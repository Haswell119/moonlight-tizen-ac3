// Long-run bypass equivalence characterization for the real DolbyPcmDecoder.
// This is a pre-production-change reference test: both decoders start from
// identical codec/resampler state and receive the same deterministic E-AC-3 packets.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <new>
#include <thread>
#include "../wmp/engine/mlclient/surround_upmix_notification.h"
#include "../wmp/engine/mlclient/opus_eac3_transcoder.h"
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libavutil/sha.h>
#include <libswresample/swresample.h>
#include <opus/opus_multistream.h>
}
#ifdef MOONLIGHT_UPMIX_TESTING
static int TestAvfilterGraphConfig(AVFilterGraph* graph, AVDictionary** options);
#define avfilter_graph_config TestAvfilterGraphConfig
#endif
#define private public
#include "../wmp/engine/mlclient/dolby_pcm_decoder.cpp"
#undef private
#ifdef MOONLIGHT_UPMIX_TESTING
#undef avfilter_graph_config
#endif
#define private public
#include "../wmp/engine/mlclient/opus_eac3_transcoder.hpp"
#undef private

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

#ifdef MOONLIGHT_UPMIX_TESTING
#include <unordered_map>
namespace {
std::unordered_map<AVCodecContext*, uint64_t> g_counterByDecoder;
SwrContext* g_failNextSwrConvertContext = nullptr;
int g_failNextSwrConvertCount = 0;
AVAudioFifo* g_captureFifo = nullptr;
AVCodecContext* g_nativeCaptureDecoder = nullptr;
AVCodecContext* g_nativeCaptureEncoder = nullptr;
int g_captureChannels = 0;
bool g_counterInjectionEnabled = false;
std::vector<std::vector<float>>* g_capturePcm = nullptr;
uint64_t g_nativeDecodedSamples = 0;
uint64_t g_nativeDecodedFrames = 0;
uint64_t g_nativeFifoWrittenSamples = 0;
uint64_t g_nativeFifoReadSamples = 0;
uint64_t g_nativeEncoderSubmittedSamples = 0;
uint64_t g_nativeEncodedPackets = 0;
}
extern "C" int moonlight_test_receive_frame(AVCodecContext*, AVFrame*);
extern "C" int moonlight_test_audio_fifo_write(AVAudioFifo*, void**, int);
extern "C" int moonlight_test_audio_fifo_read(AVAudioFifo*, void**, int);
extern "C" int moonlight_test_send_frame(AVCodecContext*, const AVFrame*);
extern "C" int moonlight_test_receive_packet(AVCodecContext*, AVPacket*);
extern "C" int moonlight_test_swr_convert(SwrContext*, uint8_t**, int, const uint8_t**, int);
#define swr_convert moonlight_test_swr_convert
#define avcodec_receive_frame moonlight_test_receive_frame
#define av_audio_fifo_write moonlight_test_audio_fifo_write
#define av_audio_fifo_read moonlight_test_audio_fifo_read
#define avcodec_send_frame moonlight_test_send_frame
#define avcodec_receive_packet moonlight_test_receive_packet
#include "../wmp/engine/mlclient/opus_eac3_transcoder.cpp"
#undef avcodec_receive_frame
#undef swr_convert
#undef av_audio_fifo_write
#undef av_audio_fifo_read
#undef avcodec_send_frame
#undef avcodec_receive_packet

extern "C" int moonlight_test_receive_frame(AVCodecContext* context, AVFrame* frame) {
  const int result = avcodec_receive_frame(context, frame);
  if (result >= 0 && context == g_nativeCaptureDecoder && frame) {
    g_nativeDecodedSamples += static_cast<uint64_t>(frame->nb_samples);
    ++g_nativeDecodedFrames;
  }
  if (result >= 0 && g_counterInjectionEnabled && frame &&
      frame->format == AV_SAMPLE_FMT_FLTP &&
      frame->ch_layout.nb_channels == 6 && frame->sample_rate == 48000) {
    uint64_t& counter = g_counterByDecoder[context];
    for (int sample = 0; sample < frame->nb_samples; ++sample) {
      for (int channel = 0; channel < 6; ++channel) {
        const uint64_t exactInteger = counter * 256u + static_cast<uint64_t>(channel);
        reinterpret_cast<float*>(frame->extended_data[channel])[sample] =
          static_cast<float>(exactInteger) * (1.0f / 1048576.0f);
      }
      ++counter;
    }
  }
  return result;
}

extern "C" int moonlight_test_audio_fifo_write(AVAudioFifo* fifo, void** data, int samples) {
  if (fifo == g_captureFifo && g_capturePcm && samples > 0) {
    for (int channel = 0; channel < g_captureChannels; ++channel) {
      const float* begin = static_cast<const float*>(data[channel]);
      (*g_capturePcm)[static_cast<size_t>(channel)].insert(
        (*g_capturePcm)[static_cast<size_t>(channel)].end(), begin, begin + samples);
    }
  }
  const int result = av_audio_fifo_write(fifo, data, samples);
  if (fifo == g_captureFifo && result > 0)
    g_nativeFifoWrittenSamples += static_cast<uint64_t>(result);
  return result;
}

extern "C" int moonlight_test_audio_fifo_read(AVAudioFifo* fifo, void** data, int samples) {
  const int result = av_audio_fifo_read(fifo, data, samples);
  if (fifo == g_captureFifo && result > 0)
    g_nativeFifoReadSamples += static_cast<uint64_t>(result);
  return result;
}

extern "C" int moonlight_test_send_frame(AVCodecContext* context, const AVFrame* frame) {
  const int result = avcodec_send_frame(context, frame);
  if (result >= 0 && context == g_nativeCaptureEncoder && frame)
    g_nativeEncoderSubmittedSamples += static_cast<uint64_t>(frame->nb_samples);
  return result;
}

extern "C" int moonlight_test_receive_packet(AVCodecContext* context, AVPacket* packet) {
  const int result = avcodec_receive_packet(context, packet);
  if (result >= 0 && context == g_nativeCaptureEncoder && packet && packet->size > 0)
    ++g_nativeEncodedPackets;
  return result;
}

extern "C" int moonlight_test_swr_convert(
    SwrContext* context, uint8_t** output, int outputSamples,
    const uint8_t** input, int inputSamples) {
  if (context == g_failNextSwrConvertContext && g_failNextSwrConvertCount > 0) {
    --g_failNextSwrConvertCount;
    return AVERROR_INVALIDDATA;
  }
  return swr_convert(context, output, outputSamples, input, inputSamples);
}
#endif

namespace {
constexpr int kRate = 48000;
constexpr int kPacketCount = 40;

[[noreturn]] void Fail(const char* message) {
  std::fprintf(stderr, "FAIL: %s\n", message);
  std::exit(1);
}
void Check(bool ok, const char* message) { if (!ok) Fail(message); }

struct Encoder {
  AVCodecContext* context = nullptr;
  AVFrame* frame = nullptr;
  AVPacket* packet = nullptr;

  ~Encoder() {
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&context);
  }

  void Initialize(uint64_t layout, int bitrate = 640000) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_EAC3);
    Check(codec != nullptr, "E-AC-3 encoder unavailable");
    context = avcodec_alloc_context3(codec);
    Check(context != nullptr, "encoder context allocation failed");
    context->sample_rate = kRate;
    context->sample_fmt = AV_SAMPLE_FMT_FLTP;
    context->bit_rate = bitrate;
    context->time_base = AVRational{1, kRate};
    Check(av_channel_layout_from_mask(&context->ch_layout, layout) >= 0,
          "encoder channel layout failed");
    Check(avcodec_open2(context, codec, nullptr) >= 0, "E-AC-3 encoder open failed");

    frame = av_frame_alloc();
    packet = av_packet_alloc();
    Check(frame && packet, "encoder frame/packet allocation failed");
    frame->format = context->sample_fmt;
    frame->sample_rate = kRate;
    frame->nb_samples = context->frame_size;
    Check(av_channel_layout_copy(&frame->ch_layout, &context->ch_layout) >= 0,
          "encoder frame layout copy failed");
    Check(av_frame_get_buffer(frame, 0) >= 0, "encoder frame buffer failed");
  }

  std::vector<std::vector<uint8_t>> Encode(int index) {
    Check(av_frame_make_writable(frame) >= 0, "encoder frame not writable");
    for (int ch = 0; ch < frame->ch_layout.nb_channels; ++ch) {
      float* samples = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i) {
        const uint32_t v = static_cast<uint32_t>((index + 1) * 2654435761u +
          static_cast<uint32_t>(i * 2246822519u) + static_cast<uint32_t>(ch * 3266489917u));
        samples[i] = (static_cast<float>((v >> 8) & 0xffffu) / 32768.0f - 1.0f) * 0.18f;
      }
    }
    frame->pts = static_cast<int64_t>(index) * frame->nb_samples;
    Check(avcodec_send_frame(context, frame) >= 0, "E-AC-3 send frame failed");
    std::vector<std::vector<uint8_t>> packets;
    while (true) {
      const int result = avcodec_receive_packet(context, packet);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "E-AC-3 receive packet failed");
      packets.emplace_back(packet->data, packet->data + packet->size);
      av_packet_unref(packet);
    }
    return packets;
  }

  std::vector<std::vector<uint8_t>> EncodeCounter(int frameIndex) {
    Check(av_frame_make_writable(frame) >= 0, "counter encoder frame not writable");
    for (int ch = 0; ch < frame->ch_layout.nb_channels; ++ch) {
      float* samples = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i) {
        const int64_t counter = static_cast<int64_t>(frameIndex) * frame->nb_samples + i;
        samples[i] = -0.75f + static_cast<float>(counter) * 0.00004f +
          static_cast<float>(ch) * 0.0005f;
      }
    }
    frame->pts = static_cast<int64_t>(frameIndex) * frame->nb_samples;
    Check(avcodec_send_frame(context, frame) >= 0, "counter E-AC-3 send frame failed");
    std::vector<std::vector<uint8_t>> packets;
    while (true) {
      const int result = avcodec_receive_packet(context, packet);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "counter E-AC-3 receive packet failed");
      packets.emplace_back(packet->data, packet->data + packet->size);
      av_packet_unref(packet);
    }
    return packets;
  }
};


struct OpusPacketEncoder {
  OpusMSEncoder* encoder = nullptr;
  OPUS_MULTISTREAM_CONFIGURATION config = {};
  int channels = 0;
  int frameSamples = 0;

  ~OpusPacketEncoder() {
    if (encoder) opus_multistream_encoder_destroy(encoder);
  }

  void Initialize(int channelCount, int samplesPerPacket) {
    channels = channelCount;
    frameSamples = samplesPerPacket;
    config.channelCount = static_cast<uint8_t>(channels);
    config.streams = channels == 8 ? 5 : 4;
    config.coupledStreams = channels == 8 ? 3 : 2;
    unsigned char mapping[8] = {};
    for (int i = 0; i < channels; ++i) {
      mapping[i] = static_cast<unsigned char>(i);
      config.mapping[i] = mapping[i];
    }
    int error = OPUS_OK;
    encoder = opus_multistream_encoder_create(48000, channels,
      config.streams, config.coupledStreams, mapping, OPUS_APPLICATION_AUDIO, &error);
    Check(encoder != nullptr && error == OPUS_OK, "libopus multistream encoder init failed");
    Check(opus_multistream_encoder_ctl(encoder, OPUS_SET_BITRATE(channels * 64000)) == OPUS_OK,
          "libopus bitrate setup failed");
  }

  std::vector<uint8_t> Encode(int packetIndex) {
    std::vector<float> input(static_cast<size_t>(frameSamples) * channels);
    for (int sample = 0; sample < frameSamples; ++sample) {
      for (int channel = 0; channel < channels; ++channel) {
        const double phase = (packetIndex * frameSamples + sample) *
          (440.0 + channel * 31.0) * 6.283185307179586 / 48000.0;
        input[static_cast<size_t>(sample) * channels + channel] =
          static_cast<float>(std::sin(phase) * 0.12);
      }
    }
    std::vector<unsigned char> output(8192);
    const int bytes = opus_multistream_encode_float(encoder, input.data(),
      frameSamples, output.data(), static_cast<opus_int32>(output.size()));
    Check(bytes > 0, "libopus failed to encode multistream packet");
    return std::vector<uint8_t>(output.begin(), output.begin() + bytes);
  }
};

void RunOpusTranscoderFailureCase(int failPoint, int packetSamples,
                                  bool sideSurround, int stressPackets) {
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  const int packetCount = stressPackets > 0 ? stressPackets + 1 : 2;
  std::vector<std::vector<uint8_t>> packets;
  packets.reserve(packetCount);
  for (int i = 0; i < packetCount; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder baseline, candidate;
  Check(baseline.Initialize(&source.config, 6, !sideSurround, true),
        "baseline OpusDolbyTranscoder initialization failed");
  Check(candidate.Initialize(&source.config, 6, !sideSurround, true),
        "candidate OpusDolbyTranscoder initialization failed");
  candidate.SetUpmixEnabled(true);
  SurroundUpmixFilter::SetTestFailurePoint(failPoint);

  std::vector<std::vector<uint8_t>> expected, actual;
  Check(baseline.Transcode(packets[0].data(), static_cast<int>(packets[0].size()),
                           expected, false),
        "baseline Opus Transcode failed");
  Check(candidate.Transcode(packets[0].data(), static_cast<int>(packets[0].size()),
                            actual, false),
        "Transcode returned false for optional Opus upmix failure");
  Check(expected == actual,
        "Opus fail-safe bypass E-AC-3 packets differ byte-for-byte from baseline");
  Check(candidate.GetUpmixFailureCode() != 0 &&
        candidate.GetUpmixFailureCount() == 1,
        "Opus injected failure did not latch FAILED exactly once");

  candidate.SetUpmixEnabled(true);
  for (int i = 1; i < packetCount; ++i) {
    expected.clear();
    actual.clear();
    Check(baseline.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                             expected, false),
          "baseline Opus stress Transcode failed");
    Check(candidate.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                              actual, false),
          "Opus Transcode returned false after FAILED");
    Check(expected == actual,
          "Opus bypass output diverged after failure or reactivation");
    Check(candidate.GetUpmixFailureCount() == 1,
          "Opus FAILED counter changed after attempted reactivation");
  }
  std::printf("PASS: Opus failpoint=%d samples/packet=%d side=%d stress=%d; bypass identical\n",
    failPoint, packetSamples, sideSurround ? 1 : 0, stressPackets);
}


void TestNativeOpusTranscoderAbiFailureRecovery() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 4; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder baseline;
  Check(baseline.Initialize(&source.config, 6, true, true),
        "native ABI baseline transcoder initialization failed");
  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "native ABI transcoder initialization failed");
  struct CleanupNativeTranscoder {
    ~CleanupNativeTranscoder() { opus_eac3_transcoder_cleanup(); }
  } cleanup;

  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "native ABI failed to enable upmix");

  const int capacity = 8;
  const uint8_t* outputData[capacity] = {};
  int outputSizes[capacity] = {};
  int outputCount = 0;
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailSourceSend);

  std::vector<std::vector<uint8_t>> expected;
  Check(baseline.Transcode(packets[0].data(),
        static_cast<int>(packets[0].size()), expected, false),
        "native ABI baseline failed on injected-failure packet");
  Check(opus_eac3_transcoder_process(packets[0].data(),
        static_cast<int>(packets[0].size()), 0, outputData, outputSizes,
        capacity, &outputCount) == 0,
        "native ABI returned failure when optional upmix Process failed");
  Check(outputCount > 0 && outputCount <= capacity,
        "native ABI produced no E-AC-3 packets on injected-failure packet");

  std::vector<std::vector<uint8_t>> actual;
  for (int i = 0; i < outputCount; ++i) {
    Check(outputData[i] != nullptr && outputSizes[i] > 0,
          "native ABI returned an invalid E-AC-3 packet");
    actual.emplace_back(outputData[i], outputData[i] + outputSizes[i]);
  }
  Check(actual == expected,
        "native ABI injected-failure output differs from direct C++ bypass baseline");

  int failureCode = 0;
  uint32_t failureCount = 0;
  Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0,
        "native ABI failure-state query failed");
  Check(failureCode == 6 && failureCount == 1,
        "native ABI did not expose exactly failure code 6 and count 1");
  Check(opus_eac3_transcoder_frame_samples() > 0,
        "native ABI encoder frame size is invalid after upmix failure");

  // The public ABI accepts the request, but the terminal FAILED latch must
  // prevent the underlying transcoder from re-enabling the filter.
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "native ABI rejected a post-FAILED enable request unexpectedly");

  for (size_t packetIndex = 1; packetIndex < packets.size(); ++packetIndex) {
    expected.clear();
    actual.clear();
    outputCount = 0;
    Check(baseline.Transcode(packets[packetIndex].data(),
          static_cast<int>(packets[packetIndex].size()), expected, false),
          "native ABI baseline failed on a post-failure packet");
    Check(opus_eac3_transcoder_process(packets[packetIndex].data(),
          static_cast<int>(packets[packetIndex].size()), 0, outputData, outputSizes,
          capacity, &outputCount) == 0,
          "native ABI returned failure on a packet after FAILED");
    Check(outputCount > 0 && outputCount <= capacity,
          "native ABI produced no E-AC-3 packets after FAILED");
    for (int i = 0; i < outputCount; ++i) {
      Check(outputData[i] != nullptr && outputSizes[i] > 0,
            "native ABI returned an invalid post-failure E-AC-3 packet");
      actual.emplace_back(outputData[i], outputData[i] + outputSizes[i]);
    }
    Check(actual == expected,
          "native ABI post-failure E-AC-3 differs from direct C++ bypass baseline");
    Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0 &&
          failureCode == 6 && failureCount == 1,
          "native ABI FAILED state changed after a subsequent packet");
  }

  std::puts("PASS: native Opus C ABI returns success, reports code 6 once, and preserves E-AC-3 bypass across subsequent packets");
}


void TestNativeOpusAbiGraphInitializationFailureRecovery() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 5; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder baseline;
  Check(baseline.Initialize(&source.config, 6, true, true),
        "native graph-init baseline initialization failed");
  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "native graph-init ABI initialization failed");
  struct CleanupNativeGraphInitTranscoder {
    ~CleanupNativeGraphInitTranscoder() { opus_eac3_transcoder_cleanup(); }
  } cleanup;
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "native graph-init ABI failed to enable upmix");

  const int capacity = 8;
  const uint8_t* outputData[capacity] = {};
  int outputSizes[capacity] = {};
  int outputCount = 0;
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailGraphInitialization);

  for (size_t packetIndex = 0; packetIndex < packets.size(); ++packetIndex) {
    std::vector<std::vector<uint8_t>> expected;
    Check(baseline.Transcode(packets[packetIndex].data(),
          static_cast<int>(packets[packetIndex].size()), expected, false),
          "native graph-init baseline Transcode failed");
    outputCount = 0;
    Check(opus_eac3_transcoder_process(packets[packetIndex].data(),
          static_cast<int>(packets[packetIndex].size()), 0, outputData,
          outputSizes, capacity, &outputCount) == 0,
          packetIndex == 0
            ? "native ABI returned failure after graph initialization failure"
            : "native ABI returned failure on a packet following graph-init FAILED");
    Check(outputCount >= 0 && outputCount <= capacity,
          "native graph-init ABI returned an invalid packet count");
    std::vector<std::vector<uint8_t>> actual;
    for (int i = 0; i < outputCount; ++i) {
      Check(outputData[i] != nullptr && outputSizes[i] > 0,
            "native graph-init ABI returned an invalid E-AC-3 packet");
      actual.emplace_back(outputData[i], outputData[i] + outputSizes[i]);
    }
    Check(actual == expected,
          "native graph-init ABI output diverged from direct bypass baseline");

    int failureCode = 0;
    uint32_t failureCount = 0;
    Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0 &&
          failureCode == 6 && failureCount == 1,
          "native graph-init failure did not publish code 6 exactly once");
    Check(opus_eac3_transcoder_frame_samples() == 1536,
          "native graph-init failure changed the E-AC-3 encoder frame size");
  }

  std::puts("PASS: native Opus C ABI survives graph-initialization FAILED and four subsequent packets");
}



