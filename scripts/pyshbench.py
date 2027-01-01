#!/usr/bin/python3
"""Benchmark two chess engines (e.g. stockfish) against each other.

For every run the 'bench' (or 'speedtest') command of the base and the
test engine is executed concurrently on disjoint sets of physical cores,
alternating between two core sets from run to run to cancel systematic
differences between cores.  Consecutive runs form pairs with swapped
cpu sets (or swapped measurement order when running sequentially); the
diff and speedup statistics are computed over these pairs so that
systematic differences between the sets cancel, and an odd trailing
run is not used.  If the requested number of threads does not fit on an
engine's core set, the engines are run sequentially on the whole
machine instead.  Engine affinity is applied while the engines
idle waiting for input, and the output of both engines is drained
concurrently, so neither engine can be slowed down by a full pipe.

The benchmark runs until a stopping criterion is met, whichever comes
first: the 95% CI of the speedup reaching a target width (--ci-target,
0.3% by default), a maximum number of runs (--max-runs), or a time
budget (--max-time), enforced by a background timer that kills the
running engines.  Without limits it runs until interrupted with Ctrl-C;
the statistics of the completed runs are shown.

Cpu topology, isolation and affinity work on linux (sysfs, procfs) and
on windows (kernel32 api, at most 64 logical cpus); on other platforms
the engines run unpinned.

Adapted from https://github.com/hazzl/pyshbench

Usage: pyshbench.py [--speedtest] [--threads N|all] [--ci-target PCT]
                    [--max-runs N|inf] [--max-time SEC|inf] base test
"""

import argparse
import concurrent.futures
import ctypes
import functools
import math
import os
import re
import signal
import statistics
import subprocess
import sys
import textwrap
import threading
import time

# ------------------------------------------------------------- statistics


def erf_inv(x):
    """Inverse of math.erf()"""
    a = 8 * (math.pi - 3) / (3 * math.pi * (4 - math.pi))
    y = math.log(1 - x * x)
    z = 2 / (math.pi * a) + y / 2
    return math.copysign(math.sqrt(math.sqrt(z * z - y / a) - z), x)


def CDF(q):
    """CDF of the standard Gaussian law"""
    return 0.5 * (1 + math.erf(q / math.sqrt(2)))


def Quantile(p):
    """Quantile function of the standard Gaussian law"""
    assert 0 <= p <= 1
    return math.sqrt(2) * erf_inv(2 * p - 1)


def fmt_pm(x):
    """Format a value for a '+/- x' field, allowing inf and nan"""
    if math.isinf(x) or math.isnan(x):
        return f"{x}"
    return f"{round(x):n}"


def fmt_duration(seconds):
    """Format a duration for human consumption"""
    if seconds < 60:
        return f"{seconds:.1f} s"
    minutes, sec = divmod(int(seconds), 60)
    if minutes < 60:
        return f"{minutes} min {sec} s"
    hours, minutes = divmod(minutes, 60)
    return f"{hours} h {minutes} min {sec} s"


def t_quantile(df):
    """97.5% quantile of the Student t law with df degrees of freedom:
    exact values up to 3, Wallace's approximation above"""
    if df <= 3:
        return (12.706, 4.303, 3.182)[df - 1]
    z = Quantile(0.975) * (8 * df + 3) / (8 * df + 1)
    return math.sqrt(df * (math.exp(z * z / df) - 1))


def mean_sem(xs):
    """Mean and standard error of the mean.  The standard error is
    infinite when there are fewer than 2 samples, and widened by the
    ratio of the Student t and Gaussian quantiles otherwise."""
    if len(xs) < 2:
        return statistics.mean(xs), float("inf")
    widen = t_quantile(len(xs) - 1) / Quantile(0.975)
    return statistics.mean(xs), widen * statistics.stdev(xs) / math.sqrt(len(xs))


MIN_CI_PAIRS = 10  # run pairs needed before the CI target can stop the benchmark


def ci_half_width(speedups):
    """Half width of the 95% CI of the mean speedup, in percent, or None if it
    cannot be computed yet. `speedup` should contain the log of the ratios."""
    if len(speedups) < 2:
        return None
    mean, sem = mean_sem(speedups)
    # multiplying with exp(mean) for linear error propagation.
    return Quantile(0.975) * sem * math.exp(mean) * 100


# --------------------------------------------------------------- topology


