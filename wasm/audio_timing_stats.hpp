#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

class AudioTimingHistogram {
public:
  static constexpr uint64_t kBucketWidthNs = 50000;
  static constexpr size_t kBucketCount = 256;

  void Reset() {
    for (size_t i = 0; i < kBucketCount; ++i) {
      m_Buckets[i].store(0, std::memory_order_relaxed);
    }
    m_MaxNs.store(0, std::memory_order_relaxed);
  }

  void Record(uint64_t durationNs) {
    size_t bucket = static_cast<size_t>(durationNs / kBucketWidthNs);
    if (bucket >= kBucketCount) bucket = kBucketCount - 1;
    m_Buckets[bucket].fetch_add(1, std::memory_order_relaxed);

    uint64_t maximum = m_MaxNs.load(std::memory_order_relaxed);
    while (durationNs > maximum &&
           !m_MaxNs.compare_exchange_weak(
             maximum, durationNs, std::memory_order_relaxed)) {
    }
  }

  uint64_t MaxNs() const {
    return m_MaxNs.load(std::memory_order_relaxed);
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
  std::atomic<uint64_t> m_Buckets[kBucketCount]{};
  std::atomic<uint64_t> m_MaxNs{0};
};
