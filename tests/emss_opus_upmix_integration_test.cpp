#include "Limelight.h"
#include "dolby_decoder.hpp"
#include "opus_dolby_transcoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <opus_multistream.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kSampleRate = 48000;
constexpr int kFrameSamples = 960;

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct OpusFixture {
  OPUS_MULTISTREAM_CONFIGURATION config{};
  std::vector<std::vector<uint8_t>> packets;
};

OpusFixture MakeOpusFixture(int channels, int packetCount) {
  Check(channels == 6 || channels == 8, "fixture channel count must be 5.1 or 7.1");

  OpusFixture fixture;
  fixture.config.sampleRate = kSampleRate;
  fixture.config.channelCount = channels;
  fixture.config.streams = channels;
  fixture.config.coupledStreams = 0;
  fixture.config.samplesPerFrame = kFrameSamples;
  for (int channel = 0; channel < channels; ++channel) {
    fixture.config.mapping[channel] = static_cast<unsigned char>(channel);
  }

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    kSampleRate, channels, fixture.config.streams, fixture.config.coupledStreams,
    fixture.config.mapping, OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK, "create Opus multistream fixture encoder");

  std::vector<float> input(static_cast<size_t>(kFrameSamples) * channels);
  std::vector<unsigned char> packet(8192);
  fixture.packets.reserve(static_cast<size_t>(packetCount));
  for (int frame = 0; frame < packetCount; ++frame) {
    for (int sample = 0; sample < kFrameSamples; ++sample) {
      for (int channel = 0; channel < channels; ++channel) {
        const double frequency = 180.0 + channel * 73.0;
        const double phase = (frame * kFrameSamples + sample) * frequency *
          6.283185307179586 / kSampleRate;
        input[static_cast<size_t>(sample) * channels + channel] =
          static_cast<float>(0.12 * std::sin(phase));
      }
    }
    const int packetSize = opus_multistream_encode_float(
      encoder, input.data(), kFrameSamples, packet.data(),
      static_cast<opus_int32>(packet.size()));
    Check(packetSize > 0, "encode Opus multistream fixture packet");
    fixture.packets.emplace_back(packet.begin(), packet.begin() + packetSize);
  }

  opus_multistream_encoder_destroy(encoder);
  return fixture;
}

std::vector<int16_t> RunPcmDecode(const OpusFixture& fixture, bool upmixEnabled) {
  DolbySoftwareDecoder decoder;
  Check(decoder.InitializeOpus(
    kSampleRate, fixture.config.channelCount, fixture.config.streams,
    fixture.config.coupledStreams, fixture.config.mapping, false),
    "initialize EMSS Opus-to-PCM decoder");
  decoder.SetUpmixEnabled(upmixEnabled);

  std::vector<int16_t> captured;
  for (const auto& packet : fixture.packets) {
    std::vector<int16_t> pcm;
    int samplesPerChannel = 0;
    Check(decoder.Decode(packet.data(), static_cast<int>(packet.size()),
      pcm, samplesPerChannel), "decode Opus packet through EMSS PCM route");
    if (samplesPerChannel == 0) {
      Check(pcm.empty(), "PCM route returned samples without a sample count");
      continue;
    }
    Check(pcm.size() == static_cast<size_t>(samplesPerChannel) *
      fixture.config.channelCount, "PCM route output channel count");
    captured.insert(captured.end(), pcm.begin(), pcm.end());
  }
  decoder.Cleanup();
  Check(!captured.empty(), "EMSS Opus-to-PCM route produced no PCM");
  return captured;
}

std::vector<std::vector<uint8_t>> RunDolbyTranscode(
  const OpusFixture& fixture, bool upmixEnabled) {
  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&fixture.config, 6, false, true),
    "initialize EMSS Opus-to-E-AC-3 5.1 transcoder");
  Check(transcoder.GetOutputFrameSamples() > 0,
    "E-AC-3 encoder did not expose a frame size");
  transcoder.SetUpmixEnabled(upmixEnabled);

  std::vector<std::vector<uint8_t>> encoded;
  for (const auto& packet : fixture.packets) {
    std::vector<std::vector<uint8_t>> output;
    Check(transcoder.Transcode(packet.data(), static_cast<int>(packet.size()),
      output, false), "transcode Opus packet to E-AC-3");
    encoded.insert(encoded.end(), output.begin(), output.end());
  }
  transcoder.Cleanup();
  Check(!encoded.empty(), "EMSS Opus-to-E-AC-3 route produced no access units");
  return encoded;
}

