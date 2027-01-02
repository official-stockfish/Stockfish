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

#include "nnue_accumulator.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <new>

#include "../bitboard.h"
#include "../misc.h"
#include "../position.h"
#include "../types.h"
#include "nnue_architecture.h"
#include "nnue_common.h"
#include "nnue_feature_transformer.h"  // IWYU pragma: keep
#include "simd.h"

namespace Stockfish::Eval::NNUE {

using namespace SIMD;

namespace {

template<bool Forward>
void update_accumulator_incremental(Color                     perspective,
                                    const FeatureTransformer& featureTransformer,
                                    const Square              ksq,
                                    int                       psqBlock,
                                    AccumulatorState&         target_state,
                                    const AccumulatorState&   computed);

void update_accumulator_incremental_both(const FeatureTransformer& featureTransformer,
                                         const Square (&ksq)[COLOR_NB],
                                         const int (&psqBlock)[COLOR_NB],
                                         AccumulatorState&       target_state,
                                         const AccumulatorState& computed);

void update_accumulator_refresh_cache(Color                     perspective,
                                      const FeatureTransformer& featureTransformer,
                                      const Position&           pos,
                                      AccumulatorState&         accumulatorState,
                                      AccumulatorCaches&        cache);

}

const AccumulatorState& AccumulatorStack::latest() const noexcept { return accumulators[size - 1]; }

AccumulatorState& AccumulatorStack::mut_latest() noexcept { return accumulators[size - 1]; }

void AccumulatorStack::reset() noexcept {
    accumulators[0].dirtyPiece = {};
    new (&accumulators[0].dirtyThreats) DirtyThreats;
    new (&accumulators[0].dirtyPawnPairs) DirtyPawnPairs;
    accumulators[0].key = 1;  // no move leads to the root, the key only has to differ from zero
    size                = 1;

    // Also the accumulations of an earlier search, as the network may have changed
    for (auto& st : accumulators)
        st.computedKey.fill(0);
}

Dirties& AccumulatorStack::push(const Position& pos) noexcept {
    assert(size < MaxSize);
    auto& st       = accumulators[size];
    st.blockBefore = PSQFeatureSet::block_state(pos);
    new (&st.dirtyThreats) DirtyThreats;
    new (&st.dirtyPawnPairs) DirtyPawnPairs;
#ifndef USE_AVX512ICL
    st.dirtyTrio = {{pos.pieces(PAWN), pos.pieces(KNIGHT), pos.pieces(BISHOP), pos.pieces(ROOK)},
                    pos.pieces(WHITE)};
#endif
    size++;
    return st;
}

void AccumulatorStack::pop() noexcept {
    assert(size > 1);
    size--;
}

void AccumulatorStack::evaluate(const Position&           pos,
                                const FeatureTransformer& featureTransformer,
                                // Silence spurious warning on GCC 10
                                [[maybe_unused]] AccumulatorCaches& cache) noexcept {
    const usize last_white = find_last_usable_accumulator(WHITE, pos);
    const usize last_black = find_last_usable_accumulator(BLACK, pos);

    if (accumulators[last_white].computed(WHITE) && accumulators[last_black].computed(BLACK))
        forward_update_incremental_both(pos, featureTransformer, last_white, last_black);
    else
    {
        evaluate_side(WHITE, pos, featureTransformer, cache, last_white);
        evaluate_side(BLACK, pos, featureTransformer, cache, last_black);
    }
}

void AccumulatorStack::evaluate_side(Color                     perspective,
                                     const Position&           pos,
                                     const FeatureTransformer& featureTransformer,
                                     AccumulatorCaches&        cache,
                                     usize                     last_usable_accum) noexcept {

    if (accumulators[last_usable_accum].computed(perspective)
        || try_hybrid_update(perspective, pos, featureTransformer, cache, last_usable_accum))
        forward_update_incremental(perspective, pos, featureTransformer, last_usable_accum);

    else
    {
        update_accumulator_refresh_cache(perspective, featureTransformer, pos, mut_latest(), cache);
        backward_update_incremental(perspective, pos, featureTransformer, last_usable_accum);
    }
}

// Find the earliest usable accumulator, this can either be a computed accumulator or the accumulator
// state just after a change that requires full refresh.
usize AccumulatorStack::find_last_usable_accumulator(Color           perspective,
                                                     const Position& pos) const noexcept {
    return find_last_usable_accumulator(perspective, PSQFeatureSet::block(pos, perspective),
                                        size - 1);
}

usize AccumulatorStack::find_last_usable_accumulator(Color perspective,
                                                     int   psqBlock,
                                                     usize idx) const noexcept {

    // All traversed states must use the same block.
    for (usize curr_idx = idx; curr_idx > 0; curr_idx--)
    {
        if (accumulators[curr_idx].computed(perspective))
            return curr_idx;

        const auto& dirtyPiece = accumulators[curr_idx].dirtyPiece;
        const int   before     = accumulators[curr_idx].blockBefore[perspective];

        // Threat feature set refreshes require a king move across the center, i.e.,
        // a subset of halfka refreshes
        if (PSQFeatureSet::requires_refresh(dirtyPiece, perspective, before, psqBlock))
            return curr_idx;
    }

    return 0;
}

void AccumulatorStack::forward_update_incremental(Color                     perspective,
                                                  const Position&           pos,
                                                  const FeatureTransformer& featureTransformer,
                                                  const usize               begin) noexcept {

    forward_update_incremental(perspective, pos.square<KING>(perspective),
                               PSQFeatureSet::block(pos, perspective), featureTransformer, begin,
                               size);

    assert(latest().computed(perspective));
}

void AccumulatorStack::forward_update_incremental(Color                     perspective,
                                                  Square                    ksq,
                                                  int                       psqBlock,
                                                  const FeatureTransformer& featureTransformer,
                                                  const usize               begin,
                                                  const usize               end) noexcept {

    assert(begin < accumulators.size());
    assert(end <= size);
    assert(accumulators[begin].computed(perspective));

    for (usize next = begin + 1; next < end; next++)
        update_accumulator_incremental<true>(perspective, featureTransformer, ksq, psqBlock,
                                             accumulators[next], accumulators[next - 1]);
}

void AccumulatorStack::backward_update_incremental(Color                     perspective,
                                                   const Position&           pos,
                                                   const FeatureTransformer& featureTransformer,
                                                   const usize               end) noexcept {

    assert(end < accumulators.size());
    assert(end < size);
    assert(latest().computed(perspective));

    const Square ksq      = pos.square<KING>(perspective);
    const int    psqBlock = PSQFeatureSet::block(pos, perspective);

    for (i64 next = i64(size) - 2; next >= i64(end); next--)
        update_accumulator_incremental<false>(perspective, featureTransformer, ksq, psqBlock,
                                              accumulators[next], accumulators[next + 1]);

    assert(accumulators[end].computed(perspective));
}

void AccumulatorStack::forward_update_incremental_both(const Position&           pos,
                                                       const FeatureTransformer& featureTransformer,
                                                       usize                     white_begin,
                                                       usize black_begin) noexcept {

    assert(white_begin < size);
    assert(black_begin < size);
    assert(accumulators[white_begin].computed(WHITE));
    assert(accumulators[black_begin].computed(BLACK));

    const Square ksq[COLOR_NB]      = {pos.square<KING>(WHITE), pos.square<KING>(BLACK)};
    const int    psqBlock[COLOR_NB] = {PSQFeatureSet::block(pos, WHITE),
                                       PSQFeatureSet::block(pos, BLACK)};
    const usize  shared_begin       = std::max(white_begin, black_begin);

    // Catch up the lagging perspective, then traverse the common suffix once.
    for (usize next = white_begin + 1; next <= shared_begin; ++next)
        update_accumulator_incremental<true>(WHITE, featureTransformer, ksq[WHITE], psqBlock[WHITE],
                                             accumulators[next], accumulators[next - 1]);
    for (usize next = black_begin + 1; next <= shared_begin; ++next)
        update_accumulator_incremental<true>(BLACK, featureTransformer, ksq[BLACK], psqBlock[BLACK],
                                             accumulators[next], accumulators[next - 1]);

    for (usize next = shared_begin + 1; next < size; ++next)
        update_accumulator_incremental_both(featureTransformer, ksq, psqBlock, accumulators[next],
                                            accumulators[next - 1]);

    assert(latest().computed(WHITE));
    assert(latest().computed(BLACK));
}

namespace {

constexpr IndexType Dimensions = FeatureTransformer::OutputDimensions;

#ifdef USE_RVV

struct Tiling {
    static constexpr int NumRegs = 1;
};

using Tile = vint16m8_t;

sf_always_inline Tile load_tile(IndexType j, const i16* data) {
    usize vl = __riscv_vsetvl_e16m8(Dimensions - j);
    return __riscv_vle16_v_i16m8(data + j, vl);
}

sf_always_inline void store_tile(IndexType j, i16* dest, Tile acc) {
    usize vl = __riscv_vsetvl_e16m8(Dimensions - j);
    __riscv_vse16_v_i16m8(dest + j, acc, vl);
}

sf_always_inline void increment_index(IndexType& j) { j += __riscv_vsetvl_e16m8(Dimensions - j); }

template<int sign>
sf_always_inline Tile apply_feature_single(IndexType j, Tile acc, const i8* data) {
    static_assert(sign == +1 || sign == -1);
    usize     vl         = __riscv_vsetvl_e16m8(Dimensions - j);
    vint8m4_t weight_vec = __riscv_vle8_v_i8m4(data, vl);
    if constexpr (sign == +1)
        acc = __riscv_vwadd_wv_i16m8(acc, weight_vec, vl);
    else
        acc = __riscv_vwsub_wv_i16m8(acc, weight_vec, vl);
    return acc;
}

#else  // VECTOR or non VECTOR

