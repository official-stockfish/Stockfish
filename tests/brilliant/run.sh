#!/bin/sh
# Net-free unit tests for src/brilliant.cpp (sacrifice detection, PV material
# settling and the brilliancy filters). They do not need an NNUE network.
#
# Usage:  sh tests/brilliant/run.sh        (from the repository root)
set -e
cd "$(dirname "$0")/../../src"
make -j"$(nproc 2>/dev/null || echo 2)" all ARCH="${ARCH:-x86-64}" EXTRACXXFLAGS=-DNNUE_EMBEDDING_OFF >/dev/null
OBJS=$(ls ./*.o | grep -v '/main\.o$' | tr '\n' ' ')
g++ -std=c++17 -O1 -fno-exceptions -DNNUE_EMBEDDING_OFF -DNDEBUG -DIS_64BIT -msse -DUSE_SSE2 -msse2 \
    -m64 -flto -flto-partition=one -I. -o /tmp/brilliant_test ../tests/brilliant/brilliant_test.cpp $OBJS -lpthread
/tmp/brilliant_test
