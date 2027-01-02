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

#include "trio.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <vector>

#include "../../attacks.h"
#include "../../bitboard.h"
#include "../../position.h"

namespace Stockfish::Eval::NNUE::Features {

namespace {

constexpr unsigned piece_square(Piece pc, Square s) { return unsigned(pc) * SQUARE_NB + s; }

// Rows come in blocks of four variants: colors swapped or not, files mirrored or not
unsigned variant(Color perspective, Square ksq) {
    return unsigned(perspective) | (OrientTBL[ksq] & 2);
}

// Partner offsets (file, rank) for White: Knight_Blockade, 10 Knight_MobCover, 4 Bishop_Triangle
constexpr int PairLanes = 11, TriangleLanes = 4;
constexpr i8  Offsets[PairLanes + TriangleLanes][2] = {{0, 1}, {0, -1}, {-1, 0}, {1, 0},  {-3, 0},
                                                       {3, 0}, {-3, 2}, {3, 2},  {-2, 3}, {0, 3},
                                                       {2, 3}, {0, 1},  {-1, 2}, {0, 2},  {1, 2}};

Square partner_square(Piece pc, Square s, int lane) {
    const int df = Offsets[lane][0];
    const int f  = file_of(s) + df;
    const int r  = rank_of(s) + (color_of(pc) == WHITE ? Offsets[lane][1] : -Offsets[lane][1]);

    // Side by side, the square the pawn attacks must be on the board
    const int attacked = type_of(pc) == PAWN ? f - 2 * df : f + df;
    if ((lane == 2 || lane == 3) && (attacked < 0 || attacked > 7))
        return SQ_NONE;

    return f < 0 || f > 7 || r < 0 || r > 7 ? SQ_NONE : make_square(File(f), Rank(r));
}

#ifndef USE_AVX512ICL
struct alignas(32) Partners {
    Bitboard knightPawns, pawnKnights, pawnBishops, bishopPawns;
};
#endif

struct alignas(CacheLineSize) Tables {
#ifdef USE_AVX512ICL
    // Partner squares by lane, the square itself if off the board
    alignas(CacheLineSize) u8 squares[PIECE_NB * SQUARE_NB][16]{};

    // Partner piece by lane
    alignas(16) u8 wanted[PIECE_NB][16]{};
#else
    Partners partners[PIECE_NB * SQUARE_NB]{};
#endif

    // Knight and pawn rows, by lane (AVX-512) or by partner square
    alignas(CacheLineSize) u16 pairRows[PIECE_NB * SQUARE_NB][16]{};

    // Bishop rows by pawn pattern
    u16 triangleRows[COLOR_NB][SQUARE_NB][16]{};

    std::array<IndexType, Trio::Dimensions> memoryRow;