    #ifdef VECTOR

using Tiling = SIMDTiling<Dimensions, Dimensions>;

    #else

// Group adjacent weights so the compiler can vectorize across accumulator lanes.
struct Tiling {
    static constexpr int NumRegs    = Is64Bit ? 32 : 16;
    static constexpr int TileHeight = NumRegs;
    static_assert(Dimensions % TileHeight == 0);
};

using vec_t    = i16;
using vec_i8_t = i8;

        #define vec_add_16(a, b) ((a) + (b))
        #define vec_sub_16(a, b) ((a) - (b))
        #define vec_convert_8_16(a) (i16(a))

    #endif

struct Tile {
    #if defined(__GNUC__) && defined(USE_SSE2)
    // Hold the registers in the 16-bit lane type the additions use. With vec_t, GCC sees two
    // values per register and carries both through the loops, using extra moves and spills.
    typedef u16 Lanes __attribute__((vector_size(sizeof(vec_t))));

    struct Ref {
        Lanes& lanes;
        operator vec_t() const { return vec_t(lanes); }
        void operator=(vec_t v) { lanes = Lanes(v); }
    };

    Lanes inner[Tiling::NumRegs];
    Ref   operator[](int i) { return {inner[i]}; }
    #else
    vec_t inner[Tiling::NumRegs];
    auto& operator[](int i) { return inner[i]; }
    #endif
};

sf_always_inline Tile load_tile(IndexType j, const i16* data) {
    Tile  acc;
    auto* column = reinterpret_cast<const vec_t*>(&data[j]);
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; ++k)
        acc[k] = column[k];
    return acc;
}

sf_always_inline void store_tile(IndexType j, i16* dest, Tile acc) {
    auto* column = reinterpret_cast<vec_t*>(&dest[j]);
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; ++k)
        column[k] = acc[k];
}

