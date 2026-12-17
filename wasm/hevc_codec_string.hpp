#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace moonlight {
namespace hevc {

class HevcBitReader {
public:
  explicit HevcBitReader(const std::vector<uint8_t>& data) : data_(data) {}
  bool Read(unsigned int count, uint64_t& value) {
    if (count > 64 || bit_ > data_.size() * 8 || count > data_.size() * 8 - bit_) return false;
    value = 0;
    for (unsigned int i = 0; i < count; ++i, ++bit_)
      value = (value << 1) | ((data_[bit_ / 8] >> (7 - bit_ % 8)) & 1);
    return true;
  }
private:
  const std::vector<uint8_t>& data_;
  size_t bit_ = 0;
};

static uint32_t ReverseHevcCompatibilityFlags(uint32_t v) {
  v = ((v & 0x55555555u) << 1) | ((v >> 1) & 0x55555555u);
  v = ((v & 0x33333333u) << 2) | ((v >> 2) & 0x33333333u);
  v = ((v & 0x0F0F0F0Fu) << 4) | ((v >> 4) & 0x0F0F0F0Fu);
  v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
  return (v << 16) | (v >> 16);
}

static bool ExtractHevcSpsCodecStringFromAnnexB(const uint8_t* p, size_t n, std::string& codec) {
  if (!p || n < 5) return false;
    size_t off = 0;
    for (size_t i = 0; i + 3 <= n; ++i) {
      if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) { off = i+3; break; }
      if (i+4 <= n && p[i] == 0 && p[i+1] == 0 && p[i+2] == 0 && p[i+3] == 1) { off = i+4; break; }
    }
    if (off == 0 || off + 3 > n || ((p[off] >> 1) & 0x3F) != 33) return false;

    std::vector<uint8_t> rbsp;
    rbsp.reserve(n - off - 2);
    unsigned int zeros = 0;
    for (size_t i = off + 2; i < n; ++i) {
      uint8_t b = p[i];
      if (zeros >= 2 && b == 3) { zeros = 0; continue; }
      rbsp.push_back(b);
      zeros = b == 0 ? zeros + 1 : 0;
    }

    HevcBitReader bits(rbsp);
    uint64_t v = 0, profileSpace = 0, tier = 0, profile = 0;
    uint64_t compat = 0, constraints = 0, level = 0;
    if (!bits.Read(4, v) || !bits.Read(3, v)) return false;
    const uint64_t maxSubLayersMinus1 = v;
    if (maxSubLayersMinus1 > 6 || !bits.Read(1, v) ||
        !bits.Read(2, profileSpace) || !bits.Read(1, tier) ||
        !bits.Read(5, profile) || !bits.Read(32, compat) ||
        !bits.Read(48, constraints) || !bits.Read(8, level) ||
        profile == 0 || level == 0) return false;

    char compatText[16];
    std::snprintf(compatText, sizeof(compatText), "%X",
      ReverseHevcCompatibilityFlags(static_cast<uint32_t>(compat)));
    uint8_t constraintBytes[6];
    for (int i = 0; i < 6; ++i)
      constraintBytes[i] = static_cast<uint8_t>((constraints >> (40 - 8*i)) & 0xFF);
    int constraintLen = 6;
    while (constraintLen && constraintBytes[constraintLen-1] == 0) --constraintLen;
    std::string constraintText;
    for (int i = 0; i < constraintLen; ++i) {
      char byteText[3];
      std::snprintf(byteText, sizeof(byteText), "%02X", constraintBytes[i]);
      if (i != 0) constraintText += ".";
      constraintText += byteText;
    }

    char space = profileSpace ? static_cast<char>('A' + profileSpace - 1) : '\0';
    char out[96];
    std::snprintf(out, sizeof(out), "hev1.%s%llu.%s.%c%llu%s%s",
      space ? std::string(1, space).c_str() : "",
      static_cast<unsigned long long>(profile), compatText, tier ? 'H' : 'L',
      static_cast<unsigned long long>(level), constraintLen ? "." : "", constraintText.c_str());
    codec = out;
  return true;
}


} // namespace hevc
} // namespace moonlight
