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

#include "pp_3wide.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <vector>

#include "../../bitboard.h"
#include "../../misc.h"
#include "../../position.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish::Eval::NNUE::Features {

namespace {

// Numbers of the rows for White if the first pawn is white, ^ 1 if it is black; 0 for what is no
// pair. A pair may be looked at from both of its pawns, that leads to the same row.
struct PairRows {
    // [different colors][white pawn][partner], squares as the side of each pawn sees them
    std::array<u16, 2 * SQUARE_NB * SQUARE_NB> numbers{};
    IndexType                                  end = PP_3Wide::IndexBase;

    static constexpr usize index(bool mixed, int pawn, int partner) {
        return (mixed * SQUARE_NB + pawn) * SQUARE_NB + partner;
    }
};

constexpr PairRows pair_rows = [] {
    PairRows t{};

    for (bool mixed : {false, true})
        for (int a = SQ_A2; a <= SQ_H7; ++a)
            for (int b = SQ_A2; b <= SQ_H7; ++b)
            {
                const int files = (a & 7) - (b & 7);
                if (files < -1 || files > 1 || (a == b && !mixed)
                    || t.numbers[PairRows::index(mixed, a, b)])
                    continue;

                // The next block of four rows: the pair, seen from its other pawn, and the mirror
                // images of both
                const auto set = [&](int pawn, int partner, int row) {
                    u16& number = t.numbers[PairRows::index(mixed, pawn, partner)];
                    if (!number)
                        number = u16(t.end + (row ^ (t.end / 2 & 2)));
                };
                set(a, b, 0);
                set(b, a, mixed);
                set(a ^ 7, b ^ 7, 2);
                set(b ^ 7, a ^ 7, 2 + mixed);
                t.end += 4;
            }

    return t;
}();

static_assert(pair_rows.end == PP_3Wide::IndexBase + PP_3Wide::RowCount);

// Calls push(row) for the pairs of the updated pawns with each other and with the unchanged ones
template<typename Push>
sf_always_inline void for_each_pair(
  Color perspective, Square ksq, Bitboard updated, Bitboard pawnsW, Bitboard pawnsB, Push push) {

    const int      mirror    = OrientTBL[ksq];
    const Bitboard unchanged = (pawnsW | pawnsB) & ~updated;
    for (Bitboard u = updated; u;)
    {
        const Square   a        = pop_lsb(u);
        const Bitboard partners = pawn_pair_bb(a) & (unchanged | u);
        const Color    color    = pawnsB & a ? BLACK : WHITE;

        const auto pairs = [&](Bitboard others, Color c) {
            const u16* numbers =
              &pair_rows.numbers[PairRows::index(c != color, int(a) ^ mirror ^ (56 * color), 0)];
            while (others)
                push(numbers[int(pop_lsb(others)) ^ mirror ^ (56 * c)] ^ color ^ perspective);
        };

        pairs(pawnsB & partners, BLACK);
        pairs(pawnsW & partners, WHITE);
    }
}

}  // namespace

std::vector<u16> PP_3Wide::features_of_rows() {
    std::vector<u16> features(RowCount);

    // Number of a pawn for White: those of the other side come behind her own
    const auto id = [](int color, int square) {
        return IndexType(color == WHITE ? square : PawnIds / 2 + (square ^ 56)) - SQ_A2;
    };

    for (int color : {WHITE, BLACK})
        for (bool mixed : {false, true})
            for (int a = SQ_A2; a <= SQ_H7; ++a)
                for (int b = SQ_A2; b <= SQ_H7; ++b)
                    if (const int row = pair_rows.numbers[PairRows::index(mixed, a, b)])
                        for (int mirror : {0, 1})
                        {
                            const IndexType n0 = id(color, a ^ (7 * mirror));
                            const IndexType n1 = id(color ^ int(mixed), b ^ (7 * mirror));
                            const IndexType hi = std::max(n0, n1), lo = std::min(n0, n1);

                            features[(row ^ color ^ (2 * mirror)) - IndexBase] =
                              u16(hi * (hi - 1) / 2 + lo);
                        }

    return features;
}

void PP_3Wide::list_active_rows(Color                   perspective,
                                const Position&         pos,
                                const ThreatWeightType* weights,
                                RowLists&               lists) {
    const Bitboard white = pos.pieces(WHITE, PAWN);
    const Bitboard black = pos.pieces(BLACK, PAWN);

    for_each_pair(perspective, pos.square<KING>(perspective), white | black, white, black,
                  [&](IndexType index) { lists.push(RowLists::row(weights, index), true); });
}

void PP_3Wide::list_changed_rows(Color                   perspective,
                                 Square                  ksq,
                                 const DiffType&         diff,
                                 const ThreatWeightType* weights,
                                 RowLists&               lists,
                                 bool                    takeBack) {
    const auto& before = diff.before;
    const auto& after  = diff.after;

    if (before[WHITE] == after[WHITE] && before[BLACK] == after[BLACK])
        return;

    for_each_pair(
      perspective, ksq, (after[WHITE] & ~before[WHITE]) | (after[BLACK] & ~before[BLACK]),
      after[WHITE], after[BLACK],
      [&](IndexType index) { lists.push(RowLists::fetched_row(weights, index), !takeBack); });
    for_each_pair(
      perspective, ksq, (before[WHITE] & ~after[WHITE]) | (before[BLACK] & ~after[BLACK]),
      before[WHITE], before[BLACK],
      [&](IndexType index) { lists.push(RowLists::fetched_row(weights, index), takeBack); });
}

}  // namespace Stockfish::Eval::NNUE::Features