sf_always_inline void increment_index(IndexType& j) { j += Tiling::TileHeight; }

    #if !defined(USE_PAIRED_WIDENING_ADD)
template<int sign>
sf_always_inline Tile apply_feature_single([[maybe_unused]] IndexType j, Tile acc, const i8* data) {
    static_assert(sign == +1 || sign == -1);
    [[maybe_unused]] auto* column = reinterpret_cast<const vec_i8_t*>(data);
        #ifdef USE_NEON
            #if defined(__APPLE__) && defined(USE_NEON_DOTPROD)
    constexpr IndexType Lookahead = 2 * Tiling::TileHeight;
    if (j + Lookahead < Dimensions)
        prefetch(data + Lookahead);
            #endif
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        if constexpr (sign == +1)
        {
            acc[k]     = vaddw_s8(acc[k], vget_low_s8(column[k / 2]));
            acc[k + 1] = vaddw_high_s8(acc[k + 1], column[k / 2]);
        }
        else
        {
            acc[k]     = vsubw_s8(acc[k], vget_low_s8(column[k / 2]));
            acc[k + 1] = vsubw_high_s8(acc[k + 1], column[k / 2]);
        }
    }
        #elif defined(USE_LSX) && !defined(USE_LASX)
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        if constexpr (sign == +1)
        {
            const __m128i weight = __lsx_vld(reinterpret_cast<const void*>(&column[k]), 0);
            acc[k]               = vec_add_16(acc[k], __lsx_vsllwil_h_b(weight, 0));
            acc[k + 1]           = vec_add_16(acc[k + 1], __lsx_vexth_h_b(weight));
        }
        else
        {
            const __m128i weight = __lsx_vld(reinterpret_cast<const void*>(&column[k]), 0);
            acc[k]               = vec_sub_16(acc[k], __lsx_vsllwil_h_b(weight, 0));
            acc[k + 1]           = vec_sub_16(acc[k + 1], __lsx_vexth_h_b(weight));
        }
    }
        #elif defined(USE_SSE2) && !defined(__wasm__) && !defined(__VSX__)
    static_assert(Tiling::NumRegs % 2 == 0);
    const vec_t zero = vec_zero();
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        // Plain SSE2: one compare gives the sign bytes for both halves
        const vec_t weight = vec_load(reinterpret_cast<const vec_t*>(data) + k / 2);
        const vec_t signs  = _mm_cmpgt_epi8(zero, weight);
        const vec_t lo     = vec_unpacklo_8(weight, signs);
        const vec_t hi     = vec_unpackhi_8(weight, signs);
        if constexpr (sign == +1)
        {
            acc[k]     = vec_add_16(acc[k], lo);
            acc[k + 1] = vec_add_16(acc[k + 1], hi);
        }
        else
        {
            acc[k]     = vec_sub_16(acc[k], lo);
            acc[k + 1] = vec_sub_16(acc[k + 1], hi);
        }
    }
        #else
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; ++k)
        if constexpr (sign == +1)
            acc[k] = vec_add_16(acc[k], vec_convert_8_16(column[k]));
        else
            acc[k] = vec_sub_16(acc[k], vec_convert_8_16(column[k]));
        #endif
    return acc;
}

    #endif