    Tables();
};

#ifndef USE_AVX512ICL
// Pattern of enemy pawns ahead of a bishop
unsigned triangle_pattern([[maybe_unused]] Color  c,
                          [[maybe_unused]] Square s,
                          Bitboard                enemyPawns,
                          const Partners&         zone) {
    #if defined(USE_PEXT)
    return unsigned(pext(enemyPawns, zone.bishopPawns));
    #else
    // Bit 0: one ahead, bits 1 to 3: two ahead
    Bitboard b = enemyPawns & zone.bishopPawns;
    if (c == BLACK)
    {
        s = flip_rank(s);
        b = Attacks::byteswap_bb(b);
    }
    b >>= (int(s) + 8) & 63;
    return unsigned(b & 1) | unsigned((b >> 6) & 14);
    #endif
}
#endif

Tables::Tables() {
#ifdef USE_AVX512ICL
    std::fill_n(&wanted[0][0], sizeof(wanted), 0xFF);
#endif
    memoryRow.fill(Trio::NoRow);
    IndexType next = 0;

    // Places a row's four variants, index(v) is the file index of variant v
    auto place = [&](auto index) {
        if (memoryRow[index(0)] == Trio::NoRow)
        {
            for (unsigned v = 0; v < 4; ++v)
                memoryRow[index(v)] = next + v;
            next += 4;
        }
        return u16(memoryRow[index(0)]);
    };
    auto orient = [](Square s, unsigned v) { return unsigned(s) ^ (v & 1) * 56 ^ (v >> 1) * 7; };
    auto on_pawn_rank = [](Square s) { return s >= SQ_A2 && s <= SQ_H7; };

    auto pair_row = [&](Color c, Square knight, Square pawn, bool blockade) {
        return place([&](unsigned v) {
            const IndexType color = c ^ (v & 1), p = orient(pawn, v) - SQ_A2;
            return blockade ? Trio::MobCoverDimensions + (color ^ 1) * 48 + p
                            : (color * 64 + orient(knight, v)) * 48 + p;
        });
    };

    for (Color c : {WHITE, BLACK})
    {
        const Piece knight = make_piece(c, KNIGHT), bishop = make_piece(c, BISHOP);
        const Piece pawn = make_piece(c, PAWN);

#ifdef USE_AVX512ICL
        const Piece enemyPawn = make_piece(~c, PAWN);
        for (int lane = 0; lane < 16; ++lane)
        {
            const bool pair = lane < PairLanes, triangle = !pair && lane < 15;
            wanted[pawn][lane]   = pair     ? make_piece(~c, KNIGHT)
                                 : triangle ? make_piece(~c, BISHOP)
                                            : 0xFF;
            wanted[knight][lane] = pair ? enemyPawn : 0xFF;
            wanted[bishop][lane] = triangle ? enemyPawn : 0xFF;
        }
#endif

        for (Square s = SQ_A1; s <= SQ_H8; ++s)
        {
            const auto each_lane = [&](Piece pc, int first, int last, auto&& f) {
                for (int lane = first; lane < last; ++lane)
                    if (const Square to = partner_square(pc, s, lane); to != SQ_NONE)
                        f(lane, to);
            };
            constexpr int End = PairLanes + TriangleLanes;

#ifdef USE_AVX512ICL
            for (PieceType pt : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN, KING})
            {
                u8* to = squares[piece_square(make_piece(c, pt), s)];
                std::fill_n(to, 16, u8(s));
                each_lane(make_piece(c, pt), 0, pt <= BISHOP ? End : 0,
                          [&](int lane, Square partner) { to[lane] = partner; });
            }
#else
            Partners &ofPawn   = partners[piece_square(pawn, s)],
                     &ofKnight = partners[piece_square(knight, s)],
                     &ofBishop = partners[piece_square(bishop, s)];

            each_lane(knight, 0, PairLanes, [&](int, Square to) {
                ofKnight.knightPawns |= on_pawn_rank(to) ? square_bb(to) : 0;
            });
            each_lane(bishop, PairLanes, End, [&](int, Square to) {
                ofBishop.bishopPawns |= on_pawn_rank(to) ? square_bb(to) : 0;
            });
            if (on_pawn_rank(s))
            {
                each_lane(pawn, 0, PairLanes,
                          [&](int, Square to) { ofPawn.pawnKnights |= square_bb(to); });
                each_lane(pawn, PairLanes, End,
                          [&](int, Square to) { ofPawn.pawnBishops |= square_bb(to); });
            }
#endif

            const auto place_of = []([[maybe_unused]] int lane, [[maybe_unused]] Bitboard zone,
                                     [[maybe_unused]] Square to) {
#ifdef USE_AVX512ICL
                return lane;
#else
                return popcount(zone & (square_bb(to) - 1));
#endif
            };
#ifdef USE_AVX512ICL
            const Bitboard knightZone = 0, pawnZone = 0;
#else
            const Bitboard knightZone = ofKnight.knightPawns, pawnZone = ofPawn.pawnKnights;
#endif
            each_lane(knight, 0, PairLanes, [&](int lane, Square to) {
                if (on_pawn_rank(to))
                    pairRows[piece_square(knight, s)][place_of(lane, knightZone, to)] =
                      pair_row(c, s, to, lane == 0);
            });
            each_lane(pawn, 0, PairLanes, [&](int lane, Square to) {
                if (on_pawn_rank(s))
                    pairRows[piece_square(pawn, s)][place_of(lane, pawnZone, to)] =
                      pair_row(~c, to, s, lane == 0);
            });

            for (unsigned sub = 1; sub < 16; ++sub)
            {
                Bitboard pawns = 0;
                each_lane(bishop, PairLanes, End, [&](int lane, Square to) {
                    if ((sub >> (lane - PairLanes) & 1) && on_pawn_rank(to))
                        pawns |= square_bb(to);
                });
                const bool valid = popcount(pawns) == popcount(sub);
                if (!valid)
                    continue;

#ifdef USE_AVX512ICL
                const unsigned pattern = sub;
#else
                const unsigned pattern =
                  triangle_pattern(c, s, pawns, partners[piece_square(bishop, s)]);
#endif
                triangleRows[c][s][pattern] = place([&](unsigned v) {
                    const unsigned low = sub >> 1 & 1, mid = sub >> 2 & 1, high = sub >> 3;
                    const unsigned mirror = v >> 1;
                    const unsigned pat    = (sub & 1) | mid << 1 | (mirror ? high : low) << 2
                                       | (mirror ? low : high) << 3;
                    return Trio::MobCoverDimensions + Trio::BlockadeDimensions
                         + ((c ^ (v & 1)) * 64 + orient(s, v)) * 16 + pat;
                });
            }
        }
    }

