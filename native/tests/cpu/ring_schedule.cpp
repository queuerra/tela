#include "check.h"
#include "core/ring.h"
#include "models/common/vram.h"
#include "models/h3/dit.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace {

using check::require;

void check_stream_order() {
  using namespace tela::model;
  constexpr std::array<std::uint64_t, 5> masks{0, 1, 0x1c00, 0x1555555555555, ~std::uint64_t{0}};
  require(ring_slots_for(RingMode::none) == 0, "none must have 0 slots");
  require(ring_slots_for(RingMode::block) == 2, "block must have 2 slots");
  require(ring_slots_for(RingMode::linear_3slot) == 3, "linear_3slot must have 3 slots");
  require(ring_slots_for(RingMode::linear_2slot) == 2, "linear_2slot must have 2 slots");
  for (int resident = 0; resident <= block_count; ++resident) {
    for (const auto mode : {RingMode::block, RingMode::linear_3slot, RingMode::linear_2slot}) {
      const int width = is_linear_ring(mode) ? 4 : 1;
      for (const auto mask : masks) {
        StreamOrder order;
        const auto selected = order.select(resident, mode, mask);
        std::size_t next = 0;
        for (int p = 0; p < (block_count - resident) * width; ++p) {
          const int block = resident + p / width;
          if ((mask >> block) & 1) continue;
          require(next < selected.size() && selected[next] == p, "wrong weight or linear order");
          ++next;
        }
        require(next == selected.size(), "skipped weight still scheduled");
      }
    }
  }
}

void check_wraparound() {
  for (int slots : {1, 2, 3, 64}) {
    tela::RingWindow window{41, slots};
    for (int piece = 0; piece < window.count; ++piece) {
      while (window.can_issue()) window.next_issue();
      window.check_acquire_range(piece);
      window.check_acquired(piece);
      window.check_release(piece);
      ++window.released;
      try {
        window.check_acquire_range(piece);
      } catch (const std::out_of_range&) {
        continue;
      }
      throw std::runtime_error("released piece still allowed to wait on a recycled slot");
    }
  }
}

void check_feeder_reuse_and_recovery() {
  std::vector<int> seen;
  std::atomic<bool> fail_piece{false};
  std::atomic<int> on_error_calls{0};
  tela::RingFeeder feeder(
      0, 1,
      [&](int piece) {
        if (fail_piece.load(std::memory_order_acquire) && piece == 2)
          throw std::runtime_error("injected upload error");
        seen.push_back(piece);
      },
      [&] { on_error_calls.fetch_add(1, std::memory_order_relaxed); });

  for (int pass = 0; pass < 3; ++pass) {
    seen.clear();
    const int count = 5 + pass;
    const int slots = (pass % 3) + 1;
    feeder.reset(count, slots);
    feeder.prefetch();
    for (int p = 0; p < count; ++p) {
      feeder.wait_issued(p);
      feeder.notify_released(p + 1, true);
    }
    feeder.pause();
    require(int(seen.size()) == count, "feeder reuse pass missed pieces");
    for (int p = 0; p < count; ++p) require(seen[std::size_t(p)] == p, "feeder reuse order mismatch");
  }

  seen.clear();
  fail_piece.store(true, std::memory_order_release);
  feeder.reset(5, 2);
  feeder.prefetch();
  bool caught = false;
  try {
    for (int p = 0; p < 5; ++p) {
      feeder.wait_issued(p);
      feeder.notify_released(p + 1, true);
    }
  } catch (const std::runtime_error&) {
    caught = true;
  }
  require(caught && on_error_calls.load(std::memory_order_relaxed) == 1, "feeder must propagate upload failure");

  fail_piece.store(false, std::memory_order_release);
  seen.clear();
  feeder.reset(4, 3);
  feeder.prefetch();
  for (int p = 0; p < 4; ++p) {
    feeder.wait_issued(p);
    feeder.notify_released(p + 1, true);
  }
  feeder.pause();
  require(seen.size() == 4, "feeder must recover cleanly after reset following an error");
  feeder.stop();
}

void check_hash_pieces_sensitivity() {
  std::array<std::byte, 256> buf{};
  tela::Pieces a = tela::Pieces::uniform(buf.data(), 64, 4);
  tela::Pieces b = tela::Pieces::uniform(buf.data(), 64, 4);
  require(tela::hash_pieces(a) == tela::hash_pieces(b), "identical pieces must hash identically");
  b.copies[2][0].host = buf.data();
  require(tela::hash_pieces(a) != tela::hash_pieces(b), "host pointer change must change hash_pieces");
  b = a;
  b.slot_bytes = 128;
  require(tela::hash_pieces(a) != tela::hash_pieces(b), "slot_bytes change must change hash_pieces");
}

void check_linear_3slot_wins_8gb_tier() {
  constexpr std::size_t MiB = std::size_t(1) << 20;
  constexpr std::size_t GiB = std::size_t(1) << 30;
  const std::vector<std::size_t> blocks(50, 304 * MiB);
  const std::size_t raw = 8 * GiB - tela::vram::k_ctx_overhead_bytes;
  const std::size_t budget = raw - tela::vram::safety_bytes(raw);
  const std::vector<tela::vram::Option> opts{
      {.fixed_bytes = 200 * MiB, .workspace_bytes = 1300 * MiB, .ring_bytes = 2 * 304 * MiB, .extra_ms = 0.0},
      {.fixed_bytes = 200 * MiB, .workspace_bytes = 1300 * MiB, .ring_bytes = 3 * 136 * MiB, .extra_ms = 0.0,
       .non_overlap_ms = 0.0},
      {.fixed_bytes = 200 * MiB, .workspace_bytes = 1300 * MiB, .ring_bytes = 2 * 136 * MiB, .extra_ms = 0.0,
       .non_overlap_ms = 5.5},
  };
  const tela::vram::Pick p = tela::vram::pick(budget, blocks, opts, 24.0, 9.0);
  require(p.index == 1 && p.resident_blocks == 17,
          "8 GiB streaming must prefer linear_3slot (+1 resident block over block, zero stall over linear_2slot)");
}

}

int main() {
  return check::run("ring_schedule", [] {
    check_wraparound();
    check_stream_order();
    check_feeder_reuse_and_recovery();
    check_hash_pieces_sensitivity();
    check_linear_3slot_wins_8gb_tier();
  });
}
