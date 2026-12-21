#pragma once
#include "defs.h"
#include "nnue.h"
#include "params.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using std::array;
using uint128_t = unsigned __int128;

struct ThreadInfo {
  uint16_t thread_id = 0;
  std::array<GameHistory, GameSize> game_hist;
  uint16_t game_ply = 0;
  uint16_t search_ply = 0;
  uint64_t tb_hits = 0;
  uint64_t nodes = 0;
  std::vector<RootMoveInfo> root_moves;
  std::vector<Move> search_moves;
  std::chrono::steady_clock::time_point start_time;
  int seldepth = 0;
  uint32_t max_time = 0;
  uint32_t opt_time = 0;
  uint32_t original_opt = 0;
  uint16_t time_checks = 0;
  NNUE_State nnue_state;
  MultiArray<int16_t, 14, 64> HistoryScores;
  MultiArray<int16_t, 14, 64, 14, 64> ContHistScores;
  MultiArray<int16_t, 14, 64, 14, 64> ContCorrHist;
  MultiArray<int16_t, 14, 64> CapHistScores;
  MultiArray<int16_t, 2, 16384> PawnCorrHist;
  MultiArray<int16_t, 2, 2, 16384> NonPawnCorrHist;
  std::array<Move, MaxSearchDepth + 1> KillerMoves;
  std::array<int16_t, MaxSearchDepth + 2> FailHighCount;
  uint8_t current_iter = 0;
  uint16_t multipv = 1;
  uint16_t multipv_index = 0;
  Move excluded_move = MoveNone;
  std::array<Move, ListSize> best_moves;
  std::array<int, ListSize> best_scores;
  uint8_t max_iter_depth = MaxSearchDepth;
  uint64_t max_nodes_searched = UINT64_MAX / 2;
  uint64_t opt_nodes_searched = UINT64_MAX / 2;
  bool doing_datagen = false;
  bool datagen_stop = false;
  bool is_human = false;
  int cp_accum_loss = 0;
  int cp_loss = 0;
  std::array<Move, MaxSearchDepth * MaxSearchDepth> pv;
  std::array<int, 5> pv_material;
  Position position;
  uint8_t searches = 0;
  volatile bool searching = false;
  uint8_t phase = 0;
};

inline RootMoveInfo *find_root_move(ThreadInfo &thread_info, Move move) {
  for (RootMoveInfo &root_move : thread_info.root_moves)
    if (root_move.move == move)
      return &root_move;
  return nullptr;
}

struct ThreadData {
  std::vector<ThreadInfo> thread_infos;
  std::vector<std::thread> threads;
  int num_threads = 1;
  std::atomic<bool> stop{true};
  std::atomic<bool> terminate{false};
  bool is_frc = false;
  int move_overhead = 50;
};

inline ThreadData thread_data;
inline uint64_t TT_size = 1 << 20;
inline std::vector<TTBucket> TT(TT_size);

inline void new_game(ThreadInfo &thread_info, std::vector<TTBucket> &TT) {
  auto clear = [](auto &table) { std::memset(&table, 0, sizeof(table)); };
  clear(thread_info.HistoryScores);
  clear(thread_info.ContHistScores);
  clear(thread_info.CapHistScores);
  clear(thread_info.PawnCorrHist);
  clear(thread_info.NonPawnCorrHist);
  clear(thread_info.ContCorrHist);
  clear(thread_info.game_hist);
  std::memset(TT.data(), 0, TT.size() * sizeof(TTBucket));
  thread_info.game_ply = 6;
  thread_info.thread_id = 0;
  thread_info.searches = 0;
  thread_info.cp_accum_loss = 0;
}

inline uint16_t get_hash_low_bits(uint64_t hash) {
  return static_cast<uint16_t>(hash);
}

inline int32_t score_to_tt(int32_t score, int32_t ply) {
  if (score == ScoreNone)
    return ScoreNone;
  if (score >= ScoreWin)
    return score + ply;
  if (score <= ScoreLost)
    return score - ply;
  return score;
}

inline int32_t score_from_tt(int32_t score, int32_t ply) {
  if (score == ScoreNone)
    return ScoreNone;
  if (score >= ScoreWin)
    return score - ply;
  if (score <= ScoreLost)
    return score + ply;
  return score;
}