int DecodeEac3ChannelCount(const std::vector<std::vector<uint8_t>>& packets) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
  Check(codec != nullptr, "find E-AC-3 decoder for output verification");
  AVCodecContext* context = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  Check(context != nullptr && frame != nullptr, "allocate E-AC-3 verification decoder");
  Check(avcodec_open2(context, codec, nullptr) >= 0,
    "open E-AC-3 verification decoder");

  int decodedFrames = 0;
  int decodedChannels = 0;
  for (const auto& bytes : packets) {
    AVPacket* packet = av_packet_alloc();
    Check(packet != nullptr && av_new_packet(packet, static_cast<int>(bytes.size())) >= 0,
      "allocate E-AC-3 verification packet");
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const int sendResult = avcodec_send_packet(context, packet);
    av_packet_free(&packet);
    Check(sendResult >= 0, "submit E-AC-3 output to verification decoder");

    while (true) {
      const int result = avcodec_receive_frame(context, frame);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
      Check(result >= 0, "decode E-AC-3 output access unit");
      decodedChannels = frame->ch_layout.nb_channels;
      ++decodedFrames;
      av_frame_unref(frame);
    }
  }

  av_frame_free(&frame);
  avcodec_free_context(&context);
  Check(decodedFrames > 0, "E-AC-3 output could not be decoded");
  return decodedChannels;
}

bool SamePackets(
  const std::vector<std::vector<uint8_t>>& left,
  const std::vector<std::vector<uint8_t>>& right) {
  return left == right;
}

void TestPcmRoute(int channels) {
  const OpusFixture fixture = MakeOpusFixture(channels, 12);
  const auto bypass = RunPcmDecode(fixture, false);
  const auto upmixed = RunPcmDecode(fixture, true);
  Check(!bypass.empty() && !upmixed.empty(), "PCM route comparison has no samples");
  const size_t compared = std::min(bypass.size(), upmixed.size());
  Check(!std::equal(bypass.begin(), bypass.begin() + compared, upmixed.begin()),
    "enabling the FFmpeg surround filter did not change PCM output");
  std::printf("PASS: EMSS Opus-to-PCM %d-channel input, selected upmix changes output\n",
    channels);
}

void TestEac3Route(int inputChannels) {
  const OpusFixture fixture = MakeOpusFixture(inputChannels, 16);

  // The E-AC-3 encoder must never be initialized with a 7.1 output layout.
  OpusDolbyTranscoder invalidOutput;
  Check(!invalidOutput.Initialize(&fixture.config, 8, false, true),
    "E-AC-3 7.1 output must be rejected");

  const auto bypass = RunDolbyTranscode(fixture, false);
  const auto upmixed = RunDolbyTranscode(fixture, true);
  Check(DecodeEac3ChannelCount(bypass) == 6,
    "E-AC-3 bypass output is not 5.1");
  Check(DecodeEac3ChannelCount(upmixed) == 6,
    "E-AC-3 upmix output is not 5.1");
  Check(!SamePackets(bypass, upmixed),
    "enabling the FFmpeg surround filter did not change E-AC-3 output");

  std::printf("PASS: EMSS Opus %d-channel input -> E-AC-3 5.1; upmix changes output\n",
    inputChannels);
}

} // namespace

int main() {
  av_log_set_level(AV_LOG_ERROR);

  TestPcmRoute(6);
  TestPcmRoute(8);
  TestEac3Route(6);
  TestEac3Route(8);

  std::puts("PASS: EMSS Opus PCM and E-AC-3 integration coverage");
  return 0;
}
