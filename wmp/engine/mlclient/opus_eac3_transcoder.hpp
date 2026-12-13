#pragma once

#include <atomic>
#include <cstdint>
#include <stdint.h>
#include <vector>
#include "surround_upmix.hpp"
#include "surround_upmix_stages.h"

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct AVAudioFifo;
struct SwrContext;

class OpusDolbyTranscoder {
public:
  OpusDolbyTranscoder() = default;
  ~OpusDolbyTranscoder();

  OpusDolbyTranscoder(const OpusDolbyTranscoder&) = delete;
  OpusDolbyTranscoder& operator=(const OpusDolbyTranscoder&) = delete;

  bool Initialize(const void* opusConfiguration, int outputChannels,
    bool useBackSurround, bool eac3);
  void SetUpmixEnabled(bool enabled);
#ifdef MOONLIGHT_UPMIX_TESTING
  int GetTestLastTranscodeFailureStage() const { return m_TestLastTranscodeFailureStage; }
  void GetTestLastFailureDetails(int* fifoSize, int* fifoSpace,
                                 int* bypassSamples) const {
    if (fifoSize) *fifoSize = m_TestLastFailureFifoSize;
    if (fifoSpace) *fifoSpace = m_TestLastFailureFifoSpace;
    if (bypassSamples) *bypassSamples = m_TestLastBypassStagedSamples;
  }
#endif
  bool Transcode(const uint8_t* data, int size,
    std::vector<std::vector<uint8_t>>& encodedPackets, bool collectStats);
  void Cleanup();
  double GetAverageProcessingLatencyMs() const;
  int GetOutputFrameSamples() const;
  int GetUpmixFailureCode() const;
  uint32_t GetUpmixFailureCount() const;
  void GetUpmixFailureDiagnostic(int* failureCode, int* failureStage,
                                 int* failureAvError) const;
#ifdef MOONLIGHT_UPMIX_TESTING
  static void ResetTestEnsureBypassShadowCalls() {
    s_TestEnsureBypassShadowCalls.store(0, std::memory_order_relaxed);
  }
  static uint64_t GetTestEnsureBypassShadowCalls() {
    return s_TestEnsureBypassShadowCalls.load(std::memory_order_relaxed);
  }
  inline static std::atomic<uint64_t> s_TestEnsureBypassShadowCalls{0};
  static void ResetTestBypassCopyCounters() {
    s_TestAppendBypassCalls.store(0, std::memory_order_relaxed);
    s_TestAppendBypassBytes.store(0, std::memory_order_relaxed);
  }
  static uint64_t GetTestAppendBypassCalls() {
    return s_TestAppendBypassCalls.load(std::memory_order_relaxed);
  }
  static uint64_t GetTestAppendBypassBytes() {
    return s_TestAppendBypassBytes.load(std::memory_order_relaxed);
  }
  inline static std::atomic<uint64_t> s_TestAppendBypassCalls{0};
  inline static std::atomic<uint64_t> s_TestAppendBypassBytes{0};
  void ResetTestNormalBypassHash() { m_TestNormalBypassHash = 1469598103934665603ULL; }
  uint64_t GetTestNormalBypassHash() const { return m_TestNormalBypassHash; }
  uint64_t GetTestNormalBypassBytes() const { return m_TestNormalBypassBytes; }
  uint64_t GetTestNormalBypassCalls() const { return m_TestNormalBypassCalls; }
  uint64_t GetTestDirectBypassPendingSamples() const { return m_TestDirectBypassPendingSamples; }
  void SetTestForceLegacyBypassStaging(bool enabled) {
    m_TestForceLegacyBypassStaging = enabled;
  }
#endif

private:
  bool DrainEncoder(std::vector<std::vector<uint8_t>>& encodedPackets);
  bool PublishUpmixFailure(int code, int stage, int avError);
  void MarkUpmixFailed(int code,
                       int stage = SurroundUpmixStages::TranscoderExceptionTerminal,
                       int avError = SurroundUpmixStages::NoAvError);
  bool PrepareUpmixStaging();
  bool EnsureBypassShadow();
  bool CanUpmixFrame(int currentFrames, int currentSamples, int nextSamples) const;
  bool AppendBypassFrame(const AVFrame* frame);
  bool AppendUpmixFrame(AVFrame* frame, int validSamples);
  bool AppendNormalBypassFrame(AVFrame* frame);
  int CommitStagedFrame(AVFrame* frame, int samples);
  bool ConsumeBypassStaging(int samples);
  bool CommitBypassStaging();

