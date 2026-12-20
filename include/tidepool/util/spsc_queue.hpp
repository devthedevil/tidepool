// SPDX-License-Identifier: MIT
// Bounded lock-free single-producer / single-consumer ring buffer.
//
// The usual low-latency layout: head and tail on separate cache lines, and each side
// caches the other side's index so the shared atomic is only re-read when the cached
// value says the queue looks full (producer) or empty (consumer).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <type_traits>

namespace tidepool::util {

// 64 bytes on x86-64 and most ARM cores. (std::hardware_destructive_interference_size is
// avoided on purpose: GCC warns that its value can change between compiler versions.)
inline constexpr std::size_t kCacheLine = 64;

template <class T, std::size_t Capacity>
class SpscQueue {
    static_assert((Capacity & (Capacity - 1)) == 0, "capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "keep queue payloads trivially copyable");

public:
    bool try_push(const T& v) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t - head_cache_ == Capacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (t - head_cache_ == Capacity) return false;  // full
        }
        buf_[t & (Capacity - 1)] = v;
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    std::optional<T> try_pop() {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h == tail_cache_) return std::nullopt;  // empty
        }
        T v = buf_[h & (Capacity - 1)];
        head_.store(h + 1, std::memory_order_release);
        return v;
    }

    std::size_t size_approx() const {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

private:
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};  // consumer-owned
    alignas(kCacheLine) std::size_t tail_cache_ = 0;         // consumer's view of tail
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};  // producer-owned
    alignas(kCacheLine) std::size_t head_cache_ = 0;         // producer's view of head
    alignas(kCacheLine) std::array<T, Capacity> buf_{};
};

}  // namespace tidepool::util