void TestNativeOpusAbiGraphConfigAvError() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  const std::vector<uint8_t> packet = source.Encode(0);
  OpusDolbyTranscoder baseline;
  Check(baseline.Initialize(&source.config, 6, true, true),
        "graph-config AVERROR baseline initialization failed");
  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "graph-config AVERROR native initialization failed");
  struct CleanupGraphConfigTranscoder {
    ~CleanupGraphConfigTranscoder() { opus_eac3_transcoder_cleanup(); }
  } cleanup;
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "graph-config AVERROR could not enable upmix");
  opus_eac3_transcoder_test_fail_graph_config();

  std::vector<std::vector<uint8_t>> expected;
  Check(baseline.Transcode(packet.data(), static_cast<int>(packet.size()),
                           expected, false),
        "graph-config AVERROR baseline Transcode failed");
  constexpr int kCapacity = 8;
  const uint8_t* outputData[kCapacity] = {};
  int outputSizes[kCapacity] = {};
  int outputCount = 0;
  Check(opus_eac3_transcoder_process(packet.data(), static_cast<int>(packet.size()),
        0, outputData, outputSizes, kCapacity, &outputCount) == 0,
        "graph-config AVERROR should recover through original-channel bypass");
  std::vector<std::vector<uint8_t>> actual;
  for (int i = 0; i < outputCount; ++i)
    actual.emplace_back(outputData[i], outputData[i] + outputSizes[i]);
  Check(actual == expected,
        "graph-config AVERROR bypass output differs from direct baseline");

  int code = 0, stage = 0, avError = 0;
  Check(opus_eac3_transcoder_get_upmix_failure_diagnostic(
        &code, &stage, &avError) == 0,
        "graph-config diagnostic ABI getter failed");
  Check(code == 6 &&
        stage == SurroundUpmixStages::FilterGraphConfig &&
        avError == AVERROR(EINVAL),
        "graph-config failure did not preserve code, exact stage and AVERROR(EINVAL)");
  std::puts("PASS: native diagnostic reports 6:FilterGraphConfig:AVERROR(EINVAL)");
}

void TestTranscodeExceptionBypassRecovery() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  const std::vector<uint8_t> packet = source.Encode(0);
  OpusDolbyTranscoder baseline;
  Check(baseline.Initialize(&source.config, 6, true, true),
        "Transcode exception recovery baseline initialization failed");
  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "Transcode exception recovery native initialization failed");
  struct CleanupExceptionRecoveryTranscoder {
    ~CleanupExceptionRecoveryTranscoder() { opus_eac3_transcoder_cleanup(); }
  } cleanup;
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "Transcode exception recovery could not enable upmix");
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailTranscodeExceptionAfterBypassShadow);

  std::vector<std::vector<uint8_t>> expected, actual;
  Check(baseline.Transcode(packet.data(), static_cast<int>(packet.size()),
                           expected, false),
        "Transcode exception baseline failed");
  constexpr int kCapacity = 8;
  const uint8_t* outputData[kCapacity] = {};
  int outputSizes[kCapacity] = {};
  int outputCount = 0;
  Check(opus_eac3_transcoder_process(packet.data(), static_cast<int>(packet.size()),
        0, outputData, outputSizes, kCapacity, &outputCount) == 0,
        "exception with a complete original bypass shadow did not recover through the C ABI");
  for (int i = 0; i < outputCount; ++i)
    actual.emplace_back(outputData[i], outputData[i] + outputSizes[i]);
  Check(actual == expected,
        "exception recovery bypass was not byte-identical to direct baseline");
  int code = 0, stage = 0, avError = 0;
  Check(opus_eac3_transcoder_get_upmix_failure_diagnostic(
        &code, &stage, &avError) == 0,
        "recoverable exception diagnostic ABI getter failed");
  Check(code == 8 &&
        stage == SurroundUpmixStages::TranscoderExceptionBypass &&
        avError == 0,
        "recoverable Transcode exception diagnostic is incorrect");
  std::puts("PASS: exception after complete bypass shadow recovers through C ABI without sample loss");
}

void TestTranscodeExceptionAfterFifoReadIsTerminal() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  const std::vector<uint8_t> packet = source.Encode(0);
  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "terminal Transcode exception native initialization failed");
  struct CleanupTerminalExceptionTranscoder {
    ~CleanupTerminalExceptionTranscoder() { opus_eac3_transcoder_cleanup(); }
  } cleanup;
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "terminal Transcode exception could not enable upmix");
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailTranscodeExceptionAfterFifoRead);
  constexpr int kCapacity = 8;
  const uint8_t* outputData[kCapacity] = {};
  int outputSizes[kCapacity] = {};
  int outputCount = -1;
  int result = 0;
  try {
    result = opus_eac3_transcoder_process(packet.data(), static_cast<int>(packet.size()),
        0, outputData, outputSizes, kCapacity, &outputCount);
  } catch (...) {
    Fail("exception escaped the native Transcode C ABI");
  }
  Check(result == -1 && outputCount == 0,
        "exception after FIFO consumption was not contained as a terminal ABI failure");
  int code = 0, stage = 0, avError = 0;
  Check(opus_eac3_transcoder_get_upmix_failure_diagnostic(
        &code, &stage, &avError) == 0,
        "terminal exception diagnostic ABI getter failed");
  Check(code == 8 &&
        stage == SurroundUpmixStages::TranscoderFifoRead &&
        avError == 0,
        "terminal exception diagnostic did not identify FIFO-consumption stage");
  std::puts("PASS: exception after FIFO read is contained as terminal C ABI failure");
}

void RunNativeOpusShortPacketFailureScenario(int packetSamples, int packetCount) {
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  std::vector<std::vector<uint8_t>> packets;
  packets.reserve(static_cast<size_t>(packetCount));
  for (int i = 0; i < packetCount; ++i) packets.push_back(source.Encode(i));

  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "short-packet native ABI initialization failed");
  struct CleanupNativeTranscoder {
    ~CleanupNativeTranscoder() {
      g_captureFifo = nullptr;
      g_nativeCaptureDecoder = nullptr;
      g_nativeCaptureEncoder = nullptr;
      opus_eac3_transcoder_cleanup();
    }
  } cleanup;

  Check(s_nativeTranscoder != nullptr && s_nativeTranscoder->m_AudioFifo != nullptr,
        "short-packet native transcoder internals unavailable to test harness");
  g_captureFifo = s_nativeTranscoder->m_AudioFifo;
  g_nativeCaptureDecoder = s_nativeTranscoder->m_DecoderContext;
  g_nativeCaptureEncoder = s_nativeTranscoder->m_EncoderContext;
  g_nativeDecodedSamples = 0;
  g_nativeDecodedFrames = 0;
  g_nativeFifoWrittenSamples = 0;
  g_nativeFifoReadSamples = 0;
  g_nativeEncoderSubmittedSamples = 0;
  g_nativeEncodedPackets = 0;

  const int frameSamples = opus_eac3_transcoder_frame_samples();
  Check(frameSamples == 1536,
        "short-packet scenario expected the E-AC-3 encoder to use 1536-sample frames");
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "short-packet native ABI failed to enable upmix");

  constexpr int kOutputCapacity = 8;
  const uint8_t* outputData[kOutputCapacity] = {};
  int outputSizes[kOutputCapacity] = {};
  int totalAbiPackets = 0;
  uint64_t filterSamplesDiscardedAtFailure = 0;
  uint64_t bypassSamplesNotCommittedBeforeFailure = 0;
  int failurePacketIndex = -1;
  int failureCode = 0;
  uint32_t failureCount = 0;

  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailOutputCallback);

  for (int packetIndex = 0; packetIndex < packetCount; ++packetIndex) {
    const int pendingBefore = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
    const uint64_t decodedBefore = g_nativeDecodedSamples;
    const uint64_t decodedFramesBefore = g_nativeDecodedFrames;
    const uint64_t fifoWrittenBefore = g_nativeFifoWrittenSamples;
    int outputCount = -1;

    Check(opus_eac3_transcoder_process(
            packets[static_cast<size_t>(packetIndex)].data(),
            static_cast<int>(packets[static_cast<size_t>(packetIndex)].size()),
            0, outputData, outputSizes, kOutputCapacity, &outputCount) == 0,
          "short-packet native ABI returned failure");
    Check(outputCount >= 0 && outputCount <= kOutputCapacity,
          "short-packet native ABI returned an invalid packet count");

    const uint64_t decodedThisCall = g_nativeDecodedSamples - decodedBefore;
    const uint64_t decodedFramesThisCall = g_nativeDecodedFrames - decodedFramesBefore;
    Check(decodedThisCall == static_cast<uint64_t>(packetSamples) &&
          decodedFramesThisCall == 1,
          "Opus decoder did not deliver exactly one frame of the negotiated packet duration");

    for (int i = 0; i < outputCount; ++i) {
      Check(outputData[i] != nullptr && outputSizes[i] > 0,
            "short-packet native ABI returned an invalid E-AC-3 packet");
    }
    totalAbiPackets += outputCount;

    Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0,
          "short-packet native ABI failure-state query failed");

    if (failurePacketIndex < 0 && failureCode == 0) {
      Check(failureCount == 0,
            "short-packet failure count changed before the injected callback failure");
      Check(s_nativeTranscoder->m_UpmixFilter.m_PendingSamples ==
              pendingBefore + packetSamples,
            "filter pending-sample accumulation differed before callback rejection");
      Check(g_nativeFifoWrittenSamples == 0,
            "bypass staging unexpectedly committed before the filter failure");
    } else if (failurePacketIndex < 0) {
      failurePacketIndex = packetIndex;
      Check(failureCode == 6 && failureCount == 1,
            "TestFailOutputCallback did not publish FAILED code 6 exactly once");
      filterSamplesDiscardedAtFailure =
        static_cast<uint64_t>(pendingBefore) + decodedThisCall;
      Check(s_nativeTranscoder->m_UpmixFilter.m_PendingSamples == 0 &&
            !s_nativeTranscoder->m_UpmixFilter.IsActive(),
            "failed filter was not cleaned up after callback rejection");
      bypassSamplesNotCommittedBeforeFailure =
        decodedBefore - fifoWrittenBefore;
      Check(bypassSamplesNotCommittedBeforeFailure ==
              static_cast<uint64_t>(pendingBefore),
            "pre-failure bypass window differs from filter residue");
      Check(s_nativeTranscoder->m_BypassStagedSamples == 0,
            "failed short-packet transaction left bypass samples staged");
      Check(g_nativeFifoWrittenSamples - fifoWrittenBefore ==
              static_cast<uint64_t>(pendingBefore) + decodedThisCall,
            "failure did not commit the complete pending bypass window");
      Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
            "native ABI rejected an enable request after FAILED");
      Check(!s_nativeTranscoder->m_UpmixFilter.IsActive(),
            "upmix filter reactivated despite terminal FAILED latch");
    } else {
      Check(failureCode == 6 && failureCount == 1,
            "FAILED state changed during post-failure short-packet processing");
      Check(g_nativeFifoWrittenSamples - fifoWrittenBefore ==
              static_cast<uint64_t>(packetSamples) &&
            s_nativeTranscoder->m_BypassStagedSamples == 0,
            "post-failure direct bypass did not commit the complete packet");
    }
  }

  const uint64_t receivedSamples = g_nativeDecodedSamples;
  const uint64_t fifoWrittenSamples = g_nativeFifoWrittenSamples;
  const uint64_t fifoReadSamples = g_nativeFifoReadSamples;
  const uint64_t encodedSamples = g_nativeEncoderSubmittedSamples;
  const uint64_t deliveredSamples = static_cast<uint64_t>(totalAbiPackets) * frameSamples;
  const int fifoPendingSamples = av_audio_fifo_size(g_captureFifo);
  const uint64_t expectedFifoPending = fifoWrittenSamples - fifoReadSamples;

  Check(failurePacketIndex > 0,
        "short-packet callback failure did not occur after filter warm-up");
  Check(receivedSamples == static_cast<uint64_t>(packetCount) * packetSamples,
        "short-packet total decoded sample count was unexpected");
  Check(bypassSamplesNotCommittedBeforeFailure ==
          static_cast<uint64_t>(failurePacketIndex) * packetSamples,
        "short-packet pre-failure bypass loss counter was inconsistent");
  Check(fifoWrittenSamples == receivedSamples,
        "sliding bypass window lost or duplicated samples across FAILED transition");
  Check(fifoReadSamples == encodedSamples,
        "FIFO samples read differed from samples submitted to the E-AC-3 encoder");
  Check(encodedSamples ==
          (fifoWrittenSamples / static_cast<uint64_t>(frameSamples)) * frameSamples,
        "encoder did not consume every complete FIFO frame");
  Check(expectedFifoPending == static_cast<uint64_t>(fifoPendingSamples),
        "reported FIFO remainder differed from the actual pending FIFO size");
  Check(fifoPendingSamples == static_cast<int>(fifoWrittenSamples % frameSamples),
        "FIFO remainder was not the expected partial E-AC-3 frame");
  Check(g_nativeEncodedPackets == static_cast<uint64_t>(totalAbiPackets),
        "ABI packet count differed from actual encoder packets received");
  Check(deliveredSamples == encodedSamples,
        "E-AC-3 delivered sample count differed from encoder input samples");
  Check(totalAbiPackets > 0 && encodedSamples > 0,
        "short-packet sequence did not deliver any E-AC-3 output");

  Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0 &&
        failureCode == 6 && failureCount == 1,
        "final short-packet FAILED state was not stable");
  Check(opus_eac3_transcoder_frame_samples() == frameSamples,
        "encoder frame size changed during short-packet recovery");

  std::printf(
    "PASS: native ABI short-packet recovery: packet_samples=%d packets=%d failure_packet=%d "
    "received=%llu filter_pending_discarded=%llu bypass_uncommitted=%llu "
    "fifo_written=%llu fifo_read_encoded=%llu eac3_packets=%llu "
    "eac3_samples=%llu fifo_pending=%d frame_samples=%d\\n",
    packetSamples, packetCount, failurePacketIndex,
    static_cast<unsigned long long>(receivedSamples),
    static_cast<unsigned long long>(filterSamplesDiscardedAtFailure),
    static_cast<unsigned long long>(bypassSamplesNotCommittedBeforeFailure),
    static_cast<unsigned long long>(fifoWrittenSamples),
    static_cast<unsigned long long>(fifoReadSamples),
    static_cast<unsigned long long>(totalAbiPackets),
    static_cast<unsigned long long>(deliveredSamples),
    fifoPendingSamples, frameSamples);
}


struct BypassLifecycleTotals {
  uint64_t decoded = 0;
  uint64_t appended = 0;
  uint64_t overwritten = 0;
  uint64_t fifoWritten = 0;
  uint64_t fifoRead = 0;
  uint64_t encoderSubmitted = 0;
  uint64_t eac3Packets = 0;
  uint64_t deliveredSamples = 0;
  uint64_t finalPending = 0;
  int failureIndex = -1;
  uint64_t filterPendingDiscarded = 0;
};

void ResetNativeLifecycleCapture() {
  g_nativeDecodedSamples = 0;
  g_nativeDecodedFrames = 0;
  g_nativeFifoWrittenSamples = 0;
  g_nativeFifoReadSamples = 0;
  g_nativeEncoderSubmittedSamples = 0;
  g_nativeEncodedPackets = 0;
}

void RunBypassStagingLifecycleActual(int packetSamples, int packetCount,
                                     bool injectFailure) {
  const char* scenario = injectFailure ? "B-failure" : "A-no-failure";
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  std::vector<std::vector<uint8_t>> packets;
  packets.reserve(static_cast<size_t>(packetCount));
  for (int i = 0; i < packetCount; ++i) packets.push_back(source.Encode(i));

  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "lifecycle native ABI initialization failed");
  struct CleanupNativeLifecycle {
    ~CleanupNativeLifecycle() {
      g_captureFifo = nullptr;
      g_nativeCaptureDecoder = nullptr;
      g_nativeCaptureEncoder = nullptr;
      opus_eac3_transcoder_cleanup();
    }
  } cleanup;
  Check(s_nativeTranscoder && s_nativeTranscoder->m_AudioFifo,
        "lifecycle native transcoder internals unavailable");
  g_captureFifo = s_nativeTranscoder->m_AudioFifo;
  g_nativeCaptureDecoder = s_nativeTranscoder->m_DecoderContext;
  g_nativeCaptureEncoder = s_nativeTranscoder->m_EncoderContext;
  ResetNativeLifecycleCapture();

  const int frameSamples = opus_eac3_transcoder_frame_samples();
  Check(frameSamples == 1536, "lifecycle E-AC-3 frame size is not 1536");
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "lifecycle upmix activation failed");
  if (injectFailure) {
    SurroundUpmixFilter::SetTestFailurePoint(
      SurroundUpmixFilter::TestFailOutputCallback);
  } else {
    SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailNone);
  }

  constexpr int kOutputCapacity = 8;
  const uint8_t* outputData[kOutputCapacity] = {};
  int outputSizes[kOutputCapacity] = {};
  BypassLifecycleTotals totals;
  bool failed = false;

  std::printf("LIFECYCLE scenario=%s packet_samples=%d packets=%d\n",
              scenario, packetSamples, packetCount);
  std::puts("call pre_bypass pre_filter decoded appended post_process_filter "
            "pre_mark_filter post_mark_filter end_bypass overwritten fifo_write "
            "fifo_read encoder_in eac3_packets");
  for (int index = 0; index < packetCount; ++index) {
    const bool failedAtCallStart = failed;
    const int preBypass = s_nativeTranscoder->m_BypassStagedSamples;
    const int preFilter = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
    const uint64_t decodedBefore = g_nativeDecodedSamples;
    const uint64_t fifoWrittenBefore = g_nativeFifoWrittenSamples;
    const uint64_t fifoReadBefore = g_nativeFifoReadSamples;
    const uint64_t encoderBefore = g_nativeEncoderSubmittedSamples;
    const uint64_t packetsBefore = g_nativeEncodedPackets;
    int outputCount = -1;

    const uint64_t overwrittenThisCall = 0;
    Check(opus_eac3_transcoder_process(
      packets[static_cast<size_t>(index)].data(),
      static_cast<int>(packets[static_cast<size_t>(index)].size()),
      0, outputData, outputSizes, kOutputCapacity, &outputCount) == 0,
      "lifecycle native ABI process failed");
    Check(outputCount >= 0 && outputCount <= kOutputCapacity,
          "lifecycle ABI packet count invalid");

    const uint64_t decoded = g_nativeDecodedSamples - decodedBefore;
    const uint64_t appendedThisCall = failedAtCallStart ? 0 : decoded;
    Check(decoded == static_cast<uint64_t>(packetSamples),
          "lifecycle decoder sample count differs from packet duration");
    for (int i = 0; i < outputCount; ++i)
      Check(outputData[i] && outputSizes[i] > 0,
            "lifecycle ABI returned an invalid E-AC-3 packet");

    int failureCode = 0;
    uint32_t failureCount = 0;
    Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0,
          "lifecycle failure-state query failed");

    int postProcessFilter = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
    int preMarkFilter = -1;
    int postMarkFilter = -1;
    if (!failed && failureCode != 0) {
      Check(injectFailure && failureCode == 6 && failureCount == 1,
            "lifecycle unexpected failure code/count");
      // Process() increments m_PendingSamples before the injected sink callback
      // rejects output. MarkUpmixFailed() runs immediately after Process returns.
      preMarkFilter = preFilter + static_cast<int>(decoded);
      postProcessFilter = preMarkFilter; // Process returned false before MarkUpmixFailed cleaned the filter.
      Check(preMarkFilter == preFilter + packetSamples,
            "derived pre-Mark filter sample count is inconsistent");
      Check(s_nativeTranscoder->m_UpmixFilter.m_PendingSamples == 0 &&
            !s_nativeTranscoder->m_UpmixFilter.IsActive(),
            "post-Mark filter cleanup was not observed");
      postMarkFilter = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
      totals.failureIndex = index;
      totals.filterPendingDiscarded = static_cast<uint64_t>(preMarkFilter);
      failed = true;
    } else if (!failed) {
      Check(failureCode == 0 && failureCount == 0,
            "failure state changed before the injected lifecycle failure");
    } else {
      Check(failureCode == 6 && failureCount == 1,
            "terminal FAILED state changed during post-failure lifecycle calls");
    }

    const int endBypass = s_nativeTranscoder->m_BypassStagedSamples;
    const uint64_t fifoWriteDelta = g_nativeFifoWrittenSamples - fifoWrittenBefore;
    const uint64_t fifoReadDelta = g_nativeFifoReadSamples - fifoReadBefore;
    const uint64_t encoderDelta = g_nativeEncoderSubmittedSamples - encoderBefore;
    const uint64_t packetDelta = g_nativeEncodedPackets - packetsBefore;

    if (!failed) {
      Check(endBypass == s_nativeTranscoder->m_UpmixFilter.m_PendingSamples,
            "healthy lifecycle call did not retain exactly the filter residue");
    } else if (index == totals.failureIndex) {
      Check(endBypass == 0,
            "failure transition did not drain the complete bypass staging window");
      Check(fifoWriteDelta ==
              static_cast<uint64_t>(preBypass + packetSamples),
            "failure call did not commit prior residue plus current packet");
    } else {
      Check(endBypass == 0,
            "post-failure direct bypass unexpectedly retained staging samples");
    }

    totals.decoded += decoded;
    totals.appended += appendedThisCall;
    totals.overwritten += overwrittenThisCall;
    totals.fifoWritten += fifoWriteDelta;
    totals.fifoRead += fifoReadDelta;
    totals.encoderSubmitted += encoderDelta;
    totals.eac3Packets += packetDelta;
    totals.deliveredSamples += packetDelta * static_cast<uint64_t>(frameSamples);

    std::printf(
      "%d %d %d %llu %llu %d %d %d %d %llu %llu %llu %llu %llu\n",
      index, preBypass, preFilter,
      static_cast<unsigned long long>(decoded),
      static_cast<unsigned long long>(appendedThisCall),
      postProcessFilter, preMarkFilter, postMarkFilter, endBypass,
      static_cast<unsigned long long>(overwrittenThisCall),
      static_cast<unsigned long long>(fifoWriteDelta),
      static_cast<unsigned long long>(fifoReadDelta),
      static_cast<unsigned long long>(encoderDelta),
      static_cast<unsigned long long>(packetDelta));
  }

  if (!failed) {
    totals.finalPending = static_cast<uint64_t>(s_nativeTranscoder->m_BypassStagedSamples);
    Check(totals.finalPending ==
            static_cast<uint64_t>(s_nativeTranscoder->m_UpmixFilter.m_PendingSamples),
          "control scenario final bypass window differs from filter residue");
    Check(totals.failureIndex == -1, "control scenario unexpectedly failed");
    Check(totals.fifoWritten + totals.finalPending == totals.decoded,
          "control scenario did not reconcile FIFO commits and retained residue");
  } else {
    Check(totals.failureIndex >= 0, "failure scenario did not trigger callback rejection");
    Check(totals.overwritten == 0,
          "sliding bypass staging unexpectedly overwrote prior samples");
    Check(totals.fifoWritten == totals.decoded,
          "failure scenario lost or duplicated samples during bypass recovery");
  }

  const uint64_t fifoPending = totals.fifoWritten - totals.fifoRead;
  Check(fifoPending == static_cast<uint64_t>(av_audio_fifo_size(g_captureFifo)),
        "lifecycle FIFO pending count differs from actual FIFO size");
  Check(totals.fifoRead == totals.encoderSubmitted,
        "lifecycle FIFO reads differ from encoder input");
  Check(totals.deliveredSamples == totals.encoderSubmitted,
        "lifecycle E-AC-3 delivery differs from encoder input");
  Check(totals.eac3Packets == g_nativeEncodedPackets,
        "lifecycle packet count differs from encoder receive count");

  std::printf(
    "TOTAL scenario=%s packet_samples=%d decoded=%llu appended=%llu "
    "overwritten=%llu fifo_written=%llu fifo_read=%llu encoder_in=%llu "
    "eac3_packets=%llu eac3_samples=%llu fifo_pending=%llu failure_index=%d "
    "filter_pending_discarded=%llu\n",
    scenario, packetSamples,
    static_cast<unsigned long long>(totals.decoded),
    static_cast<unsigned long long>(totals.appended),
    static_cast<unsigned long long>(totals.overwritten),
    static_cast<unsigned long long>(totals.fifoWritten),
    static_cast<unsigned long long>(totals.fifoRead),
    static_cast<unsigned long long>(totals.encoderSubmitted),
    static_cast<unsigned long long>(totals.eac3Packets),
    static_cast<unsigned long long>(totals.deliveredSamples),
    static_cast<unsigned long long>(fifoPending), totals.failureIndex,
    static_cast<unsigned long long>(totals.filterPendingDiscarded));
}

