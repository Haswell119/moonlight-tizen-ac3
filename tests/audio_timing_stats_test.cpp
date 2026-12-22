#include "../wasm/audio_timing_stats.hpp"

#include <cassert>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

int main() {
  AudioTimingHistogram histogram;
  assert(histogram.MaxNs() == 0);
  assert(histogram.Percentile99Ns() == 0);

  histogram.Record(10000);
  assert(histogram.MaxNs() == 10000);
  assert(histogram.Percentile99Ns() == 50000);

  histogram.Record(60000);
  assert(histogram.MaxNs() == 60000);
  assert(histogram.Percentile99Ns() == 100000);

  histogram.Reset();
  histogram.Record(1234567);
  assert(histogram.MaxNs() == 1234000); // Maximum is intentionally quantized to 1 us.

  histogram.Reset();
  histogram.Record(13000000); // Last bucket is open-ended and reports the measured maximum.
  assert(histogram.Percentile99Ns() == 13000000);

  histogram.Reset();
  std::vector<std::thread> writers;
  for (uint32_t thread = 0; thread < 4; ++thread) {
    writers.emplace_back([&histogram, thread] {
      for (uint32_t i = 0; i < 10000; ++i) {
        histogram.Record(1000000ull + thread * 10000ull + i);
      }
    });
  }
  for (auto& writer : writers) writer.join();
  assert(histogram.MaxNs() == 103999000);

  std::atomic<uint32_t> counter{std::numeric_limits<uint32_t>::max() - 2};
  SaturatingAtomicAdd(counter, 10);
  assert(counter.load(std::memory_order_relaxed) == std::numeric_limits<uint32_t>::max());
  SaturatingAtomicAdd(counter, 1);
  assert(counter.load(std::memory_order_relaxed) == std::numeric_limits<uint32_t>::max());

  std::atomic<uint32_t> concurrentCounter{0};
  writers.clear();
  for (uint32_t thread = 0; thread < 4; ++thread) {
    writers.emplace_back([&concurrentCounter] {
      for (uint32_t i = 0; i < 10000; ++i) {
        SaturatingAtomicAdd(concurrentCounter, 1);
      }
    });
  }
  for (auto& writer : writers) writer.join();
  assert(concurrentCounter.load(std::memory_order_relaxed) == 40000);

  return 0;
}