#endif

constexpr int MaxRows = RowLists::MaxRows;

static_assert(MaxRows
              == PSQFeatureSet::MaxActiveDimensions + ThreatFeatureSet::MaxActiveDimensions
                   + TrioFeatureSet::MaxActiveDimensions);
static_assert(RowLists::RowSize == Dimensions);

#if defined(USE_PAIRED_WIDENING_ADD)

// The signs of row i and row i + 1 are at MaxRows - removed + i, where removed is the number of rows
// to subtract, which come first. One byte for each, and both twice: then the load alone spreads
// them over a vector.
alignas(CacheLineSize) constexpr auto RowSigns = [] {
    std::array<i32, 2 * MaxRows + 1> signs{};
    for (int i = 0; i < int(signs.size()); ++i)
        signs[i] = i + 1 < MaxRows ? -1 : i < MaxRows ? 0x01FF01FF : 0x01010101;
    return signs;
}();

// Weights of zero, stored like all others. Makes the number of rows even.
alignas(CacheLineSize) constexpr auto ZeroRow = [] {
    std::array<i8, Dimensions> row{};
    for (auto& weight : row)
        weight = -128;
    return row;
}();

// Adds two rows with their signs, one unpack and one maddubs for each half. maddubs wants one
// unsigned operand, so the weights are stored with an offset of 128.
sf_always_inline Tile apply_row_pair(Tile acc, const i8* row0, const i8* row1, vec_t signs) {
    static_assert(Tiling::NumRegs % 2 == 0);
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        vec_t w0 = vec_load(reinterpret_cast<const vec_t*>(row0) + k / 2);
        vec_t w1 = vec_load(reinterpret_cast<const vec_t*>(row1) + k / 2);
    #if defined(__GNUC__)
        // Both are used twice, and GCC before version 14 would load one of them again
        asm("" : "+v"(w0), "+v"(w1));
    #endif
        acc[k]     = vec_add_16(acc[k], vec_maddubs_16(vec_unpacklo_8(w0, w1), signs));
        acc[k + 1] = vec_add_16(acc[k + 1], vec_maddubs_16(vec_unpackhi_8(w0, w1), signs));
    }
    return acc;
}

// Adds count rows to a tile. The hardware prefetcher doesn't keep up with that many rows, so the
// next tile of each of them can be requested meanwhile.
template<bool PrefetchNext>
sf_always_inline void update_tile(IndexType        j,
                                  const i16*       from,
                                  i16*             to,
                                  const i8* const* rows,
                                  const i32*       signs,
                                  int              count,
                                  vec_t            offset) {
    Tile acc = load_tile(j, from);
    UNROLLED_FOR (IndexType k = 0; k < Tiling::NumRegs; ++k)
        acc[k] = vec_add_16(acc[k], offset);

    usize tile = j;
    for (int i = 0; i < count; i += 2)
    {
        if constexpr (PrefetchNext)
            for (const i8* row : {rows[i], rows[i + 1]})
                for (IndexType k = 0; k < Tiling::TileHeight; k += CacheLineSize)
                    prefetch(row + j + Tiling::TileHeight + k);

    #if defined(__GNUC__)
        // Or GCC keeps the address of every vector of the tile in a register of its own
        asm("" : "+r"(tile));
    #endif
        acc = apply_row_pair(acc, rows[i] + tile, rows[i + 1] + tile, vec_broadcast_32(signs[i]));
    }

    store_tile(j, to, acc);
}

