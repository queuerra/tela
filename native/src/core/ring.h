#pragma once

#include "core/cuda_raii.h"
#include "core/os.h"

#include <cuda_runtime.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tela {

struct DevCopy;
class PinnedUploader;

struct PinBudget {
  std::size_t span_bytes = 0, headroom_bytes = 0, pinned_bytes = 0, pin_limit_bytes = 0;
  os::HostMemInfo mem{};
  os::HostRangeResidency residency{};
  bool is_reserved = false;
};

enum class PinPlan : std::uint8_t { ok, trim_ws, low_host_ram, pin_limit };
PinPlan check_pin_budget(const PinBudget& b) noexcept;
PinPlan reserve_pin_budget(std::atomic<std::size_t>& total_pinned, PinBudget b) noexcept;
void release_pin_budget(std::atomic<std::size_t>& total_pinned, std::size_t span_bytes) noexcept;

struct RingWindow {
  int count = 0;
  int slots = 0;
  int issued = 0;
  int released = 0;

  int slot_of(int piece) const noexcept { return piece % slots; }
  bool can_issue() const noexcept { return issued < count && issued < released + slots; }
  int next_issue() noexcept { return issued++; }
  void check_acquire_range(int piece) const {
    if (piece < released || piece >= count)
      throw std::out_of_range("Ring::acquire: no piece " + std::to_string(piece));
  }
  void check_acquired(int piece) const {
    if (piece >= issued)
      throw std::logic_error("Ring::acquire: piece " + std::to_string(piece) + " waits for piece " +
                             std::to_string(piece - slots) + " to be released");
  }
  void check_release(int piece) const {
    if (piece != released)
      throw std::logic_error("Ring::release: pieces are released in order, expected " + std::to_string(released));
  }
};

class RingFeeder {
 public:
  using UploadFn = std::function<void(int)>;
  using OnErrorFn = std::function<void()>;

  RingFeeder(int count, int slots, UploadFn upload, OnErrorFn on_error = {})
      : count_(count), slots_(slots), upload_(std::move(upload)), on_error_(std::move(on_error)) {
    thread_ = std::thread([this] { loop(); });
  }
  ~RingFeeder() noexcept { stop(); }
  RingFeeder(const RingFeeder&) = delete;
  RingFeeder& operator=(const RingFeeder&) = delete;

  void prefetch() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      active_ = true;
    }
    cv_feeder_.notify_one();
  }

  void wait_issued(int piece) {
    std::unique_lock<std::mutex> lock(mu_);
    if (!active_) {
      active_ = true;
      cv_feeder_.notify_one();
    }
    cv_main_.wait(lock, [&] { return issued_ > piece || error_ != nullptr || stop_; });
    if (error_) std::rethrow_exception(error_);
  }

  void notify_released(int released, bool rethrow_error) {
    std::exception_ptr err;
    {
      std::lock_guard<std::mutex> lock(mu_);
      released_ = released;
      if (rethrow_error) err = error_;
    }
    cv_feeder_.notify_one();
    if (err) std::rethrow_exception(err);
  }

  void reset(int count, int slots) {
    std::unique_lock<std::mutex> lock(mu_);
    active_ = false;
    cv_main_.wait(lock, [&] { return !in_upload_ || stop_; });
    count_ = count;
    slots_ = slots;
    issued_ = 0;
    released_ = 0;
    error_ = nullptr;
  }

  void pause() noexcept {
    std::unique_lock<std::mutex> lock(mu_);
    active_ = false;
    cv_main_.wait(lock, [&] { return !in_upload_ || stop_; });
  }

  void stop() noexcept {
    if (!thread_.joinable()) return;
    {
      std::lock_guard<std::mutex> lock(mu_);
      stop_ = true;
    }
    cv_feeder_.notify_all();
    thread_.join();
  }

  bool had_activity() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return had_activity_ || issued_ > 0 || active_;
  }

 private:
  void loop() noexcept {
    for (;;) {
      int piece = -1;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_feeder_.wait(lock, [&] {
          return stop_ || (active_ && issued_ < count_ && issued_ < released_ + slots_);
        });
        if (stop_) return;
        piece = issued_;
        in_upload_ = true;
        had_activity_ = true;
      }
      try {
        upload_(piece);
      } catch (...) {
        if (on_error_) {
          try {
            on_error_();
          } catch (...) {
          }
        }
        {
          std::lock_guard<std::mutex> lock(mu_);
          in_upload_ = false;
          active_ = false;
          error_ = std::current_exception();
        }
        cv_main_.notify_all();
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(mu_);
        in_upload_ = false;
        ++issued_;
      }
      cv_main_.notify_all();
    }
  }

  int count_ = 0;
  int slots_ = 0;
  UploadFn upload_;
  OnErrorFn on_error_;
  mutable std::mutex mu_;
  std::condition_variable cv_feeder_;
  std::condition_variable cv_main_;
  std::thread thread_;
  int issued_ = 0;
  int released_ = 0;
  bool active_ = false;
  bool in_upload_ = false;
  bool had_activity_ = false;
  bool stop_ = false;
  std::exception_ptr error_;
};