  SurroundUpmixFilter m_UpmixFilter;
  std::atomic<bool> m_UpmixEnabled{false};
  AVCodecContext* m_DecoderContext = nullptr;
  AVCodecContext* m_EncoderContext = nullptr;
  AVFrame* m_DecodedFrame = nullptr;
  AVFrame* m_EncodeFrame = nullptr;
  AVFrame* m_ResampledFrame = nullptr;
  AVPacket* m_EncodedPacket = nullptr;
  AVAudioFifo* m_AudioFifo = nullptr;
  SwrContext* m_Resampler = nullptr;
  SwrContext* m_BypassResampler = nullptr;
  AVFrame* m_UpmixStagingFrame = nullptr;
  AVFrame* m_BypassStagingFrame = nullptr;
#ifdef MOONLIGHT_UPMIX_TESTING
  uint64_t m_TestNormalBypassHash = 1469598103934665603ULL;
  uint64_t m_TestNormalBypassBytes = 0;
  uint64_t m_TestNormalBypassCalls = 0;
  uint64_t m_TestDirectBypassPendingSamples = 0;
#endif
#ifdef MOONLIGHT_UPMIX_TESTING
  bool m_TestForceLegacyBypassStaging = false;
#endif
  bool m_BypassShadowPrepared = false;
  bool m_BypassStagingOverflow = false;
  int m_UpmixStagedSamples = 0;
  int m_BypassStagedSamples = 0;
  int m_MaxPacketFrames = 0;
  int m_MaxPacketSamples = 0;
  std::atomic<bool> m_UpmixFailed{false};
  std::atomic<int> m_UpmixFailureCode{0};
  // Published before m_UpmixFailed with release; readers acquire that flag.
  // Keep the diagnostic as two 32-bit atomics for the ARM32 target.
  std::atomic<int> m_UpmixFailureStage{0};
  std::atomic<int> m_UpmixFailureAvError{0};
  std::atomic<uint32_t> m_UpmixFailureCount{0};
  uint64_t m_ChannelLayout = 0;
  int m_Channels = 0;
  int64_t m_NextEncoderPts = 0;
  std::atomic<uint64_t> m_ProcessingTimeNs{0};
  std::atomic<uint64_t> m_ProcessedPackets{0};
#ifdef MOONLIGHT_UPMIX_TESTING
  int m_TestLastTranscodeFailureStage = 0;
  int m_TestLastFailureFifoSize = -1;
  int m_TestLastFailureFifoSpace = -1;
  int m_TestLastBypassStagedSamples = -1;
#endif
};


#ifdef __cplusplus
extern "C" {
#endif
int opus_eac3_transcoder_init(const void* opus_configuration, int channels);
int opus_eac3_transcoder_process(const uint8_t* data, int size, int collect_stats,
    const uint8_t** packet_data, int* packet_sizes,
    int packet_capacity, int* packet_count);
int opus_eac3_transcoder_frame_samples(void);
int opus_eac3_transcoder_get_upmix_failure(int* failure_code, uint32_t* failure_count);
int opus_eac3_transcoder_get_upmix_failure_diagnostic(
    int* failure_code, int* failure_stage, int* failure_av_error);
uint32_t opus_eac3_transcoder_average_latency_us(void);
void opus_eac3_transcoder_cleanup(void);
#ifdef __cplusplus
}
#endif
