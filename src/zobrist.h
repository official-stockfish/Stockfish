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

#ifndef ZOBRIST_H_INCLUDED
#define ZOBRIST_H_INCLUDED

#include <initializer_list>

#include "types.h"

namespace Stockfish::Zobrist {

// constexpr-generated Zobrist constants
struct Keys {
    Key psq[PIECE_NB][SQUARE_NB];
    Key enpassant[FILE_NB];
    Key castling[CASTLING_RIGHT_NB];
};

constexpr Keys generate_keys() {
    Keys k{};
    u64  s    = 1070372;
    auto next = [&s] {
        s ^= s >> 12;
        s ^= (s << 25) & 0xFFFFFFFFFFFFFFFFULL;
        s ^= s >> 27;
        return Key((s * 2685821657736338717ULL) & 0xFFFFFFFFFFFFFFFFULL);
    };
    for (Piece pc : {W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING, B_PAWN, B_KNIGHT,
                     B_BISHOP, B_ROOK, B_QUEEN, B_KING})
        for (Square sq = SQ_A1; sq <= SQ_H8; ++sq)
            k.psq[pc][sq] = next() << 1;
    // Pawns on these squares will promote: keep the impossible placements zero
    for (Square sq = SQ_A8; sq <= SQ_H8; ++sq)
        k.psq[W_PAWN][sq] = Key(0);
    for (Square sq = SQ_A1; sq <= SQ_H1; ++sq)
        k.psq[B_PAWN][sq] = Key(0);
    for (auto& e : k.enpassant)
        e = next() << 1;
    for (auto& c : k.castling)
        c = next() << 1;
    return k;
}

inline constexpr Keys keys = generate_keys();

inline constexpr auto& psq       = keys.psq;
inline constexpr auto& enpassant = keys.enpassant;
inline constexpr auto& castling  = keys.castling;

constexpr Key material(Piece piece, int count) { return psq[piece][8 + count]; }

}  // namespace Stockfish::Zobrist

#endif  // ZOBRIST_H_INCLUDED