struct Copy {
  const std::byte* host = nullptr;
  std::size_t offset = 0, bytes = 0;
  const os::MappedFile* file = nullptr;
};

class Pinned {
 public:
  class UnpinGuard {
   public:
    explicit UnpinGuard(Pinned* buf = nullptr) noexcept : buf_(buf) {}
    ~UnpinGuard() noexcept {
      if (buf_) buf_->unpin();
    }
    UnpinGuard(const UnpinGuard&) = delete;
    UnpinGuard& operator=(const UnpinGuard&) = delete;

   private:
    Pinned* buf_ = nullptr;
  };
  explicit Pinned(std::size_t bytes, std::size_t headroom_bytes = 0);
  ~Pinned() noexcept;
  Pinned(const Pinned&) = delete;
  Pinned& operator=(const Pinned&) = delete;

  static std::unique_ptr<Pinned> unpinned(std::size_t bytes);
  static std::unique_ptr<Pinned> reserved(std::size_t bytes);
  static std::size_t total_pinned_bytes() noexcept;

  void commit(std::size_t offset_bytes, std::size_t bytes);
  void decommit(std::size_t offset_bytes, std::size_t bytes) noexcept;
  bool pin(std::size_t offset_bytes, std::size_t bytes, std::size_t headroom_bytes = 0,
           const char* perf_key = "host_pin_pageable");
  void unpin() noexcept;

  std::byte* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }
  bool is_pinned() const noexcept { return is_pinned_; }
  std::size_t pinned_bytes() const noexcept { return pinned_bytes_; }
  std::size_t pinned_offset() const noexcept {
    return pinned_base_ ? std::size_t(pinned_base_ - data_) : 0;
  }

 private:
  struct UnpinnedTag {};
  struct ReservedTag {};
  Pinned(std::size_t bytes, UnpinnedTag);
  Pinned(std::size_t bytes, ReservedTag);

  std::byte* data_ = nullptr;
  std::size_t size_ = 0;
  std::byte* pinned_base_ = nullptr;
  std::size_t pinned_bytes_ = 0;
  bool is_pinned_ = false;
  bool is_reserved_ = false;
};

inline std::unique_ptr<Pinned> try_pin(std::size_t bytes, std::size_t headroom_bytes = 0) {
  return bytes > 0 ? std::make_unique<Pinned>(bytes, headroom_bytes) : nullptr;
}

inline bool can_retain_host_pin(std::size_t extra_pin_reserve = std::size_t(256) << 20,
                                std::size_t extra_ram_reserve = std::size_t(512) << 20) noexcept {
  const os::HostMemInfo mem = os::host_mem_info();
  if (mem.total_bytes == 0) return false;
  const std::size_t pinned_now = Pinned::total_pinned_bytes();
  const std::size_t pin_ceil = os::host_pin_ceiling_bytes(mem, pinned_now);
  const std::size_t headroom = os::host_pin_headroom_bytes();
  const std::size_t ram_need =
      headroom > std::numeric_limits<std::size_t>::max() - extra_ram_reserve
          ? std::numeric_limits<std::size_t>::max()
          : headroom + extra_ram_reserve;
  return pinned_now <= pin_ceil && (pin_ceil - pinned_now) >= extra_pin_reserve &&
         mem.effective_available_bytes() >= ram_need;
}

struct Pieces {
  std::vector<std::vector<Copy>> copies;
  std::size_t slot_bytes = 0;

  static Pieces uniform(const std::byte* base, std::size_t piece_bytes, int count, int passes = 1) {
    Pieces p;
    p.slot_bytes = piece_bytes;
    if (count <= 0 || passes <= 0 || piece_bytes == 0) return p;
    p.copies.reserve(std::size_t(passes) * std::size_t(count));
    for (int pass = 0; pass < passes; ++pass)
      for (int i = 0; i < count; ++i)
        p.copies.push_back({Copy{base + std::size_t(i) * piece_bytes, 0, piece_bytes}});
    return p;
  }
};

std::uint64_t hash_pieces(const Pieces& pieces) noexcept;

