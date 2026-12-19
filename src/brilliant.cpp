/*
  BrilliantFish, a Stockfish-based UCI chess engine.

  BrilliantFish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  BrilliantFish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "brilliant.h"

#include <algorithm>
#include <climits>
#include <memory>

#include "movegen.h"
#include "position.h"
#include "uci.h"

namespace Stockfish::Brilliant {

namespace {

// Material is counted in centipawns with the classical values below,
// independent of the engine's internal Value scale.
constexpr int    MateScore = 1000000;
constexpr int    QsDepth   = 6;
constexpr usize  MaxPvPlies = 12;
constexpr int    DecisiveCp = 100000;

constexpr int cp_value(PieceType pt) {
    switch (pt)
    {
    case PAWN :
        return 100;
    case KNIGHT :
    case BISHOP :
        return 300;
    case ROOK :
        return 500;
    case QUEEN :
        return 900;
    default :
        return 0;
    }
}

int side_material(const Position& pos, Color c) {
    return 100 * pos.count<PAWN>(c) + 300 * (pos.count<KNIGHT>(c) + pos.count<BISHOP>(c))
         + 500 * pos.count<ROOK>(c) + 900 * pos.count<QUEEN>(c);
}

// Material balance in centipawns from `c`'s point of view.
int balance(const Position& pos, Color c) { return side_material(pos, c) - side_material(pos, ~c); }

int mvv_lva(const Position& pos, Move m) {
    PieceType victim =
      m.type_of() == EN_PASSANT ? PAWN : type_of(pos.piece_on(m.to_sq()));
    PieceType attacker = type_of(pos.piece_on(m.from_sq()));
    int       score    = 10 * cp_value(victim) - cp_value(attacker);
    if (m.type_of() == PROMOTION)
        score += cp_value(m.promotion_type());
    return score;
}

// Capture-only search on material. Returns the balance for the side to move.
int qsearch(Position& pos, int alpha, int beta, int depth) {
    const MoveList<ALL> legal(pos);
    const bool          inCheck = bool(pos.checkers());

    if (legal.size() == 0)
        return inCheck ? -MateScore : balance(pos, pos.side_to_move());

    std::vector<Move> moves;
    moves.reserve(32);
    int best;

    if (inCheck)
    {
        if (depth <= 0)
            return balance(pos, pos.side_to_move());
        best = -MateScore;
        moves.assign(legal.begin(), legal.end());
    }
    else
    {
        const int stand = balance(pos, pos.side_to_move());
        if (depth <= 0 || stand >= beta)
            return stand;
        best  = stand;
        alpha = std::max(alpha, stand);
        for (Move m : legal)
            if (pos.capture(m) || m.type_of() == PROMOTION)
                moves.push_back(m);
    }

    std::sort(moves.begin(), moves.end(),
              [&](Move a, Move b) { return mvv_lva(pos, a) > mvv_lva(pos, b); });

    for (Move m : moves)
    {
        pos.do_move(m);
        const int score = -qsearch(pos, -beta, -alpha, depth - 1);
        pos.undo_move(m);

        best = std::max(best, score);
        if (best >= beta)
            break;
        alpha = std::max(alpha, best);
    }
    return best;
}

// Material balance for `us` once all captures have played out.
int settled_balance(Position& pos, Color us) {
    if (MoveList<ALL>(pos).size() == 0)
        return balance(pos, us);

    const int q = qsearch(pos, -MateScore, MateScore, QsDepth);
    return pos.side_to_move() == us ? q : -q;
}

std::unique_ptr<Position> copy_of(const Position& root) {
    auto pos = std::make_unique<Position>();
    if (pos->set(root.fen(), root.is_chess960()))  // returns an error value on failure
        return nullptr;
    return pos;
}

int to_centipawns(Value v, const Position& root) {
    if (is_win(v))
        return DecisiveCp;
    if (is_loss(v))
        return -DecisiveCp;
    return UCIEngine::to_cp(v, root);
}

}  // namespace


std::vector<Move> sacrifice_candidates(const Position& root, int minSacrificeCp) {

    std::vector<Move> out;

    auto posPtr = copy_of(root);
    if (!posPtr)
        return out;
    Position& pos = *posPtr;

    const Color us    = pos.side_to_move();
    const int   start = balance(pos, us);

    // Material we would lose anyway by passing is not part of a move's sacrifice.
    int passLoss = 0;
    if (!pos.checkers())
    {
        pos.do_null_move();
        passLoss = std::max(0, start - settled_balance(pos, us));
        pos.undo_null_move();
    }

    const MoveList<ALL> moves(pos);
    for (Move m : moves)
    {
        pos.do_move(m);

        // Mate and stalemate are not sacrifices
        if (MoveList<ALL>(pos).size() == 0)
        {
            pos.undo_move(m);
            continue;
        }

        const int loss = start - settled_balance(pos, us);
        pos.undo_move(m);

        if (loss - passLoss >= minSacrificeCp)
            out.push_back(m);
    }
    return out;
}


int pv_material_loss(const Position& root, const std::vector<Move>& pv) {

    auto posPtr = copy_of(root);
    if (!posPtr)
        return 0;
    Position& pos = *posPtr;

    const Color us    = pos.side_to_move();
    const int   start = balance(pos, us);

    usize plies = 0;
    for (Move m : pv)
    {
        if (plies++ >= MaxPvPlies || m == Move::none() || !MoveList<ALL>(pos).contains(m))
            break;
        pos.do_move(m);
    }

    return start - settled_balance(pos, us);
}


Move select(const Position&          root,
            const Search::RootMoves& rootMoves,
            const std::vector<Move>& candidates,
            const Params&            params,
            int*                     lossOut,
            int*                     cpOut) {

    // Score of a root move: the latest one if this iteration searched it,
    // otherwise the one from the last completed iteration.
    auto line_score = [](const Search::RootMove& rm) {
        return rm.score != -VALUE_INFINITE ? rm.score : rm.previousScore;
    };

    int bestCp = INT_MIN;
    for (const auto& rm : rootMoves)
    {
        const Value v = line_score(rm);
        if (v != -VALUE_INFINITE)
            bestCp = std::max(bestCp, to_centipawns(v, root));
    }

    // No usable scores, or the position is already completely winning:
    // nothing can be "brilliant", so play the normal best move.
    if (bestCp == INT_MIN || bestCp >= params.maxEvalBefore)
        return Move::none();

    Move best       = Move::none();
    int  bestMoveCp = INT_MIN, bestLoss = 0;

    for (Move cand : candidates)
    {
        const auto it = std::find(rootMoves.begin(), rootMoves.end(), cand);
        if (it == rootMoves.end())
            continue;

        const Value v = line_score(*it);
        if (v == -VALUE_INFINITE)
            continue;

        const int cp = to_centipawns(v, root);
        if (cp < params.minEvalAfter || cp < bestCp - params.maxEvalLoss)
            continue;

        const auto& pvMoves = it->score != -VALUE_INFINITE ? it->pv : it->previousPV;
        const int   loss    = pv_material_loss(root, std::vector<Move>(pvMoves.begin(), pvMoves.end()));
        if (loss < params.minSacrifice)
            continue;

        if (cp > bestMoveCp || (cp == bestMoveCp && loss > bestLoss))
        {
            best       = cand;
            bestMoveCp = cp;
            bestLoss   = loss;
        }
    }

    if (best != Move::none())
    {
        if (lossOut)
            *lossOut = bestLoss;
        if (cpOut)
            *cpOut = bestMoveCp;
    }
    return best;
}

}  // namespace Stockfish::Brilliant