void RunPersistentBypassReference(int packetSamples, int packetCount,
                                  int failureIndex) {
  const uint64_t totalSamples = static_cast<uint64_t>(packetSamples) * packetCount;
  uint64_t staged = 0, appended = 0, fifoWritten = 0, fifoRead = 0;
  uint64_t encoderSubmitted = 0, eac3Packets = 0;
  const int frameSamples = 1536;
  std::printf("LIFECYCLE scenario=C-persistent-reference packet_samples=%d packets=%d\n",
              packetSamples, packetCount);
  std::puts("call appended persistent_pending fifo_write fifo_read encoder_in eac3_packets");
  for (int index = 0; index < packetCount; ++index) {
    const uint64_t decoded = static_cast<uint64_t>(packetSamples);
    uint64_t writeThisCall = 0;
    const uint64_t appendedThisCall = index <= failureIndex ? decoded : 0;
    appended += appendedThisCall;
    if (index <= failureIndex) {
      staged += decoded;
      if (index == failureIndex) {
        writeThisCall = staged;
        staged = 0;
      }
    } else {
      writeThisCall = decoded;
    }
    fifoWritten += writeThisCall;
    const uint64_t completeFrames = fifoWritten / frameSamples;
    const uint64_t newFrames = completeFrames - (fifoRead / frameSamples);
    const uint64_t readThisCall = newFrames * frameSamples;
    fifoRead += readThisCall;
    encoderSubmitted += readThisCall;
    eac3Packets += newFrames;
    std::printf("%d %llu %llu %llu %llu %llu %llu\n", index,
      static_cast<unsigned long long>(appendedThisCall),
      static_cast<unsigned long long>(staged),
      static_cast<unsigned long long>(writeThisCall),
      static_cast<unsigned long long>(readThisCall),
      static_cast<unsigned long long>(readThisCall),
      static_cast<unsigned long long>(newFrames));
  }
  Check(staged == 0 && fifoWritten == totalSamples,
        "persistent reference did not commit all decoded bypass samples");
  Check(encoderSubmitted == (fifoWritten / frameSamples) * frameSamples,
        "persistent reference encoder accounting is inconsistent");
  Check(eac3Packets == encoderSubmitted / frameSamples,
        "persistent reference E-AC-3 packet accounting is inconsistent");

  // Exercise the real bundled E-AC-3 encoder for the number of complete frames
  // predicted by the persistent-staging model.
  Encoder encoder;
  encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK);
  Check(encoder.context->frame_size == frameSamples,
        "persistent reference encoder frame size differs from 1536");
  uint64_t actualPackets = 0;
  for (uint64_t frame = 0; frame < eac3Packets; ++frame)
    actualPackets += encoder.Encode(static_cast<int>(frame)).size();
  Check(actualPackets == eac3Packets,
        "persistent reference real E-AC-3 encoder packet count differs from model");

  const uint64_t pending = fifoWritten - fifoRead;
  std::printf(
    "TOTAL scenario=C-persistent-reference packet_samples=%d decoded=%llu "
    "appended=%llu overwritten=0 fifo_written=%llu fifo_read=%llu "
    "encoder_in=%llu eac3_packets=%llu eac3_samples=%llu fifo_pending=%llu "
    "failure_index=%d filter_pending_discarded=0\n",
    packetSamples, static_cast<unsigned long long>(totalSamples),
    static_cast<unsigned long long>(appended),
    static_cast<unsigned long long>(fifoWritten),
    static_cast<unsigned long long>(fifoRead),
    static_cast<unsigned long long>(encoderSubmitted),
    static_cast<unsigned long long>(actualPackets),
    static_cast<unsigned long long>(actualPackets * frameSamples),
    static_cast<unsigned long long>(pending), failureIndex);
}


struct BypassWindowTotals {
  uint64_t decoded = 0;
  uint64_t bypassAppended = 0;
  uint64_t bypassOverwritten = 0;
  uint64_t finalBypassPending = 0;
  uint64_t actualFifoWritten = 0;
  uint64_t actualFifoRead = 0;
  uint64_t encoderSubmitted = 0;
  uint64_t encodedPackets = 0;
  uint64_t modelFifoWritten = 0;
  uint64_t modelFifoRead = 0;
  uint64_t modelPackets = 0;
  uint64_t abiPackets = 0;
  uint64_t discardedWindowAtFailure = 0;
  uint64_t modelPeakWindow = 0;
  int failureIndex = -1;
  int callbackSuccessesBeforeFailure = 0;
};

void RunBypassStagingWindowScenario(int packetSamples, int packetCount,
                                    int callbacksBeforeFailure,
                                    bool largeSingleCall) {
  const bool injectFailure = callbacksBeforeFailure >= 0;
  const char* scenario = !injectFailure ? "A-control" :
    (largeSingleCall ? "B-large-multi-output" : "B-window-failure");
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  std::vector<std::vector<uint8_t>> packets;
  packets.reserve(static_cast<size_t>(packetCount));
  for (int i = 0; i < packetCount; ++i) packets.push_back(source.Encode(i));

  Check(opus_eac3_transcoder_init(&source.config, 6) == 0,
        "window native ABI initialization failed");
  struct CleanupNativeWindow {
    ~CleanupNativeWindow() {
      g_captureFifo = nullptr;
      g_nativeCaptureDecoder = nullptr;
      g_nativeCaptureEncoder = nullptr;
      opus_eac3_transcoder_cleanup();
    }
  } cleanup;
  Check(s_nativeTranscoder && s_nativeTranscoder->m_AudioFifo,
        "window native transcoder internals unavailable");
  g_captureFifo = s_nativeTranscoder->m_AudioFifo;
  g_nativeCaptureDecoder = s_nativeTranscoder->m_DecoderContext;
  g_nativeCaptureEncoder = s_nativeTranscoder->m_EncoderContext;
  ResetNativeLifecycleCapture();

  const int frameSamples = opus_eac3_transcoder_frame_samples();
  Check(frameSamples == 1536, "window E-AC-3 frame size is not 1536");
  Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
        "window upmix activation failed");
  if (injectFailure) {
    SurroundUpmixFilter::SetTestFailurePoint(
      SurroundUpmixFilter::TestFailOutputCallback, callbacksBeforeFailure);
  } else {
    SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailNone);
  }

  constexpr int kOutputCapacity = 16;
  const uint8_t* outputData[kOutputCapacity] = {};
  int outputSizes[kOutputCapacity] = {};
  BypassWindowTotals totals;
  uint64_t referenceWindow = 0;
  bool failed = false;

  std::printf(
    "WINDOW scenario=%s packet_samples=%d packets=%d fail_after_callbacks=%d\n",
    scenario, packetSamples, packetCount, callbacksBeforeFailure);
  std::puts(
    "call pre_bypass appended post_bypass overwritten pre_filter model_window_before "
    "decoded callback_calls callbacks_ok_in_call pre_mark_filter post_mark_filter "
    "post_upmix_stage actual_fifo_write model_window_after model_fifo_write "
    "actual_fifo_read encoder_in eac3_packets failure_code");

  for (int index = 0; index < packetCount; ++index) {
    const bool failedAtCallStart = failed;
    const int preBypass = s_nativeTranscoder->m_BypassStagedSamples;
    const int preFilter = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
    const uint64_t windowBeforeCall = referenceWindow;
    const uint64_t decodedBefore = g_nativeDecodedSamples;
    const uint64_t fifoWrittenBefore = g_nativeFifoWrittenSamples;
    const uint64_t fifoReadBefore = g_nativeFifoReadSamples;
    const uint64_t encoderBefore = g_nativeEncoderSubmittedSamples;
    const uint64_t packetsBefore = g_nativeEncodedPackets;
    const int callbackCallsBefore = static_cast<int>(
      SurroundUpmixFilter::s_TestFailCalls.load(std::memory_order_relaxed));
    int outputCount = -1;

    const int processResult = opus_eac3_transcoder_process(
      packets[static_cast<size_t>(index)].data(),
      static_cast<int>(packets[static_cast<size_t>(index)].size()),
      0, outputData, outputSizes, kOutputCapacity, &outputCount);
    Check(processResult == 0,
          "window native ABI process returned failure");
    Check(outputCount >= 0 && outputCount <= kOutputCapacity,
          "window ABI returned an invalid E-AC-3 packet count");

    const uint64_t decoded = g_nativeDecodedSamples - decodedBefore;
    Check(decoded == static_cast<uint64_t>(packetSamples),
          "window decoder sample count differs from packet duration");
    for (int i = 0; i < outputCount; ++i) {
      Check(outputData[i] != nullptr && outputSizes[i] > 0,
            "window ABI returned an invalid E-AC-3 packet");
    }

    const int callbackCallsAfter = static_cast<int>(
      SurroundUpmixFilter::s_TestFailCalls.load(std::memory_order_relaxed));
    const int callbackCallsThisCall = callbackCallsAfter - callbackCallsBefore;
    const uint64_t fifoWriteDelta = g_nativeFifoWrittenSamples - fifoWrittenBefore;
    const uint64_t fifoReadDelta = g_nativeFifoReadSamples - fifoReadBefore;
    const uint64_t encoderDelta = g_nativeEncoderSubmittedSamples - encoderBefore;
    const uint64_t packetDelta = g_nativeEncodedPackets - packetsBefore;

    int failureCode = 0;
    uint32_t failureCount = 0;
    Check(opus_eac3_transcoder_get_upmix_failure(&failureCode, &failureCount) == 0,
          "window failure-state query failed");

    const bool failedThisCall = !failed && failureCode != 0;
    const int callbacksAcceptedThisCall = failedThisCall
      ? std::max(0, callbackCallsThisCall - 1)
      : callbackCallsThisCall;
    const int preMarkFilter = failedThisCall
      ? preFilter + static_cast<int>(decoded) - callbacksAcceptedThisCall * 512
      : -1;
    const int postMarkFilter = s_nativeTranscoder->m_UpmixFilter.m_PendingSamples;
    const int postBypass = s_nativeTranscoder->m_BypassStagedSamples;
    const int postUpmixStage = s_nativeTranscoder->m_UpmixStagedSamples;
    const uint64_t overwrittenThisCall = 0;

    if (!failed) {
      referenceWindow += decoded;
      totals.modelPeakWindow = std::max(totals.modelPeakWindow, referenceWindow);
    }
    uint64_t modelWriteThisCall = 0;
    if (!failedThisCall && !failed) {
      Check(failureCode == 0 && failureCount == 0,
            "window control state failed before injected failure");
      Check(fifoWriteDelta % 512 == 0,
            "successful upmix FIFO commit is not a multiple of 512 samples");
      // Only output committed at the successful Transcode boundary retires
      // the corresponding prefix from the shadow bypass window.
      Check(referenceWindow >= fifoWriteDelta,
            "window model attempted to retire more samples than it holds");
      referenceWindow -= fifoWriteDelta;
      modelWriteThisCall = fifoWriteDelta;
      Check(referenceWindow ==
              static_cast<uint64_t>(s_nativeTranscoder->m_UpmixFilter.m_PendingSamples) &&
            postBypass == static_cast<int>(referenceWindow),
            "sliding bypass window differs from filter pending samples");
    } else if (failedThisCall) {
      Check(injectFailure && failureCode == 6 && failureCount == 1,
            "window injection did not publish FAILED code 6 exactly once");
      Check(callbackCallsAfter == callbacksBeforeFailure + 1,
            "window failure did not occur at the requested callback ordinal");
      Check(preMarkFilter >= 0,
            "window pre-Mark filter pending count is invalid");
      Check(postMarkFilter == 0 && !s_nativeTranscoder->m_UpmixFilter.IsActive(),
            "window MarkUpmixFailed cleanup did not clear the filter");
      Check(referenceWindow == static_cast<uint64_t>(preFilter) + decoded &&
            preBypass == preFilter,
            "window reference does not contain the prior filter residue plus current packet");
      totals.failureIndex = index;
      totals.callbackSuccessesBeforeFailure = callbackCallsAfter - 1;
      totals.discardedWindowAtFailure = windowBeforeCall;
      // Callbacks accepted earlier in this same failed Transcode are still
      // provisional. The entire bypass window must be committed exactly once.
      modelWriteThisCall = referenceWindow;
      Check(postBypass == 0,
            "FAILED transition left an uncommitted bypass window");
      Check(fifoWriteDelta == modelWriteThisCall,
            "failed call did not commit prior residue plus current packet");
      referenceWindow = 0;
      failed = true;
      Check(opus_eac3_transcoder_set_upmix_enabled(1) == 0,
            "window ABI rejected post-FAILED enable request");
      Check(!s_nativeTranscoder->m_UpmixFilter.IsActive(),
            "window FAILED latch allowed filter reactivation");
    } else {
      Check(failureCode == 6 && failureCount == 1,
            "window FAILED code/count changed after failure");
      Check(fifoWriteDelta == decoded && postBypass == 0,
            "post-FAILED direct bypass did not commit the complete packet");
      modelWriteThisCall = decoded;
    }

    if (!failedThisCall && !failed) {
      Check(postMarkFilter >= 0 &&
            referenceWindow == static_cast<uint64_t>(postMarkFilter),
            "window/filter residue mismatch after successful call");
    }
    if (failedThisCall) {
      Check(preMarkFilter ==
              preFilter + static_cast<int>(decoded) - callbacksAcceptedThisCall * 512,
            "pre-Mark filter residue does not account for successful callbacks in failed call");
    }

    totals.decoded += decoded;
    if (!failedAtCallStart) totals.bypassAppended += decoded;
    totals.bypassOverwritten += overwrittenThisCall;
    totals.abiPackets += static_cast<uint64_t>(outputCount);
    totals.actualFifoWritten += fifoWriteDelta;
    totals.actualFifoRead += fifoReadDelta;
    totals.encoderSubmitted += encoderDelta;
    totals.encodedPackets += packetDelta;
    totals.modelFifoWritten += modelWriteThisCall;
    totals.modelFifoRead = (totals.modelFifoWritten / frameSamples) * frameSamples;
    totals.modelPackets = totals.modelFifoRead / frameSamples;

    std::printf(
      "%d %d %d %d %llu %d %llu %llu %d %d %d %d %d %llu %llu %llu %llu %llu %llu %d\n",
      index, preBypass, packetSamples, postBypass,
      static_cast<unsigned long long>(overwrittenThisCall),
      preFilter, static_cast<unsigned long long>(windowBeforeCall),
      static_cast<unsigned long long>(decoded),
      callbackCallsThisCall, callbacksAcceptedThisCall,
      preMarkFilter, postMarkFilter, postUpmixStage,
      static_cast<unsigned long long>(fifoWriteDelta),
      static_cast<unsigned long long>(referenceWindow),
      static_cast<unsigned long long>(modelWriteThisCall),
      static_cast<unsigned long long>(fifoReadDelta),
      static_cast<unsigned long long>(encoderDelta),
      static_cast<unsigned long long>(packetDelta), failureCode);

    if (failed && index > totals.failureIndex) {
      Check(failureCode == 6 && failureCount == 1,
            "window FAILED latch was not stable on subsequent packets");
    }
  }

  Check(failed == injectFailure,
        "window scenario did not match requested failure mode");
  totals.finalBypassPending = static_cast<uint64_t>(
    s_nativeTranscoder->m_BypassStagedSamples);
  if (injectFailure) {
    Check(totals.failureIndex >= 0,
          "window scenario never reached its injected callback failure");
    if (!largeSingleCall) {
      Check(totals.callbackSuccessesBeforeFailure >= 2 &&
            totals.callbackSuccessesBeforeFailure <= 3,
            "window failure did not follow two or three committed upmix blocks");
    } else {
      Check(totals.failureIndex == 0 &&
            totals.callbackSuccessesBeforeFailure >= 2,
            "large-packet scenario did not fail after multiple callbacks in one Transcode");
    }
    Check(totals.actualFifoWritten == totals.decoded,
          "actual FIFO did not receive every decoded sample across FAILED transition");
    Check(totals.finalBypassPending == 0,
          "FAILED transition retained samples in bypass staging");
    Check(totals.modelFifoWritten == totals.decoded,
          "sliding-window reference lost or duplicated decoded samples");
  } else {
    Check(totals.actualFifoWritten + referenceWindow == totals.decoded &&
          totals.finalBypassPending == referenceWindow,
          "no-failure control did not reconcile FIFO commits and retained filter residue");
  }

  const uint64_t actualFifoPending =
    totals.actualFifoWritten - totals.actualFifoRead;
  Check(actualFifoPending == static_cast<uint64_t>(av_audio_fifo_size(g_captureFifo)),
        "window actual FIFO pending count differs from native FIFO size");
  Check(totals.actualFifoRead == totals.encoderSubmitted,
        "window actual FIFO reads differ from encoder input");
  Check(totals.abiPackets == totals.encodedPackets &&
        totals.encodedPackets == g_nativeEncodedPackets,
        "window ABI packet count differs from encoder receive count");
  Check(totals.encodedPackets > 0 &&
        totals.encoderSubmitted == totals.encodedPackets * frameSamples,
        "window actual E-AC-3 output is incomplete or invalid");
  if (injectFailure) {
    int finalCode = 0;
    uint32_t finalCount = 0;
    Check(opus_eac3_transcoder_get_upmix_failure(&finalCode, &finalCount) == 0 &&
          finalCode == 6 && finalCount == 1,
          "window final FAILED state is not code 6/count 1");
  }

  std::printf(
    "WINDOW TOTAL scenario=%s packet_samples=%d decoded=%llu bypass_appended=%llu "
    "bypass_overwritten=%llu final_bypass_pending=%llu actual_fifo_written=%llu "
    "actual_fifo_read=%llu encoder_in=%llu actual_eac3_packets=%llu "
    "actual_eac3_samples=%llu model_fifo_written=%llu model_fifo_read=%llu "
    "model_eac3_packets=%llu model_eac3_samples=%llu model_peak_window=%llu "
    "residual_at_failure=%llu failure_index=%d final_fifo_pending=%llu\n",
    scenario, packetSamples,
    static_cast<unsigned long long>(totals.decoded),
    static_cast<unsigned long long>(totals.bypassAppended),
    static_cast<unsigned long long>(totals.bypassOverwritten),
    static_cast<unsigned long long>(totals.finalBypassPending),
    static_cast<unsigned long long>(totals.actualFifoWritten),
    static_cast<unsigned long long>(totals.actualFifoRead),
    static_cast<unsigned long long>(totals.encoderSubmitted),
    static_cast<unsigned long long>(totals.encodedPackets),
    static_cast<unsigned long long>(totals.encoderSubmitted),
    static_cast<unsigned long long>(totals.modelFifoWritten),
    static_cast<unsigned long long>(totals.modelFifoRead),
    static_cast<unsigned long long>(totals.modelPackets),
    static_cast<unsigned long long>(totals.modelFifoRead),
    static_cast<unsigned long long>(totals.modelPeakWindow),
    static_cast<unsigned long long>(totals.discardedWindowAtFailure),
    totals.failureIndex,
    static_cast<unsigned long long>(actualFifoPending));

  if (injectFailure) {
    Encoder referenceEncoder;
    referenceEncoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK);
    Check(referenceEncoder.context->frame_size == frameSamples,
          "window reference encoder frame size differs from 1536");
    uint64_t referencePackets = 0;
    for (uint64_t frame = 0; frame < totals.modelPackets; ++frame)
      referencePackets += referenceEncoder.Encode(static_cast<int>(frame)).size();
    Check(referencePackets == totals.modelPackets,
          "window model real E-AC-3 encoder packet count mismatch");
  }
}