#endif

// All changes of accumulators go through this one function: its code is large, and there is
// nothing to gain from copies for the different kinds of updates, which would push each other and
// the rest of the search out of the instruction cache.
sf_never_inline void update_accumulator(const i16* from, i16* to, RowLists& lists) {
    // First the rows to subtract, then those to add
    const i8** rows    = lists.removed;
    const int  removed = int(&lists.rows[MaxRows] - rows);
    int        count   = int(lists.added - rows);

#if defined(USE_PAIRED_WIDENING_ADD)
    // Used if the number of rows is odd
    rows[count] = ZeroRow.data();
    count += count & 1;

    const i32* signs = &RowSigns[MaxRows - removed];

    // Takes back what the offsets of 128 of all rows add up to
    const vec_t offset = vec_set_16(i16(128 * (2 * removed - count)));

    // Behind the last tile lies another row, and lines of it in the cache would only be in the way.
    // Rows of only two tiles (AVX-512) get no lead time from prefetches and are faster without.
    IndexType j = 0;
    #if defined(USE_AVX2)
    if constexpr (Dimensions / Tiling::TileHeight > 2)
        for (; j < Dimensions - Tiling::TileHeight; increment_index(j))
            update_tile<true>(j, from, to, rows, signs, count, offset);
    #endif
    for (; j < Dimensions; increment_index(j))
        update_tile<false>(j, from, to, rows, signs, count, offset);
#else
    for (IndexType j = 0; j < Dimensions; increment_index(j))
    {
        Tile acc = load_tile(j, from);

        for (int i = 0; i < removed; ++i)
            acc = apply_feature_single<-1>(j, acc, rows[i] + j);
        for (int i = removed; i < count; ++i)
            acc = apply_feature_single<+1>(j, acc, rows[i] + j);

        store_tile(j, to, acc);
    }
#endif
}

// acc += added - removed
void exchange_psq(i16* acc, const i16* removed, const i16* added) {
    for (IndexType j = 0; j < Dimensions; ++j)
        acc[j] = i16(acc[j] + added[j] - removed[j]);
}

template<bool Forward>
void update_accumulator_incremental(Color                     perspective,
                                    const FeatureTransformer& featureTransformer,
                                    const Square              ksq,
                                    int                       psqBlock,
                                    AccumulatorState&         target_state,
                                    const AccumulatorState&   computed) {

    assert(computed.computed(perspective));
    assert(!target_state.computed(perspective));

    const Dirties& dirties    = Forward ? target_state : computed;
    const auto*    psqWeights = featureTransformer.psq_weights(psqBlock);
    const auto*    thrWeights = featureTransformer.threatAndPpWeights.data();

    RowLists lists;
    PSQFeatureSet::list_changed_rows(perspective, ksq, dirties.dirtyPiece, psqWeights, lists,
                                     !Forward);
    ThreatFeatureSet::list_changed_rows(perspective, ksq, dirties.dirtyThreats, thrWeights, lists,
                                        !Forward);
    PairFeatureSet::list_changed_rows(perspective, ksq, dirties.dirtyPawnPairs, thrWeights, lists,
                                      !Forward);
    TrioFeatureSet::list_changed_rows(perspective, ksq, dirties, thrWeights, lists, !Forward);

    update_accumulator(computed.accumulation[perspective].data(),
                       target_state.accumulation[perspective].data(), lists);

    target_state.set_computed(perspective);
}

