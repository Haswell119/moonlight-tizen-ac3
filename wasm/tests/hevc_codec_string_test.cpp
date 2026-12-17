#include "hevc_codec_string.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

static std::vector<uint8_t> FromHex(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
  }
  return out;
}

static bool Check(const char* name, const std::string& spsHex, const char* expected) {
  const std::vector<uint8_t> nal = FromHex(spsHex);
  std::vector<uint8_t> annexB{0, 0, 0, 1};
  annexB.insert(annexB.end(), nal.begin(), nal.end());

  std::string actual;
  if (!moonlight::hevc::ExtractHevcSpsCodecStringFromAnnexB(
        annexB.data(), annexB.size(), actual)) {
    std::cerr << name << ": SPS rejected\n";
    return false;
  }
  if (actual != expected) {
    std::cerr << name << ": expected " << expected << ", got " << actual << "\n";
    return false;
  }
  std::cout << name << ": " << actual << "\n";
  return true;
}

static void AppendBits(std::vector<uint8_t>& out, size_t& bitCount,
                       uint64_t value, unsigned int count) {
  for (unsigned int i = 0; i < count; ++i, ++bitCount) {
    if (bitCount % 8 == 0) out.push_back(0);
    if ((value >> (count - i - 1)) & 1)
      out.back() |= static_cast<uint8_t>(1u << (7 - (bitCount % 8)));
  }
}

static bool CheckConstraintBytes(const char* name, uint64_t constraints, const char* expected) {
  // Minimal SPS prefix through general_level_idc; the parser only needs
  // general_profile_tier_level fields to construct the codec identifier.
  std::vector<uint8_t> nal{0x42, 0x01};
  std::vector<uint8_t> rbsp;
  size_t bitCount = 0;
  AppendBits(rbsp, bitCount, 0, 4);          // sps_video_parameter_set_id
  AppendBits(rbsp, bitCount, 0, 3);          // sps_max_sub_layers_minus1
  AppendBits(rbsp, bitCount, 1, 1);          // sps_temporal_id_nesting_flag
  AppendBits(rbsp, bitCount, 0, 2);          // general_profile_space
  AppendBits(rbsp, bitCount, 0, 1);          // general_tier_flag
  AppendBits(rbsp, bitCount, 1, 5);          // general_profile_idc
  AppendBits(rbsp, bitCount, 0, 32);         // general_profile_compatibility_flags
  AppendBits(rbsp, bitCount, constraints, 48); // general_constraint_indicator_flags
  AppendBits(rbsp, bitCount, 120, 8);        // general_level_idc
  nal.insert(nal.end(), rbsp.begin(), rbsp.end());

  std::vector<uint8_t> annexB{0, 0, 0, 1};
  annexB.insert(annexB.end(), nal.begin(), nal.end());

  std::string actual;
  if (!moonlight::hevc::ExtractHevcSpsCodecStringFromAnnexB(
        annexB.data(), annexB.size(), actual)) {
    std::cerr << name << ": synthetic SPS rejected\n";
    return false;
  }
  if (actual != expected) {
    std::cerr << name << ": expected " << expected << ", got " << actual << "\n";
    return false;
  }
  std::cout << name << ": " << actual << "\n";
  return true;
}

int main() {
  // Real SPS NAL units from Eyevinn/mp4ff hevc/sps_test.go.
  // Main 10, 960x540, Level 4.1.
  const bool main10 = Check(
    "Main10 960x540",
    "420101022000000300b0000003000003007ba0078200887db6718b92448053888892cf24a69272c9124922dc91aa48fca223ff000100016a02020201",
    "hev1.2.4.L123.B0");

  // Real HDR10 SPS NAL from the same upstream test vectors.
  const bool hdr10 = Check(
    "Main10 4K HDR",
    "420101022000000300b0000003000003009ca001e020021c4d8815ee4595602d4244024020",
    "hev1.2.4.L156.B0");

  // Real Main profile SPS with HRD timing information.
  const bool main = Check(
    "Main 4K HRD",
    "42010101400000030000030000030000030096a001e02002207c4e5ad290964b8c0404000003000400000300658017794400014fb1000004c4b3c40",
    "hev1.1.2.L150");

  const bool twoConstraintBytes = CheckConstraintBytes(
    "Two non-zero constraint bytes", 0xB02300000000ULL,
    "hev1.1.0.L120.B0.23");
  const bool threeConstraintBytes = CheckConstraintBytes(
    "Three non-zero constraint bytes", 0xB02340000000ULL,
    "hev1.1.0.L120.B0.23.40");
  const bool internalZeroConstraintByte = CheckConstraintBytes(
    "Internal zero constraint byte", 0xB00023000000ULL,
    "hev1.1.0.L120.B0.00.23");

  return main10 && hdr10 && main && twoConstraintBytes &&
         threeConstraintBytes && internalZeroConstraintByte ? 0 : 1;
}