inline void resize_TT(int size) {
  TT_size = static_cast<uint64_t>(size) * 1024 * 1024 / sizeof(TTBucket);
  TT.resize(TT_size);
  std::memset(TT.data(), 0, TT.size() * sizeof(TTBucket));
}

inline uint64_t hash_to_idx(uint64_t hash) {
  return static_cast<uint128_t>(hash) * TT_size >> 64;
}

inline int entry_quality(TTEntry &entry, int searches) {
  const int age_diff = (MaxAge + searches - entry.get_age()) % MaxAge;
  return entry.depth - age_diff * 8;
}

inline TTEntry &probe_entry(uint64_t hash, bool &hit, uint8_t searches,
                            std::vector<TTBucket> &TT) {
  const uint16_t hash_key = get_hash_low_bits(hash);
  auto &entries = TT[hash_to_idx(hash)].entries;
  for (TTEntry &entry : entries) {
    const bool empty = entry.score == 0 && entry.get_type() == EntryTypes::None;
    if (empty || entry.position_key == hash_key) {
      hit = !empty;
      entry.age_bound = (searches << 2) | entry.get_type();
      return entry;
    }
  }
  TTEntry *worst = &entries[0];
  int worst_quality = entry_quality(*worst, searches);
  for (int i = 1; i < BucketEntries; i++) {
    const int quality = entry_quality(entries[i], searches);
    if (quality < worst_quality) {
      worst = &entries[i];
      worst_quality = quality;
    }
  }
  hit = false;
  return *worst;
}

inline void insert_entry(TTEntry &entry, uint64_t hash, int depth,
                         Move best_move, int32_t static_eval, int32_t score,
                         uint8_t bound_type, uint8_t searches) {
  const uint16_t hash_key = get_hash_low_bits(hash);
  const bool same_position = entry.position_key == hash_key;
  if (best_move != MoveNone || !same_position)
    entry.best_move = best_move;
  if (same_position && bound_type != EntryTypes::Exact &&
      entry.depth > depth + 4)
    return;
  entry.position_key = hash_key;
  entry.depth = static_cast<uint8_t>(depth);
  entry.static_eval = static_eval;
  entry.score = score;
  entry.age_bound = (searches << 2) | bound_type;
}

inline void calculate(Position &position) {
  uint64_t hash = 0;
  uint64_t pawn_hash = 0;
  position.non_pawn_key[Colors::White] = 0;
  position.non_pawn_key[Colors::Black] = 0;
  for (int sq = 0; sq < 64; sq++) {
    const int piece = position.board[sq];
    if (!piece)
      continue;
    const auto key = zobrist_keys[get_zobrist_key(piece, sq)];
    hash ^= key;
    if (get_piece_type(piece) == PieceTypes::Pawn)
      pawn_hash ^= key;
    else
      position.non_pawn_key[get_color(piece)] ^= key;
  }
  if (position.color)
    hash ^= zobrist_keys[side_index];
  if (position.ep_square != 255)
    hash ^= zobrist_keys[ep_index];
  for (int i = castling_index; i < 778; i++)
    if (position.castling_squares[i > 775][i & 1] != SquareNone)
      hash ^= zobrist_keys[i];
  position.zobrist_key = hash;
  position.pawn_key = pawn_hash;
}

inline int get_corrhist_index(uint64_t key) { return key % 16384; }

inline int64_t time_elapsed(std::chrono::steady_clock::time_point start_time) {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now() - start_time).count();
}

class Barrier {
public:
  explicit Barrier(int64_t expected) { reset(expected); }

  void reset(int64_t expected) {
    m_total.store(expected);
    m_current.store(expected);
  }

  void arrive_and_wait() {
    std::unique_lock lock{m_mutex};
    if (--m_current > 0) {
      const auto phase = m_phase.load(std::memory_order::relaxed);
      m_signal.wait(lock, [this, phase] {
        return phase - m_phase.load(std::memory_order::acquire) < 0;
      });
    } else {
      m_current.store(m_total.load(std::memory_order::acquire),
                      std::memory_order::release);
      m_phase++;
      m_signal.notify_all();
    }
  }

private:
  std::atomic<int64_t> m_total{};
  std::atomic<int64_t> m_current{};
  std::atomic<int64_t> m_phase{};
  std::mutex m_mutex{};
  std::condition_variable m_signal{};
};

inline Barrier reset_barrier{1};
inline Barrier idle_barrier{1};
inline Barrier search_end_barrier{1};