// First the side of the player who moved: most of the threats that change are those of their own
// pieces, and the first row of a block is the one for the side of the attacker
void update_accumulator_incremental_both(const FeatureTransformer& featureTransformer,
                                         const Square (&ksq)[COLOR_NB],
                                         const int (&psqBlock)[COLOR_NB],
                                         AccumulatorState&       target_state,
                                         const AccumulatorState& computed) {

    assert(computed.computed(WHITE));
    assert(computed.computed(BLACK));
    assert(!target_state.computed(WHITE));
    assert(!target_state.computed(BLACK));

    const Color first  = color_of(target_state.dirtyPiece.pc);
    const Color second = ~first;

    const auto* thrWeights = featureTransformer.threatAndPpWeights.data();
    RowLists    lists;

    // RowLists::turn() works on the addresses
    assert(reinterpret_cast<std::uintptr_t>(thrWeights) % (4 * RowLists::RowSize) == 0);

    ThreatFeatureSet::list_changed_rows(first, ksq[first], target_state.dirtyThreats, thrWeights,
                                        lists, false);
    PairFeatureSet::list_changed_rows(first, ksq[first], target_state.dirtyPawnPairs, thrWeights,
                                      lists, false);
    TrioFeatureSet::list_changed_rows(first, ksq[first], target_state, thrWeights, lists, false);

    const auto removed = lists.removed, added = lists.added;
    const auto update = [&](Color c) {
        PSQFeatureSet::list_changed_rows(c, ksq[c], target_state.dirtyPiece,
                                         featureTransformer.psq_weights(psqBlock[c]), lists, false);
        update_accumulator(computed.accumulation[c].data(), target_state.accumulation[c].data(),
                           lists);
        target_state.set_computed(c);
    };

    update(first);

    // The same threats and pawn pairs as the other side sees them, and its own rows of the pieces
    lists.removed = removed;
    lists.added   = added;
    lists.turn(OrientTBL[ksq[WHITE]] == OrientTBL[ksq[BLACK]]);
    update(second);
}

Bitboard get_changed_pieces(const std::array<Piece, SQUARE_NB>& oldPieces,
                            const std::array<Piece, SQUARE_NB>& newPieces) {
#if defined(USE_AVX2)
    static_assert(sizeof(Piece) == 1);
    Bitboard sameBB = 0;

    for (int i = 0; i < 64; i += 32)
    {
        const __m256i old_v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&oldPieces[i]));
        const __m256i new_v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&newPieces[i]));
        const __m256i cmpEqual  = _mm256_cmpeq_epi8(old_v, new_v);
        const u32     equalMask = _mm256_movemask_epi8(cmpEqual);
        sameBB |= static_cast<Bitboard>(equalMask) << i;
    }
    return ~sameBB;
#elif defined(USE_LASX)
    static_assert(sizeof(Piece) == 1);

    Bitboard changed = 0;

    for (int i = 0; i < 64; i += 32)
    {
        const __m256i old_v = __lasx_xvld(reinterpret_cast<const void*>(&oldPieces[i]), 0);
        const __m256i new_v = __lasx_xvld(reinterpret_cast<const void*>(&newPieces[i]), 0);
        const __m256i diff  = __lasx_xvxor_v(old_v, new_v);
        const __m256i mask  = __lasx_xvmsknz_b(diff);
        const auto    lo    = __lasx_xvpickve2gr_d(mask, 0);
        const auto    hi    = __lasx_xvpickve2gr_d(mask, 2);

        changed |= (static_cast<Bitboard>(lo) | (static_cast<Bitboard>(hi) << 16)) << i;
    }

    return changed;
#elif defined(USE_LSX)
    static_assert(sizeof(Piece) == 1);

    Bitboard changed = 0;

    for (int i = 0; i < 64; i += 16)
    {
        const __m128i old_v = __lsx_vld(reinterpret_cast<const void*>(&oldPieces[i]), 0);
        const __m128i new_v = __lsx_vld(reinterpret_cast<const void*>(&newPieces[i]), 0);
        const __m128i diff  = __lsx_vxor_v(old_v, new_v);
        const __m128i mask  = __lsx_vmsknz_b(diff);

        changed |= static_cast<Bitboard>(__lsx_vpickve2gr_d(mask, 0)) << i;
    }

    return changed;
#elif defined(USE_NEON)
    uint8x16x4_t old_v = vld4q_u8(reinterpret_cast<const u8*>(oldPieces.data()));
    uint8x16x4_t new_v = vld4q_u8(reinterpret_cast<const u8*>(newPieces.data()));
    auto         cmp   = [=](const int i) { return vceqq_u8(old_v.val[i], new_v.val[i]); };

    uint8x16_t cmp0_1 = vsriq_n_u8(cmp(1), cmp(0), 1);
    uint8x16_t cmp2_3 = vsriq_n_u8(cmp(3), cmp(2), 1);
    uint8x16_t merged = vsriq_n_u8(cmp2_3, cmp0_1, 2);
    merged            = vsriq_n_u8(merged, merged, 4);
    uint8x8_t sameBB  = vshrn_n_u16(vreinterpretq_u16_u8(merged), 4);

    return ~vget_lane_u64(vreinterpret_u64_u8(sameBB), 0);
