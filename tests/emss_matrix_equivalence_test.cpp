#include "Limelight.h"
#include "opus_dolby_transcoder.hpp"

extern "C" {
#include <opus_multistream.h>
}

#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

static void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

static void WriteU32(std::ofstream& output, uint32_t value) {
  const unsigned char bytes[4] = {
    static_cast<unsigned char>(value),
    static_cast<unsigned char>(value >> 8),
    static_cast<unsigned char>(value >> 16),
    static_cast<unsigned char>(value >> 24)
  };
  output.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

int main(int argc, char** argv) {
  Check(argc == 2, "usage: emss_matrix_equivalence_test output.bin");

  OPUS_MULTISTREAM_CONFIGURATION config{};
  config.sampleRate = 48000;
  config.channelCount = 6;
  config.streams = 6;
  config.coupledStreams = 0;
  config.samplesPerFrame = 960;
  for (int channel = 0; channel < config.channelCount; ++channel) {
    config.mapping[channel] = static_cast<unsigned char>(channel);
  }

  int error = OPUS_OK;
  OpusMSEncoder* encoder = opus_multistream_encoder_create(
    48000, 6, 6, 0, config.mapping, OPUS_APPLICATION_AUDIO, &error);
  Check(encoder != nullptr && error == OPUS_OK, "create deterministic Opus encoder");

  std::vector<float> pcm(960 * 6);
  std::vector<unsigned char> opusPacket(8192);
  OpusDolbyTranscoder transcoder;
  Check(transcoder.Initialize(&config, 6, false, true),
    "initialize EMSS E-AC-3 transcoder");
  transcoder.SetUpmixEnabled(false);

  std::ofstream output(argv[1], std::ios::binary | std::ios::trunc);
  Check(output.good(), "open equivalence output");
  output.write("EMSSMX01", 8);
  uint32_t totalPackets = 0;

  for (int frame = 0; frame < 24; ++frame) {
    for (int sample = 0; sample < 960; ++sample) {
      for (int channel = 0; channel < 6; ++channel) {
        const double frequency = 190.0 + channel * 61.0;
        const double phase = (frame * 960 + sample) * frequency *
          6.283185307179586 / 48000.0;
        pcm[static_cast<size_t>(sample) * 6 + channel] =
          static_cast<float>(0.1 * std::sin(phase));
      }
    }
    const int size = opus_multistream_encode_float(
      encoder, pcm.data(), 960, opusPacket.data(),
      static_cast<opus_int32>(opusPacket.size()));
    Check(size > 0, "encode deterministic Opus packet");

    std::vector<std::vector<uint8_t>> encoded;
    Check(transcoder.Transcode(opusPacket.data(), size, encoded, false),
      "transcode with upmix disabled");
    for (const auto& packet : encoded) {
      WriteU32(output, static_cast<uint32_t>(packet.size()));
      output.write(reinterpret_cast<const char*>(packet.data()),
        static_cast<std::streamsize>(packet.size()));
      Check(output.good(), "write E-AC-3 access unit");
      ++totalPackets;
    }
  }

  WriteU32(output, totalPackets);
  output.close();
  transcoder.Cleanup();
  opus_multistream_encoder_destroy(encoder);
  Check(totalPackets > 0, "disabled route produced no E-AC-3 packets");
  std::printf("PASS: captured %u disabled-route E-AC-3 access units\n", totalPackets);
  return 0;
}
