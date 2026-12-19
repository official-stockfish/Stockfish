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

// "Brilliant move" selection.
//
// A brilliant move, as defined here, is a sound sacrifice: a move that really
// gives up material, yet whose search score shows it is not losing, is almost
// as good as the best move, and wasn't played from an already-won position.
//
// How it is used by the search (see Search::Worker::start_searching):
//   1. Before searching, sacrifice_candidates() lists legal root moves that
//      statically give up material. If there are none, search is unchanged.
//   2. Otherwise every root move is searched as a MultiPV line, so each
//      candidate gets a proper score and principal variation.
//   3. When the search ends, select() picks the best candidate that passes
//      the filters below. If one exists it is played instead of the usual
//      best move, otherwise the search result is unchanged.

#ifndef BRILLIANT_H_INCLUDED
#define BRILLIANT_H_INCLUDED

#include <vector>

#include "position.h"
#include "search.h"
#include "types.h"

namespace Stockfish::Brilliant {

struct Params {
    int minSacrifice;  // centipawns of material that must really be given up
    int maxEvalLoss;   // allowed drop in eval (cp) versus the best move
    int minEvalAfter;  // the sacrifice must not evaluate below this (cp)
    int maxEvalBefore; // do nothing if the position is already this winning (cp)
};

// Legal moves from `root` that statically give up at least `minSacrificeCp`
// centipawns of material (after all captures have played out). Material that
// would be lost anyway by passing is not counted against a move, so a hanging
// queen does not make every move in the position look like a sacrifice.
std::vector<Move> sacrifice_candidates(const Position& root, int minSacrificeCp);

// Material (cp) the side to move at `root` has given up by the end of `pv`,
// once the remaining captures are settled. Positive means material was lost.
int pv_material_loss(const Position& root, const std::vector<Move>& pv);

// Picks the best brilliant move among `candidates`, or Move::none(). Scores in
// `rootMoves` are converted to centipawns with UCIEngine::to_cp(). If a move
// is chosen and `loss`/`cp` are non-null they receive its material sacrifice
// and its eval, both in centipawns.
Move select(const Position&          root,
            const Search::RootMoves& rootMoves,
            const std::vector<Move>& candidates,
            const Params&            params,
            int*                     loss,
            int*                     cp);

}  // namespace Stockfish::Brilliant

#endif  // #ifndef BRILLIANT_H_INCLUDED
