/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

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

#ifndef GEOMETRY_H_INCLUDED
#define GEOMETRY_H_INCLUDED

#include <array>
#include <tuple>

#include "types.h"

namespace Stockfish {
namespace Geometry {

constexpr auto Permuations = []() constexpr {
    constexpr std::array<std::tuple<i8, i8>, 64> offsets{{
      {2, -1},  {1, 0},   {2, 0},   {3, 0},   {4, 0},   {5, 0},   {6, 0},   {7, 0},    // N
      {2, 1},   {1, 1},   {2, 2},   {3, 3},   {4, 4},   {5, 5},   {6, 6},   {7, 7},    // NE
      {1, 2},   {0, 1},   {0, 2},   {0, 3},   {0, 4},   {0, 5},   {0, 6},   {0, 7},    // E
      {-1, 2},  {-1, 1},  {-2, 2},  {-3, 3},  {-4, 4},  {-5, 5},  {-6, 6},  {-7, 7},   // SE
      {-2, 1},  {-1, 0},  {-2, 0},  {-3, 0},  {-4, 0},  {-5, 0},  {-6, 0},  {-7, 0},   // S
      {-2, -1}, {-1, -1}, {-2, -2}, {-3, -3}, {-4, -4}, {-5, -5}, {-6, -6}, {-7, -7},  // SW
      {-1, -2}, {0, -1},  {0, -2},  {0, -3},  {0, -4},  {0, -5},  {0, -6},  {0, -7},   // W
      {1, -2},  {1, -1},  {2, -2},  {3, -3},  {4, -4},  {5, -5},  {6, -6},  {7, -7},   // NW
    }};

    std::array<std::array<Square, SQUARE_NB>, SQUARE_NB> permutations{};
    for (Square focus = SQ_A1; focus <= SQ_H8; ++focus)
    {
        for (int i = 0; i < 64; ++i)
        {
            const auto rank = static_cast<Rank>(rank_of(focus) + std::get<0>(offsets[i]));
            const auto file = static_cast<File>(file_of(focus) + std::get<1>(offsets[i]));
            permutations[focus][i] =
              (rank >= RANK_NB || file >= FILE_NB) ? SQ_NONE : make_square(file, rank);
        }
    }
    return permutations;
}();

enum PieceBit : u8 {
    PBIT_WHITE_PAWN = 0b00000001,
    PBIT_BLACK_PAWN = 0b00000010,
    PBIT_PAWN       = 0b00000011,
    PBIT_KNIGHT     = 0b00000100,
    PBIT_BISHOP     = 0b00001000,
    PBIT_ROOK       = 0b00010000,
    PBIT_QUEEN      = 0b00100000,
    PBIT_KING       = 0b01000000,
    PBIT_NONE       = 0b10000000,
};

constexpr PieceBit operator|(PieceBit a, PieceBit b) {
    return static_cast<PieceBit>(static_cast<u8>(a) | static_cast<u8>(b));
}

constexpr auto PieceToPieceBit = [] {
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_WHITE_PAWN;
    lut[B_PAWN]   = PBIT_BLACK_PAWN;
    lut[W_KNIGHT] = PBIT_KNIGHT;
    lut[B_KNIGHT] = PBIT_KNIGHT;
    lut[W_BISHOP] = PBIT_BISHOP;
    lut[B_BISHOP] = PBIT_BISHOP;
    lut[W_ROOK]   = PBIT_ROOK;
    lut[B_ROOK]   = PBIT_ROOK;
    lut[W_QUEEN]  = PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_QUEEN;
    lut[W_KING]   = PBIT_KING;
    lut[B_KING]   = PBIT_KING;
    return lut;
}();

constexpr auto IncomingThreatsMask = [] {
    // PBIT_KING removed due to no king threats
    constexpr auto ORTH      = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto DIAG      = PBIT_QUEEN | PBIT_BISHOP;
    constexpr auto ORTH_NEAR = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto WHTE_PAWN = PBIT_QUEEN | PBIT_BISHOP | PBIT_WHITE_PAWN;
    constexpr auto BLCK_PAWN = PBIT_QUEEN | PBIT_BISHOP | PBIT_BLACK_PAWN;

    return std::array<PieceBit, 64>{
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // N
      PBIT_KNIGHT, BLCK_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NE
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // E
      PBIT_KNIGHT, WHTE_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SE
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // S
      PBIT_KNIGHT, WHTE_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SW
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // W
      PBIT_KNIGHT, BLCK_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NW
    };
}();

constexpr auto OutgoingThreatsMask = [] {
    std::array<u64, 16> mask{};
    mask[W_PAWN]   = 0b00000010'00000000'00000000'00000000'00000000'00000000'00000010'00000000;
    mask[B_PAWN]   = 0b00000000'00000000'00000010'00000000'00000010'00000000'00000000'00000000;
    mask[W_KNIGHT] = 0b00000001'00000001'00000001'00000001'00000001'00000001'00000001'00000001;
    mask[B_KNIGHT] = 0b00000001'00000001'00000001'00000001'00000001'00000001'00000001'00000001;
    mask[W_BISHOP] = 0b11111110'00000000'11111110'00000000'11111110'00000000'11111110'00000000;
    mask[B_BISHOP] = 0b11111110'00000000'11111110'00000000'11111110'00000000'11111110'00000000;
    mask[W_ROOK]   = 0b00000000'11111110'00000000'11111110'00000000'11111110'00000000'11111110;
    mask[B_ROOK]   = 0b00000000'11111110'00000000'11111110'00000000'11111110'00000000'11111110;
    mask[W_QUEEN]  = 0b11111110'11111110'11111110'11111110'11111110'11111110'11111110'11111110;
    mask[B_QUEEN]  = 0b11111110'11111110'11111110'11111110'11111110'11111110'11111110'11111110;
    mask[W_KING]   = 0;  // excluded
    mask[B_KING]   = 0;  // excluded
    return mask;
}();

constexpr auto SliderMask = [] {
    // PBIT_KING removed due to no king threats
    constexpr auto ORTH = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto DIAG = PBIT_QUEEN | PBIT_BISHOP;

    return std::array<PieceBit, 64>{
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // N
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NE
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // E
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SE
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // S
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SW
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // W
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NW
    };
}();

constexpr auto OutgoingInclusions = [] {
    // Indexed by attacker
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_KNIGHT | PBIT_ROOK;
    lut[B_PAWN]   = PBIT_KNIGHT | PBIT_ROOK;
    lut[W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[B_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[W_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[B_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[W_QUEEN]  = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_KING]   = PBIT_NONE;
    lut[B_KING]   = PBIT_NONE;
    return lut;
}();

constexpr auto IncomingInclusions = [] {
    // Indexed by victim
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_PAWN]   = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_QUEEN]  = PBIT_KNIGHT | PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_KNIGHT | PBIT_QUEEN;
    lut[W_KING]   = PBIT_NONE;
    lut[B_KING]   = PBIT_NONE;
    return lut;
}();

#ifdef USE_AVX512ICL

static u64 non_zero(__m512i v) { return _mm512_test_epi8_mask(v, v); }
static u64 non_king(__m512i v) {
    return non_zero(_mm512_and_si512(v, _mm512_set1_epi8(~Geometry::PBIT_KING)));
}

static u64 ray_flip(u64 br) { return (br << 32) | (br >> 32); }
static u64 ray_fill(u64 br) {
    br = (br + 0x7E7E7E7E7E7E7E7EULL) & 0x8080808080808080ULL;
    return br - (br >> 7);
}

inline __m512i rayspace_permutation_for(Square s) {
    return _mm512_loadu_epi8(Permuations[s].data());
}

inline __m512i permute_board(__m512i squares, __m512i board) {
    return _mm512_permutexvar_epi8(squares, board);
}

inline __m512i permute_board(__m512i squares, const std::array<Piece, SQUARE_NB>& board) {
    return permute_board(squares, _mm512_loadu_epi8(board.data()));
}

inline u64 exclusion_mask(__m512i squares, Square s) {
    return _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8(s));
}

inline __m512i convert_pieces_to_pbit(__m512i squares, __m512i pieces) {
    const u64 valid = _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8(SQ_NONE));
    return _mm512_maskz_shuffle_epi8(
      valid, _mm512_broadcast_i32x4(_mm_loadu_epi8(PieceToPieceBit.data())), pieces);
}

inline u64 find_closest(__m512i pbit) {
    const u64 occupied = non_zero(pbit);
    const u64 o        = occupied | 0x8181818181818181ULL;
    // Every occupied bit is set in o, so only bits cleared by the
    // subtraction can survive. This lets the mask use AND-NOT directly.
    return occupied & ~(o - 0x0303030303030303ULL);
}

inline u64 outgoing_threats(Piece pc, __m512i pbit, u64 closest) {
    return OutgoingThreatsMask[pc]
         & non_zero(_mm512_and_si512(pbit, _mm512_set1_epi8(OutgoingInclusions[pc]))) & closest;
}

inline u64 incoming_threats(Piece pc, __m512i pbit, u64 closest) {
    return non_zero(
             _mm512_and_si512(_mm512_and_si512(pbit, _mm512_loadu_epi8(IncomingThreatsMask.data())),
                              _mm512_set1_epi8(IncomingInclusions[pc])))
         & closest;
}

inline u64 find_sliders(__m512i pbit, u64 closest) {
    return non_zero(_mm512_and_si512(pbit, _mm512_loadu_epi8(SliderMask.data()))) & closest;
}

#endif

}
}

#endif