#elif defined(USE_SSE2)
    Bitboard sameBB = 0;

    for (int i = 0; i < 64; i += 16)
    {
        const __m128i old_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&oldPieces[i]));
        const __m128i new_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&newPieces[i]));
        const __m128i same  = _mm_cmpeq_epi8(old_v, new_v);

        sameBB |= static_cast<Bitboard>(_mm_movemask_epi8(same)) << i;
    }

    return ~sameBB;
#elif defined(USE_RVV)

    #define IMPL(mx, bx) \
        return __riscv_vmv_x_s_u64m1_u64(__riscv_vreinterpret_v_u8m1_u64m1( \
          __riscv_vreinterpret_v_b##bx##_u8m1(__riscv_vmsne_vv_i8m##mx##_b##bx( \
            __riscv_vle8_v_i8m##mx(reinterpret_cast<const i8*>(oldPieces.data()), 64), \
            __riscv_vle8_v_i8m##mx(reinterpret_cast<const i8*>(newPieces.data()), 64), 64))))


    usize vl = __riscv_vsetvlmax_e8m1();
    if (vl >= 64)
        IMPL(1, 8);
    else if (vl == 32)
        IMPL(2, 4);
    else
        IMPL(4, 2);

    #undef IMPL

#else
    Bitboard changed = 0;

    for (Square sq = SQUARE_ZERO; sq < SQUARE_NB; ++sq)
        changed |= static_cast<Bitboard>(oldPieces[sq] != newPieces[sq]) << sq;

    return changed;
#endif
}

// Brings an entry of the cache up to date with a board
void update_cache_entry(AccumulatorCaches::Entry&           entry,
                        Color                               perspective,
                        Square                              ksq,
                        const std::array<Piece, SQUARE_NB>& pieces,
                        Bitboard                            pieceBB,
                        const WeightType*                   weights) {
    const Bitboard changedBB = get_changed_pieces(entry.pieces, pieces);
    if (!changedBB)
        return;

    const Bitboard removedBB = changedBB & entry.pieceBB;
    const Bitboard addedBB   = changedBB & pieceBB;
    RowLists       lists;

#if defined(USE_AVX512ICL)
    PSQFeatureSet::IndexList removed, added;
    PSQFeatureSet::write_indices(entry.pieces, pieces, removedBB, addedBB, perspective, ksq,
                                 removed, added);

    for (const auto index : removed)
        lists.push(RowLists::fetched_row(weights, index), false);
    for (const auto index : added)
        lists.push(RowLists::fetched_row(weights, index), true);
#else
    const auto push = [&](Square sq, Piece pc, bool add) {
        const auto index = PSQFeatureSet::make_index(perspective, sq, pc, ksq);
        lists.push(RowLists::fetched_row(weights, index), add);
    };

    for (Bitboard r = removedBB; r;)
    {
        const Square sq = pop_lsb(r);
        push(sq, entry.pieces[sq], false);
    }

    for (Bitboard a = addedBB; a;)
    {
        const Square sq = pop_lsb(a);
        push(sq, pieces[sq], true);
    }
#endif

    update_accumulator(entry.accumulation.data(), entry.accumulation.data(), lists);

    entry.pieces  = pieces;
    entry.pieceBB = pieceBB;
}

void undo_dirty_piece(const DirtyPiece&             dirtyPiece,
                      std::array<Piece, SQUARE_NB>& pieces,
                      Bitboard&                     pieceBB) {
    if (dirtyPiece.to != SQ_NONE)
    {
        pieces[dirtyPiece.to] = NO_PIECE;
        pieceBB &= ~square_bb(dirtyPiece.to);
    }

    if (dirtyPiece.add_sq != SQ_NONE)
    {
        pieces[dirtyPiece.add_sq] = NO_PIECE;
        pieceBB &= ~square_bb(dirtyPiece.add_sq);
    }

    if (dirtyPiece.remove_sq != SQ_NONE)
    {
        pieces[dirtyPiece.remove_sq] = dirtyPiece.remove_pc;
        pieceBB |= square_bb(dirtyPiece.remove_sq);
    }

    pieces[dirtyPiece.from] = dirtyPiece.pc;
    pieceBB |= square_bb(dirtyPiece.from);
}

// HalfKA data comes from the Finny table entry, while the threats are built
// from the active threat features
void update_accumulator_refresh_cache(Color                     perspective,
                                      const FeatureTransformer& featureTransformer,
                                      const Position&           pos,
                                      AccumulatorState&         accumulator,
                                      AccumulatorCaches&        cache) {

    const int    psqBlock   = PSQFeatureSet::block(pos, perspective);
    const Square ksq        = pos.square<KING>(perspective);
    auto&        entry      = cache[psqBlock][ksq][perspective];
    const auto*  thrWeights = featureTransformer.threatAndPpWeights.data();

    update_cache_entry(entry, perspective, ksq, pos.piece_array(), pos.pieces(),
                       featureTransformer.psq_weights(psqBlock));

    RowLists lists;
    ThreatFeatureSet::list_active_rows(perspective, pos, thrWeights, lists);
    PairFeatureSet::list_active_rows(perspective, pos, thrWeights, lists);
    TrioFeatureSet::list_active_rows(perspective, pos, thrWeights, lists);
    update_accumulator(entry.accumulation.data(), accumulator.accumulation[perspective].data(),
                       lists);

    accumulator.set_computed(perspective);
}

}

