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

//Definition of input features FullThreats of NNUE evaluation function

#include "full_threats.h"

#include <array>
#include <cstdint>
#include <initializer_list>

#include "../../attacks.h"
#include "../../bitboard.h"
#include "../../misc.h"
#include "../../position.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish::Eval::NNUE::Features {

struct alignas(64) ThreatLUTs {
    // [attacker][attacked][from < to]
    std::array<std::array<std::array<u32, 2>, PIECE_NB>, PIECE_NB> lut1{};
    // [pt][from][to]
    std::array<std::array<std::array<u16, SQUARE_NB>, SQUARE_NB>, PIECE_TYPE_NB> lut2{};
};

constexpr std::array<Piece, 12> AllPieces = {
  W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING,
  B_PAWN, B_KNIGHT, B_BISHOP, B_ROOK, B_QUEEN, B_KING,
};

constexpr auto init_threat_luts() {
    ThreatLUTs                     tables{};
    std::array<u16, PIECE_TYPE_NB> offsets{};

    for (PieceType pt : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN, KING})
    {
        u16 offset = 0;
        for (Square from = SQ_A1; from <= SQ_H8; ++from)
        {
            // Pawns attack downward for lower targets, upward for higher ones
            const Bitboard below = Attacks::attacks_bb(pt, from, BLACK);
            const Bitboard above = Attacks::attacks_bb(pt, from, WHITE);
            auto&          row   = tables.lut2[pt][from];

            for (Square to = SQ_A1; to <= SQ_H8; ++to)
                row[to] =
                  offset + constexpr_popcount(((1ULL << to) - 1) & (to < from ? below : above));

            if (pt != PAWN || (from >= SQ_A2 && from <= SQ_H7))
                offset += constexpr_popcount(above);
        }

        offsets[pt] = offset;
    }

    IndexType cumulativeOffset = 0;
    for (Piece attacker : AllPieces)
    {
        const PieceType attackerType          = type_of(attacker);
        const IndexType cumulativePieceOffset = offsets[attackerType];
        const IndexType validTargets          = numValidTargets[attacker];

        for (Piece attacked : AllPieces)
        {
            bool      enemy        = (attacker ^ attacked) == 8;
            PieceType attackedType = type_of(attacked);

            int  map           = FullThreats::map[attackerType - 1][attackedType - 1];
            bool semi_excluded = attackerType == attackedType && (enemy || attackerType != PAWN);
            IndexType feature =
              cumulativeOffset
              + (color_of(attacked) * (validTargets / 2) + map) * cumulativePieceOffset;

            bool excluded                      = map < 0;
            tables.lut1[attacker][attacked][0] = excluded ? FullThreats::Dimensions : feature;
            tables.lut1[attacker][attacked][1] =
              excluded || semi_excluded ? FullThreats::Dimensions : feature;
        }

        cumulativeOffset += validTargets * cumulativePieceOffset;
    }

    return tables;
}

constexpr ThreatLUTs threat_luts = init_threat_luts();

#ifdef USE_AVX512ICL

namespace {

struct ContactBase {
    u32 plane, offset;
};

constexpr unsigned PlaneSize = SQUARE_NB * SQUARE_NB;

constexpr unsigned plane_of(PieceType pt) {
    return pt == PAWN ? 0 : pt == KNIGHT || pt == QUEEN ? 1 : 2;
}

constexpr auto ContactBases = [] {
    std::array<ContactBase, PIECE_NB * PIECE_NB> r{};

    for (Piece pa : AllPieces)
    {
        for (Piece pb : AllPieces)
        {
            const bool same  = type_of(pa) == type_of(pb);
            const bool enemy = same && pa != pb;
            const u32  plane = plane_of(type_of(pa))
                            + (!same                   ? 0
                               : pa == pb              ? 2
                               : color_of(pa) == WHITE ? 4
                                                       : 6);
            const u32 w     = threat_luts.lut1[pa][pb][0];
            const u32 b     = threat_luts.lut1[pa ^ 8][pb ^ 8][0];
            r[16 * pa + pb] = {plane * PlaneSize, enemy ? 0u : w | (b << 16)};
        }
    }

    return r;
}();

constexpr auto contact_offsets(unsigned flip) {
    std::array<u32, 9 * PlaneSize> offsets{};

    for (PieceType pt : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN})
    {
        const auto& row = threat_luts.lut2[pt];
        const u32   w   = threat_luts.lut1[pt][pt + 8][0];
        const u32   b   = threat_luts.lut1[pt + 8][pt][0];

        for (Square from = SQ_A1; from <= SQ_H8; ++from)
        {
            const Bitboard targets =
              Attacks::attacks_bb(pt, from, WHITE) | Attacks::attacks_bb(pt, from, BLACK);

            for (Square to = SQ_A1; to <= SQ_H8; ++to)
            {
                if (targets & (1ULL << to))
                {
                    const unsigned i = plane_of(pt) * PlaneSize + to * SQUARE_NB + from;
                    const unsigned x = u8(from) ^ flip, y = u8(to) ^ flip;
                    offsets[i] = row[from][to] | (u32(row[x][y]) << 16);

                    if (pt == PAWN)
                        continue;

                    const u32 lo = from < to ? row[to][from] : row[from][to];
                    const u32 hi = x < y ? row[y][x] : row[x][y];

                    offsets[i + 2 * PlaneSize] = lo | (hi << 16);
                    offsets[i + 4 * PlaneSize] =
                      (lo + (from < to ? b : w)) | ((hi + (x < y ? w : b)) << 16);
                    offsets[i + 6 * PlaneSize] =
                      (lo + (from < to ? w : b)) | ((hi + (x < y ? b : w)) << 16);
                }
            }
        }
    }