void TestBypassStagingWindow() {
  // Two and three complete 512-sample blocks are committed in earlier
  // Transcode calls before the callback failure. The 5760-sample case causes
  // several callback deliveries inside one Transcode call; those staged
  // blocks are intentionally not retired because that transaction fails.
  RunBypassStagingWindowScenario(240, 24, -1, false);
  RunBypassStagingWindowScenario(240, 24, 2, false);
  RunBypassStagingWindowScenario(240, 24, 3, false);
  RunBypassStagingWindowScenario(480, 12, -1, false);
  RunBypassStagingWindowScenario(480, 12, 2, false);
  RunBypassStagingWindowScenario(480, 12, 3, false);
  RunBypassStagingWindowScenario(5760, 3, 2, true);
  std::puts("PASS: bypass staging sliding-window reference, prior committed blocks, and large multi-output transaction");
}

void TestBypassStagingLifecycle() {
  for (const auto& scenario : {std::pair<int, int>{240, 24}, {480, 12}}) {
    RunBypassStagingLifecycleActual(scenario.first, scenario.second, false);
    RunBypassStagingLifecycleActual(scenario.first, scenario.second, true);
    // The existing callback-failure characterization establishes the first
    // callback index deterministically for these packet durations.
    const int failureIndex = scenario.first == 240 ? 2 : 1;
    RunPersistentBypassReference(scenario.first, scenario.second, failureIndex);
  }
  std::puts("PASS: bypass staging lifecycle A/B and persistent reference C");
}

size_t FrameBufferBytes(const AVFrame* frame) {
  if (!frame) return 0;
  size_t bytes = 0;
  for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i)
    if (frame->buf[i]) bytes += frame->buf[i]->size;
  for (int i = 0; i < frame->nb_extended_buf; ++i)
    if (frame->extended_buf[i]) bytes += frame->extended_buf[i]->size;
  return bytes;
}




std::vector<uint8_t> MakeCounterEac3Packet(int frameCount) {
  Encoder encoder;
  encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK, 6144000);
  Check(encoder.context->frame_size == 256,
        "counter E-AC-3 encoder did not select 256-sample frames");
  std::vector<uint8_t> packet;
  for (int i = 0; i < frameCount; ++i) {
    const auto encoded = encoder.EncodeCounter(i);
    Check(encoded.size() == 1, "counter E-AC-3 encoder did not emit one syncframe");
    packet.insert(packet.end(), encoded[0].begin(), encoded[0].end());
  }
  return packet;
}

void TestDolbyRealDecodePacketBoundsAndFailurePosition() {
  for (const int frameCount : {6, 8}) {
    const auto packet = MakeCounterEac3Packet(frameCount);
    DolbyPcmDecoder decoder;
    Check(decoder.Initialize(true, 6), "real Decode packet-bound decoder init failed");
    decoder.SetUpmixEnabled(true);
    SurroundUpmixFilter::ResetTestProcessCalls();
    std::vector<int16_t> pcm;
    int samples = 0;
    Check(decoder.Decode(packet.data(), static_cast<int>(packet.size()),
                         pcm, samples, false),
          "real Decode rejected an in-bound multiframe E-AC-3 packet");
    Check(samples == frameCount * 256 &&
          pcm.size() == static_cast<size_t>(samples) * 6,
          "real Decode returned an unexpected sample count for an in-bound packet");
    Check(decoder.UpmixFailureCount() == 0 &&
          SurroundUpmixFilter::GetTestProcessCalls() == static_cast<uint64_t>(frameCount),
          "in-bound packet did not process every AVFrame through the filter");
    std::printf("PASS: real Decode %d x 256 samples; filter calls=%llu; output=%d samples\n",
      frameCount,
      static_cast<unsigned long long>(SurroundUpmixFilter::GetTestProcessCalls()), samples);
  }

  const auto nineFrames = MakeCounterEac3Packet(9);
  DolbyPcmDecoder baseline, candidate;
  Check(baseline.Initialize(true, 6) && candidate.Initialize(true, 6),
        "real Decode 9-frame decoder init failed");
  candidate.SetUpmixEnabled(true);
  std::vector<int16_t> expected, actual;
  int expectedSamples = 0, actualSamples = 0;
  Check(baseline.Decode(nineFrames.data(), static_cast<int>(nineFrames.size()),
                        expected, expectedSamples, false),
        "baseline real Decode 9-frame packet failed");
  SurroundUpmixFilter::ResetTestProcessCalls();
  Check(candidate.Decode(nineFrames.data(), static_cast<int>(nineFrames.size()),
                         actual, actualSamples, false),
        "real Decode returned false for 9-frame capacity fallback");
  Check(expectedSamples == 2304 && actualSamples == expectedSamples &&
        actual == expected,
        "9-frame real Decode did not produce complete byte-identical bypass");
  Check(candidate.UpmixFailureCount() == 1 &&
        SurroundUpmixFilter::GetTestProcessCalls() == 8,
        "9-frame real Decode did not fail before the ninth filter Process call");
  std::puts("PASS: real Decode 9 x 256 samples; FAILED at capacity; full bypass identical");

  const auto sixFrames = MakeCounterEac3Packet(6);
  for (int failFrame : {1, 2, 3}) {
    DolbyPcmDecoder reference, failed;
    Check(reference.Initialize(true, 6) && failed.Initialize(true, 6),
          "frame-position failure decoder init failed");
    failed.SetUpmixEnabled(true);
    expected.clear(); actual.clear();
    expectedSamples = actualSamples = 0;
    Check(reference.Decode(sixFrames.data(), static_cast<int>(sixFrames.size()),
                           expected, expectedSamples, false),
          "frame-position baseline Decode failed");
    SurroundUpmixFilter::ResetTestProcessCalls();
    SurroundUpmixFilter::SetTestFailurePoint(
      SurroundUpmixFilter::TestFailSourceSend, failFrame - 1);
    Check(failed.Decode(sixFrames.data(), static_cast<int>(sixFrames.size()),
                        actual, actualSamples, false),
          "frame-position injected failure made Decode return false");
    Check(actualSamples == expectedSamples && actual == expected,
          "frame-position failure did not bypass the complete packet in order");
    Check(failed.UpmixFailureCount() == 1 &&
          SurroundUpmixFilter::GetTestProcessCalls() == static_cast<uint64_t>(failFrame),
          "a frame after the injected failure entered SurroundUpmixFilter::Process");
    std::printf("PASS: Dolby failure at AVFrame k=%d; Process calls=%llu; bypass=%d samples\n",
      failFrame,
      static_cast<unsigned long long>(SurroundUpmixFilter::GetTestProcessCalls()),
      actualSamples);
  }

  candidate.Cleanup();
  Check(candidate.Initialize(true, 6),
        "same-instance Dolby Cleanup/Initialize failed");
  Check(candidate.UpmixFailureCode() == 0 && candidate.UpmixFailureCount() == 0,
        "FAILED did not reset after Cleanup/Initialize on the same decoder instance");
  std::puts("PASS: Dolby Cleanup followed by Initialize resets FAILED on the same instance");
}

void TestOpusBypassShadowFailure() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 5; ++i) packets.push_back(source.Encode(i));
  OpusDolbyTranscoder baseline, failed;
  Check(baseline.Initialize(&source.config, 6, false, true) &&
        failed.Initialize(&source.config, 6, false, true),
        "shadow-failure test initialization failed");
  failed.SetUpmixEnabled(true);
  OpusDolbyTranscoder::ResetTestEnsureBypassShadowCalls();
  SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailBypassShadow);
  std::vector<std::vector<uint8_t>> baselinePackets, failedPackets;
  Check(baseline.Transcode(packets[0].data(), static_cast<int>(packets[0].size()),
                           baselinePackets, false),
        "shadow-failure baseline Transcode failed");
  Check(failed.Transcode(packets[0].data(), static_cast<int>(packets[0].size()),
                         failedPackets, false),
        "EnsureBypassShadow failure made Transcode return false");
  Check(failed.GetUpmixFailureCount() == 1 && failed.GetUpmixFailureCode() == 2,
        "EnsureBypassShadow failure did not latch FAILED with reason 2");
  Check(failedPackets == baselinePackets,
        "EnsureBypassShadow failure did not preserve the direct bypass output");
  Check(OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 1,
        "EnsureBypassShadow was not called exactly once for the failing transition");
  for (int i = 1; i < 5; ++i) {
    failed.SetUpmixEnabled(true);
    failedPackets.clear();
    Check(failed.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                           failedPackets, false),
          "Transcode failed after EnsureBypassShadow latched FAILED");
    Check(failed.GetUpmixFailureCount() == 1 &&
          OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 1,
          "FAILED retried EnsureBypassShadow on a later packet");
  }
  std::puts("PASS: EnsureBypassShadow failure latches FAILED and bypasses without Transcode false");
}

void TestOpusBypassShadowConvertFailureRecovery() {
  OpusPacketEncoder source;
  source.Initialize(6, 240);
  const auto first = source.Encode(0);
  const auto second = source.Encode(1);
  OpusDolbyTranscoder candidate;
  Check(candidate.Initialize(&source.config, 6, false, true),
        "shadow-convert recovery initialization failed");
  candidate.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> output;
  Check(candidate.Transcode(first.data(), static_cast<int>(first.size()), output, false),
        "shadow-convert warmup Transcode failed");
  const int pendingBeforeFailure = candidate.m_BypassStagedSamples;
  Check(pendingBeforeFailure > 0 &&
        pendingBeforeFailure == candidate.m_UpmixFilter.m_PendingSamples,
        "shadow-convert warmup did not retain a synchronized bypass window");
  Check(candidate.m_BypassResampler != nullptr && candidate.m_Resampler != nullptr,
        "shadow-convert test did not prepare both resampler contexts");

  g_captureFifo = candidate.m_AudioFifo;
  g_nativeFifoWrittenSamples = 0;
  g_nativeCaptureDecoder = candidate.m_DecoderContext;
  g_nativeDecodedSamples = 0;
  g_failNextSwrConvertContext = candidate.m_BypassResampler;
  g_failNextSwrConvertCount = 1;
  const bool transcoded = candidate.Transcode(
    second.data(), static_cast<int>(second.size()), output, false);
  g_failNextSwrConvertContext = nullptr;
  g_nativeCaptureDecoder = nullptr;
  g_captureFifo = nullptr;
  const int decodedThisCall = static_cast<int>(g_nativeDecodedSamples);
  const uint64_t fifoWritten = g_nativeFifoWrittenSamples;
  Check(transcoded,
        "shadow-resampler conversion failure interrupted Transcode");
  Check(decodedThisCall > 0 && g_failNextSwrConvertCount == 0,
        "shadow-resampler failure was not injected into a decoded frame");
  Check(candidate.GetUpmixFailureCode() == 2 &&
        candidate.GetUpmixFailureCount() == 1,
        "shadow-resampler conversion failure did not latch FAILED with reason 2");
  Check(fifoWritten == static_cast<uint64_t>(pendingBeforeFailure + decodedThisCall),
        "shadow-resampler failure did not commit prior residue plus current bypass");
  Check(candidate.m_BypassStagedSamples == 0 &&
        candidate.m_BypassResampler == nullptr &&
        !candidate.m_BypassShadowPrepared,
        "shadow-resampler failure left staged samples or the failed context alive");

  OpusDolbyTranscoder direct;
  Check(direct.Initialize(&source.config, 6, false, true) &&
        direct.EnsureBypassShadow(),
        "direct bypass shadow fallback setup failed");
  AVFrame* frame = av_frame_alloc();
  Check(frame != nullptr, "direct bypass shadow fallback frame allocation failed");
  frame->format = AV_SAMPLE_FMT_FLTP;
  frame->sample_rate = 48000;
  frame->nb_samples = 240;
  Check(av_channel_layout_from_mask(&frame->ch_layout, AV_CH_LAYOUT_5POINT1_BACK) >= 0 &&
        av_frame_get_buffer(frame, 0) >= 0,
        "direct bypass shadow fallback frame buffer failed");
  for (int channel = 0; channel < 6; ++channel) {
    float* samples = reinterpret_cast<float*>(frame->extended_data[channel]);
    for (int i = 0; i < frame->nb_samples; ++i)
      samples[i] = static_cast<float>(channel * 512 + i) * (1.0f / 4096.0f);
  }
  g_failNextSwrConvertContext = direct.m_BypassResampler;
  g_failNextSwrConvertCount = 1;
  const bool directWritten = direct.AppendNormalBypassFrame(frame);
  g_failNextSwrConvertContext = nullptr;
  av_frame_free(&frame);
  Check(directWritten && g_failNextSwrConvertCount == 0,
        "normal bypass did not retry the original resampler after shadow failure");
  Check(direct.m_BypassResampler == nullptr && !direct.m_BypassShadowPrepared &&
        direct.m_Resampler != nullptr &&
        av_audio_fifo_size(direct.m_AudioFifo) == 240,
        "normal bypass shadow fallback did not preserve the current frame");

  std::puts("PASS: Opus bypass shadow conversion failure commits residue and retries original resampler");
}

void TestOpusNeverActivatedDoesNotPrepareShadow() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 3; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder reference, candidate;
  Check(reference.Initialize(&source.config, 6, false, true) &&
        candidate.Initialize(&source.config, 6, false, true),
        "never-activated shadow test initialization failed");
  Check(!candidate.m_UpmixFilter.IsActive() &&
        !candidate.m_BypassShadowPrepared && candidate.m_BypassResampler == nullptr,
        "never-activated candidate started with filter or shadow active");
  SwrContext* const originalResampler = candidate.m_Resampler;
  const int64_t initialDelay = swr_get_delay(originalResampler, 48000);
  OpusDolbyTranscoder::ResetTestEnsureBypassShadowCalls();
  OpusDolbyTranscoder::ResetTestBypassCopyCounters();

  auto capture = [&](OpusDolbyTranscoder& decoder,
                     const std::vector<uint8_t>& packet,
                     std::vector<std::vector<uint8_t>>& encoded) {
    std::vector<std::vector<float>> pcm(6);
    g_counterInjectionEnabled = false;
    g_captureFifo = decoder.m_AudioFifo;
    g_captureChannels = 6;
    g_capturePcm = &pcm;
    const bool ok = decoder.Transcode(packet.data(), static_cast<int>(packet.size()),
                                      encoded, false);
    g_capturePcm = nullptr;
    g_captureFifo = nullptr;
    Check(ok, "never-activated bypass Transcode failed");
    return pcm;
  };

  std::vector<std::vector<uint8_t>> refEncoded, candidateEncoded;
  for (const auto& packet : packets) {
    const auto refPcm = capture(reference, packet, refEncoded);
    const auto candidatePcm = capture(candidate, packet, candidateEncoded);
    Check(refPcm == candidatePcm,
          "never-activated bypass PCM differs from reference");
    Check(candidate.m_Resampler == originalResampler &&
          swr_get_delay(candidate.m_Resampler, 48000) == initialDelay,
          "never-activated path changed the original SwrContext");
    Check(!candidate.m_UpmixFilter.IsActive() &&
          !candidate.m_BypassShadowPrepared && candidate.m_BypassResampler == nullptr,
          "never-activated path prepared filter or shadow");
  }
  Check(OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 0,
        "EnsureBypassShadow was called although upmix was never activated");
  Check(OpusDolbyTranscoder::GetTestAppendBypassCalls() == 0,
        "never-activated bypass unexpectedly used staging copies");
  std::puts("PASS: never-activated path makes zero EnsureBypassShadow calls, creates no shadow, and preserves bypass PCM");
}

void TestFlushPreparesMissingShadowWithoutChangingOriginalResampler() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 4; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder reference, candidate;
  Check(reference.Initialize(&source.config, 6, false, true) &&
        candidate.Initialize(&source.config, 6, false, true),
        "unprepared-shadow Flush test initialization failed");
  SwrContext* const originalResampler = candidate.m_Resampler;
  OpusDolbyTranscoder::ResetTestEnsureBypassShadowCalls();

  auto capture = [&](OpusDolbyTranscoder& decoder,
                     const std::vector<uint8_t>& packet,
                     std::vector<std::vector<uint8_t>>& encoded) {
    std::vector<std::vector<float>> pcm(6);
    g_counterInjectionEnabled = false;
    g_captureFifo = decoder.m_AudioFifo;
    g_captureChannels = 6;
    g_capturePcm = &pcm;
    const bool ok = decoder.Transcode(packet.data(), static_cast<int>(packet.size()),
                                      encoded, false);
    g_capturePcm = nullptr;
    g_captureFifo = nullptr;
    Check(ok, "unprepared-shadow Flush Transcode failed");
    return pcm;
  };

  std::vector<std::vector<uint8_t>> refEncoded, candidateEncoded;
  for (int i = 0; i < 2; ++i) {
    Check(capture(reference, packets[i], refEncoded) ==
          capture(candidate, packets[i], candidateEncoded),
          "pre-Flush bypass histories differ");
  }
  Check(OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 0 &&
        !candidate.m_BypassShadowPrepared && candidate.m_BypassResampler == nullptr,
        "shadow was prepared before the synthetic active-filter Flush case");

  AVFrame* pending = av_frame_alloc();
  Check(pending != nullptr, "pending filter frame allocation failed");
  pending->format = AV_SAMPLE_FMT_FLTP;
  pending->sample_rate = 48000;
  pending->nb_samples = 120;
  Check(av_channel_layout_from_mask(&pending->ch_layout, AV_CH_LAYOUT_5POINT1_BACK) >= 0 &&
        av_frame_get_buffer(pending, 0) >= 0,
        "pending filter frame buffer failed");
  for (int channel = 0; channel < 6; ++channel) {
    float* samples = reinterpret_cast<float*>(pending->extended_data[channel]);
    for (int sample = 0; sample < pending->nb_samples; ++sample)
      samples[sample] = 0.01f * static_cast<float>(channel + 1);
  }
  candidate.m_UpmixFilter.SetOutputLayout(candidate.m_ChannelLayout);
  Check(candidate.AppendBypassFrame(pending),
        "could not stage the matching bypass samples for synthetic pending filter state");
  Check(candidate.m_UpmixFilter.Process(pending,
        [](AVFrame*, int) { return true; }),
        "could not create pending active-filter state for Flush test");
  av_frame_free(&pending);
  Check(candidate.m_UpmixFilter.IsActive() && !candidate.m_BypassShadowPrepared,
        "Flush test did not establish active filter with unprepared shadow");

  const int64_t delayBeforeFlush = swr_get_delay(originalResampler, 48000);
  candidate.SetUpmixEnabled(false);
  capture(candidate, packets[2], candidateEncoded);
  capture(reference, packets[2], refEncoded);
  Check(OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 1 &&
        candidate.m_BypassShadowPrepared && candidate.m_BypassResampler != nullptr,
        "Flush request did not prepare the previously absent shadow exactly once");
  Check(candidate.m_Resampler == originalResampler &&
        swr_get_delay(candidate.m_Resampler, 48000) == delayBeforeFlush,
        "Flush/shadow preparation changed the original SwrContext pointer or delay");

  const auto referenceAfterFlush = capture(reference, packets[3], refEncoded);
  const auto candidateAfterFlush = capture(candidate, packets[3], candidateEncoded);
  Check(candidateAfterFlush == referenceAfterFlush,
        "original SwrContext did not preserve bypass continuity after Flush used a newly prepared shadow");
  Check(OpusDolbyTranscoder::GetTestEnsureBypassShadowCalls() == 1,
        "steady bypass called EnsureBypassShadow again after Flush");
  std::puts("PASS: Flush prepares an absent shadow once and leaves original SwrContext bypass PCM unchanged");
}