class Ring {
 public:
  class Guard {
   public:
    Guard() = default;
    Guard(Ring* ring, int piece, const std::byte* p) noexcept : ptr(p), ring_(ring), piece_(piece) {}
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    Guard(Guard&& o) noexcept
        : ptr(std::exchange(o.ptr, nullptr)), ring_(std::exchange(o.ring_, nullptr)), piece_(o.piece_) {}
    Guard& operator=(Guard&& o) noexcept {
      if (this != &o) {
        if (ring_) ring_->release_nothrow(piece_);
        ptr = std::exchange(o.ptr, nullptr);
        ring_ = std::exchange(o.ring_, nullptr);
        piece_ = o.piece_;
      }
      return *this;
    }
    ~Guard() noexcept {
      if (ring_) ring_->release_nothrow(piece_);
    }

    void release() {
      if (Ring* r = std::exchange(ring_, nullptr)) {
        ptr = nullptr;
        r->release(piece_);
      }
    }

    const std::byte* ptr = nullptr;

   private:
    Ring* ring_ = nullptr;
    int piece_ = -1;
  };

  class DualGuard {
   public:
    DualGuard() = default;
    DualGuard(DualGuard&& o) noexcept
        : first(std::exchange(o.first, nullptr)), second(std::exchange(o.second, nullptr)),
          g1_(std::move(o.g1_)), g0_(std::move(o.g0_)) {}
    DualGuard& operator=(DualGuard&& o) noexcept {
      if (this != &o) {
        g0_ = std::move(o.g0_);
        g1_ = std::move(o.g1_);
        first = std::exchange(o.first, nullptr);
        second = std::exchange(o.second, nullptr);
      }
      return *this;
    }
    void release() { first = second = nullptr; g0_.release(); g1_.release(); }
    const std::byte *first = nullptr, *second = nullptr;
   private:
    friend class Ring;
    DualGuard(Guard a, Guard b) noexcept : first(a.ptr), second(b.ptr), g1_(std::move(b)), g0_(std::move(a)) {}
    Guard g1_, g0_;
  };

  class PassGuard {
   public:
    PassGuard() = default;
    explicit PassGuard(Ring* ring) noexcept : ring_(ring) {}
    PassGuard(const PassGuard&) = delete;
    PassGuard& operator=(const PassGuard&) = delete;
    PassGuard(PassGuard&& o) noexcept : ring_(std::exchange(o.ring_, nullptr)) {}
    PassGuard& operator=(PassGuard&& o) noexcept {
      if (this != &o) {
        if (ring_) ring_->abort_pass();
        ring_ = std::exchange(o.ring_, nullptr);
      }
      return *this;
    }
    ~PassGuard() noexcept {
      if (ring_) ring_->abort_pass();
    }

    void finish() {
      if (Ring* r = std::exchange(ring_, nullptr)) r->finish_pass();
    }

   private:
    Ring* ring_ = nullptr;
  };

  Ring() noexcept;
  Ring(const Pieces& pieces, int slots, std::byte* device, cudaStream_t compute, PinnedUploader* uploader = nullptr,
       std::span<const int> order = {});
  ~Ring() noexcept;
  Ring(const Ring&) = delete;
  Ring& operator=(const Ring&) = delete;
  void prepare_resources(int slots, bool use_feeder = false);
  [[nodiscard]] PassGuard begin_pass(const Pieces& pieces, int slots, std::byte* device, cudaStream_t compute,
                                     PinnedUploader* uploader = nullptr, std::span<const int> order = {});
  void finish_pass();
  void abort_pass() noexcept;
  const std::byte* slot(int piece) const { return device_ + std::size_t(window_.slot_of(piece)) * pieces_->slot_bytes; }
  void prefetch();
  const std::byte* acquire(int piece);
  [[nodiscard]] Guard lease(int piece) { return Guard(this, piece, acquire(piece)); }
  [[nodiscard]] DualGuard lease_pair(int p0, int p1) {
    Guard g0 = lease(p0);
    return DualGuard(std::move(g0), lease(p1));
  }
  void release(int piece);
  void release_nothrow(int piece) noexcept;

 private:
  const Pieces* pieces_ = nullptr;
  std::vector<int> order_;
  PinnedUploader* uploader_ = nullptr;
  RingWindow window_{};
  std::byte* device_ = nullptr;
  cudaStream_t compute_ = nullptr;
  // Each stream enqueues its wait before the other can re-record the slot fence.
  std::vector<gpu::Event> ready_;
  gpu::Event join_;
  gpu::Stream copy_;
  std::vector<DevCopy> batch_;
  std::exception_ptr issue_error_;
  int dev_ = -1;
  bool pass_active_ = false;
  std::unique_ptr<RingFeeder> feeder_;
  const gpu::Event& fence(int piece) const noexcept { return ready_[std::size_t(window_.slot_of(piece))]; }
  void ensure_resources(int slots, bool need_feeder);
  void configure_pass(const Pieces& pieces, int slots, std::byte* device, cudaStream_t compute,
                      PinnedUploader* uploader, std::span<const int> order);
  void upload_piece(int piece);
  void issue();
};

}