    return offsets;
}

alignas(64) constexpr auto SameHalf     = contact_offsets(56);
alignas(64) constexpr auto OppositeHalf = contact_offsets(63);

template<bool Both>
void append_contacts(Color                   perspective,
                     Square                  ksq,
                     Square                  otherKsq,
                     const DirtyThreats&     diff,
                     FullThreats::IndexList& removed,
                     FullThreats::IndexList& added,
                     FullThreats::IndexList* otherRemoved,
                     FullThreats::IndexList* otherAdded,
                     const ThreatWeightType* prefetchBase,
                     IndexType               prefetchStride) {
    FullThreats::IndexList* const first[]  = {&removed, &added};
    FullThreats::IndexList* const second[] = {otherRemoved, otherAdded};

    const auto& offsets = Both && OrientTBL[ksq] != OrientTBL[otherKsq] ? OppositeHalf : SameHalf;
    const u32   orient  = (OrientTBL[ksq] ^ (56 * perspective)) * 65;
    const u32   swap    = 0x88 * perspective;

    for (const auto& dirty : diff.list)
    {
        const u32   raw     = dirty.raw();
        const auto& base    = ContactBases[u8(raw >> 16) ^ swap];
        const u32   squares = u32(pext(raw, 0x3F3F) ^ orient);
        const u32   indices = base.offset + offsets[base.plane | squares];

        const auto append = [&](FullThreats::IndexList& dest, u16 index) {
            if (prefetchBase)
                prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
                  reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(index) * prefetchStride));
            dest.push_back(index);
        };

        append(*first[raw >> 31], u16(indices));
        if constexpr (Both)
            append(*second[raw >> 31], u16(indices >> 16));
    }
}

}  // namespace

#endif  // USE_AVX512ICL

// Index of a feature for a given king position and another piece on some square
sf_always_inline IndexType FullThreats::make_index(
  Color perspective, Piece attacker, Square from, Square to, Piece attacked, Square ksq) {
    const u8 orientation   = OrientTBL[ksq] ^ (56 * perspective);
    unsigned from_oriented = u8(from) ^ orientation;
    unsigned to_oriented   = u8(to) ^ orientation;

    const u8 swap              = 8 * perspective;
    unsigned attacker_oriented = attacker ^ swap;
    unsigned attacked_oriented = attacked ^ swap;

    return threat_luts.lut1[attacker_oriented][attacked_oriented][from_oriented < to_oriented]
         + threat_luts.lut2[type_of(attacker)][from_oriented][to_oriented];
}

// Get a list of indices for active features in ascending order

