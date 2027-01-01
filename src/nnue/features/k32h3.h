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

//Definition of input features K32H3 of NNUE evaluation function

#ifndef NNUE_FEATURES_K32H3_H_INCLUDED
#define NNUE_FEATURES_K32H3_H_INCLUDED

#include <array>

#include "../../misc.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish {
class Position;
}

namespace Stockfish::Eval::NNUE::Features {

// Feature K32H3: Combination of the position of own king (32 buckets), a piece-square block (3 states)
// and piece-square positions. Position mirrored such that king is always on e..h files.
class K32H3 {

    // Unique number for each piece type on each square
    enum {
        PS_NONE     = 0,
        PS_W_PAWN   = 0,
        PS_B_PAWN   = 1 * SQUARE_NB,
        PS_W_KNIGHT = 2 * SQUARE_NB,
        PS_B_KNIGHT = 3 * SQUARE_NB,
        PS_W_BISHOP = 4 * SQUARE_NB,
        PS_B_BISHOP = 5 * SQUARE_NB,
        PS_W_ROOK   = 6 * SQUARE_NB,
        PS_B_ROOK   = 7 * SQUARE_NB,
        PS_W_QUEEN  = 8 * SQUARE_NB,
        PS_B_QUEEN  = 9 * SQUARE_NB,
        PS_KING     = 10 * SQUARE_NB,
        PS_NB       = 11 * SQUARE_NB
    };

    alignas(64) static constexpr u16 PieceSquareIndex[COLOR_NB][PIECE_NB] = {
      // Convention: W - us, B - them
      // Viewed from other side, W and B are reversed
      {PS_NONE, PS_W_PAWN, PS_W_KNIGHT, PS_W_BISHOP, PS_W_ROOK, PS_W_QUEEN, PS_KING, PS_NONE,
       PS_NONE, PS_B_PAWN, PS_B_KNIGHT, PS_B_BISHOP, PS_B_ROOK, PS_B_QUEEN, PS_KING, PS_NONE},
      {PS_NONE, PS_B_PAWN, PS_B_KNIGHT, PS_B_BISHOP, PS_B_ROOK, PS_B_QUEEN, PS_KING, PS_NONE,
       PS_NONE, PS_W_PAWN, PS_W_KNIGHT, PS_W_BISHOP, PS_W_ROOK, PS_W_QUEEN, PS_KING, PS_NONE}};

   public:
    // Hash value embedded in the evaluation file
    static constexpr u32 HashValue = 0xab005cefu;

    // Piece-square block of a perspective, in order of increasing heavy material:
    //   0: no rook or queen on the board,
    //   1: some rook or queen on the board, but the opponent has no queen,
    //   2: the opponent has a queen.
    static constexpr int NumBlocks = 3;

    // Block of each perspective
    using BlockState = std::array<u8, COLOR_NB>;

    static int        block(const Position& pos, Color perspective);
    static BlockState block_state(const Position& pos);

    // Number of features per block (22,528 piece-squares)
    static constexpr IndexType BlockDimensions =
      static_cast<IndexType>(SQUARE_NB / 2) * static_cast<IndexType>(PS_NB);

    static constexpr IndexType block_offset(int block) {
        return IndexType(block) * BlockDimensions;
    }

    // Number of feature dimensions (67,584 piece-squares)
    static constexpr IndexType Dimensions = NumBlocks * BlockDimensions;

#define B(v) (v * PS_NB)
    // clang-format off
    static constexpr IndexType KingBuckets[SQUARE_NB] = {
        B(28), B(29), B(30), B(31), B(31), B(30), B(29), B(28),
        B(24), B(25), B(26), B(27), B(27), B(26), B(25), B(24),
        B(20), B(21), B(22), B(23), B(23), B(22), B(21), B(20),
        B(16), B(17), B(18), B(19), B(19), B(18), B(17), B(16),
        B(12), B(13), B(14), B(15), B(15), B(14), B(13), B(12),
        B( 8), B( 9), B(10), B(11), B(11), B(10), B( 9), B( 8),
        B( 4), B( 5), B( 6), B( 7), B( 7), B( 6), B( 5), B( 4),
        B( 0), B( 1), B( 2), B( 3), B( 3), B( 2), B( 1), B( 0),
    };
    // clang-format on
#undef B

    // Maximum number of simultaneously active features.
    static constexpr IndexType MaxActiveDimensions = 32;
    using IndexList                                = ValueList<u16, MaxActiveDimensions>;
    using DiffType                                 = DirtyPiece;

#if defined(USE_AVX512ICL)
    // Compute all changed feature indices and write them to the given lists
    static void write_indices(const std::array<Piece, SQUARE_NB>& oldPieces,
                              const std::array<Piece, SQUARE_NB>& newPieces,
                              Bitboard                            removedBB,
                              Bitboard                            addedBB,
                              Color                               perspective,
                              Square                              ksq,
                              IndexList&                          removed,
                              IndexList&                          added);
#endif

    // Index of a feature within its block for a given king position and another piece
    // on some square
    static IndexType make_index(Color perspective, Square s, Piece pc, Square ksq);

    // List the rows of recently changed features, the other way round if the last move is taken back
    static void list_changed_rows(Color             perspective,
                                  Square            ksq,
                                  const DiffType&   diff,
                                  const WeightType* weights,
                                  RowLists&         lists,
                                  bool              takeBack);

    // Returns whether the change stored in this DirtyPiece means that a full
    // accumulator refresh is required
    static bool
    requires_refresh(const DiffType& diff, Color perspective, int blockBefore, int blockAfter);
};

}  // namespace Stockfish::Eval::NNUE::Features

#endif  // #ifndef NNUE_FEATURES_K32H3_H_INCLUDED