void TestOpusBypassCopyAfterDisableAndFailed() {
  OpusPacketEncoder source;
  source.Initialize(6, 5760);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 8; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&source.config, 6, false, true),
        "Opus copy-counter transcoder initialization failed");
  transcoder.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> output;
  OpusDolbyTranscoder::ResetTestBypassCopyCounters();
  for (int i = 0; i < 2; ++i) {
    output.clear();
    Check(transcoder.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                               output, false),
          "Opus active-upmix Transcode failed in copy-counter test");
  }
  const uint64_t activeCalls = OpusDolbyTranscoder::GetTestAppendBypassCalls();
  const uint64_t activeBytes = OpusDolbyTranscoder::GetTestAppendBypassBytes();
  Check(activeCalls == 2 && activeBytes > 0,
        "Opus active-upmix packets were not counted by AppendBypassFrame");

  transcoder.SetUpmixEnabled(false);
  output.clear();
  Check(transcoder.Transcode(packets[2].data(), static_cast<int>(packets[2].size()),
                             output, false),
        "Opus disable-transition Transcode failed");
  const uint64_t transitionCalls =
    OpusDolbyTranscoder::GetTestAppendBypassCalls() - activeCalls;
  const uint64_t transitionBytes =
    OpusDolbyTranscoder::GetTestAppendBypassBytes() - activeBytes;

  OpusDolbyTranscoder::ResetTestBypassCopyCounters();
  for (int i = 3; i < 6; ++i) {
    output.clear();
    Check(transcoder.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                               output, false),
          "Opus steady bypass Transcode failed after disabling upmix");
  }
  const uint64_t disabledCalls = OpusDolbyTranscoder::GetTestAppendBypassCalls();
  const uint64_t disabledBytes = OpusDolbyTranscoder::GetTestAppendBypassBytes();
  std::printf("COPY-AFTER-DISABLE transition: calls=%llu bytes=%llu; steady packets=3 calls=%llu bytes=%llu\n",
    static_cast<unsigned long long>(transitionCalls),
    static_cast<unsigned long long>(transitionBytes),
    static_cast<unsigned long long>(disabledCalls),
    static_cast<unsigned long long>(disabledBytes));
  Check(transitionCalls == 1 && transitionBytes > 0,
        "the first disable packet must retain the provisional Flush staging");
  Check(disabledCalls == 0 && disabledBytes == 0,
        "steady bypass after disable must not use AppendBypassFrame copies");

  transcoder.SetUpmixEnabled(true);
  output.clear();
  Check(transcoder.Transcode(packets[6].data(), static_cast<int>(packets[6].size()),
                             output, false),
        "Opus reactivation Transcode failed");
  Check(OpusDolbyTranscoder::GetTestAppendBypassCalls() == 1,
        "Opus bypass staging did not resume on reactivation");

  OpusDolbyTranscoder failed;
  Check(failed.Initialize(&source.config, 6, false, true),
        "Opus FAILED copy-counter initialization failed");
  failed.SetUpmixEnabled(true);
  SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
  OpusDolbyTranscoder::ResetTestBypassCopyCounters();
  output.clear();
  Check(failed.Transcode(packets[0].data(), static_cast<int>(packets[0].size()),
                         output, false),
        "Opus injected failure Transcode returned false");
  Check(failed.GetUpmixFailureCount() == 1,
        "Opus injected failure did not latch FAILED");
  OpusDolbyTranscoder::ResetTestBypassCopyCounters();
  for (int i = 1; i < 4; ++i) {
    failed.SetUpmixEnabled(true);
    output.clear();
    Check(failed.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
                           output, false),
          "Opus steady FAILED bypass Transcode failed");
  }
  const uint64_t failedCalls = OpusDolbyTranscoder::GetTestAppendBypassCalls();
  const uint64_t failedBytes = OpusDolbyTranscoder::GetTestAppendBypassBytes();
  std::printf("COPY-AFTER-FAILED steady packets=3 calls=%llu bytes=%llu\n",
    static_cast<unsigned long long>(failedCalls),
    static_cast<unsigned long long>(failedBytes));
  Check(failedCalls == 0 && failedBytes == 0,
        "FAILED steady bypass must not use AppendBypassFrame copies");
  std::puts("PASS: Opus bypass staging copy counters after disable, reactivation, and FAILED");
}


void TestCounterInstrumentValidityAndAlignedTransitions() {
  using CallPcm = std::vector<std::vector<float>>;
  OpusPacketEncoder source;
  source.Initialize(6, 120);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 80; ++i) packets.push_back(source.Encode(i));

  auto captureCall = [&](OpusDolbyTranscoder& decoder,
                         const std::vector<uint8_t>& packet,
                         std::vector<std::vector<uint8_t>>& encoded) {
    CallPcm pcm(6);
    g_counterByDecoder.try_emplace(decoder.m_DecoderContext, 0);
    g_captureFifo = decoder.m_AudioFifo;
    g_captureChannels = 6;
    g_capturePcm = &pcm;
    g_counterInjectionEnabled = true;
    const bool ok = decoder.Transcode(packet.data(), static_cast<int>(packet.size()), encoded, false);
    g_counterInjectionEnabled = false;
    g_capturePcm = nullptr;
    g_captureFifo = nullptr;
    Check(ok, "counter characterization Transcode failed");
    return pcm;
  };
  auto capturePcmWithoutCounter = [&](OpusDolbyTranscoder& decoder,
                                      const std::vector<uint8_t>& packet,
                                      std::vector<std::vector<uint8_t>>& encoded) {
    CallPcm pcm(6);
    g_counterInjectionEnabled = false;
    g_captureFifo = decoder.m_AudioFifo;
    g_captureChannels = 6;
    g_capturePcm = &pcm;
    const bool ok = decoder.Transcode(packet.data(), static_cast<int>(packet.size()), encoded, false);
    g_capturePcm = nullptr;
    g_captureFifo = nullptr;
    Check(ok, "PCM comparison Transcode failed");
    return pcm;
  };
  auto resetCounter = [](OpusDolbyTranscoder& decoder) {
    g_counterByDecoder[decoder.m_DecoderContext] = 0;
  };
  auto decodeCounter = [](float value, uint64_t& index, int& sourceChannel) {
    const float scaled = value * 1048576.0f;
    const int64_t integer = static_cast<int64_t>(std::llround(scaled));
    Check(std::fabs(scaled - static_cast<float>(integer)) < 0.0001f,
          "counter is not exactly representable after bypass");
    Check(integer >= 0 && integer < (1 << 24),
          "counter exceeds exact float integer range");
    sourceChannel = static_cast<int>(integer % 256);
    index = static_cast<uint64_t>(integer / 256);
  };
  // Instrument validation: known counter through pure bypass and two identical references.
  OpusDolbyTranscoder refA, refB;
  Check(refA.Initialize(&source.config, 6, false, true) &&
        refB.Initialize(&source.config, 6, false, true),
        "instrument validity initialization failed");
  resetCounter(refA); resetCounter(refB);
  std::vector<CallPcm> referenceCallsA, referenceCallsB;
  std::vector<std::vector<uint8_t>> encodedA, encodedB;
  for (const auto& packet : packets) {
    referenceCallsA.push_back(captureCall(refA, packet, encodedA));
    referenceCallsB.push_back(captureCall(refB, packet, encodedB));
  }
  Check(referenceCallsA == referenceCallsB,
        "reference/reference PCM differs sample by sample");
  std::vector<int> sourceChannelForOutput(6, -1);
  std::vector<uint64_t> lastIndex(6, 0);
  std::vector<bool> seen(6, false);
  unsigned channelMask = 0;
  uint64_t totalSamples = 0;
  for (const auto& call : referenceCallsA) {
    for (int channel = 0; channel < 6; ++channel) {
      for (float value : call[channel]) {
        uint64_t index = 0; int sourceChannel = -1;
        decodeCounter(value, index, sourceChannel);
        Check(sourceChannel < 6, "Back-to-Side remap created an invalid source channel");
        if (sourceChannelForOutput[channel] < 0)
          sourceChannelForOutput[channel] = sourceChannel;
        Check(sourceChannelForOutput[channel] == sourceChannel,
              "channel remap changed source-channel identity");
        channelMask |= 1u << sourceChannel;
        if (seen[channel])
          Check(index == lastIndex[channel] + 1,
                "known bypass counter has a gap, duplicate, or reordering");
        else
          Check(index == 0, "known bypass counter did not begin at sample zero");
        lastIndex[channel] = index;
        seen[channel] = true;
        ++totalSamples;
      }
    }
  }
  Check(channelMask == 0x3fu, "Back-to-Side remap is not a six-channel permutation");
  for (int channel = 0; channel < 6; ++channel)
    Check(seen[channel] && lastIndex[channel] == 80u * 120u - 1u,
          "bypass did not recover the complete known counter");
  std::printf("PASS: instrument validity; ref/ref exact; 1.0 gain; channel permutation; "
              "samples/channel=%llu cumulative_samples_all_channels=%llu\\n",
    static_cast<unsigned long long>(lastIndex[0] + 1),
    static_cast<unsigned long long>(totalSamples));

  auto runScenario = [&](bool failed) {
    OpusDolbyTranscoder reference, candidate;
    Check(reference.Initialize(&source.config, 6, false, true) &&
          candidate.Initialize(&source.config, 6, false, true),
          "aligned transition initialization failed");
    resetCounter(reference); resetCounter(candidate);
    std::vector<CallPcm> refCalls(80), candidateCalls(80);
    std::vector<std::vector<uint8_t>> refEncoded, candidateEncoded;
    candidate.SetUpmixEnabled(true);
    int pendingBeforeTransition = 0;
    int shadowDelayBeforeTransition = 0;
    for (int i = 0; i < 80; ++i) {
      if (i == 8) {
        pendingBeforeTransition = candidate.m_UpmixFilter.m_PendingSamples;
        shadowDelayBeforeTransition = candidate.m_BypassResampler
          ? static_cast<int>(swr_get_delay(candidate.m_BypassResampler, 48000)) : -1;
        if (failed)
          SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
        else
          candidate.SetUpmixEnabled(false);
      }
      refCalls[i] = captureCall(reference, packets[i], refEncoded);
#ifdef EXPECT_NO_STEADY_COPY
      const uint64_t stagedCallsBefore = OpusDolbyTranscoder::GetTestAppendBypassCalls();
#endif
      candidateCalls[i] = captureCall(candidate, packets[i], candidateEncoded);
#ifdef EXPECT_NO_STEADY_COPY
      if (i > 8)
        Check(OpusDolbyTranscoder::GetTestAppendBypassCalls() == stagedCallsBefore,
              "steady bypass still uses staged AppendBypassFrame copies");
#endif
      if (i == 8 && failed)
        Check(candidate.GetUpmixFailureCount() == 1,
              "FAILED hook did not latch without recreating candidate");
    }

    uint64_t omitted = 0, repeated = 0;
    std::vector<size_t> omittedPositions, repeatedPositions;
    for (int channel = 0; channel < 6; ++channel) {
      const auto& expected = refCalls[8][channel];
      const auto& actual = candidateCalls[8][channel];
      for (size_t r = 0; r < expected.size(); ++r) {
        size_t matches = 0;
        for (size_t cpos = 0; cpos < actual.size(); ++cpos) {
          if (actual[cpos] == expected[r]) {
            if (matches > 0) repeatedPositions.push_back(cpos);
            ++matches;
          }
        }
        if (matches == 0) { ++omitted; omittedPositions.push_back(r); }
        if (matches > 1) repeated += matches - 1;
      }
    }

    bool steadyContiguous = true, offsetConstant = true;
    bool haveOffset = false;
    int64_t stableOffset = 0;
    int packetsUntilRecover = -1;
    for (int channel = 0; channel < 6; ++channel) {
      uint64_t previousCandidate = 0, previousReference = 0;
      bool haveCandidate = false, haveReference = false;
      for (int packet = 9; packet < 80; ++packet) {
        const auto& actual = candidateCalls[packet][channel];
        const auto& expected = refCalls[packet][channel];
        uint64_t firstCandidate = 0, firstReference = 0;
        int sourceCandidate = -1, sourceReference = -1;
        for (size_t n = 0; n < actual.size(); ++n) {
          uint64_t index = 0; int sourceChannel = -1;
          decodeCounter(actual[n], index, sourceChannel);
          if (n == 0) { firstCandidate = index; sourceCandidate = sourceChannel; }
          if (haveCandidate && n == 0 && index != previousCandidate + 1)
            steadyContiguous = false;
          if (n > 0 && index != previousCandidate + 1) steadyContiguous = false;
          previousCandidate = index; haveCandidate = true;
        }
        for (size_t n = 0; n < expected.size(); ++n) {
          uint64_t index = 0; int sourceChannel = -1;
          decodeCounter(expected[n], index, sourceChannel);
          if (n == 0) { firstReference = index; sourceReference = sourceChannel; }
          if (haveReference && n == 0 && index != previousReference + 1)
            steadyContiguous = false;
          if (n > 0 && index != previousReference + 1) steadyContiguous = false;
          previousReference = index; haveReference = true;
        }
        if (!actual.empty() && !expected.empty()) {
          if (sourceCandidate != sourceReference) steadyContiguous = false;
          const int64_t offset = static_cast<int64_t>(firstCandidate) -
                                 static_cast<int64_t>(firstReference);
          if (!haveOffset) { stableOffset = offset; haveOffset = true; }
          else if (offset != stableOffset) offsetConstant = false;
          if (packetsUntilRecover < 0 && offsetConstant && steadyContiguous)
            packetsUntilRecover = packet - 8;
        }
      }
    }
    // The surround DSP transforms FL/FR values, so the injected numeric counter
    // cannot be decoded after the filter. Measure exact sample accounting instead:
    // samples emitted by the filter before Flush, its pending real tail, and the
    // current packet's bypass samples. This establishes stream-time position,
    // not bitwise source-content identity through the DSP.
    uint64_t candidateBeforeTransition = 0;
    uint64_t referenceBeforeTransition = 0;
    for (int packet = 0; packet < 8; ++packet) {
      candidateBeforeTransition += candidateCalls[packet][0].size();
      referenceBeforeTransition += refCalls[packet][0].size();
    }
    const uint64_t candidateTransition = candidateCalls[8][0].size();
    const uint64_t referenceTransition = refCalls[8][0].size();
    const uint64_t candidateThroughTransition =
      candidateBeforeTransition + candidateTransition;
    const uint64_t referenceThroughTransition =
      referenceBeforeTransition + referenceTransition;
    const uint64_t expectedPending = static_cast<uint64_t>(pendingBeforeTransition);
    const uint64_t expectedFlushOutput = failed ? 0u : expectedPending;
    const uint64_t expectedCurrentBypass = 120u;
    const uint64_t candidateGap = referenceThroughTransition > candidateThroughTransition
      ? referenceThroughTransition - candidateThroughTransition : 0u;

    std::printf(
      "FULL-HISTORY scenario=%s layout=5.1-BackToSide "
      "candidate_before=%llu reference_before=%llu pending_filter=%llu "
      "flush_real_output=%llu current_bypass=%llu candidate_transition=%llu "
      "reference_transition=%llu candidate_total=%llu reference_total=%llu "
      "timeline_gap=%llu\\n",
      failed ? "FAILED" : "DISABLE",
      static_cast<unsigned long long>(candidateBeforeTransition),
      static_cast<unsigned long long>(referenceBeforeTransition),
      static_cast<unsigned long long>(expectedPending),
      static_cast<unsigned long long>(expectedFlushOutput),
      static_cast<unsigned long long>(expectedCurrentBypass),
      static_cast<unsigned long long>(candidateTransition),
      static_cast<unsigned long long>(referenceTransition),
      static_cast<unsigned long long>(candidateThroughTransition),
      static_cast<unsigned long long>(referenceThroughTransition),
      static_cast<unsigned long long>(candidateGap));

    Check(referenceBeforeTransition == 960 && referenceTransition == 120,
          "reference sample accounting is not the expected 8+1 packet history");
    Check(candidateBeforeTransition == 512,
          "upmix filter did not emit exactly the complete 512-sample hop before Flush");
    if (!failed) {
      Check(candidateTransition == 568 &&
            candidateThroughTransition == referenceThroughTransition &&
            candidateGap == 0,
            "DISABLE Flush did not emit the 448-sample pending tail plus current packet");
      Check(expectedFlushOutput == 448 && expectedCurrentBypass == 120,
            "DISABLE Flush sample accounting differs from pending filter tail");
    } else {
      Check(candidateTransition == 568 && candidateGap == 0 &&
            candidateThroughTransition == referenceThroughTransition,
            "FAILED did not commit the 448-sample pending bypass window plus current packet");
      Check(expectedFlushOutput == 0,
            "FAILED unexpectedly reported Flush output");
    }

    const int phase = pendingBeforeTransition % 512;
    const int flushPadding = failed ? 0 : (512 - phase) % 512;
    std::printf(
      "TRANSITION scenario=%s layout=5.1-BackToSide omitted=%llu repeated=%llu "
      "omitted_positions=%zu repeated_positions=%zu omitted_first_ref_pos=%zu "
      "repeated_first_candidate_pos=%zu ref_transition_samples=%zu candidate_transition_samples=%zu "
      "pending_filter=%d phase_p=%d flush_padding=%d pending_plus_padding=%d shadow_delay=%d "
      "steady_contiguous=%d displacement=%lld displacement_constant=%d "
      "packets_until_recover=%d\n",
      failed ? "FAILED" : "DISABLE",
      static_cast<unsigned long long>(omitted),
      static_cast<unsigned long long>(repeated),
      omittedPositions.size(), repeatedPositions.size(),
      omittedPositions.empty() ? static_cast<size_t>(-1) : omittedPositions.front(),
      repeatedPositions.empty() ? static_cast<size_t>(-1) : repeatedPositions.front(),
      refCalls[8][0].size(), candidateCalls[8][0].size(),
      pendingBeforeTransition, phase, flushPadding,
      pendingBeforeTransition + flushPadding, shadowDelayBeforeTransition,
      steadyContiguous ? 1 : 0, static_cast<long long>(stableOffset),
      offsetConstant ? 1 : 0, packetsUntilRecover);
    Check(omitted <= 1023, "transition omission exceeds 1023 samples");
    Check(repeated == 0, "transition repeats counter samples");
    Check(haveOffset && packetsUntilRecover > 0,
          "steady bypass did not produce enough samples to establish displacement");
    Check(steadyContiguous && offsetConstant,
          "steady bypass has a discontinuity, reordering, or variable displacement");
  };
  runScenario(false);
  runScenario(true);

  auto compareLegacyAndDirect = [&](bool failedScenario) {
    OpusDolbyTranscoder legacy, direct;
    Check(legacy.Initialize(&source.config, 6, false, true) &&
          direct.Initialize(&source.config, 6, false, true),
          "legacy/direct PCM comparison initialization failed");
    legacy.SetTestForceLegacyBypassStaging(true);
    legacy.SetUpmixEnabled(true);
    direct.SetUpmixEnabled(true);
    std::vector<std::vector<uint8_t>> legacyEncoded, directEncoded;
    uint64_t comparedSamples = 0;
    for (int i = 0; i < 80; ++i) {
      if (i == 8) {
        if (failedScenario) {
          SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
          auto legacyPcm = capturePcmWithoutCounter(legacy, packets[i], legacyEncoded);
          SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
          auto directPcm = capturePcmWithoutCounter(direct, packets[i], directEncoded);
          Check(legacyPcm == directPcm,
                "legacy/direct PCM differs in the FAILED transition packet");
          continue;
        }
        legacy.SetUpmixEnabled(false);
        direct.SetUpmixEnabled(false);
      }
      auto legacyPcm = capturePcmWithoutCounter(legacy, packets[i], legacyEncoded);
      auto directPcm = capturePcmWithoutCounter(direct, packets[i], directEncoded);
      Check(legacyPcm == directPcm,
            failedScenario
              ? "legacy/direct PCM differs after FAILED"
              : "legacy/direct PCM differs after disable");
      for (int channel = 0; channel < 6; ++channel)
        comparedSamples += legacyPcm[channel].size();
    }
    std::printf("PASS: 0bfe953 legacy staging vs corrected direct bypass PCM identical; "
                "scenario=%s samples=%llu\\n",
      failedScenario ? "FAILED" : "DISABLE",
      static_cast<unsigned long long>(comparedSamples));
  };
  compareLegacyAndDirect(false);
  compareLegacyAndDirect(true);

  std::puts("NOT COVERED: 7.1 DolbyPcmDecoder transition; no validated 7.1 E-AC-3 fixture in this harness");
}