void FullThreats::append_active_indices(Color perspective, const Position& pos, IndexList& active) {
    const Square   ksq                = pos.square<KING>(perspective);
    const Bitboard occupied           = pos.pieces();
    const Bitboard pawnTargets        = pos.pieces(KNIGHT, ROOK);
    const Bitboard minorSliderTargets = pos.pieces(PAWN, KNIGHT, BISHOP, ROOK);
    const Bitboard queenTargets       = pos.pieces(PAWN, KNIGHT, BISHOP, ROOK, QUEEN);

    auto process_pawn_attacks = [&](Color c, Direction attkDir) {
        const Bitboard cPawns  = pos.pieces(c, PAWN);
        Bitboard       attacks = shift(cPawns, attkDir) & pawnTargets;
        while (attacks)
        {
            Square    to       = pop_lsb(attacks);
            Square    from     = to - attkDir;
            Piece     attacked = pos.piece_on(to);
            Piece     attacker = make_piece(c, PAWN);
            IndexType index    = make_index(perspective, attacker, from, to, attacked, ksq);
            active.push_back_if_lt(index, Dimensions);
        }
    };

    process_pawn_attacks(WHITE, NORTH_EAST);
    process_pawn_attacks(WHITE, NORTH_WEST);

    process_pawn_attacks(BLACK, SOUTH_WEST);
    process_pawn_attacks(BLACK, SOUTH_EAST);

    for (Color c : {WHITE, BLACK})
    {
        for (PieceType pt = KNIGHT; pt < KING; ++pt)
        {
            Piece    attacker = make_piece(c, pt);
            Bitboard bb       = pos.pieces(c, pt);
            Bitboard targets  = pt == KNIGHT || pt == QUEEN ? queenTargets : minorSliderTargets;
            while (bb)
            {
                Square   from    = pop_lsb(bb);
                Bitboard attacks = Attacks::attacks_bb(pt, from, occupied) & targets;
                while (attacks)
                {
                    Square    to       = pop_lsb(attacks);
                    Piece     attacked = pos.piece_on(to);
                    IndexType index    = make_index(perspective, attacker, from, to, attacked, ksq);
                    active.push_back_if_lt(index, Dimensions);
                }
            }
        }
    }
}

// Get a list of indices for recently changed features

void FullThreats::append_changed_indices(Color                   perspective,
                                         Square                  ksq,
                                         const DiffType&         diff,
                                         IndexList&              removed,
                                         IndexList&              added,
                                         const ThreatWeightType* prefetchBase,
                                         IndexType               prefetchStride) {
#ifdef USE_AVX512ICL
    append_contacts<false>(perspective, ksq, ksq, diff, removed, added, nullptr, nullptr,
                           prefetchBase, prefetchStride);
#else
    const unsigned orient    = OrientTBL[ksq] ^ (56 * perspective);
    const unsigned pair_swap = 0x88 * perspective;
    const auto*    lut1_flat = &threat_luts.lut1[0][0];

    for (const auto& dirty : diff.list)
    {
        const u32      raw   = dirty.raw();
        const unsigned from  = u8(raw) ^ orient;
        const unsigned to    = u8(raw >> 8) ^ orient;
        const unsigned pair  = u8(raw >> 16);
        const auto&    plut2 = threat_luts.lut2[(pair >> 4) & 7];

        const IndexType index = lut1_flat[pair ^ pair_swap][from < to] + plut2[from][to];

        if (prefetchBase)
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(index) * prefetchStride));

        if (raw >> 31)
            added.push_back_if_lt(index, Dimensions);
        else
            removed.push_back_if_lt(index, Dimensions);
    }
#endif
}

void FullThreats::append_changed_indices_both(Square                  white_ksq,
                                              Square                  black_ksq,
                                              const DiffType&         diff,
                                              IndexList&              white_removed,
                                              IndexList&              white_added,
                                              IndexList&              black_removed,
                                              IndexList&              black_added,
                                              const ThreatWeightType* prefetchBase,
                                              IndexType               prefetchStride) {
#ifdef USE_AVX512ICL
    append_contacts<true>(WHITE, white_ksq, black_ksq, diff, white_removed, white_added,
                          &black_removed, &black_added, prefetchBase, prefetchStride);
#else
    const unsigned w_orient  = OrientTBL[white_ksq];
    const unsigned b_orient  = OrientTBL[black_ksq] ^ 56;
    const auto*    lut1_flat = &threat_luts.lut1[0][0];

    for (const auto& dirty : diff.list)
    {
        const u32      raw   = dirty.raw();
        const unsigned from  = u8(raw);
        const unsigned to    = u8(raw >> 8);
        const unsigned pair  = u8(raw >> 16);
        const auto&    plut2 = threat_luts.lut2[(pair >> 4) & 7];

        const unsigned  w_from      = from ^ w_orient;
        const unsigned  w_to        = to ^ w_orient;
        const IndexType white_index = lut1_flat[pair][w_from < w_to] + plut2[w_from][w_to];

        const unsigned  b_from      = from ^ b_orient;
        const unsigned  b_to        = to ^ b_orient;
        const IndexType black_index = lut1_flat[pair ^ 0x88][b_from < b_to] + plut2[b_from][b_to];

        if (prefetchBase)
        {
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(white_index) * prefetchStride));
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(black_index) * prefetchStride));
        }

        if (raw >> 31)
        {
            white_added.push_back_if_lt(white_index, Dimensions);
            black_added.push_back_if_lt(black_index, Dimensions);
        }
        else
        {
            white_removed.push_back_if_lt(white_index, Dimensions);
            black_removed.push_back_if_lt(black_index, Dimensions);
        }
    }
#endif
}

}  // namespace Stockfish::Eval::NNUE::Features
