/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2027 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// Input features Knight_MobCover, Knight_Blockade and Bishop_Triangle of NNUE evaluation function
//   Knight_MobCover: enemy pawns attacking a knight's destination squares
//   Knight_Blockade: pawns blocked by an enemy knight
//   Bishop_Triangle: enemy pawns on the four squares ahead of a bishop

#ifndef NNUE_FEATURES_TRIO_INCLUDED
#define NNUE_FEATURES_TRIO_INCLUDED

#include <vector>

#include "../../misc.h"
#include "../../types.h"
#include "../nnue_common.h"
#include "pp_3wide.h"

namespace Stockfish {
class Position;
}

namespace Stockfish::Eval::NNUE::Features {

class Trio {
   public:
    static constexpr u32 MobCoverHashValue = 0x4b4d4332u;
    static constexpr u32 BlockadeHashValue = 0x4b424b32u;
    static constexpr u32 TriangleHashValue = 0x42545231u;

    static constexpr IndexType MobCoverDimensions = 2 * 64 * 48;
    static constexpr IndexType BlockadeDimensions = 2 * 48;
    static constexpr IndexType TriangleDimensions = 2 * 64 * 16;
    static constexpr IndexType Dimensions =
      MobCoverDimensions + BlockadeDimensions + TriangleDimensions;

    // Pruned input size
    static constexpr IndexType RowCount  = 1772;
    static constexpr IndexType IndexBase = PP_3Wide::IndexBase + PP_3Wide::RowCount;
    static constexpr IndexType NoRow     = IndexType(-1);

    static constexpr IndexType MaxActiveDimensions = 96;

    // Features of the rows kept
    static std::vector<u16> features_of_rows();

    using DiffType = Dirties;

#ifdef USE_AVX512ICL
    // Lanes where a piece has a partner
    static u16 partners(__m512i board, Piece pc, Square s);
    // Same for two squares, the second one in the upper half
    static u32 partners(__m512i board, Piece pc, Square from, Square to);
#endif

    static void list_active_rows(Color                   perspective,
                                 const Position&         pos,
                                 const ThreatWeightType* weights,
                                 RowLists&               lists);

    static void list_changed_rows(Color                   perspective,
                                  Square                  ksq,
                                  const DiffType&         diff,
                                  const ThreatWeightType* weights,
                                  RowLists&               lists,
                                  bool                    takeBack);
};

}  // namespace Stockfish::Eval::NNUE::Features

#endif  // #ifndef NNUE_FEATURES_TRIO_INCLUDED
