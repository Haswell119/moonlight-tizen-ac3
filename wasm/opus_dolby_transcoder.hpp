#pragma once

#include <atomic>
#include "audio_timing_stats.hpp"
#include "surround_upmix.hpp"
#include "surround_upmix_matrix.h"
#include <cstdint>
#include <vector>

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
  bool Transcode(const uint8_t* data, int size,
    std::vector<std::vector<uint8_t>>& encodedPackets, bool measurePerformance);
  void Cleanup();
  double GetAverageProcessingLatencyMs() const;
  int GetOutputFrameSamples() const;

private:
  bool DrainEncoder(std::vector<std::vector<uint8_t>>& encodedPackets);
  bool EnsureMatrixFrame();

  SurroundUpmixFilter m_UpmixFilter;
  SurroundUpmixMatrixState m_MatrixState{};
  std::atomic<bool> m_MatrixResetRequested{false};
  AVFrame* m_MatrixFrame = nullptr;
  std::atomic<bool> m_UpmixEnabled{false};
  AVCodecContext* m_DecoderContext = nullptr;
  AVCodecContext* m_EncoderContext = nullptr;
  AVFrame* m_DecodedFrame = nullptr;
  AVFrame* m_EncodeFrame = nullptr;
  AVFrame* m_ResampledFrame = nullptr;
  AVPacket* m_EncodedPacket = nullptr;
  AVAudioFifo* m_AudioFifo = nullptr;
  SwrContext* m_Resampler = nullptr;
  uint64_t m_InputChannelLayout = 0;
  uint64_t m_ChannelLayout = 0;
  int m_InputChannels = 0;
  int m_Channels = 0;
  int64_t m_NextEncoderPts = 0;
  std::atomic<uint32_t> m_ProcessingTimeUs{0};
  std::atomic<uint32_t> m_ProcessedPackets{0};
};