def parse_cpu_list(s):
    """Parse a kernel cpu list such as '0-3,8,10-11' into a set of ints"""
    cpus = set()
    for part in s.strip().split(","):
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-")
            cpus.update(range(int(lo), int(hi) + 1))
        else:
            cpus.add(int(part))
    return cpus


def available_cpus():
    """The logical cpus we are allowed to use"""
    try:
        return sorted(os.sched_getaffinity(0))
    except AttributeError:  # not linux
        return list(range(os.cpu_count() or 1))


@functools.lru_cache(maxsize=1)
def windows_topology():
    """Cores, cache domains and numa nodes of the machine on windows.
    Returns a dict with 'cores', 'l2', 'l3' and 'numa' as lists of cpu
    sets, or None on other platforms or when the query fails.  Based on
    GetLogicalProcessorInformation: a single processor group, i.e. at
    most 64 logical cpus."""
    if os.name != "nt":
        return None

    class CacheDescriptor(ctypes.Structure):
        _fields_ = [
            ("level", ctypes.c_ubyte),
            ("associativity", ctypes.c_ubyte),
            ("line_size", ctypes.c_ushort),
            ("size", ctypes.c_ulong),
            ("type", ctypes.c_int),  # 0: unified, 1: instruction, 2: data
        ]

    class InfoUnion(ctypes.Union):
        _fields_ = [
            ("processor_core", ctypes.c_ubyte),  # smt flag
            ("numa_node", ctypes.c_ulong),
            ("cache", CacheDescriptor),
            ("reserved", ctypes.c_ulonglong * 2),
        ]

    class Info(ctypes.Structure):
        _fields_ = [
            ("mask", ctypes.c_size_t),
            ("relationship", ctypes.c_int),  # 0: core, 1: numa, 2: cache, ...
            ("u", InfoUnion),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetLogicalProcessorInformation.argtypes = [
        ctypes.POINTER(Info),
        ctypes.POINTER(ctypes.c_ulong),
    ]
    size = ctypes.c_ulong(0)
    kernel32.GetLogicalProcessorInformation(None, ctypes.byref(size))
    if size.value == 0 or size.value % ctypes.sizeof(Info) != 0:
        return None  # query failed, or an unexpected struct layout
    entries = (Info * (size.value // ctypes.sizeof(Info)))()
    size = ctypes.c_ulong(ctypes.sizeof(entries))
    if not kernel32.GetLogicalProcessorInformation(entries, ctypes.byref(size)):
        return None

    result = {"cores": [], "l2": [], "l3": [], "numa": []}
    for entry in entries:
        cpus = {c for c in range(64) if (entry.mask >> c) & 1}
        if entry.relationship == 0:  # processor core
            result["cores"].append(cpus)
        elif entry.relationship == 1:  # numa node
            result["numa"].append(cpus)
        elif (
            entry.relationship == 2  # cache
            and entry.u.cache.level in (2, 3)
            and entry.u.cache.type != 1
        ):
            result[f"l{entry.u.cache.level}"].append(cpus)
    return result


def windows_domains(kind, cpuset):
    """Cpus grouped by 'numa', 'l2' or 'l3' domain on windows, or None"""
    info = windows_topology()
    if info is None:
        return None
    domains, seen = [], set()
    for domain in info[kind]:
        cpus = domain & cpuset
        if not cpus or cpus & seen:
            return None
        domains.append(cpus)
        seen |= cpus
    return domains if seen == cpuset else None


def _windows_set_affinity(pid, cpus):
    """Pin a process to cpus on windows (single processor group only)"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.restype = ctypes.c_void_p
    kernel32.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
    kernel32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    mask = 0
    for c in cpus:
        mask |= 1 << c
    if mask >> 64:
        raise OSError("pinning to cpus beyond 63 is not supported on windows")
    handle = kernel32.OpenProcess(0x0200, False, pid)  # PROCESS_SET_INFORMATION
    if not handle:
        raise OSError(ctypes.get_last_error(), "OpenProcess failed")
    try:
        if not kernel32.SetProcessAffinityMask(handle, mask):
            raise OSError(ctypes.get_last_error(), "SetProcessAffinityMask failed")
    finally:
        kernel32.CloseHandle(handle)


def affinity_supported():
    """Whether set_cpu_affinity() is implemented for this platform"""
    return hasattr(os, "sched_setaffinity") or os.name == "nt"


def set_cpu_affinity(pid, cpus):
    """Pin a process to the given cpus (linux and windows)"""
    if hasattr(os, "sched_setaffinity"):
        os.sched_setaffinity(pid, cpus)
    elif os.name == "nt":
        _windows_set_affinity(pid, cpus)
    else:
        raise AttributeError("no cpu affinity support on this platform")


def core_groups(cpus):
    """Partition cpus into physical cores, keeping hyperthread siblings
    together in the same group.  Tries the kernel topology in sysfs
    first, then falls back to /proc/cpuinfo."""

    cpuset = set(cpus)

    def from_windows():
        info = windows_topology()
        if info is None:
            return None
        groups, seen = [], set()
        for domain in info["cores"]:
            cpugroup = domain & cpuset
            if not cpugroup or cpugroup & seen:
                return None
            groups.append(sorted(cpugroup))
            seen |= cpugroup
        return groups if seen == cpuset else None

    def from_sysfs():
        groups, seen = [], set()
        for c in cpus:
            if c in seen:
                continue
            path = f"/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list"
            try:
                with open(path) as f:
                    sibs = parse_cpu_list(f.read()) & cpuset
            except (OSError, ValueError):
                return None
            if not sibs:
                return None
            groups.append(sorted(sibs))
            seen |= sibs
        return groups if seen == cpuset else None

    def from_cpuinfo():
        info, cur = {}, {}
        try:
            with open("/proc/cpuinfo") as f:
                for line in f:
                    if not line.strip():
                        cur = {}
                        continue
                    if ":" not in line:
                        continue
                    key, val = (t.strip() for t in line.split(":", 1))
                    cur[key] = val
                    if key == "core id" and "processor" in cur and "physical id" in cur:
                        info[int(cur["processor"])] = (cur["physical id"], val)
        except (OSError, ValueError):
            return None
        if set(info) != cpuset:
            return None
        bycore = {}
        for c in cpus:
            bycore.setdefault(info[c], []).append(c)
        return list(bycore.values())

    groups = from_windows() or from_sysfs() or from_cpuinfo()
    if not groups:
        print("Warning: cannot detect cpu topology, assuming one core per cpu")
        groups = [[c] for c in cpus]
    return sorted(groups, key=lambda g: g[0])


def cache_domains(cpus, level):
    """Cpus grouped by the cache of the given level, or None"""
    cpuset = set(cpus)
    if windows_topology() is not None:
        return windows_domains(f"l{level}", cpuset)
    domains, seen = [], set()
    for c in cpus:
        if c in seen:
            continue
        shared = set()
        try:
            for idx in os.listdir(f"/sys/devices/system/cpu/cpu{c}/cache"):
                if not idx.startswith("index"):
                    continue
                base = f"/sys/devices/system/cpu/cpu{c}/cache/{idx}"
                with open(f"{base}/level") as f:
                    if int(f.read()) != level:
                        continue
                with open(f"{base}/shared_cpu_list") as f:
                    shared |= parse_cpu_list(f.read())
        except (OSError, ValueError):
            return None
        shared &= cpuset
        if not shared or shared & seen:
            return None
        domains.append(shared)
        seen |= shared
    return domains if seen == cpuset else None


def numa_domains(cpus):
    """Cpus grouped by numa node, or None"""
    if windows_topology() is not None:
        return windows_domains("numa", set(cpus))
    bynode = {}
    for c in cpus:
        try:
            nodes = [
                d
                for d in os.listdir(f"/sys/devices/system/cpu/cpu{c}")
                if d.startswith("node")
            ]
        except OSError:
            return None
        if len(nodes) != 1:
            return None
        bynode.setdefault(nodes[0], set()).add(c)
    return list(bynode.values())


def isolation_units(cpus, groups):
    """The units to alternate between the engines: the coarsest of numa
    node, L3 or L2 cache domain partitioning with at least two domains,
    falling back to physical cores.  Units are lists of core groups."""

    def as_units(domains):
        """Merge core groups into domains, or None if the domains do not
        partition the core groups"""
        units, covered = [], set()
        for domain in domains:
            inside = [g for g in groups if set(g) <= domain]
            flat = {c for g in inside for c in g}
            if flat != domain or flat & covered:
                return None
            units.append(inside)
            covered |= flat
        return units if covered == set(cpus) else None

    candidates = [
        ("NUMA node", numa_domains(cpus)),
        ("L3 cache domain", cache_domains(cpus, 3)),
        ("L2 cache domain", cache_domains(cpus, 2)),
    ]
    for name, domains in candidates:
        if not domains or len(domains) < 2 or len(domains) >= len(groups):
            continue
        units = as_units(domains)
        if units:
            return name, units
    return "physical core", [[g] for g in groups]


# -------------------------------------------------------------- measuring


NPS_RE = re.compile(r"Nodes/second\s*:\s*(\d+)")
NODES_RE = re.compile(r"nodes searched\s*:\s*(\d+)", re.IGNORECASE)
NAME_RE = re.compile(r"^id name (.+?)\s*$", re.MULTILINE)


class EngineError(Exception):
    pass


ENGINE_TIMEOUT = 600  # seconds to wait for an engine to finish 'bench'

_live_procs = set()  # engine processes that are currently running

_time_exceeded = False  # set when the --max-time budget is exceeded


def kill_live_engines():
    """Kill all engines that are currently running"""
    for proc in list(_live_procs):
        try:
            proc.kill()
        except OSError:
            pass


def _sigint_handler(signum, frame):
    # kill the engines so that pending reads finish immediately, then
    # behave like the default handler
    kill_live_engines()
    raise KeyboardInterrupt


def _expire_time_budget():
    """Kill the engines once the time budget is exceeded (timer thread)"""
    global _time_exceeded
    _time_exceeded = True
    kill_live_engines()


def run_engine(engine, commands, cpus=None):
    """Start engine, feed it commands on stdin, return its full output"""
    try:
        proc = subprocess.Popen(
            [engine],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        )
    except OSError as e:
        raise EngineError(f"cannot start {engine}: {e}")
    _live_procs.add(proc)
    try:
        # The engine idles until it receives input, so pinning it now
        # cannot race with the benchmark itself.
        if cpus is not None and affinity_supported():
            try:
                set_cpu_affinity(proc.pid, cpus)
            except (AttributeError, OSError) as e:
                print(f"Warning: could not pin {engine} to cpus {cpus}: {e}")
        try:
            out, _ = proc.communicate(commands, timeout=ENGINE_TIMEOUT)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            raise EngineError(f"{engine} did not finish within {ENGINE_TIMEOUT} s")
    finally:
        _live_procs.discard(proc)
    return out


def measure(engine, command, cpus=None):
    """Run one test command of the engine pinned to cpus, returns
    (nps, nodes searched)"""
    out = run_engine(engine, f"uci\n{command}\nquit\n", cpus)
    m = NPS_RE.search(out)
    if not m:
        raise EngineError(
            f"no 'Nodes/second' found in output of {engine} "
            f"(engine crashed or not uci compatible?), output was:\n{out[:1000]}"
        )
    nodes = NODES_RE.search(out)
    return int(m.group(1)), int(nodes.group(1)) if nodes else None


def nodes_summary(nodes):
    """Human readable summary of the node counts over all runs"""
    if not nodes or None in nodes:
        return "?"
    lo, hi = min(nodes), max(nodes)
    return f"{lo}" if lo == hi else f"{lo}..{hi} (varies between runs!)"


# ------------------------------------------------------------------- cli


def threads_arg(s):
    """Parse the --threads argument: an integer >= 1 or 'all'"""
    if s == "all":
        return s
    try:
        n = int(s)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid thread count {s!r}")
    if n < 1:
        raise argparse.ArgumentTypeError("thread count must be >= 1")
    return n


def ci_target_arg(s):
    """Parse the --ci-target argument: a non-negative number of percent"""
    try:
        v = float(s)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid CI target {s!r}")
    if v < 0:
        raise argparse.ArgumentTypeError("CI target must be >= 0")
    return v


def max_runs_arg(s):
    """Parse the --max-runs argument: a positive integer or 'inf'"""
    if s == "inf":
        return float("inf")
    try:
        n = int(s)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid run count {s!r}")
    if n < 1:
        raise argparse.ArgumentTypeError("run count must be >= 1")
    return n


def max_time_arg(s):
    """Parse the --max-time argument: a positive number of seconds or 'inf'"""
    if s == "inf":
        return float("inf")
    try:
        v = float(s)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid time budget {s!r}")
    if v <= 0:
        raise argparse.ArgumentTypeError("time budget must be > 0")
    return v


def parse_args():
    parser = argparse.ArgumentParser(
        description="Benchmark two chess engines against each other by running "
        "'bench' (default) or 'speedtest' on both. Runs until the 95% CI of "
        "the speedup reaches the target width (0.3% by default), or another "
        "limit is reached; without limits until interrupted with Ctrl-C."
    )
    parser.add_argument("base", help="path to the baseline engine")
    parser.add_argument("test", help="path to the test engine")
    parser.add_argument(
        "--speedtest",
        action="store_true",
        help="run the engines' 'speedtest' command instead of 'bench' "
        "(the engine default movetime of 150 s per engine run applies)",
    )
    parser.add_argument(
        "--threads",
        default="1",
        type=threads_arg,
        metavar="N|all",
        help="threads per engine, an integer or 'all' (default: 1). If the "
        "threads do not fit on the core set of an engine, the engines run "
        "sequentially on the whole machine. The hash size scales with the "
        "threads, matching the engine defaults at the default thread count "
        "(16 MiB per thread for bench, 128 MiB per thread for speedtest)",
    )
    parser.add_argument(
        "--ci-target",
        default=0.3,
        type=ci_target_arg,
        metavar="PCT",
        help="stop once the 95%% CI of the speedup is at most PCT percent "
        "wide; 0 disables the target (default: 0.3)",
    )
    parser.add_argument(
        "--max-runs",
        default=float("inf"),
        type=max_runs_arg,
        metavar="N",
        help="stop after at most N completed runs (default: inf)",
    )
    parser.add_argument(
        "--max-time",
        default=float("inf"),
        type=max_time_arg,
        metavar="SEC",
        help="stop once SEC seconds have elapsed, killing running engines "
        "like Ctrl-C (default: inf)",
    )
    return parser.parse_args()


def test_command(kind, threads):
    """The engine command running one measurement.  The hash size scales
    with the thread count, matching the engine defaults at the default
    thread count (16 MiB per thread for bench, 128 MiB for speedtest)."""
    if kind == "speedtest":
        return f"speedtest {threads} {128 * threads}"
    return f"bench {16 * threads} {threads} 13"


def main():
    args = parse_args()
    base_engine, test_engine = args.base, args.test
    kind = "speedtest" if args.speedtest else "bench"

    # kill the engines immediately when interrupted with Ctrl-C
    signal.signal(signal.SIGINT, _sigint_handler)

    print("Base:", base_engine)
    print("Test:", test_engine)

    # determine the physical cores and two disjoint sets of them to run
    # the engines on, alternating from run to run
    cpus = available_cpus()
    groups = core_groups(cpus)
    level, units = isolation_units(cpus, groups)
    threads = len(cpus) if args.threads == "all" else args.threads
    threads_str = f"all ({threads})" if args.threads == "all" else str(threads)
    command = test_command(kind, threads)
    print(f"Test kind: {kind}, threads: {threads_str}")
    print(f"Engine command: {command}")

    # alternate whole isolation units (cache domains or cores) between
    # the engines, swapping every run
    if len(units) >= 2:
        engine_sets = [[], []]  # core groups per engine
        for j, unit in enumerate(units):
            engine_sets[j % 2].append(unit)
        cpu_sets = [
            sorted(c for unit in engine_set for group in unit for c in group)
            for engine_set in engine_sets
        ]
        cores_per_set = min(sum(len(unit) for unit in s) for s in engine_sets)
    else:
        cpu_sets = None

    if not affinity_supported():
        print("Warning: no cpu affinity support on this platform, running unpinned")

    # the engines can run concurrently if each engine fits with its
    # threads on its own set of cores
    if cpu_sets is not None and threads <= cores_per_set:
        if affinity_supported():
            print(f"Isolating engines per {level}")
            print("CPU sets:")
            for s in cpu_sets:
                print(
                    textwrap.fill(
                        str(s), width=76, initial_indent="  ", subsequent_indent="  "
                    )
                )
        sequential = False
    else:
        if cpu_sets is None:
            print("Not enough cores to isolate the engines, running sequentially")
        else:
            print(
                f"Not enough cores per engine set for {threads_str} threads, "
                "running sequentially"
            )
        if threads > len(cpus):
            print(f"Warning: {threads} threads on only {len(cpus)} cpus")
        sequential = True

    base, test, speedup = [], [], []
    pair_diff, pair_speedup = [], []
    running_estimates = []
    base_nodes, test_nodes = [], []
    stop_message = None
    start_time = None
    timer = None

    def time_budget_message(runs):
        return f"Stopped after {runs} runs: time budget of {args.max_time:g} s exceeded"

    try:
        # check that both engines start, and get their uci names (this
        # also warms them up before the first measured run)
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            base_fut = pool.submit(run_engine, base_engine, "uci\nquit\n")
            test_fut = pool.submit(run_engine, test_engine, "uci\nquit\n")
            m = NAME_RE.search(base_fut.result())
            base_name = m.group(1) if m else base_engine
            m = NAME_RE.search(test_fut.result())
            test_name = m.group(1) if m else test_engine
        print("Base engine:", base_name)
        print("Test engine:", test_name)

        print(
            "{:>3} {:>12} {:>12} {:>12} {:>9} {:>18}".format(
                "run", "base", "test", "diff", "speedup", "estimate +/- CI/2"
            )
        )

        # a background timer enforces the time budget by killing the
        # engines, like Ctrl-C
        start_time = time.monotonic()
        if args.max_time != float("inf"):
            timer = threading.Timer(args.max_time, _expire_time_budget)
            timer.daemon = True
            timer.start()

        i = 0
        while True:
            if _time_exceeded:
                stop_message = time_budget_message(len(base))
                break
            i += 1
            if sequential:
                # not enough cores: run the engines one after the other,
                # alternating the order to cancel drift over time
                if i % 2 == 1:
                    b = measure(base_engine, command, cpus)
                    t = measure(test_engine, command, cpus)
                else:
                    t = measure(test_engine, command, cpus)
                    b = measure(base_engine, command, cpus)
            else:
                with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                    base_fut = pool.submit(
                        measure, base_engine, command, cpu_sets[(i - 1) % 2]
                    )
                    test_fut = pool.submit(
                        measure, test_engine, command, cpu_sets[i % 2]
                    )
                    b, t = base_fut.result(), test_fut.result()
            base.append(b[0])
            test.append(t[0])
            base_nodes.append(b[1])
            test_nodes.append(t[1])
            sp = math.log(t[0] / b[0])
            speedup.append(sp)
            if i % 2 == 0:
                # this run and the previous one had swapped cpu sets (or
                # swapped measurement order): pair them so systematic
                # differences between the sets cancel
                pair_diff.append(((test[-2] - base[-2]) + (test[-1] - base[-1])) / 2)
                pair_speedup.append((speedup[-2] + speedup[-1]) / 2)
            half = ci_half_width(pair_speedup)
            est_str = "-"
            if half is not None:
                est_pct = 100 * math.expm1(statistics.mean(pair_speedup))
                est_str = f"{est_pct:+.2f}% +/- {half:.2f}%"
                running_estimates.append((est_pct, half))
            print(
                f"{i:>3} {b[0]:>12n} {t[0]:>12n} {t[0] - b[0]:>+12n} {100 * math.expm1(sp):>+8.2f}% {est_str:>18}"
            )
            # stopping criteria, whichever comes first
            if (
                half is not None
                and len(pair_speedup) >= MIN_CI_PAIRS
                and 2 * half <= args.ci_target
            ):
                stop_message = (
                    f"Stopped after {i} runs: CI target of {args.ci_target:g}% reached "
                    f"(width {2 * half:.2f}%)"
                )
                break
            if i >= args.max_runs:
                width = "" if half is None else f" (CI width {2 * half:.2f}%)"
                stop_message = f"Stopped after {i} runs: --max-runs reached{width}"
                break
    except KeyboardInterrupt:
        kill_live_engines()
        stop_message = f"Interrupted after {len(base)} runs"
    except EngineError:
        # engines killed by the time budget report truncated output
        if _time_exceeded:
            stop_message = time_budget_message(len(base))
        else:
            raise
    finally:
        if timer is not None:
            timer.cancel()

    if stop_message:
        print("\n" + stop_message)
        if start_time is not None:
            elapsed = time.monotonic() - start_time
            print(f"Benchmarking time: {fmt_duration(elapsed)}")
    if not base:
        sys.exit(1)

    # diff and speedup statistics are computed over the run pairs; with
    # fewer than 2 runs there is no pair and the single run is used
    if pair_diff:
        diff_values, speedup_values = pair_diff, pair_speedup
    else:
        diff_values = [t - b for b, t in zip(base, test)]
        speedup_values = speedup
    base_mean, base_sem = mean_sem(base)
    test_mean, test_sem = mean_sem(test)
    diff_mean, diff_sem = mean_sem(diff_values)
    speedup_mean, speedup_sem = mean_sem(speedup_values)
    ci = Quantile(0.975)

    title = f"Result of {len(base):3n} runs ({command})"
    print(f"\n{title}\n{'=' * len(title)}")

    def p_faster(threshold):
        """P(true speedup >= threshold percent)"""
        if threshold <= -100:
            return 1.0
        limit = math.log1p(threshold / 100)
        if math.isinf(speedup_sem) or math.isnan(speedup_sem):
            return float("nan")
        if speedup_sem == 0:
            return (
                1.0 if speedup_mean > limit else (0.5 if speedup_mean == limit else 0.0)
            )
        return CDF((speedup_mean - limit) / speedup_sem)

    speedup_pct = 100 * math.expm1(speedup_mean)
    low = 100 * math.expm1(speedup_mean - ci * speedup_sem)
    high = 100 * math.expm1(speedup_mean + ci * speedup_sem)
    # window of speedup thresholds around the measured speedup
    center = round(speedup_pct / 0.25) * 0.25
    thresholds = sorted({0.0} | {center + 0.25 * k for k in range(-2, 3)})

    lines = [
        (
            f"base ({os.path.basename(base_engine)})",
            f"{round(base_mean):>12n} +/- {fmt_pm(ci * base_sem)} nps  (nodes searched: {nodes_summary(base_nodes)})",
        ),
        (
            f"test ({os.path.basename(test_engine)})",
            f"{round(test_mean):>12n} +/- {fmt_pm(ci * test_sem)} nps  (nodes searched: {nodes_summary(test_nodes)})",
        ),
        (
            "diff",
            f"{round(diff_mean):>+12n} +/- {fmt_pm(ci * diff_sem)}",
        ),
        (
            "speedup (test/base)",
            f"{speedup_pct:>+7.2f}%   [95% CI: {low:>+7.2f}% .. {high:>+7.2f}%]",
        ),
    ]
    if len(running_estimates) >= 2:
        consistent = sum(
            abs(speedup_pct - est) <= half for est, half in running_estimates
        )
        total = len(running_estimates)
        lines.append(
            (
                "running estimates consistent with final",
                f"{consistent} of {total} ({100 * consistent / total:.1f}%)",
            )
        )
    probs_start = len(lines)
    lines += [
        (
            "P(test faster than base)"
            if t == 0
            else f"P(test {t:+.2f}% faster than base)",
            f"{100 * p_faster(t):>7.2f}%",
        )
        for t in thresholds
    ]

    width = max(len(label) for label, _ in lines)
    for i, (label, value) in enumerate(lines):
        if i == 3 or i == probs_start:
            # blank lines before the speedup and the probabilities
            print()
        print(f"{label:<{width}} = {value}")

    if len(base) > 1 and len(base) % 2 == 1:
        print(
            "\nNote: odd run count, the last run has no swap partner "
            "and is not used in the diff and speedup statistics."
        )

    if (
        base_nodes
        and test_nodes
        and None not in base_nodes
        and None not in test_nodes
        and len(set(base_nodes)) == 1
        and len(set(test_nodes)) == 1
        and base_nodes[0] != test_nodes[0]
    ):
        print("\nNote: the engines searched a different number of nodes.")

    cpu = ""
    if os.path.exists("/proc/cpuinfo"):
        exp = re.compile(r"^model name\s+:\s+(.*)$")
        with open("/proc/cpuinfo", "r") as infile:
            for line in infile:
                m = exp.match(line)
                if m:
                    cpu = m.group(1)
                    break
    elif os.name == "nt":
        import winreg

        key = r"HARDWARE\DESCRIPTION\System\CentralProcessor\0"
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key) as k:
            cpu = winreg.QueryValueEx(k, "ProcessorNameString")[0].strip()
    if cpu == "":
        cpu = "unknown"
    print("\nCPU:", len(groups), "x", cpu)
    print("Hyperthreading:", "on" if any(len(g) > 1 for g in groups) else "off", "\n")


if __name__ == "__main__":
    try:
        main()
    except EngineError as e:
        sys.exit(f"Error: {e}")
