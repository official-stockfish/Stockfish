// Net-free unit test for src/brilliant.cpp, linked against the engine's objects.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "brilliant.h"
#include "movegen.h"
#include "position.h"
#include "search.h"
#include "uci.h"

using namespace Stockfish;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { ++failures; std::cout << "  FAIL: " << msg << "\n"; } else { std::cout << "  ok:   " << msg << "\n"; } } while (0)

static std::unique_ptr<Position> from_fen(const std::string& fen) {
    auto p = std::make_unique<Position>();
    if (p->set(fen, false)) { std::cout << "bad fen\n"; std::exit(2); }
    return p;
}
static std::string names(const Position& pos, const std::vector<Move>& ms) {
    std::string s;
    for (Move m : ms) s += UCIEngine::move(m, false) + " ";
    (void) pos;
    return s;
}
static bool has(const std::vector<Move>& ms, const Position& pos, const std::string& uci) {
    for (Move m : ms) if (UCIEngine::move(m, false) == uci) return true;
    return false;
}
static Move mv(const Position& pos, const std::string& uci) { return UCIEngine::to_move(pos, uci); }

int main() {
    std::cout << "== start position: no sacrifices ==\n";
    {
        auto p = from_fen("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
        auto c = Brilliant::sacrifice_candidates(*p, 200);
        CHECK(c.empty(), "no candidates at startpos (" + names(*p, c) + ")");
    }

    std::cout << "== Fried Liver position (same as the Python prototype) ==\n";
    auto fl = from_fen("r1bqkb1r/ppp2ppp/2n5/3np1N1/2B5/8/PPPP1PPP/RNBQK2R w KQkq - 0 6");
    {
        auto c = Brilliant::sacrifice_candidates(*fl, 200);
        std::cout << "  candidates: " << names(*fl, c) << "\n";
        // Python prototype found exactly: Nxh7 Nxf7 Ne6 Ba6 Bb5 Bd3 Be2 Bf1 Qg4
        CHECK(c.size() == 9, "9 candidates, like the Python prototype (got " + std::to_string(c.size()) + ")");
        CHECK(has(c, *fl, "g5f7"), "Nxf7 is a candidate");
        CHECK(has(c, *fl, "g5h7"), "Nxh7 is a candidate");
        CHECK(has(c, *fl, "d1g4"), "Qg4 (hangs the queen) is a candidate");
        CHECK(!has(c, *fl, "d2d3"), "quiet d3 is not a candidate");
        auto strict = Brilliant::sacrifice_candidates(*fl, 250);
        CHECK(!has(strict, *fl, "g5f7"), "with MinSacrifice 250, Nxf7 (a 200cp sacrifice) is excluded");
    }

    std::cout << "== PV material settling ==\n";
    {
        std::vector<Move> pv = { mv(*fl, "g5f7"), mv(*fl, "e8f7") };
        int loss = Brilliant::pv_material_loss(*fl, pv);
        CHECK(loss == 200, "Nxf7 Kxf7 loses 200cp net (knight for pawn): got " + std::to_string(loss));
        std::vector<Move> single = { mv(*fl, "g5f7") };
        CHECK(Brilliant::pv_material_loss(*fl, single) == 200, "1-move PV is settled by captures: 200");
    }

    std::cout << "== already-hanging material is not a 'sacrifice' ==\n";
    {
        // White queen on d4 attacked by black rook d8; white to move. Most moves leave the queen en prise.
        auto p = from_fen("3r2k1/8/8/8/3Q4/8/8/6K1 w - - 0 1");
        auto c = Brilliant::sacrifice_candidates(*p, 200);
        CHECK(c.empty(), "hanging queen does not make random moves count as sacrifices (" + names(*p, c) + ")");
    }

    std::cout << "== a plain hanging move IS flagged ==\n";
    {
        auto p = from_fen("4k3/8/8/3p4/8/8/3R4/4K3 w - - 0 1");   // nothing hangs now
        auto c = Brilliant::sacrifice_candidates(*p, 200);
        CHECK(!has(c, *p, "d2d5"), "Rxd5 winning a pawn is not flagged");
        auto q = from_fen("4k3/8/2p5/3p4/8/8/3R4/4K3 w - - 0 1"); // d5 defended by c6
        auto c2 = Brilliant::sacrifice_candidates(*q, 200);
        CHECK(has(c2, *q, "d2d5"), "Rxd5 into a pawn recapture (R for P = -400) is flagged");
    }

    std::cout << "== select(): the brilliancy filters (synthetic scores) ==\n";
    {
        std::vector<Move> cands = { mv(*fl, "g5f7"), mv(*fl, "g5h7") };
        auto mkroot = [&](Move m, Value score, std::vector<Move> pv) {
            Search::RootMove rm(m);
            rm.score = rm.uciScore = score;
            rm.pv.clear();
            for (Move x : pv) rm.pv.push_back(x);
            return rm;
        };
        const Value PV = PawnValue;
        Move best = mv(*fl, "c4f7");
        auto sac_pv = std::vector<Move>{ mv(*fl, "g5f7"), mv(*fl, "e8f7") };
        auto bad_pv = std::vector<Move>{ mv(*fl, "g5h7"), mv(*fl, "h8h7") };

        {   // sacrifice nearly as good as best, not losing -> brilliant
            Search::RootMoves rms = { mkroot(best, Value(PV), { best }), mkroot(cands[0], Value(PV * 9 / 10), sac_pv) };
            int loss = 0, cp = 0;
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, &loss, &cp);
            CHECK(m == cands[0], "sound sacrifice is selected (loss " + std::to_string(loss) + ", cp " + std::to_string(cp) + ")");
        }
        {   // sacrifice much worse than best -> rejected
            Search::RootMoves rms = { mkroot(best, Value(PV * 3), { best }), mkroot(cands[0], Value(PV), sac_pv) };
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, nullptr, nullptr);
            CHECK(m == Move::none(), "sacrifice far below the best move is rejected");
        }
        {   // sacrifice that is losing -> rejected
            Search::RootMoves rms = { mkroot(best, Value(-PV * 3), { best }), mkroot(cands[0], Value(-PV * 3), sac_pv) };
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, nullptr, nullptr);
            CHECK(m == Move::none(), "losing sacrifice is rejected (even if it is the best move)");
        }
        {   // already completely winning -> nothing is brilliant
            Search::RootMoves rms = { mkroot(best, Value(PV * 12), { best }), mkroot(cands[0], Value(PV * 12), sac_pv) };
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, nullptr, nullptr);
            CHECK(m == Move::none(), "no brilliant move when already completely winning");
        }
        {   // the PV recoups the material -> not a real sacrifice
            std::vector<Move> recoup = { mv(*fl, "g5f7"), mv(*fl, "e8f7"), mv(*fl, "d1f3") };
            Search::RootMoves rms = { mkroot(best, Value(PV), { best }), mkroot(cands[0], Value(PV), recoup) };
            int loss = 0;
            Move m = Brilliant::select(*fl, rms, cands, {400, 60, -30, 700}, &loss, nullptr);
            CHECK(m == Move::none(), "a 200cp sacrifice is rejected when MinSacrifice is 400");
        }
        {   // two passing candidates -> higher eval wins
            Search::RootMoves rms = { mkroot(best, Value(PV), { best }),
                                      mkroot(cands[0], Value(PV * 8 / 10), sac_pv),
                                      mkroot(cands[1], Value(PV * 95 / 100), bad_pv) };
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, nullptr, nullptr);
            CHECK(m == cands[1], "of two passing candidates, the better-scoring one wins");
        }
        {   // unsearched line (score -INF) falls back to previousScore
            Search::RootMove rm(cands[0]);
            rm.previousScore = Value(PV);
            rm.previousPV.clear();
            for (Move x : sac_pv) rm.previousPV.push_back(x);
            Search::RootMoves rms = { mkroot(best, Value(PV), { best }), rm };
            Move m = Brilliant::select(*fl, rms, cands, {200, 60, -30, 700}, nullptr, nullptr);
            CHECK(m == cands[0], "falls back to the previous iteration's score/PV when a line wasn't reached");
        }
    }

    std::cout << (failures ? "\nFAILURES: " : "\nAll checks passed. failures=") << failures << "\n";
    return failures ? 1 : 0;
}
