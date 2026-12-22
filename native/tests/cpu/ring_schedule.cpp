#include "check.h"
#include "core/ring.h"
#include "models/h3/dit.h"

#include <array>
#include <cstdint>
#include <stdexcept>

namespace {

void check_stream_order() {
  using namespace tela::model;
  constexpr std::array<std::uint64_t, 5> masks{0, 1, 0x1c00, 0x1555555555555, ~std::uint64_t{0}};
  for (int resident = 0; resident <= block_count; ++resident) {
    for (const auto mode : {RingMode::block, RingMode::linear_2slot}) {
      const int width = mode == RingMode::block ? 1 : 4;
      for (const auto mask : masks) {
        StreamOrder order;
        const auto selected = order.select(resident, mode, mask);
        std::size_t next = 0;
        for (int p = 0; p < (block_count - resident) * width; ++p) {
          const int block = resident + p / width;
          if ((mask >> block) & 1) continue;
          check::require(next < selected.size() && selected[next] == p, "wrong weight or linear order");
          ++next;
        }
        check::require(next == selected.size(), "skipped weight still scheduled");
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

}

int main() {
  return check::run("ring_schedule", [] {
    check_wraparound();
    check_stream_order();
  });
}
