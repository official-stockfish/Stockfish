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

#include "pp_3wide.h"

#include <algorithm>
#include <cassert>

#include "../../bitboard.h"
#include "../../misc.h"
#include "../../position.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish::Eval::NNUE::Features {

static constexpr IndexType make_pawn_id(Color color, Square square) {
    assert(square >= SQ_A2 && square <= SQ_H7);
    return 48 * int(color) + square - SQ_A2;
}

static constexpr IndexType pp_idx(IndexType a, IndexType b) {
    const IndexType hi = std::max(a, b);
    const IndexType lo = std::min(a, b);
    return hi * (hi - 1) / 2 + lo + PP_3Wide::IndexBase;
}

#ifdef USE_AVX512ICL
static inline __m256i pp_idx_epi16(__m256i a, __m256i b) {
    const __m256i hi   = _mm256_max_epu16(a, b);
    const __m256i lo   = _mm256_min_epu16(a, b);
    const __m256i prod = _mm256_mullo_epi16(hi, _mm256_sub_epi16(hi, _mm256_set1_epi16(1)));
    return _mm256_add_epi16(_mm256_add_epi16(_mm256_srli_epi16(prod, 1), lo),
                            _mm256_set1_epi16(i16(PP_3Wide::IndexBase)));
}
#endif

// Calls push(i, index) for perspective number i and every pair of the updated pawns with each other
// and with the unchanged ones
template<usize N, typename Push>
static void for_each_pair(Color perspective,
                          const Square (&ksq)[N],
                          Bitboard updated,
                          Bitboard pawnsW,
                          Bitboard pawnsB,
                          Push&&   push) {
    static_assert(N == 1 || N == 2);

    if (!updated)
        return;

    u8 orientation[N];
    for (usize i = 0; i < N; ++i)
        orientation[i] = OrientTBL[ksq[i]] ^ u8(56 * (perspective ^ i));

#ifdef USE_AVX512ICL
    __m512i ids[N];
    for (usize i = 0; i < N; ++i)
    {
        const Bitboard enemy    = (perspective ^ i) == WHITE ? pawnsB : pawnsW;
        const __m512i  adjusted = _mm512_sub_epi8(
          _mm512_xor_si512(AllSquares, _mm512_set1_epi8(orientation[i])), _mm512_set1_epi8(8));
        ids[i] = _mm512_mask_add_epi8(adjusted, enemy, adjusted, _mm512_set1_epi8(48));
    }
#endif

    // Enumerate changed pawns and their partners once for all requested perspectives.
    const Bitboard unchanged = (pawnsW | pawnsB) & ~updated;
    for (Bitboard u = updated; u;)
    {
        const Square   a        = pop_lsb(u);
        const Bitboard partners = pawn_pair_bb(a) & (unchanged | u);
        if (!partners)
            continue;

#ifdef USE_AVX512ICL
        const int n = popcount(partners);
        assert(n <= 16);

        for (usize i = 0; i < N; ++i)
        {
            const Bitboard enemy = (perspective ^ i) == WHITE ? pawnsB : pawnsW;
            const u16      aId   = u16(((u8(a) ^ orientation[i]) - 8) + ((enemy & a) ? 48 : 0));
            const __m256i  pids  = _mm256_cvtepu8_epi16(
              _mm512_castsi512_si128(_mm512_maskz_compress_epi8(partners, ids[i])));

            alignas(32) u16 feats[16];
            _mm256_store_si256(reinterpret_cast<__m256i*>(feats),
                               pp_idx_epi16(_mm256_set1_epi16(aId), pids));
            for (int k = 0; k < n; ++k)
                push(i, feats[k]);
        }
#else
        const Color aCol = (pawnsB & a) ? BLACK : WHITE;
        IndexType   aId[N];
        for (usize i = 0; i < N; ++i)
            aId[i] = make_pawn_id(Color(aCol ^ perspective ^ i), Square(u8(a) ^ orientation[i]));

        const auto pair = [&](Square to, Color pairedColor) {
            for (usize i = 0; i < N; ++i)
                push(i, pp_idx(aId[i], make_pawn_id(Color(pairedColor ^ perspective ^ i),
                                                    Square(u8(to) ^ orientation[i]))));
        };

        for (Bitboard pb = pawnsB & partners; pb;)
            pair(pop_lsb(pb), BLACK);
        for (Bitboard pw = pawnsW & partners; pw;)
            pair(pop_lsb(pw), WHITE);
#endif
    }
}

template<usize N>
static void list_changed_rows_impl(Color perspective,
                                   const Square (&ksq)[N],
                                   const PP_3Wide::DiffType& diff,
                                   const ThreatWeightType*   weights,
                                   RowLists* const (&lists)[N],
                                   bool takeBack) {
    const Bitboard whiteBefore = diff.before[WHITE];
    const Bitboard blackBefore = diff.before[BLACK];
    const Bitboard whiteAfter  = diff.after[WHITE];
    const Bitboard blackAfter  = diff.after[BLACK];

    if (whiteBefore == whiteAfter && blackBefore == blackAfter)
        return;

    for_each_pair<N>(perspective, ksq, (whiteAfter & ~whiteBefore) | (blackAfter & ~blackBefore),
                     whiteAfter, blackAfter, [&](usize i, IndexType index) {
                         lists[i]->push(RowLists::fetched_row(weights, index), !takeBack);
                     });
    for_each_pair<N>(perspective, ksq, (whiteBefore & ~whiteAfter) | (blackBefore & ~blackAfter),
                     whiteBefore, blackBefore, [&](usize i, IndexType index) {
                         lists[i]->push(RowLists::fetched_row(weights, index), takeBack);
                     });
}

void PP_3Wide::list_active_rows(Color                   perspective,
                                const Position&         pos,
                                const ThreatWeightType* weights,
                                RowLists&               lists) {
    const Bitboard white = pos.pieces(WHITE, PAWN);
    const Bitboard black = pos.pieces(BLACK, PAWN);

    for_each_pair<1>(
      perspective, {pos.square<KING>(perspective)}, white | black, white, black,
      [&](usize, IndexType index) { lists.push(RowLists::row(weights, index), true); });
}

void PP_3Wide::list_changed_rows(Color                   perspective,
                                 Square                  ksq,
                                 const DiffType&         diff,
                                 const ThreatWeightType* weights,
                                 RowLists&               lists,
                                 bool                    takeBack) {
    list_changed_rows_impl<1>(perspective, {ksq}, diff, weights, {&lists}, takeBack);
}

void PP_3Wide::list_changed_rows_both(Square                  white_ksq,
                                      Square                  black_ksq,
                                      const DiffType&         diff,
                                      const ThreatWeightType* weights,
                                      RowLists&               white_lists,
                                      RowLists&               black_lists) {
    list_changed_rows_impl<2>(WHITE, {white_ksq, black_ksq}, diff, weights,
                              {&white_lists, &black_lists}, false);
}

}  // namespace Stockfish::Eval::NNUE::Features