    assert(next == Trio::RowCount);
}

const Tables T;

// Upper bound of the rows of a position
constexpr int MaxRowsFound = 128;

// The functions below write rows of variant 0 and return the end

#ifdef USE_AVX512ICL

sf_always_inline unsigned partner_lanes(__m512i board, Piece pc, Square s) {
    const __m128i squares = _mm_load_si128((const __m128i*) T.squares[piece_square(pc, s)]);
    const __m512i pieces  = _mm512_permutexvar_epi8(_mm512_castsi128_si512(squares), board);
    return _mm_cmpeq_epi8_mask(_mm512_castsi512_si128(pieces),
                               _mm_load_si128((const __m128i*) T.wanted[pc]));
}

sf_always_inline u16* write_pairs(Piece pc, Square s, unsigned lanes, u16* out) {
    lanes &= (1 << PairLanes) - 1;
    const __m256i rows = _mm256_load_si256((const __m256i*) T.pairRows[piece_square(pc, s)]);
    _mm256_storeu_si256((__m256i*) out, _mm256_maskz_compress_epi16(__mmask16(lanes), rows));
    return out + popcount(lanes);
}

sf_never_inline void write_changes(const Dirties& d, u16*& removed, u16*& added) {
    const DirtyPiece& dp    = d.dirtyPiece;
    const auto&       lanes = d.dirtyThreats.trio;
    const unsigned    from = lanes[0], put = lanes[1], cap = lanes[2];

    const bool   other = dp.add_sq != SQ_NONE;
    const Piece  putPc = other ? dp.add_pc : dp.pc;
    const Square to    = other ? dp.add_sq : dp.to;

    removed = write_pairs(dp.pc, dp.from, from, removed);
    added   = write_pairs(putPc, to, put, added);

    if (cap)
        removed = write_pairs(dp.remove_pc, dp.remove_sq, cap, removed);

    if (!((from | put | cap) >> PairLanes))
        return;

    // Bishops moved, captured or with a changed pawn ahead
    auto piece = [&](Piece pc, Square s, unsigned pattern, u16*& out) {
        if (type_of(pc) == BISHOP && pattern)
            *out++ = T.triangleRows[color_of(pc)][s][pattern];
    };
    piece(dp.pc, dp.from, from >> PairLanes, removed);
    piece(putPc, to, put >> PairLanes, added);

    auto watching = [&](Piece pc, Square s, unsigned l) {
        Bitboard b = 0;
        if (type_of(pc) == PAWN)
            for (l >>= PairLanes; l; l &= l - 1)
                b |= square_bb(Square(T.squares[piece_square(pc, s)][PairLanes + lsb(l)]));
        return b;
    };
    auto update = [&](Color c, Bitboard bishops) {
        const Bitboard before = d.dirtyPawnPairs.before[~c], after = d.dirtyPawnPairs.after[~c];
        while (bishops)
        {
            const Square s             = pop_lsb(bishops);
            unsigned     patternBefore = 0, patternAfter = 0;
            for (int i = 0; i < TriangleLanes; ++i)
            {
                const u8 sq = T.squares[piece_square(make_piece(c, BISHOP), s)][PairLanes + i];
                patternBefore |= unsigned(before >> sq & 1) << i;
                patternAfter |= unsigned(after >> sq & 1) << i;
            }
            *removed = T.triangleRows[c][s][patternBefore];
            removed += patternBefore != 0;
            *added = T.triangleRows[c][s][patternAfter];
            added += patternAfter != 0;
        }
    };

    const Color us = color_of(dp.pc);
    update(~us, watching(dp.pc, dp.from, from) | watching(putPc, to, put));

    if (cap)
    {
        piece(dp.remove_pc, dp.remove_sq, cap >> PairLanes, removed);
        update(us, watching(dp.remove_pc, dp.remove_sq, cap));
    }
}

sf_always_inline bool any_change(const Dirties& d) {
    u64 any;
    static_assert(sizeof(d.dirtyThreats.trio) == sizeof(any));
    std::memcpy(&any, d.dirtyThreats.trio.data(), sizeof(any));
    return any;
}

u16* write_active(const Position& pos, u16* out) {
    const __m512i board = _mm512_loadu_si512(pos.piece_array().data());

    for (Bitboard b = pos.pieces(KNIGHT, BISHOP); b;)
    {
        const Square   s     = pop_lsb(b);
        const Piece    pc    = pos.piece_on(s);
        const unsigned lanes = partner_lanes(board, pc, s);
        if (!lanes)
            continue;
        if (type_of(pc) == KNIGHT)
            out = write_pairs(pc, s, lanes, out);
        else
            *out++ = T.triangleRows[color_of(pc)][s][lanes >> PairLanes];
    }
    return out;
}

#else

sf_always_inline u16* write_pairs(unsigned pcSq, Bitboard zone, Bitboard partners, u16* out) {
    const u16* rows = T.pairRows[pcSq];
    for (Bitboard b = partners; b; b &= b - 1)
        *out++ = rows[popcount(zone & ((b & -b) - 1))];
    return out;
}

sf_always_inline u16*
write_triangle(Color c, Square s, Bitboard enemyPawns, const Partners& zone, u16* out) {
    const unsigned pattern = triangle_pattern(c, s, enemyPawns, zone);
    *out                   = T.triangleRows[c][s][pattern];
    return out + (pattern != 0);
}

// Zones are empty for other pieces than pawns, knights and bishops
sf_always_inline u16*
write_piece(unsigned pcSq, const Partners& zone, Bitboard pawns, Bitboard knights, u16* out) {
    out = write_pairs(pcSq, zone.knightPawns | zone.pawnKnights,
                      (zone.knightPawns & pawns) | (zone.pawnKnights & knights), out);
    return write_triangle(color_of(Piece(pcSq / SQUARE_NB)), Square(pcSq % SQUARE_NB), pawns, zone,
                          out);
}

// any() tells if a move changes rows, write() lists them
struct Finder {
    const Dirties&  d;
    const unsigned  from, put, cap;
    const Bitboard  ours;
    const Partners &zFrom, &zPut, &zCap;

