#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

// Statistics are deliberately bounded to 32-bit atomics for WebAssembly targets
// that do not provide native lock-free 64-bit atomic operations.
inline void SaturatingAtomicAdd(std::atomic<uint32_t>& counter, uint32_t increment) {
  uint32_t current = counter.load(std::memory_order_relaxed);
  while (current != std::numeric_limits<uint32_t>::max()) {
    const uint32_t remaining = std::numeric_limits<uint32_t>::max() - current;
    const uint32_t next = increment > remaining
      ? std::numeric_limits<uint32_t>::max()
      : current + increment;
    if (counter.compare_exchange_weak(
          current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
      return;
    }
  }
}

class AudioTimingHistogram {
public:
  static constexpr uint64_t kBucketWidthNs = 50000;
  static constexpr size_t kBucketCount = 256;

  void Reset() {
    for (size_t i = 0; i < kBucketCount; ++i) {
      m_Buckets[i].store(0, std::memory_order_relaxed);
    }
    m_MaxUs.store(0, std::memory_order_relaxed);
  }

  void Record(uint64_t durationNs) {
    size_t bucket = static_cast<size_t>(durationNs / kBucketWidthNs);
    if (bucket >= kBucketCount) bucket = kBucketCount - 1;
    SaturatingAtomicAdd(m_Buckets[bucket], 1);

    const uint64_t durationUs = durationNs / 1000;
    const uint32_t boundedDurationUs = durationUs > std::numeric_limits<uint32_t>::max()
      ? std::numeric_limits<uint32_t>::max()
      : static_cast<uint32_t>(durationUs);
    uint32_t maximum = m_MaxUs.load(std::memory_order_relaxed);
    while (boundedDurationUs > maximum &&
           !m_MaxUs.compare_exchange_weak(
             maximum, boundedDurationUs, std::memory_order_relaxed)) {
    }
  }

  uint64_t MaxNs() const {
    return static_cast<uint64_t>(m_MaxUs.load(std::memory_order_relaxed)) * 1000ull;
  }

  uint64_t Percentile99Ns() const {
    uint64_t total = 0;
    for (size_t i = 0; i < kBucketCount; ++i) {
      total += m_Buckets[i].load(std::memory_order_relaxed);
    }
    if (total == 0) return 0;

    const uint64_t target = (total * 99 + 99) / 100;
    uint64_t cumulative = 0;
    for (size_t i = 0; i < kBucketCount; ++i) {
      cumulative += m_Buckets[i].load(std::memory_order_relaxed);
      if (cumulative >= target) {
        return i == kBucketCount - 1
          ? MaxNs()
          : static_cast<uint64_t>(i + 1) * kBucketWidthNs;
      }
    }
    return MaxNs();
  }

private:
  std::atomic<uint32_t> m_Buckets[kBucketCount]{};
  // Microsecond precision is finer than the two-decimal millisecond UI display.
  std::atomic<uint32_t> m_MaxUs{0};
};
