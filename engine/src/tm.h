#pragma once

#include "defs.h"
#include "utils.h"
#include <algorithm>
#include <cstdint>

inline void adjust_soft_limit(ThreadInfo& info, std::uint64_t best_move_nodes,
                              int best_move_stability, int score, int previous_score) noexcept {
    const std::uint64_t nodes = info.nodes;

    if (info.original_opt >= INT32_MAX / 2 || nodes == 0 || ScoreDropDiv == 0)
        return;

    const double node_share = static_cast<double>(best_move_nodes) / nodes;
    const double node_factor = (NodeTmFactor1 * 0.01 - node_share) * (NodeTmFactor2 * 0.01);
    const double stability_factor = BmFactor1 * 0.01 - best_move_stability * 0.06;
    const double score_drop = static_cast<double>(previous_score) - score;
    const double score_factor = std::clamp(
        1.0 + score_drop / ScoreDropDiv, ScoreDropMin * 0.01, ScoreDropMax * 0.01);

    const double soft_limit = info.original_opt * node_factor * stability_factor * score_factor;

    info.opt_time = static_cast<std::uint32_t>(
        std::clamp<double>(soft_limit, 0.0, info.max_time));
}