// Updates accumulator for a king move or a block change, and also updates the
// accumulator cache for the old and new king position and block.
bool AccumulatorStack::try_hybrid_update(Color                     perspective,
                                         const Position&           pos,
                                         const FeatureTransformer& featureTransformer,
                                         AccumulatorCaches&        cache,
                                         usize                     idx) noexcept {

    constexpr int MIN_PC_COUNT_HYBRID = 15;

    if (idx == 0 || pos.count<ALL_PIECES>() < MIN_PC_COUNT_HYBRID)
        return false;

    auto&       target     = accumulators[idx];
    const auto& dirtyPiece = target.dirtyPiece;

    const Square ksq      = pos.square<KING>(perspective);
    const int    psqBlock = PSQFeatureSet::block(pos, perspective);
    const Square oldKsq   = dirtyPiece.pc == make_piece(perspective, KING) ? dirtyPiece.from : ksq;
    const int    oldBlock = target.blockBefore[perspective];

    if (((int(oldKsq) ^ int(ksq)) & FILE_E) || (oldKsq == ksq && oldBlock == psqBlock))
        return false;

    if (!accumulators[idx - 1].computed(perspective))
    {
        const usize begin = find_last_usable_accumulator(perspective, oldBlock, idx - 1);

        if (!accumulators[begin].computed(perspective))
            return false;

        forward_update_incremental(perspective, oldKsq, oldBlock, featureTransformer, begin, idx);
    }

    auto     pieces  = pos.piece_array();
    Bitboard pieceBB = pos.pieces();

    for (usize i = size - 1; i > idx; --i)
        undo_dirty_piece(accumulators[i].dirtyPiece, pieces, pieceBB);

    assert(accumulators[idx - 1].computed(perspective));
    assert(!target.computed(perspective));

    auto     previousPieces  = pieces;  // copies 64 bytes!
    Bitboard previousPieceBB = pieceBB;
    undo_dirty_piece(dirtyPiece, previousPieces, previousPieceBB);

    auto& oldEntry = cache[oldBlock][oldKsq][perspective];
    auto& newEntry = cache[psqBlock][ksq][perspective];

    update_cache_entry(oldEntry, perspective, oldKsq, previousPieces, previousPieceBB,
                       featureTransformer.psq_weights(oldBlock));
    update_cache_entry(newEntry, perspective, ksq, pieces, pieceBB,
                       featureTransformer.psq_weights(psqBlock));

    // Changing the threats and pp features of the old accumulator gives all the threats and pp
    // weights that we need
    const auto* thrWeights = featureTransformer.threatAndPpWeights.data();
    auto&       toAcc      = target.accumulation[perspective];

    RowLists lists;
    ThreatFeatureSet::list_changed_rows(perspective, ksq, target.dirtyThreats, thrWeights, lists,
                                        false);
    PairFeatureSet::list_changed_rows(perspective, ksq, target.dirtyPawnPairs, thrWeights, lists,
                                      false);
    TrioFeatureSet::list_changed_rows(perspective, ksq, target, thrWeights, lists, false);
    update_accumulator(accumulators[idx - 1].accumulation[perspective].data(), toAcc.data(), lists);

    // But it has a whole bunch of psq weights for the wrong king bucket or block, which we need to
    // replace, with the help of the cached psq accumulations of both
    exchange_psq(toAcc.data(), oldEntry.accumulation.data(), newEntry.accumulation.data());

    target.set_computed(perspective);

    return true;
}

}
