#pragma once

#include <atomic>
#include <cstdint>
#include "surround_upmix.hpp"
#include "surround_upmix_matrix.h"
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct SwrContext;

enum class DolbyOpusOutputLayout {
  Stereo,
  Surround,
  ThreeOne,
  FiveOne,
  FiveOneBack,
  SevenOne,
  Discrete,
};

class DolbySoftwareDecoder {
public:
  DolbySoftwareDecoder() = default;
  ~DolbySoftwareDecoder();

  DolbySoftwareDecoder(const DolbySoftwareDecoder&) = delete;
  DolbySoftwareDecoder& operator=(const DolbySoftwareDecoder&) = delete;

  void SetUpmixEnabled(bool enabled);
  bool Initialize(bool eac3, int outputChannels, bool useBackSurround);
  bool InitializeOpus(int sampleRate, int inputChannels, int outputChannels,
    int streams, int coupledStreams, const uint8_t* mapping,
    DolbyOpusOutputLayout outputLayout);
  bool Decode(const uint8_t* data, int size, std::vector<int16_t>& pcm, int& samplesPerChannel);
  void Cleanup();

private:
  bool ConfigureResampler(const AVFrame* frame);
  bool EnsureMatrixFrame();
  bool AppendUpmixedFrame(AVFrame* frame, int validSamples,
    std::vector<int16_t>& pcm, int& samplesPerChannel);

  SurroundUpmixFilter m_UpmixFilter;
  SurroundUpmixMatrixState m_MatrixState{};
  std::atomic<bool> m_MatrixResetRequested{false};
  AVFrame* m_MatrixFrame = nullptr;
  std::atomic<bool> m_UpmixEnabled{false};
  AVCodecContext* m_CodecContext = nullptr;
  AVFrame* m_Frame = nullptr;
  SwrContext* m_Resampler = nullptr;
  int m_OutputChannels = 0;
  int m_InputChannels = 0;
  int m_InputSampleRate = 0;
  int m_InputSampleFormat = -1;
  uint64_t m_InputChannelLayout = 0;
  bool m_ResamplerUpmixMatrixEnabled = false;
  uint64_t m_OutputChannelLayout = 0;
  uint64_t m_OpusInputChannelLayout = 0;
  bool m_IsOpus = false;
};