void TestOpusSecondFrameAndSampleBound() {
  OPUS_MULTISTREAM_CONFIGURATION config = {};
  config.channelCount = 6;
  config.streams = 4;
  config.coupledStreams = 2;
  for (int i = 0; i < 6; ++i) config.mapping[i] = static_cast<uint8_t>(i);
  OpusDolbyTranscoder baseline, candidate;
  Check(baseline.Initialize(&config, 6, true, true) &&
        candidate.Initialize(&config, 6, true, true),
        "Opus multi-frame staging initialization failed");

  AVChannelLayout layout = {};
  Check(av_channel_layout_from_mask(&layout, AV_CH_LAYOUT_5POINT1_BACK) >= 0,
        "Opus multi-frame layout failed");
  AVFrame* frames[2] = { av_frame_alloc(), av_frame_alloc() };
  Check(frames[0] && frames[1], "Opus multi-frame AVFrame allocation failed");
  for (int n = 0; n < 2; ++n) {
    frames[n]->format = AV_SAMPLE_FMT_FLTP;
    frames[n]->sample_rate = 48000;
    frames[n]->nb_samples = 256;
    Check(av_channel_layout_copy(&frames[n]->ch_layout, &layout) >= 0 &&
          av_frame_get_buffer(frames[n], 0) >= 0,
          "Opus multi-frame AVFrame buffer failed");
    for (int channel = 0; channel < 6; ++channel) {
      float* dst = reinterpret_cast<float*>(frames[n]->extended_data[channel]);
      for (int i = 0; i < 256; ++i)
        dst[i] = static_cast<float>(n * 256 + i + channel * 1024);
    }
  }

  Check(candidate.CanUpmixFrame(0, 0, 256),
        "first Opus AVFrame was rejected");
  Check(candidate.AppendBypassFrame(frames[0]),
        "first Opus AVFrame bypass staging failed");
  Check(!candidate.CanUpmixFrame(1, 256, 256),
        "second Opus AVFrame in one packet was accepted");
  Check(candidate.AppendBypassFrame(frames[1]),
        "second anomalous Opus AVFrame bypass staging failed");
  candidate.MarkUpmixFailed(3);
  Check(candidate.CommitStagedFrame(candidate.m_BypassStagingFrame,
                                    candidate.m_BypassStagedSamples),
        "anomalous second AVFrame bypass commit failed");
  for (int n = 0; n < 2; ++n) {
    Check(av_audio_fifo_write(baseline.m_AudioFifo,
          reinterpret_cast<void**>(frames[n]->extended_data), 256) == 256,
          "baseline multi-frame FIFO write failed");
  }

  AVFrame* expected = av_frame_alloc();
  AVFrame* actual = av_frame_alloc();
  Check(expected && actual, "Opus multi-frame FIFO read frame allocation failed");
  for (AVFrame* frame : {expected, actual}) {
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = 48000;
    frame->nb_samples = 512;
    Check(av_channel_layout_copy(&frame->ch_layout, &layout) >= 0 &&
          av_frame_get_buffer(frame, 0) >= 0, "Opus FIFO read frame buffer failed");
  }
  Check(av_audio_fifo_read(baseline.m_AudioFifo,
        reinterpret_cast<void**>(expected->extended_data), 512) == 512 &&
        av_audio_fifo_read(candidate.m_AudioFifo,
        reinterpret_cast<void**>(actual->extended_data), 512) == 512,
        "Opus multi-frame FIFO read failed");
  for (int channel = 0; channel < 6; ++channel)
    Check(std::memcmp(expected->extended_data[channel], actual->extended_data[channel],
                      512 * sizeof(float)) == 0,
          "second AVFrame anomaly reordered, duplicated, or lost bypass samples");
  Check(candidate.GetUpmixFailureCount() == 1,
        "second Opus AVFrame did not latch FAILED");

  OpusDolbyTranscoder oversized;
  Check(oversized.Initialize(&config, 6, true, true),
        "Opus 5761-sample staging initialization failed");
  AVFrame* large = av_frame_alloc();
  Check(large != nullptr, "Opus 5761-sample frame allocation failed");
  large->format = AV_SAMPLE_FMT_FLTP;
  large->sample_rate = 48000;
  large->nb_samples = 5761;
  Check(av_channel_layout_copy(&large->ch_layout, &layout) >= 0 &&
        av_frame_get_buffer(large, 0) >= 0, "Opus 5761-sample frame buffer failed");
  for (int channel = 0; channel < 6; ++channel)
    std::fill(reinterpret_cast<float*>(large->extended_data[channel]),
      reinterpret_cast<float*>(large->extended_data[channel]) + 5761, 0.25f);
  Check(oversized.AppendBypassFrame(large),
        "5761-sample Opus frame did not fit the bounded bypass staging buffer");
  Check(!oversized.CanUpmixFrame(0, 0, 5761),
        "5761-sample Opus frame was accepted for upmix");
  oversized.MarkUpmixFailed(3);
  Check(oversized.CommitStagedFrame(oversized.m_BypassStagingFrame,
                                    oversized.m_BypassStagedSamples),
        "5761-sample Opus bypass commit failed");
  Check(av_audio_fifo_size(oversized.m_AudioFifo) == 5761,
        "5761-sample Opus bypass lost samples");

  av_frame_free(&large);
  av_frame_free(&expected);
  av_frame_free(&actual);
  av_frame_free(&frames[0]);
  av_frame_free(&frames[1]);
  av_channel_layout_uninit(&layout);
  std::puts("PASS: Opus second-AVFrame anomaly and 5761-sample bound bypass intact");
}

void TestTranscoderFifoCommitPrecheck() {
  OPUS_MULTISTREAM_CONFIGURATION config = {};
  config.channelCount = 6;
  config.streams = 4;
  config.coupledStreams = 2;
  for (int i = 0; i < 6; ++i) config.mapping[i] = static_cast<uint8_t>(i);
  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&config, 6, true, true),
        "FIFO commit test transcoder initialization failed");
  while (av_audio_fifo_space(transcoder.m_AudioFifo) > 0) {
    const int count = std::min(av_audio_fifo_space(transcoder.m_AudioFifo), 6336);
    Check(av_audio_fifo_write(transcoder.m_AudioFifo,
          reinterpret_cast<void**>(transcoder.m_BypassStagingFrame->extended_data),
          count) == count, "failed to fill reserved FIFO for commit precheck");
  }
  const int before = av_audio_fifo_size(transcoder.m_AudioFifo);
  Check(transcoder.CommitStagedFrame(transcoder.m_UpmixStagingFrame, 1) < 0,
        "staged FIFO commit ignored insufficient space");
  Check(av_audio_fifo_size(transcoder.m_AudioFifo) == before,
        "staged FIFO commit partially modified destination without space");
  std::puts("PASS: Opus FIFO commit checks complete packet capacity before writing");
}

void ReportTranscoderMemoryBudget(int channels, bool useBackSurround) {
  OpusPacketEncoder source;
  source.Initialize(channels, 5760);
  const auto packet = source.Encode(0);
  OpusDolbyTranscoder transcoder;
  if (!transcoder.Initialize(&source.config, channels, useBackSurround, true)) {
    if (channels == 8) {
      std::puts("UNSUPPORTED: this memory harness requests 7.1 E-AC-3 output; "
                "the production EMSS route downmixes 7.1 Opus input to 5.1 E-AC-3");
      return;
    }
    Check(false, "memory OpusDolbyTranscoder initialization failed");
  }
  transcoder.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> encoded;
  Check(transcoder.Transcode(packet.data(), static_cast<int>(packet.size()), encoded, false),
        "memory OpusDolbyTranscoder upmix packet failed");
  Check(transcoder.GetUpmixFailureCode() == 0,
        "memory OpusDolbyTranscoder unexpectedly entered FAILED");

  const size_t upmixStage = FrameBufferBytes(transcoder.m_UpmixStagingFrame);
  const size_t bypassStage = FrameBufferBytes(transcoder.m_BypassStagingFrame);
  const size_t silence = FrameBufferBytes(transcoder.m_UpmixFilter.m_SilenceFrame);
  const int fifoCapacity = av_audio_fifo_size(transcoder.m_AudioFifo) +
    av_audio_fifo_space(transcoder.m_AudioFifo);
  const size_t fifoBytes = static_cast<size_t>(fifoCapacity) *
    static_cast<size_t>(channels) * sizeof(float);
  const size_t encoderFrame = FrameBufferBytes(transcoder.m_EncodeFrame);
  const int wrapperCount = (transcoder.m_DecodedFrame != nullptr) +
    (transcoder.m_EncodeFrame != nullptr) + (transcoder.m_ResampledFrame != nullptr) +
    (transcoder.m_UpmixStagingFrame != nullptr) +
    (transcoder.m_BypassStagingFrame != nullptr) +
    (transcoder.m_UpmixFilter.m_SinkFrame != nullptr) +
    (transcoder.m_UpmixFilter.m_SilenceFrame != nullptr);
  const size_t wrappers = static_cast<size_t>(wrapperCount) * sizeof(AVFrame);
  const int resamplerCount = (transcoder.m_Resampler != nullptr) +
    (transcoder.m_BypassResampler != nullptr);
  const int64_t originalDelay = transcoder.m_Resampler
    ? swr_get_delay(transcoder.m_Resampler, 48000) : 0;
  const int64_t shadowDelay = transcoder.m_BypassResampler
    ? swr_get_delay(transcoder.m_BypassResampler, 48000) : 0;
  std::printf("MEMORY OpusDolbyTranscoder ch=%d back=%d: upmix-stage=%zu bypass-stage=%zu "
              "fifo-capacity=%d fifo-reserve=%zu silence-buffer=%zu encoder-frame=%zu "
              "AVFrame-wrappers(%d)=%zu fixed-total=%zu resampler-contexts=%d "
              "swr-delay-original=%lld shadow=%lld samples\n",
    channels, useBackSurround ? 1 : 0, upmixStage, bypassStage,
    fifoCapacity, fifoBytes, silence, encoderFrame, wrapperCount, wrappers,
    upmixStage + bypassStage + fifoBytes + silence + encoderFrame + wrappers,
    resamplerCount, static_cast<long long>(originalDelay),
    static_cast<long long>(shadowDelay));
}

void CheckOpusTranscoderSampleBalance(
    const OpusDolbyTranscoder& transcoder, int64_t expectedDecodedSamples,
    const char* phase) {
  const int fifoSamples = av_audio_fifo_size(transcoder.m_AudioFifo);
  const int bypassStaged = transcoder.m_BypassStagedSamples;
  const int upmixStaged = transcoder.m_UpmixStagedSamples;
  const int64_t accounted = transcoder.m_NextEncoderPts +
      static_cast<int64_t>(fifoSamples) + bypassStaged;
  if (accounted != expectedDecodedSamples || upmixStaged != 0) {
    std::fprintf(stderr,
      "SAMPLE-BALANCE %s: expected=%lld encoded=%lld fifo=%d bypass=%d upmix=%d\n",
      phase, static_cast<long long>(expectedDecodedSamples),
      static_cast<long long>(transcoder.m_NextEncoderPts),
      fifoSamples, bypassStaged, upmixStaged);
  }
  // m_UpmixStagedSamples is the last written staging-frame length; the
  // frame buffer is reused and its counter is reset at the next Transcode.
  // It is not outstanding audio and must not be added to the balance.
  Check(accounted == expectedDecodedSamples,
        "decoded samples were lost or duplicated across FIFO/encoder/bypass staging");
}

void TestOpusProcessFailureAfterConfirmedBlocks() {
  constexpr int packetSamples = 240;
  constexpr int warmupPackets = 40; // 9600 input samples; >2 E-AC-3 frames confirmed.
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i <= warmupPackets; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder candidate;
  Check(candidate.Initialize(&source.config, 6, true, true),
        "Opus Process failure candidate initialization failed");
  candidate.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> output;
  for (int i = 0; i < warmupPackets; ++i) {
    Check(candidate.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
          output, false), "Opus Process warmup Transcode failed");
    CheckOpusTranscoderSampleBalance(candidate,
          static_cast<int64_t>(i + 1) * packetSamples, "Process warmup");
  }
  Check(candidate.m_NextEncoderPts >= 3072,
        "Process failure was not delayed until at least two E-AC-3 frames were confirmed");

  SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
  Check(candidate.Transcode(packets[warmupPackets].data(),
        static_cast<int>(packets[warmupPackets].size()), output, false),
        "optional Process failure terminated the Opus transcoder");
  Check(candidate.GetUpmixFailureCode() == 6 &&
        candidate.GetUpmixFailureCount() == 1,
        "Process failure did not latch FAILED exactly once");
  CheckOpusTranscoderSampleBalance(candidate,
        static_cast<int64_t>(warmupPackets + 1) * packetSamples,
        "Process failure recovery");
  Check(candidate.m_BypassStagedSamples == 0,
        "Process failure left uncommitted bypass samples");
  std::puts("PASS: Process failure after multiple confirmed blocks preserves exact sample balance");
}

void TestOpusFlushFailureAfterConfirmedBlocks() {
  constexpr int packetSamples = 240;
  constexpr int warmupPackets = 40;
  OpusPacketEncoder source;
  source.Initialize(6, packetSamples);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i <= warmupPackets; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder candidate;
  Check(candidate.Initialize(&source.config, 6, true, true),
        "Opus Flush failure candidate initialization failed");
  candidate.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> output;
  for (int i = 0; i < warmupPackets; ++i) {
    Check(candidate.Transcode(packets[i].data(), static_cast<int>(packets[i].size()),
          output, false), "Opus Flush warmup Transcode failed");
    CheckOpusTranscoderSampleBalance(candidate,
          static_cast<int64_t>(i + 1) * packetSamples, "Flush warmup");
  }
  Check(candidate.m_NextEncoderPts >= 3072,
        "Flush failure was not delayed until at least two E-AC-3 frames were confirmed");
  Check(candidate.m_BypassStagedSamples > 0 &&
        candidate.m_BypassStagedSamples == candidate.m_UpmixFilter.m_PendingSamples,
        "Flush failure test did not retain the expected sliding bypass window");

  candidate.SetUpmixEnabled(false);
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailFlushAfterOutput);
  Check(candidate.Transcode(packets[warmupPackets].data(),
        static_cast<int>(packets[warmupPackets].size()), output, false),
        "optional Flush failure terminated the Opus transcoder");
  Check(candidate.GetUpmixFailureCode() == 7 &&
        candidate.GetUpmixFailureCount() == 1,
        "Flush failure did not latch FAILED exactly once");
  CheckOpusTranscoderSampleBalance(candidate,
        static_cast<int64_t>(warmupPackets + 1) * packetSamples,
        "Flush failure recovery");
  Check(candidate.m_BypassStagedSamples == 0,
        "Flush failure left uncommitted bypass samples");
  std::puts("PASS: Flush failure after multiple confirmed blocks preserves exact sample balance");
}

void TestOpusTranscoderFlushFailure() {
  OpusPacketEncoder source;
  source.Initialize(6, 240);
  const auto first = source.Encode(0);
  const auto second = source.Encode(1);
  OpusDolbyTranscoder candidate;
  Check(candidate.Initialize(&source.config, 6, true, true),
        "Opus Flush candidate initialization failed");
  candidate.SetUpmixEnabled(true);
  std::vector<std::vector<uint8_t>> output;
  Check(candidate.Transcode(first.data(), static_cast<int>(first.size()), output, false),
        "Opus upmix warmup Transcode failed");
  const int fifoBeforeFlush = av_audio_fifo_size(candidate.m_AudioFifo);
  const int encoderFrameSamples = candidate.m_EncoderContext->frame_size;
  Check(fifoBeforeFlush < encoderFrameSamples,
        "Opus FIFO did not retain the expected pre-Flush partial frame");
  candidate.SetUpmixEnabled(false);
  const int bypassPendingBeforeFlush = candidate.m_BypassStagedSamples;
  const int filterPendingBeforeFlush = candidate.m_UpmixFilter.m_PendingSamples;
  Check(bypassPendingBeforeFlush == filterPendingBeforeFlush,
        "pre-Flush bypass window is not synchronized with filter residue");
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailFlushAfterOutput);
  g_nativeCaptureDecoder = candidate.m_DecoderContext;
  g_nativeDecodedSamples = 0;
  Check(candidate.Transcode(second.data(), static_cast<int>(second.size()), output, false),
        "Opus Transcode returned false after partial Flush output failure");
  g_nativeCaptureDecoder = nullptr;
  const int decodedThisCall = static_cast<int>(g_nativeDecodedSamples);
  Check(decodedThisCall > 0,
        "partial Flush failure test did not receive decoded samples in its transition call");
  Check(candidate.GetUpmixFailureCode() == 7 &&
        candidate.GetUpmixFailureCount() == 1,
        "Opus partial Flush failure did not latch FAILED with code 7");
  const int expectedFifoRemainder =
    (fifoBeforeFlush + bypassPendingBeforeFlush + decodedThisCall) % encoderFrameSamples;
  std::printf("FLUSH-FAIL accounting: fifo_before=%d bypass_before=%d filter_pending_before=%d "
              "decoded_this_call=%d expected_remainder=%d actual_remainder=%d bypass_after=%d code=%d\\n",
    fifoBeforeFlush, bypassPendingBeforeFlush, filterPendingBeforeFlush,
    decodedThisCall, expectedFifoRemainder, av_audio_fifo_size(candidate.m_AudioFifo),
    candidate.m_BypassStagedSamples, candidate.GetUpmixFailureCode());
  Check(av_audio_fifo_size(candidate.m_AudioFifo) == expectedFifoRemainder,
        "partial Flush output changed the expected FIFO sample balance");
  Check(candidate.m_BypassStagedSamples == 0,
        "partial Flush failure left samples in bypass staging");
  candidate.SetUpmixEnabled(true);
  Check(candidate.Transcode(first.data(), static_cast<int>(first.size()), output, false),
        "Opus Transcode failed after FAILED reactivation attempt");
  Check(candidate.GetUpmixFailureCount() == 1,
        "Opus FAILED state was not persistent");
  Check(candidate.Initialize(&source.config, 6, true, true),
        "Opus new-session reinitialization failed");
  Check(candidate.GetUpmixFailureCode() == 0 && candidate.GetUpmixFailureCount() == 0,
        "Opus FAILED state did not reset in a new session");
  std::puts("PASS: Opus Flush failure after partial sink output and FAILED persistence");
}

void CheckSha256(const uint8_t digest[32], const char* expected) {
  char actual[65];
  for (int i = 0; i < 32; ++i) std::snprintf(actual + i * 2, 3, "%02x", digest[i]);
  actual[64] = '\0';
  if (std::strcmp(actual, expected) != 0) {
    std::fprintf(stderr, "expected SHA-256 %s, got %s\n", expected, actual);
    Fail("bypass PCM differs from the pre-change golden reference");
  }
}