    static unsigned put_piece_square(const DirtyPiece& dp) {
        return dp.add_sq != SQ_NONE ? piece_square(dp.add_pc, dp.add_sq)
                                    : piece_square(dp.pc, dp.to);
    }

    sf_always_inline explicit Finder(const Dirties& dirties) :
        d(dirties),
        from(piece_square(d.dirtyPiece.pc, d.dirtyPiece.from)),
        put(put_piece_square(d.dirtyPiece)),
        // 0 if nothing is captured
        cap(piece_square(d.dirtyPiece.remove_pc, d.dirtyPiece.remove_sq)
            & (unsigned(d.dirtyPiece.remove_sq) / SQUARE_NB - 1)),
        ours(d.dirtyTrio.white ^ -Bitboard(color_of(d.dirtyPiece.pc))),
        zFrom(T.partners[from]),
        zPut(T.partners[put]),
        zCap(T.partners[cap]) {}

    sf_always_inline bool any() const {
        const auto&    types   = d.dirtyTrio.types;
        const Bitboard moved[] = {
          zFrom.knightPawns | zPut.knightPawns | zFrom.bishopPawns | zPut.bishopPawns,
          zFrom.pawnKnights | zPut.pawnKnights, zFrom.pawnBishops | zPut.pawnBishops};
        return (types[0] & ((moved[0] & ~ours) | ((zCap.knightPawns | zCap.bishopPawns) & ours)))
             | (types[1] & ((moved[1] & ~ours) | (zCap.pawnKnights & ours)))
             | (types[2] & ((moved[2] & ~ours) | (zCap.pawnBishops & ours)));
    }

