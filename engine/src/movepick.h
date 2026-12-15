#pragma once

#include "movegen.h"
#include <algorithm>
#include <cstdint>

namespace Stages {
enum Stage : std::uint8_t {
    TT, GenCaptures, Captures, GenQuiets, Quiets, BadCaptures, BadQuiets
};
}

namespace MovePickerTuning {
inline constexpr int VictimScale = 100;
inline constexpr int CaptureHistorySeeDivisor = 128;
inline constexpr int MaxCaptureHistorySeeAdjustment = 128;
inline constexpr int ImmediateContinuationWeight = 2;
inline constexpr int BadQuietThreshold = -12000;
}

struct MovePicker {
    std::uint64_t checkers;
    const GameHistory *ss;
    int see_threshold, idx, bad_capture_idx, good_quiet_end;
    Stages::Stage stage;
    MoveInfo captures, quiets;

    void prepare_captures(Position &position, const ThreadInfo &thread) {
        captures.len = movegen_dispatch<Generate::GenCaptures>(
            position, captures.moves.data(), checkers);

        const auto enemies = position.colors_bb[position.color ^ 1];

        for (int i = 0; i < captures.len; ++i) {
            const Move move = captures.moves[i];
            const int from = extract_from(move), to = extract_to(move);
            const int piece = position.board[from];
            const int type = get_piece_type(piece);
            int victim = 0;

            if (enemies & (1ULL << to))
                victim = SeeValues[get_piece_type(position.board[to])];
            else if (type == PieceTypes::Pawn && ((from ^ to) & 7))
                victim = SeeValues[PieceTypes::Pawn];

            const int base = extract_promo(move) == Promos::Queen
                           ? QueenPromoScore : GoodCaptureBaseScore;

            captures.scores[i] = base + victim * MovePickerTuning::VictimScale
                               - SeeValues[type] + thread.CapHistScores[piece][to];
        }
    }

    void prepare_quiets(Position &position, const ThreadInfo &thread) {
        good_quiet_end = quiets.len = movegen_dispatch<Generate::GenQuiets>(
            position, quiets.moves.data(), checkers);

        if (!good_quiet_end)
            return;

        const int enemy = position.color ^ 1;
        const int king = get_king_pos(position, enemy);
        const auto occupied = position.colors_bb[Colors::White]
                            | position.colors_bb[Colors::Black];
        const auto king_zone = KingAttacks[king] | (1ULL << king);

        std::uint64_t checks[PieceTypes::King + 1]{};
        checks[PieceTypes::Pawn] = PawnAttacks[enemy][king];
        checks[PieceTypes::Knight] = KnightAttacks[king];
        checks[PieceTypes::Bishop] = get_bishop_attacks(king, occupied);
        checks[PieceTypes::Rook] = get_rook_attacks(king, occupied);
        checks[PieceTypes::Queen] = checks[PieceTypes::Bishop] | checks[PieceTypes::Rook];

        const int ply = thread.search_ply;
        const Move killer = thread.KillerMoves[ply];
        const auto continuation = [&](int distance) {
            const auto *entry = ss && distance <= ply ? ss - distance : nullptr;
            return entry && entry->played_move != MoveNone
                 ? &thread.ContHistScores[entry->piece_moved][extract_to(entry->played_move)]
                 : nullptr;
        };

        const auto one_ply = continuation(1);
        const auto two_ply = continuation(2);
        const auto four_ply = continuation(4);

        for (int i = 0; i < good_quiet_end;) {
            const Move move = quiets.moves[i];
            int score = KillerMoveScore;

            if (move != killer) {
                const int piece = position.board[extract_from(move)];
                const int to = extract_to(move);
                const auto target = 1ULL << to;

                score = thread.HistoryScores[piece][to];
                if (one_ply)
                    score += MovePickerTuning::ImmediateContinuationWeight * (*one_ply)[piece][to];
                if (two_ply)
                    score += (*two_ply)[piece][to];
                if (four_ply)
                    score += (*four_ply)[piece][to];
                if (checks[get_piece_type(piece)] & target)
                    score += QuietCheckBonus;
                if (king_zone & target)
                    score += QuietKingZoneBonus;
            }

            if (score >= MovePickerTuning::BadQuietThreshold) {
                quiets.scores[i++] = score;
            } else {
                quiets.moves[i] = quiets.moves[--good_quiet_end];
                quiets.moves[good_quiet_end] = move;
                quiets.scores[good_quiet_end] = score;
            }
        }
    }
};

inline void init_picker(MovePicker &picker, Position &, int threshold,
                        std::uint64_t checkers, GameHistory *ss) {
    picker.stage = Stages::TT;
    picker.see_threshold = threshold;
    picker.checkers = checkers;
    picker.ss = ss;
    picker.idx = picker.bad_capture_idx = picker.good_quiet_end = 0;
    picker.captures.len = picker.quiets.len = 0;
}

inline int capture_see_adjustment(const ThreadInfo &thread, int piece, int to) {
    using namespace MovePickerTuning;
    return std::clamp<int>(thread.CapHistScores[piece][to] / CaptureHistorySeeDivisor,
                           -MaxCaptureHistorySeeAdjustment, MaxCaptureHistorySeeAdjustment);
}

inline Move next_move(MovePicker &picker, Position &position, ThreadInfo &thread,
                      Move tt_move, bool skip_quiets) {
    auto &captures = picker.captures;
    auto &quiets = picker.quiets;

    const auto next_quiet = [&](int end) -> Move {
        while (!skip_quiets && picker.idx < end) {
            const Move move = get_next_move(quiets.moves.data(), quiets.scores.data(),
                                            picker.idx++, end);
            if (move != tt_move)
                return move;
        }
        return MoveNone;
    };

    switch (picker.stage) {
    case Stages::TT:
        picker.stage = Stages::GenCaptures;
        if (tt_move != MoveNone && is_pseudo_legal(position, tt_move, picker.checkers))
            return tt_move;
        [[fallthrough]];

    case Stages::GenCaptures:
        picker.prepare_captures(position, thread);
        picker.stage = Stages::Captures;
        [[fallthrough]];

    case Stages::Captures:
        while (picker.idx < captures.len) {
            const Move move = get_next_move(captures.moves.data(), captures.scores.data(),
                                            picker.idx++, captures.len);
            if (move == tt_move)
                continue;

            const int adjustment = capture_see_adjustment(
                thread, position.board[extract_from(move)], extract_to(move));

            if (SEE(position, move, picker.see_threshold - adjustment))
                return move;

            captures.moves[picker.bad_capture_idx++] = move;
        }

        captures.len = picker.bad_capture_idx;
        picker.idx = picker.bad_capture_idx = 0;
        picker.stage = Stages::GenQuiets;
        [[fallthrough]];

    case Stages::GenQuiets:
        if (!skip_quiets)
            picker.prepare_quiets(position, thread);
        picker.stage = Stages::Quiets;
        [[fallthrough]];

    case Stages::Quiets:
        if (const Move move = next_quiet(picker.good_quiet_end); move != MoveNone)
            return move;
        picker.stage = Stages::BadCaptures;
        [[fallthrough]];

    case Stages::BadCaptures:
        if (picker.bad_capture_idx < captures.len)
            return captures.moves[picker.bad_capture_idx++];
        picker.stage = Stages::BadQuiets;
        [[fallthrough]];

    case Stages::BadQuiets:
        return next_quiet(quiets.len);
    }

    return MoveNone;
}