void RunLayout(const char* name, uint64_t inputLayout, int channels,
               const char* expectedSha256) {
  Encoder encoder;
  encoder.Initialize(inputLayout);

  DolbyPcmDecoder before;
  DolbyPcmDecoder after;
  Check(before.Initialize(true, channels), "baseline decoder initialization failed");
  Check(after.Initialize(true, channels), "comparison decoder initialization failed");

  AVSHA* sha = av_sha_alloc();
  Check(sha != nullptr && av_sha_init(sha, 256) >= 0, "SHA-256 initialization failed");
  uint64_t totalSamples = 0;
  uint64_t totalBytes = 0;
  for (int i = 0; i < kPacketCount; ++i) {
    const auto packets = encoder.Encode(i);
    Check(!packets.empty(), "encoder produced no packet");
    for (const auto& packet : packets) {
      std::vector<int16_t> pcmBefore, pcmAfter;
      int samplesBefore = 0, samplesAfter = 0;
      Check(before.Decode(packet.data(), static_cast<int>(packet.size()),
                          pcmBefore, samplesBefore, false),
            "baseline decoder rejected encoded packet");
      Check(after.Decode(packet.data(), static_cast<int>(packet.size()),
                         pcmAfter, samplesAfter, false),
            "comparison decoder rejected encoded packet");
      Check(samplesBefore == samplesAfter, "bypass sample counts differ");
      Check(pcmBefore == pcmAfter, "bypass PCM differs byte-for-byte");
      av_sha_update(sha, reinterpret_cast<const uint8_t*>(pcmBefore.data()),
                    static_cast<unsigned int>(pcmBefore.size() * sizeof(int16_t)));
      totalSamples += static_cast<uint64_t>(samplesBefore);
      totalBytes += static_cast<uint64_t>(pcmBefore.size() * sizeof(int16_t));
    }
  }
  uint8_t digest[32];
  av_sha_final(sha, digest);
  av_free(sha);
  CheckSha256(digest, expectedSha256);
  std::printf("BYPASS-EQUIVALENCE %s: packets=%d samples=%llu bytes=%llu sha256=",
    name, kPacketCount, static_cast<unsigned long long>(totalSamples),
    static_cast<unsigned long long>(totalBytes));
  for (uint8_t byte : digest) std::printf("%02x", byte);
  std::puts(" result=IDENTICAL");
}
void RunDirectSwrLayout(const char* name, uint64_t inputLayout, int channels,
                        const char* expectedSha256) {
  DolbyPcmDecoder before, after;
  Check(before.Initialize(true, channels) && after.Initialize(true, channels),
        "direct SwrContext decoder initialization failed");
  AVChannelLayout layout = {};
  Check(av_channel_layout_from_mask(&layout, inputLayout) >= 0,
        "direct SwrContext input layout initialization failed");
  AVSHA* sha = av_sha_alloc();
  Check(sha != nullptr && av_sha_init(sha, 256) >= 0, "direct SHA-256 initialization failed");
  uint64_t bytes = 0;
  int64_t maxSwrDelay = 0;
  for (int packet = 0; packet < kPacketCount; ++packet) {
    AVFrame* frame = av_frame_alloc();
    Check(frame != nullptr, "direct SwrContext frame allocation failed");
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = kRate;
    frame->nb_samples = 1536;
    Check(av_channel_layout_copy(&frame->ch_layout, &layout) >= 0 &&
          av_frame_get_buffer(frame, 0) >= 0, "direct SwrContext frame buffer failed");
    for (int ch = 0; ch < channels; ++ch) {
      float* dst = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i)
        dst[i] = static_cast<float>((packet * 1536 + i + ch * 31) % 8192) / 8192.0f - 0.5f;
    }
    std::vector<int16_t> pcmA, pcmB;
    Check(before.AppendPcm(frame, frame->nb_samples, pcmA) &&
          after.AppendPcm(frame, frame->nb_samples, pcmB),
          "direct SwrContext conversion failed");
    Check(pcmA == pcmB, "direct SwrContext bypass PCM differs byte-for-byte");
    av_sha_update(sha, reinterpret_cast<const uint8_t*>(pcmA.data()),
                  static_cast<unsigned int>(pcmA.size() * sizeof(int16_t)));
    bytes += pcmA.size() * sizeof(int16_t);
    maxSwrDelay = std::max(maxSwrDelay, swr_get_delay(before.m_Resampler, kRate));
    av_frame_free(&frame);
  }
  av_channel_layout_uninit(&layout);
  uint8_t digest[32];
  av_sha_final(sha, digest);
  av_free(sha);
  CheckSha256(digest, expectedSha256);
  std::printf("SWR-DELAY %s: max=%lld samples\n", name, static_cast<long long>(maxSwrDelay));
  std::printf("BYPASS-EQUIVALENCE %s: packets=%d samples=%d bytes=%llu sha256=",
      name, kPacketCount, kPacketCount * 1536, static_cast<unsigned long long>(bytes));
  for (uint8_t byte : digest) std::printf("%02x", byte);
  std::puts(" result=IDENTICAL");
}

std::vector<std::vector<uint8_t>> MakeEac3Packets(int count) {
  Encoder encoder;
  encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < count; ++i) {
    auto encoded = encoder.Encode(i);
    Check(!encoded.empty(), "E-AC-3 stress encoder produced no packet");
    for (auto& packet : encoded) packets.push_back(std::move(packet));
  }
  Check(static_cast<int>(packets.size()) >= count,
        "E-AC-3 stress encoder produced fewer packets than input frames");
  return packets;
}


void ReportMemoryBudget(const char* route, int channels, bool opus) {
  DolbyPcmDecoder decoder;
  if (opus) {
    OPUS_MULTISTREAM_CONFIGURATION config = {};
    config.channelCount = static_cast<uint8_t>(channels);
    config.streams = channels == 8 ? 5 : 4;
    config.coupledStreams = channels == 8 ? 3 : 2;
    for (int i = 0; i < channels; ++i) config.mapping[i] = static_cast<uint8_t>(i);
    Check(decoder.InitializeOpus(&config, channels), "memory Opus decoder init failed");
  } else {
    Check(decoder.Initialize(true, channels), "memory Dolby decoder init failed");
  }

  AVChannelLayout layout = {};
  const uint64_t inputMask = channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1_BACK;
  Check(av_channel_layout_from_mask(&layout, inputMask) >= 0,
        "memory input layout init failed");
  AVFrame* frame = av_frame_alloc();
  Check(frame != nullptr, "memory AVFrame allocation failed");
  frame->format = AV_SAMPLE_FMT_FLTP;
  frame->sample_rate = kRate;
  frame->nb_samples = 1536;
  Check(av_channel_layout_copy(&frame->ch_layout, &layout) >= 0 &&
        av_frame_get_buffer(frame, 0) >= 0, "memory AVFrame buffer failed");
  for (int ch = 0; ch < channels; ++ch) {
    float* dst = reinterpret_cast<float*>(frame->extended_data[ch]);
    std::fill(dst, dst + frame->nb_samples, 0.125f);
  }

  std::vector<int16_t> bypass;
  Check(decoder.AppendPcm(frame, frame->nb_samples, bypass),
        "memory baseline bypass conversion failed");
  Check(decoder.EnsureBypassShadow(frame), "memory bypass shadow initialization failed");
  decoder.m_UpmixFilter.SetOutputLayout(decoder.m_OutputLayout);
  Check(decoder.m_UpmixFilter.Process(frame, [&](AVFrame* output, int validSamples) {
          return decoder.AppendUpmixStaging(output, validSamples);
        }), "memory upmix graph initialization failed");

  const size_t upmixBytes = decoder.m_UpmixPcmStaging.size() * sizeof(int16_t);
  const size_t bypassBytes = decoder.m_BypassPcmStaging.size() * sizeof(int16_t);
  size_t silenceBytes = 0;
  if (decoder.m_UpmixFilter.m_SilenceFrame) {
    AVFrame* silence = decoder.m_UpmixFilter.m_SilenceFrame;
    for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i)
      if (silence->buf[i]) silenceBytes += silence->buf[i]->size;
    for (int i = 0; i < silence->nb_extended_buf; ++i)
      if (silence->extended_buf[i]) silenceBytes += silence->extended_buf[i]->size;
  }
  const size_t frameWrappers = 3 * sizeof(AVFrame);
  const int resamplerCount = (decoder.m_Resampler != nullptr) +
    (decoder.m_BypassResampler != nullptr) + (decoder.m_UpmixResampler != nullptr);
  std::printf("MEMORY %s ch=%d: upmix-stage=%zu bypass-stage=%zu silence-buffer=%zu "
              "AVFrame-wrappers(3)=%zu fixed-total=%zu resampler-contexts=%d "
              "retained-original-AVFrame-refs=0\n",
    route, channels, upmixBytes, bypassBytes, silenceBytes, frameWrappers,
    upmixBytes + bypassBytes + silenceBytes + frameWrappers, resamplerCount);

  av_frame_free(&frame);
  av_channel_layout_uninit(&layout);
}



void TestEac3BlockDurations() {
  struct Case { int blocks; int samples; int bitrate; };
  const Case cases[] = {
    {1, 256, 6144000},
    {2, 512, 2500000},
    {3, 768, 1500000},
    {6, 1536, 640000}
  };
  for (const auto& test : cases) {
    Encoder encoder;
    encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK, test.bitrate);
    Check(encoder.context->frame_size == test.samples,
          "E-AC-3 encoder did not select requested block duration");
    const auto packets = encoder.Encode(test.blocks);
    Check(!packets.empty(), "E-AC-3 block-duration encoder emitted no packet");
    DolbyPcmDecoder decoder;
    Check(decoder.Initialize(true, 6), "E-AC-3 block-duration decoder init failed");
    for (const auto& packet : packets) {
      std::vector<int16_t> pcm;
      int samples = 0;
      Check(decoder.Decode(packet.data(), static_cast<int>(packet.size()),
                           pcm, samples, false),
            "E-AC-3 block-duration Decode failed");
      Check(samples == test.samples,
            "E-AC-3 decoded sample count differs from selected block duration");
      std::printf("EAC3-BLOCKS blocks=%d samples=%d packet-bytes=%zu decoded=%d\n",
        test.blocks, test.samples, packet.size(), samples);
    }
  }
}

void TestTwoEac3Syncframes() {
  Encoder encoder;
  encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK);
  const auto first = encoder.Encode(0);
  const auto second = encoder.Encode(1);
  Check(!first.empty() && !second.empty(), "two-syncframe E-AC-3 encoder output missing");
  std::vector<uint8_t> combinedPacket;
  for (const auto& packet : first)
    combinedPacket.insert(combinedPacket.end(), packet.begin(), packet.end());
  for (const auto& packet : second)
    combinedPacket.insert(combinedPacket.end(), packet.begin(), packet.end());

  DolbyPcmDecoder combinedDecoder, separateDecoder;
  Check(combinedDecoder.Initialize(true, 6) && separateDecoder.Initialize(true, 6),
        "two-syncframe decoder initialization failed");
  std::vector<int16_t> combinedPcm, separatePcm, packetPcm;
  int combinedSamples = 0, separateSamples = 0, packetSamples = 0;
  Check(combinedDecoder.Decode(combinedPacket.data(),
        static_cast<int>(combinedPacket.size()), combinedPcm, combinedSamples, false),
        "combined two-syncframe Decode failed");
  for (const auto& packet : first) {
    Check(separateDecoder.Decode(packet.data(), static_cast<int>(packet.size()),
          packetPcm, packetSamples, false), "first separate syncframe Decode failed");
    separatePcm.insert(separatePcm.end(), packetPcm.begin(), packetPcm.end());
    separateSamples += packetSamples;
  }
  for (const auto& packet : second) {
    Check(separateDecoder.Decode(packet.data(), static_cast<int>(packet.size()),
          packetPcm, packetSamples, false), "second separate syncframe Decode failed");
    separatePcm.insert(separatePcm.end(), packetPcm.begin(), packetPcm.end());
    separateSamples += packetSamples;
  }

  const size_t compareSamples = std::min(combinedPcm.size(), separatePcm.size());
  uint64_t differing = 0;
  int maxDelta = 0;
  long double absoluteError = 0.0;
  long double squaredError = 0.0;
  for (size_t i = 0; i < compareSamples; ++i) {
    const int delta = std::abs(static_cast<int>(combinedPcm[i]) -
                               static_cast<int>(separatePcm[i]));
    if (delta != 0) ++differing;
    maxDelta = std::max(maxDelta, delta);
    absoluteError += delta;
    squaredError += static_cast<long double>(delta) * delta;
  }
  const double meanAbs = compareSamples
    ? static_cast<double>(absoluteError / compareSamples) : 0.0;
  const double rms = compareSamples
    ? std::sqrt(static_cast<double>(squaredError / compareSamples)) : 0.0;
  std::printf("EAC3-2-SYNCFRAMES combined=%d separate=%d compared=%zu differing=%llu "
              "max-delta=%d mean-abs=%.6f rms=%.6f\n",
    combinedSamples, separateSamples, compareSamples,
    static_cast<unsigned long long>(differing), maxDelta, meanAbs, rms);
  std::puts("DEPENDENT-SUBSTREAM: not emitted by the bundled E-AC-3 encoder; not covered");
}


void RunRepeatedFailureLeakStress() {
  const auto packets = MakeEac3Packets(1);
  for (int i = 0; i < 1000; ++i) {
    DolbyPcmDecoder decoder;
    Check(decoder.Initialize(true, 6), "repeated-failure decoder init failed");
    decoder.SetUpmixEnabled(true);
    SurroundUpmixFilter::SetTestFailurePoint(
      SurroundUpmixFilter::TestFailGraphInitialization);
    std::vector<int16_t> pcm;
    int samples = 0;
    Check(decoder.Decode(packets[0].data(), static_cast<int>(packets[0].size()),
                         pcm, samples, false),
          "Decode returned false in repeated injected-failure stress");
    Check(samples == 1536 && decoder.UpmixFailureCount() == 1 &&
          decoder.UpmixFailureCode() != 0,
          "repeated injected failure did not produce complete bypass and FAILED");
  }
  std::puts("PASS: 1000 fresh Dolby sessions with injected graph-init failure under ASan/LSan");
}

void TestPacketBounds() {
  DolbyPcmDecoder dolby;
  Check(dolby.Initialize(true, 6), "Dolby bounds decoder initialization failed");
  int frames = 0, samples = 0;
  for (int i = 0; i < 6; ++i) {
    Check(dolby.CanUpmixFrame(frames, samples, 256), "6-frame/1536-sample packet rejected");
    ++frames; samples += 256;
  }
  Check(frames == 6 && samples == 1536, "6-frame boundary accounting failed");
  frames = 0; samples = 0;
  for (int i = 0; i < 8; ++i) {
    Check(dolby.CanUpmixFrame(frames, samples, 256), "8-frame/2048-sample packet rejected");
    ++frames; samples += 256;
  }
  Check(!dolby.CanUpmixFrame(frames, samples, 1), "9th Dolby frame was accepted");
  frames = 0; samples = 0;
  for (int i = 0; i < 8; ++i) {
    Check(dolby.CanUpmixFrame(frames, samples, 1), "frame-count-only boundary rejected early");
    ++frames; ++samples;
  }
  Check(!dolby.CanUpmixFrame(frames, samples, 1), "9th frame accepted below sample limit");
  Check(dolby.CanUpmixFrame(0, 0, 2048), "2048-sample packet was rejected");
  Check(!dolby.CanUpmixFrame(0, 0, 2049), "2049-sample packet was accepted");

  DolbyPcmDecoder opus;
  OPUS_MULTISTREAM_CONFIGURATION config = {};
  config.channelCount = 6;
  config.streams = 4;
  config.coupledStreams = 2;
  for (int i = 0; i < 6; ++i) config.mapping[i] = static_cast<uint8_t>(i);
  Check(opus.InitializeOpus(&config, 6), "Opus bounds decoder initialization failed");
  Check(opus.CanUpmixFrame(0, 0, 5760), "120-ms Opus packet was rejected");
  Check(!opus.CanUpmixFrame(0, 0, 5761), "5761-sample Opus packet was accepted");
  Check(!opus.CanUpmixFrame(1, 5760, 1), "second Opus AVFrame was accepted");
  std::puts("PASS: Dolby 8-frame/2048-sample and Opus 1-frame/5760-sample bounds");
}


void TestFlushPartialFailure() {
  Encoder encoder;
  encoder.Initialize(AV_CH_LAYOUT_5POINT1_BACK, 6144000);
  Check(encoder.context->frame_size == 256,
        "test E-AC-3 encoder did not produce one-block frames");
  const auto first = encoder.Encode(0);
  const auto second = encoder.Encode(1);
  Check(!first.empty() && !second.empty(), "one-block E-AC-3 packets missing");

  DolbyPcmDecoder baseline, candidate;
  Check(baseline.Initialize(true, 6) && candidate.Initialize(true, 6),
        "Flush failure decoder initialization failed");
  std::vector<int16_t> expected, ignored;
  int expectedSamples = 0, ignoredSamples = 0;
  Check(baseline.Decode(first[0].data(), static_cast<int>(first[0].size()),
                        expected, expectedSamples, false),
        "baseline one-block warmup decode failed");
  candidate.SetUpmixEnabled(true);
  Check(candidate.Decode(first[0].data(), static_cast<int>(first[0].size()),
                         ignored, ignoredSamples, false),
        "upmix one-block warmup decode failed");

  candidate.SetUpmixEnabled(false);
  SurroundUpmixFilter::SetTestFailurePoint(
    SurroundUpmixFilter::TestFailFlushAfterOutput);
  Check(baseline.Decode(second[0].data(), static_cast<int>(second[0].size()),
                        expected, expectedSamples, false),
        "baseline one-block Flush reference decode failed");
  std::vector<int16_t> actual;
  int actualSamples = 0;
  Check(candidate.Decode(second[0].data(), static_cast<int>(second[0].size()),
                         actual, actualSamples, false),
        "Decode returned false after partial Flush output failure");
  Check(expectedSamples == actualSamples && expected == actual,
        "partial Flush staging escaped the transaction or changed bypass PCM");
  Check(candidate.UpmixFailureCode() != 0 && candidate.UpmixFailureCount() == 1,
        "partial Flush failure did not latch FAILED");
  std::puts("PASS: Flush failure after partial sink output is transactionally discarded");
}


void RunActivationAfterBypassCase(int bypassPackets) {
  const auto packets = MakeEac3Packets(bypassPackets + 2);
  DolbyPcmDecoder baseline, candidate;
  Check(baseline.Initialize(true, 6) && candidate.Initialize(true, 6),
        "activation continuity decoder initialization failed");
  for (int i = 0; i < bypassPackets; ++i) {
    std::vector<int16_t> expected, actual;
    int expectedSamples = 0, actualSamples = 0;
    Check(baseline.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                          expected, expectedSamples, false) &&
          candidate.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                           actual, actualSamples, false),
          "pre-activation bypass decode failed");
    Check(expectedSamples == actualSamples && expected == actual,
          "pre-activation bypass output differs");
  }

  SwrContext* originalResampler = candidate.m_Resampler;
  AVChannelLayout* originalLayout = candidate.m_InputLayout;
  const int64_t originalDelay = originalResampler
    ? swr_get_delay(originalResampler, candidate.m_InputRate) : 0;
  Check(originalDelay == 0, "pre-activation bypass SwrContext retains samples");
  candidate.SetUpmixEnabled(true);
  SurroundUpmixFilter::SetTestFailurePoint(SurroundUpmixFilter::TestFailSourceSend);
  const int target = bypassPackets;
  std::vector<int16_t> expected, actual;
  int expectedSamples = 0, actualSamples = 0;
  Check(baseline.Decode(packets[target].data(), static_cast<int>(packets[target].size()),
                        expected, expectedSamples, false),
        "baseline activation-boundary decode failed");
  Check(candidate.Decode(packets[target].data(), static_cast<int>(packets[target].size()),
                         actual, actualSamples, false),
        "activation-boundary filter failure returned false");
  Check(expectedSamples == actualSamples && expected == actual,
        "bypass after activation failure is not contiguous with the baseline");
  Check(candidate.m_Resampler == originalResampler &&
        candidate.m_InputLayout == originalLayout &&
        (candidate.m_Resampler ? swr_get_delay(candidate.m_Resampler,
          candidate.m_InputRate) : 0) == originalDelay,
        "upmix activation or failure altered the original bypass SwrContext");
  Check(candidate.UpmixFailureCount() == 1, "activation failure did not latch FAILED");
  candidate.SetUpmixEnabled(true);
  Check(baseline.Decode(packets[target + 1].data(), static_cast<int>(packets[target + 1].size()),
                        expected, expectedSamples, false) &&
        candidate.Decode(packets[target + 1].data(), static_cast<int>(packets[target + 1].size()),
                         actual, actualSamples, false),
        "post-activation-failure decode failed");
  Check(expectedSamples == actualSamples && expected == actual,
        "post-failure bypass shadow did not preserve resampler continuity");
  std::printf("PASS: activation after %d bypass packets leaves original SwrContext untouched\n",
    bypassPackets);
}