    sf_always_inline void write(u16*& removed, u16*& added) const {
        const auto&    types  = d.dirtyTrio.types;
        const auto&    after  = d.dirtyPawnPairs.after;
        const Color    us     = color_of(d.dirtyPiece.pc);
        const Bitboard fromBB = square_bb(d.dirtyPiece.from);
        const Bitboard capBB  = Bitboard(cap != 0) << (cap % SQUARE_NB);

        // The row shared with the captured piece is removed here
        removed = write_piece(from, zFrom, types[0] & ~ours, types[1] & ~ours, removed);
        added = write_piece(put, zPut, types[0] & ~ours & ~capBB, types[1] & ~ours & ~capBB, added);

        // Bishops with a changed pawn ahead
        auto bishops = [&](Color c, Bitboard b, Bitboard before) {
            for (; b; b &= b - 1)
            {
                const Square s    = lsb(b);
                const auto&  zone = T.partners[piece_square(make_piece(c, BISHOP), s)];
                removed           = write_triangle(c, s, before, zone, removed);
                added             = write_triangle(c, s, after[~c], zone, added);
            }
        };
        bishops(~us, (zFrom.pawnBishops | zPut.pawnBishops) & types[2] & ~ours & ~capBB,
                types[0] & ours);

        if (cap)
        {
            removed =
              write_piece(cap, zCap, types[0] & ours & ~fromBB, types[1] & ours & ~fromBB, removed);
            bishops(us, zCap.pawnBishops & types[2] & ours & ~fromBB, types[0] & ~ours);
        }
    }
};

sf_always_inline bool any_change(const Dirties& d) { return Finder(d).any(); }

sf_never_inline void write_changes(const Dirties& d, u16*& removed, u16*& added) {
    Finder(d).write(removed, added);
}

u16* write_active(const Position& pos, u16* out) {
    for (Bitboard b = pos.pieces(KNIGHT, BISHOP); b;)
    {
        const Square   s     = pop_lsb(b);
        const Piece    pc    = pos.piece_on(s);
        const Bitboard pawns = pos.pieces(~color_of(pc), PAWN);
        const auto&    zone  = T.partners[piece_square(pc, s)];
        if ((zone.knightPawns | zone.bishopPawns) & pawns)
            out = write_piece(piece_square(pc, s), zone, pawns, 0, out);
    }
    return out;
}

#endif

}  // namespace

#ifdef USE_AVX512ICL
u32 Trio::partners(__m512i board, Piece pc, Square from, Square to) {
    const auto load = [&](Square s) {
        return _mm_load_si128((const __m128i*) T.squares[piece_square(pc, s)]);
    };
    const __m256i squares =
      _mm256_inserti128_si256(_mm256_castsi128_si256(load(from)), load(to), 1);
    const __m512i pieces = _mm512_permutexvar_epi8(_mm512_castsi256_si512(squares), board);
    return _mm256_cmpeq_epi8_mask(
      _mm512_castsi512_si256(pieces),
      _mm256_broadcastsi128_si256(_mm_load_si128((const __m128i*) T.wanted[pc])));
}
u16 Trio::partners(__m512i board, Piece pc, Square s) { return u16(partner_lanes(board, pc, s)); }
#endif

std::vector<u16> Trio::features_of_rows() {
    std::vector<u16> features(RowCount);
    for (IndexType i = 0; i < Dimensions; ++i)
        if (T.memoryRow[i] != NoRow)
            features[T.memoryRow[i]] = u16(i);
    return features;
}

void Trio::list_active_rows(Color                   perspective,
                            const Position&         pos,
                            const ThreatWeightType* weights,
                            RowLists&               lists) {
    u16            rows[MaxRowsFound];
    const u16*     end = write_active(pos, rows);
    const unsigned v   = variant(perspective, pos.square<KING>(perspective));

    for (const u16* row = rows; row != end; ++row)
        lists.push(RowLists::row(weights, IndexBase + (*row ^ v)), true);
}

void Trio::list_changed_rows(Color                   perspective,
                             Square                  ksq,
                             const DiffType&         diff,
                             const ThreatWeightType* weights,
                             RowLists&               lists,
                             bool                    takeBack) {
    if (!any_change(diff))
        return;

    u16  removed[MaxRowsFound], added[MaxRowsFound];
    u16 *removedEnd = removed, *addedEnd = added;
    write_changes(diff, removedEnd, addedEnd);

    const unsigned v = variant(perspective, ksq);
    for (const u16* row = removed; row != removedEnd; ++row)
        lists.push(RowLists::fetched_row(weights, IndexBase + (*row ^ v)), takeBack);
    for (const u16* row = added; row != addedEnd; ++row)
        lists.push(RowLists::fetched_row(weights, IndexBase + (*row ^ v)), !takeBack);
}

}  // namespace Stockfish::Eval::NNUE::Features