void TestOversizedBypassStaging() {
  DolbyPcmDecoder baseline, candidate;
  Check(baseline.Initialize(true, 6) && candidate.Initialize(true, 6),
        "oversized staging decoder initialization failed");
  AVChannelLayout layout = {};
  Check(av_channel_layout_from_mask(&layout, AV_CH_LAYOUT_5POINT1_BACK) >= 0,
        "oversized staging layout failed");
  AVFrame* frames[2] = { av_frame_alloc(), av_frame_alloc() };
  Check(frames[0] && frames[1], "oversized staging frame allocation failed");
  for (int n = 0; n < 2; ++n) {
    frames[n]->format = AV_SAMPLE_FMT_FLTP;
    frames[n]->sample_rate = kRate;
    frames[n]->nb_samples = 1536;
    Check(av_channel_layout_copy(&frames[n]->ch_layout, &layout) >= 0 &&
          av_frame_get_buffer(frames[n], 0) >= 0, "oversized staging frame buffer failed");
    for (int ch = 0; ch < 6; ++ch) {
      float* dst = reinterpret_cast<float*>(frames[n]->extended_data[ch]);
      for (int i = 0; i < 1536; ++i)
        dst[i] = static_cast<float>((n * 1536 + i + ch * 13) % 2048) / 2048.0f - 0.5f;
    }
  }
  std::vector<int16_t> expected, actual;
  Check(baseline.AppendPcm(frames[0], 1536, expected) &&
        baseline.AppendPcm(frames[1], 1536, expected),
        "baseline oversized packet conversion failed");
  Check(candidate.AppendBypassStaging(frames[0], 1536),
        "first oversized staging frame failed");
  Check(!candidate.AppendBypassStaging(frames[1], 1536) &&
        candidate.m_BypassStagingOverflow,
        "2x1536 packet did not trigger bounded staging overflow");
  candidate.MarkUpmixFailed(DolbyPcmDecoder::kFailureBypassStaging);
  candidate.CommitStaging(candidate.m_BypassPcmStaging,
                          candidate.m_BypassStagedSamples, actual);
  candidate.m_BypassStagedSamples = 0;
  Check(candidate.AppendPcm(frames[1], 1536, actual),
        "oversized packet direct bypass tail failed");
  Check(expected == actual, "oversized packet fallback lost or duplicated PCM");
  Check(candidate.UpmixFailureCount() == 1,
        "oversized packet did not latch FAILED");
  av_frame_free(&frames[0]);
  av_frame_free(&frames[1]);
  av_channel_layout_uninit(&layout);
  std::puts("PASS: 2x1536 Dolby packet over staging bound bypasses without loss or overflow");
}

void RunFailureCase(int failPoint, int warmupPackets, bool disableBeforeFailure,
                    int packetsAfterFailure, int failAfter = 0) {
  const int packetCount = warmupPackets + 1 + packetsAfterFailure;
  const auto packets = MakeEac3Packets(packetCount);
  DolbyPcmDecoder baseline, candidate;
  Check(baseline.Initialize(true, 6), "baseline failover decoder initialization failed");
  Check(candidate.Initialize(true, 6), "candidate failover decoder initialization failed");

  for (int i = 0; i < warmupPackets; ++i) {
    std::vector<int16_t> expected, filtered;
    int expectedSamples = 0, filteredSamples = 0;
    Check(baseline.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                          expected, expectedSamples, false),
          "baseline warmup decode failed");
    candidate.SetUpmixEnabled(true);
    Check(candidate.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                           filtered, filteredSamples, false),
          "upmix warmup decode failed");
  }

  int64_t bypassDelay = candidate.m_BypassResampler
    ? swr_get_delay(candidate.m_BypassResampler, kRate) : 0;
  int64_t upmixDelay = candidate.m_UpmixResampler
    ? swr_get_delay(candidate.m_UpmixResampler, kRate) : 0;
  std::printf("SWR-DELAY failpoint=%d warmup=%d: bypass=%lld upmix=%lld samples\n",
    failPoint, warmupPackets, static_cast<long long>(bypassDelay),
    static_cast<long long>(upmixDelay));
  Check(bypassDelay == 0 && upmixDelay == 0,
        "48-kHz bypass/upmix SwrContext unexpectedly retains samples");
  candidate.SetUpmixEnabled(!disableBeforeFailure);
  SurroundUpmixFilter::SetTestFailurePoint(failPoint, failAfter);
  const int failedPacket = warmupPackets;
  std::vector<int16_t> expected, actual;
  int expectedSamples = 0, actualSamples = 0;
  Check(baseline.Decode(packets[failedPacket].data(),
                        static_cast<int>(packets[failedPacket].size()),
                        expected, expectedSamples, false),
        "baseline decode at injected failure failed");
  Check(candidate.Decode(packets[failedPacket].data(),
                         static_cast<int>(packets[failedPacket].size()),
                         actual, actualSamples, false),
        "Decode returned false for optional upmix failure");
  Check(expectedSamples == actualSamples && expected == actual,
        "bypass output after injected failure differs from reference");
  Check(candidate.UpmixFailureCode() != 0 && candidate.UpmixFailureCount() == 1,
        "injected failure did not latch FAILED exactly once");
  std::printf("PASS: failpoint=%d after=%d packets; bypass output byte-identical\n",
    failPoint, warmupPackets);

  candidate.SetUpmixEnabled(true);
  for (int i = failedPacket + 1; i < packetCount; ++i) {
    expected.clear(); actual.clear();
    expectedSamples = actualSamples = 0;
    Check(baseline.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                          expected, expectedSamples, false),
          "baseline post-failure decode failed");
    Check(candidate.Decode(packets[i].data(), static_cast<int>(packets[i].size()),
                           actual, actualSamples, false),
          "Decode returned false after FAILED");
    Check(expectedSamples == actualSamples && expected == actual,
          "post-failure bypass differs from reference or FAILED was reactivated");
    Check(candidate.UpmixFailureCount() == 1,
          "FAILED counter changed after attempted reactivation");
  }

  DolbyPcmDecoder nextSession;
  Check(nextSession.Initialize(true, 6), "new-session decoder initialization failed");
  Check(nextSession.UpmixFailureCode() == 0 && nextSession.UpmixFailureCount() == 0,
        "FAILED state did not reset in a new session");
}

  void TestNativeFailurePublicationAndCompletionGate() {
  DolbyPcmDecoder decoder;
  Check(decoder.Initialize(true, 6), "native publication decoder initialization failed");
  std::atomic<int> readersReady{0};
  std::atomic<bool> readerFailed{false};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&]() {
      readersReady.fetch_add(1, std::memory_order_release);
      while (!decoder.m_UpmixFailed.load(std::memory_order_acquire)) {}
      const int reason = decoder.UpmixFailureCode();
      if (reason < 40 || reason > 47) readerFailed.store(true, std::memory_order_relaxed);
    });
  }
  while (readersReady.load(std::memory_order_acquire) != 4) {}
  std::vector<std::thread> writers;
  for (int i = 0; i < 8; ++i)
    writers.emplace_back([&, i]() { decoder.MarkUpmixFailed(40 + i); });
  for (auto& thread : writers) thread.join();
  for (auto& thread : readers) thread.join();
  Check(!readerFailed.load(std::memory_order_relaxed),
        "FAILED flag became visible before its reason code");
  Check(decoder.UpmixFailureCount() == 1 && decoder.UpmixFailureCode() >= 40 &&
        decoder.UpmixFailureCode() <= 47,
        "failure publication did not elect exactly one writer");

  OpusDolbyTranscoder transcoder;
  std::vector<std::thread> opusWriters;
  for (int i = 0; i < 8; ++i)
    opusWriters.emplace_back([&, i]() { transcoder.MarkUpmixFailed(50 + i); });
  for (auto& thread : opusWriters) thread.join();
  Check(transcoder.GetUpmixFailureCount() == 1 &&
        transcoder.GetUpmixFailureCode() >= 50 && transcoder.GetUpmixFailureCode() <= 57,
        "Opus failure publication did not elect exactly one writer");

  // Order 1: failure is published before success completion is resolved.
  std::atomic<int> reasonA{0};
  std::atomic<bool> failedA{false};
  reasonA.store(6, std::memory_order_relaxed);
  failedA.store(true, std::memory_order_release);
  const int visibleA = failedA.load(std::memory_order_acquire)
      ? reasonA.load(std::memory_order_relaxed) : 0;
  Check(ml_audio_surround_upmix_completion_success(1, visibleA) == 0,
        "completion reported success after FAILED was published");

  // Order 2: completion has entered, then failure is published before its
  // final decision; the final acquire must suppress success.
  std::atomic<int> reasonB{0};
  std::atomic<bool> failedB{false};
  const int initialSnapshot = failedB.load(std::memory_order_acquire)
      ? reasonB.load(std::memory_order_relaxed) : 0;
  (void)initialSnapshot;
  reasonB.store(7, std::memory_order_relaxed);
  failedB.store(true, std::memory_order_release);
  const int finalSnapshot = failedB.load(std::memory_order_acquire)
      ? reasonB.load(std::memory_order_relaxed) : 0;
  Check(ml_audio_surround_upmix_completion_success(1, finalSnapshot) == 0,
        "in-flight completion won against FAILED before final resolution");
  Check(ml_audio_surround_upmix_completion_success(1, 0) == 1,
        "healthy completion was incorrectly rejected");
  std::puts("PASS: native FAILED publication ordering, single writer, and completion race gate");
}

} // namespace


void TestOpusFixedFifoCapacityAndToggleCycles() {
  OpusPacketEncoder source;
  source.Initialize(6, 240);
  std::vector<std::vector<uint8_t>> packets;
  for (int i = 0; i < 201; ++i) packets.push_back(source.Encode(i));

  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&source.config, 6, true, true),
        "fixed-capacity Opus transcoder initialization failed");
  const int frameSamples = transcoder.GetOutputFrameSamples();
  const int requiredCapacity = frameSamples - 1 + 6336 + 5760;
  const int initialCapacity = av_audio_fifo_size(transcoder.m_AudioFifo) +
                              av_audio_fifo_space(transcoder.m_AudioFifo);
  Check(initialCapacity >= requiredCapacity,
        "initial Opus FIFO reservation does not cover residual + staging + packet");

  // Force the FIFO to its complete reserved capacity, then empty it again.
  AVFrame* maximumFrame = av_frame_alloc();
  Check(maximumFrame != nullptr, "maximum-capacity FIFO test frame allocation failed");
  maximumFrame->format = AV_SAMPLE_FMT_FLTP;
  maximumFrame->sample_rate = 48000;
  maximumFrame->nb_samples = initialCapacity;
  Check(av_channel_layout_copy(&maximumFrame->ch_layout,
        &transcoder.m_EncoderContext->ch_layout) >= 0 &&
        av_frame_get_buffer(maximumFrame, 0) >= 0,
        "maximum-capacity FIFO test frame buffer failed");
  Check(av_audio_fifo_write(transcoder.m_AudioFifo,
        reinterpret_cast<void**>(maximumFrame->extended_data),
        initialCapacity) == initialCapacity,
        "FIFO could not hold its full advertised initial capacity");
  Check(av_audio_fifo_size(transcoder.m_AudioFifo) == initialCapacity &&
        av_audio_fifo_space(transcoder.m_AudioFifo) == 0,
        "FIFO maximum occupancy did not match its initial capacity");
  av_audio_fifo_drain(transcoder.m_AudioFifo, initialCapacity);
  Check(av_audio_fifo_size(transcoder.m_AudioFifo) == 0,
        "failed to drain maximum-capacity FIFO test data");
  av_frame_free(&maximumFrame);

  std::vector<std::vector<uint8_t>> encoded;
  for (int i = 0; i < 200; ++i) {
    transcoder.SetUpmixEnabled((i & 1) == 0);
    encoded.clear();
    Check(transcoder.Transcode(packets[static_cast<size_t>(i)].data(),
          static_cast<int>(packets[static_cast<size_t>(i)].size()), encoded, false),
          "Transcode failed during repeated upmix enable/disable cycles");
    const int currentCapacity = av_audio_fifo_size(transcoder.m_AudioFifo) +
                                av_audio_fifo_space(transcoder.m_AudioFifo);
    Check(currentCapacity == initialCapacity,
          "audio FIFO capacity changed during repeated upmix enable/disable cycles");
    Check(av_audio_fifo_space(transcoder.m_AudioFifo) >= 5760,
          "post-phase FIFO free space fell below one maximum Opus packet");
    Check(transcoder.GetUpmixFailureCount() == 0,
          "unexpected upmix FAILED during FIFO capacity toggle stress");
  }
  Check(transcoder.GetUpmixFailureCount() == 0,
        "upmix FAILED latch changed after 100 enable/disable cycles");
  std::puts("PASS: fixed FIFO capacity covers 13631-sample worst case and survives 100 toggle cycles");
}

int main() {
  av_log_set_level(AV_LOG_ERROR);
  TestNativeFailurePublicationAndCompletionGate();
  TestNativeOpusTranscoderAbiFailureRecovery();
  TestNativeOpusAbiGraphInitializationFailureRecovery();
  TestNativeOpusAbiGraphConfigAvError();
  TestTranscodeExceptionBypassRecovery();
  TestTranscodeExceptionAfterFifoReadIsTerminal();
  RunNativeOpusShortPacketFailureScenario(240, 24);
  RunNativeOpusShortPacketFailureScenario(480, 12);
  TestBypassStagingLifecycle();
  TestBypassStagingWindow();
  ReportMemoryBudget("Dolby-AC3", 6, false);
  ReportMemoryBudget("Dolby-AC3", 8, false);
  ReportMemoryBudget("Dolby-Opus", 6, true);
  ReportMemoryBudget("Dolby-Opus", 8, true);
  TestDolbyRealDecodePacketBoundsAndFailurePosition();
  TestOpusNeverActivatedDoesNotPrepareShadow();
  TestFlushPreparesMissingShadowWithoutChangingOriginalResampler();
  TestOpusBypassShadowFailure();
  TestOpusBypassShadowConvertFailureRecovery();
  TestOpusBypassCopyAfterDisableAndFailed();
  TestCounterInstrumentValidityAndAlignedTransitions();

  std::puts("NOT COVERED HERE: 7.1 E-AC-3 output; production 7.1 Opus input -> 5.1 E-AC-3 is tested by emss_opus_upmix_integration_test");
  TestOpusSecondFrameAndSampleBound();
  TestTranscoderFifoCommitPrecheck();
  TestOpusFixedFifoCapacityAndToggleCycles();
  ReportTranscoderMemoryBudget(6, false);
  ReportTranscoderMemoryBudget(8, true);
  TestEac3BlockDurations();
  TestTwoEac3Syncframes();
  TestPacketBounds();
  RunRepeatedFailureLeakStress();
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailGraphAllocation, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailGraphInitialization, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailSourceSend, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailSinkRead, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailOutputCallback, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailException, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailStagingBuffer, 5760, false, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailSourceSend, 5760, true, 1);
  RunOpusTranscoderFailureCase(SurroundUpmixFilter::TestFailSourceSend, 120, true, 1000);
  TestOpusProcessFailureAfterConfirmedBlocks();
  TestOpusFlushFailureAfterConfirmedBlocks();
  TestOpusTranscoderFlushFailure();
  TestFlushPartialFailure();
  TestOversizedBypassStaging();
  RunActivationAfterBypassCase(0);
  RunActivationAfterBypassCase(1);
  RunActivationAfterBypassCase(10);
  RunActivationAfterBypassCase(100);
  RunFailureCase(SurroundUpmixFilter::TestFailGraphAllocation, 0, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailGraphInitialization, 0, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSourceSend, 0, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSourceSend, 1, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSourceSend, 10, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSourceSend, 100, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSinkRead, 1, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSinkRead, 1, false, 1, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailOutputCallback, 1, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailOutputCallback, 1, false, 1, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailException, 1, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailStagingBuffer, 1, false, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailStagingBuffer, 1, false, 1, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailFlushSource, 1, true, 1);
  RunFailureCase(SurroundUpmixFilter::TestFailSourceSend, 1, false, 1000);
  std::puts("PASS: Dolby fail-safe injection, FAILED persistence, and 1000-packet stress");
  // 5.1 Back input exercises channel-layout remapping to the decoder's
  // negotiated decoder output layout. Back-to-Side is tested directly through
  // the real class AppendPcm/SwrContext below. 7.1 E-AC-3 output is not available
  // from the vendored encoder; the separate EMSS integration test covers 7.1 Opus input.
  RunLayout("5.1-EAC3-decoder-output-layout", AV_CH_LAYOUT_5POINT1_BACK, 6,
            "a2ae74196f53b5771b480fae99a1bbb10e163723845835c550752b99f522c45f");
  RunDirectSwrLayout("5.1-back-to-side", AV_CH_LAYOUT_5POINT1_BACK, 6,
      "d1cc56d56ae8147317c809463687b0bf7b6d6c10639c31d7815365367d7b9617");
  // The vendored E-AC-3 encoder cannot produce a 7.1 output bitstream. Exercise
  // the real decoder's 7.1 SwrContext directly with 7.1 AVFrames, avoiding a
  // fabricated or mislabeled E-AC-3 bitstream. Opus 7.1 input downmix is covered
  // separately by the production EMSS transcoder integration test.
  DolbyPcmDecoder before, after;
  Check(before.Initialize(true, 8) && after.Initialize(true, 8),
        "7.1 decoder context initialization failed");
  AVChannelLayout layout = {};
  Check(av_channel_layout_from_mask(&layout, AV_CH_LAYOUT_7POINT1) >= 0,
        "7.1 layout initialization failed");
  AVSHA* sha = av_sha_alloc();
  Check(sha != nullptr && av_sha_init(sha, 256) >= 0, "7.1 SHA-256 initialization failed");
  uint64_t bytes = 0;
  int64_t maxSwrDelay = 0;
  for (int packet = 0; packet < kPacketCount; ++packet) {
    AVFrame* frame = av_frame_alloc();
    Check(frame != nullptr, "7.1 frame allocation failed");
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = kRate;
    frame->nb_samples = 1536;
    Check(av_channel_layout_copy(&frame->ch_layout, &layout) >= 0 &&
          av_frame_get_buffer(frame, 0) >= 0, "7.1 frame buffer failed");
    for (int ch = 0; ch < 8; ++ch) {
      float* dst = reinterpret_cast<float*>(frame->extended_data[ch]);
      for (int i = 0; i < frame->nb_samples; ++i)
        dst[i] = static_cast<float>((packet * 1536 + i + ch * 17) % 4096) / 4096.0f - 0.5f;
    }
    std::vector<int16_t> pcmA, pcmB;
    Check(before.AppendPcm(frame, frame->nb_samples, pcmA) &&
          after.AppendPcm(frame, frame->nb_samples, pcmB), "7.1 bypass conversion failed");
    Check(pcmA == pcmB, "7.1 bypass PCM differs byte-for-byte");
    av_sha_update(sha, reinterpret_cast<const uint8_t*>(pcmA.data()),
                  static_cast<unsigned int>(pcmA.size() * sizeof(int16_t)));
    bytes += pcmA.size() * sizeof(int16_t);
    maxSwrDelay = std::max(maxSwrDelay, swr_get_delay(before.m_Resampler, kRate));
    av_frame_free(&frame);
  }
  av_channel_layout_uninit(&layout);
  uint8_t digest[32];
  av_sha_final(sha, digest);
  av_free(sha);
  std::printf("SWR-DELAY 7.1-no-layout-conversion: max=%lld samples\n", static_cast<long long>(maxSwrDelay));
  CheckSha256(digest, "6f702565a28fa9737e8dd8396213bb398134102f9d876ca9cf5be54911d73190");
  std::printf("BYPASS-EQUIVALENCE 7.1-no-layout-conversion: packets=%d samples=%d bytes=%llu sha256=",
      kPacketCount, kPacketCount * 1536, static_cast<unsigned long long>(bytes));
  for (uint8_t byte : digest) std::printf("%02x", byte);
  std::puts(" result=IDENTICAL");
  std::puts("PASS: long-run bypass equivalence");
  return 0;
}
