#include "moonlight_wasm.hpp"
#include "hevc_codec_string.hpp"

#include <cmath>
#include <algorithm>

#include <condition_variable>
#include <chrono>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>
#include <mutex>

#include <emscripten.h>
#include <http.h>
#include <cstdlib>
#include <cstring>

#include <h264_stream.h>

#include <assert.h>
#include <pthread.h>
#include <unistd.h>

#include "samsung/wasm/elementary_audio_track_config.h"
#include "samsung/wasm/emss_version_info.h"
#include "samsung/wasm/elementary_media_packet.h"
#include "samsung/wasm/elementary_video_track_config.h"
#include "samsung/html/html_media_element_listener.h"
#include "samsung/wasm/operation_result.h"

#define INITIAL_DECODE_BUFFER_LEN 1024 * 1024
#define MAX_SPS_EXTRA_SIZE 32

using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
using EmssReadyState = samsung::wasm::ElementaryMediaStreamSource::ReadyState;
using EmssOperationResult = samsung::wasm::OperationResult;
using EmssAsyncResult = samsung::wasm::OperationResult;
using HTMLAsyncResult = samsung::wasm::OperationResult;
using TimeStamp = samsung::wasm::Seconds;

static constexpr TimeStamp kFrameTimeMargin = 0.5ms;
static constexpr TimeStamp kPacingSpinTime = 1ms;
static constexpr TimeStamp kTimeWindow = 1s;
static constexpr uint32_t kSampleRate = 48000;

// Codec identifiers describe the ElementaryAudioTrack successfully registered with EMSS.
static constexpr int kAudioTrackCodecUnknown = 0;
static constexpr int kAudioTrackCodecPcm = 1;
static constexpr int kAudioTrackCodecOpus = 2;
static constexpr int kAudioTrackCodecAc3 = 3;
static constexpr int kAudioTrackCodecEac3 = 4;

// Maximum time to wait for a stage of media pipeline setup.
static constexpr std::chrono::milliseconds kMediaSetupTimeout{5000};

static uint32_t s_VideoFormat = 0;
static uint32_t s_Width = 0;
static uint32_t s_Height = 0;
static uint32_t s_Framerate = 0;
// Packed SPS codec identifier: profile_idc, constraint flags, level_idc.
static std::atomic<uint32_t> s_H264CodecId{0};

static std::vector<unsigned char> s_DecodeBuffer;

// HDR SEI messages persist within a HEVC coded video sequence. Track them so
// the fallback is not repeated when the original stream already supplied them.
static bool s_HevcMdcvAvailable = false;
static bool s_HevcCllAvailable = false;
static bool s_HevcHdrSeiInspectionFailed = false;
static bool s_HdrMetadataFallbackStatusLogged = false;
static bool s_HdrMetadataFallbackInspectionWarningLogged = false;

struct HevcHdrMetadataFallbackResult {
  bool inspected;
  bool mdcvAvailable;
  bool cllAvailable;
  bool insertedMdcv;
  bool insertedCll;
};

static bool FindAnnexBStartCode(
  const std::vector<unsigned char>& data,
  size_t dataLength,
  size_t searchFrom,
  size_t& startOffset,
  size_t& startCodeLength
) {
  if (dataLength > data.size()) {
    return false;
  }

  for (size_t i = searchFrom; i + 3 <= dataLength; ++i) {
    if (data[i] != 0 || data[i + 1] != 0) {
      continue;
    }

    if (i + 4 <= dataLength && data[i + 2] == 0 && data[i + 3] == 1) {
      startOffset = i;
      startCodeLength = 4;
      return true;
    }

    if (data[i + 2] == 1) {
      startOffset = i;
      startCodeLength = 3;
      return true;
    }
  }

  return false;
}

static bool ParseHevcSeiNal(
  const unsigned char* nal,
  size_t nalLength,
  bool& hasMdcv,
  bool& hasCll
) {
  if (nalLength < 3) {
    return false;
  }

  const unsigned int nalUnitType = (nal[0] >> 1) & 0x3F;
  if (nalUnitType != 39 && nalUnitType != 40) {
    return false;
  }

  // Convert the SEI payload from EBSP to RBSP.
  std::vector<unsigned char> rbsp;
  rbsp.reserve(nalLength - 2);
  unsigned int zeroCount = 0;

  for (size_t i = 2; i < nalLength; ++i) {
    const unsigned char value = nal[i];
    if (zeroCount >= 2 && value == 0x03 &&
        i + 1 < nalLength && nal[i + 1] <= 0x03) {
      zeroCount = 0;
      continue;
    }

    rbsp.push_back(value);
    zeroCount = value == 0 ? zeroCount + 1 : 0;
  }

  // Annex-B trailing_zero_8bits may follow rbsp_trailing_bits.
  while (!rbsp.empty() && rbsp.back() == 0) {
    rbsp.pop_back();
  }

  if (rbsp.empty() || rbsp.back() != 0x80) {
    return false;
  }

  const size_t payloadEnd = rbsp.size() - 1;
  size_t position = 0;

  const auto readSeiValue = [&rbsp, payloadEnd](
    size_t& cursor,
    size_t& value
  ) -> bool {
    value = 0;
    while (cursor < payloadEnd) {
      const unsigned int byteValue = rbsp[cursor++];
      if (value > std::numeric_limits<size_t>::max() - byteValue) {
        return false;
      }
      value += byteValue;
      if (byteValue != 0xFF) {
        return true;
      }
    }
    return false;
  };

  while (position < payloadEnd) {
    size_t payloadType = 0;
    size_t payloadSize = 0;
    if (!readSeiValue(position, payloadType) ||
        !readSeiValue(position, payloadSize) ||
        payloadSize > payloadEnd - position) {
      return false;
    }

    // HEVC SEI types corresponding to FFmpeg's mastering-display and
    // content-light AVFrame side data.
    if (payloadType == 137 && payloadSize >= 24) {
      hasMdcv = true;
    } else if (payloadType == 144 && payloadSize >= 4) {
      hasCll = true;
    }

    position += payloadSize;
  }

  return position == payloadEnd;
}

static void AppendSeiValue(std::vector<unsigned char>& rbsp, size_t value) {
  while (value >= 0xFF) {
    rbsp.push_back(0xFF);
    value -= 0xFF;
  }
  rbsp.push_back(static_cast<unsigned char>(value));
}


static void AppendBigEndian16(std::vector<unsigned char>& buffer, uint16_t value) {
  buffer.push_back(static_cast<unsigned char>(value >> 8));
  buffer.push_back(static_cast<unsigned char>(value));
}

static void AppendBigEndian32(std::vector<unsigned char>& buffer, uint32_t value) {
  buffer.push_back(static_cast<unsigned char>(value >> 24));
  buffer.push_back(static_cast<unsigned char>(value >> 16));
  buffer.push_back(static_cast<unsigned char>(value >> 8));
  buffer.push_back(static_cast<unsigned char>(value));
}

static std::vector<unsigned char> BuildHevcHdrSeiNal(
  const SS_HDR_METADATA& metadata,
  bool addMdcv,
  bool addCll
) {
  std::vector<unsigned char> rbsp;

  if (addMdcv) {
    // mastering_display_colour_volume (payloadType 137), 24-byte payload.
    AppendSeiValue(rbsp, 137);
    AppendSeiValue(rbsp, 24);

    // SS_HDR_METADATA stores RGB order; the HEVC MDCV SEI uses G, B, R.
    static const size_t kHevcPrimaryOrder[] = { 1, 2, 0 };
    for (const size_t index : kHevcPrimaryOrder) {
      AppendBigEndian16(rbsp, metadata.displayPrimaries[index].x);
      AppendBigEndian16(rbsp, metadata.displayPrimaries[index].y);
    }

    AppendBigEndian16(rbsp, metadata.whitePoint.x);
    AppendBigEndian16(rbsp, metadata.whitePoint.y);
    AppendBigEndian32(rbsp, metadata.maxDisplayLuminance);
    AppendBigEndian32(rbsp, metadata.minDisplayLuminance);
  }

  if (addCll) {
    // content_light_level_info (payloadType 144), 4-byte payload.
    AppendSeiValue(rbsp, 144);
    AppendSeiValue(rbsp, 4);
    AppendBigEndian16(rbsp, metadata.maxContentLightLevel);
    AppendBigEndian16(rbsp, metadata.maxFrameAverageLightLevel);
  }

  rbsp.push_back(0x80); // rbsp_trailing_bits

  // Annex-B prefix SEI NAL: type 39, layer_id 0, temporal_id_plus1 1.
  std::vector<unsigned char> nal = { 0x00, 0x00, 0x00, 0x01, 0x4E, 0x01 };
  unsigned int zeroCount = 0;
  for (const unsigned char value : rbsp) {
    if (zeroCount >= 2 && value <= 0x03) {
      nal.push_back(0x03);
      zeroCount = 0;
    }
    nal.push_back(value);
    zeroCount = value == 0 ? zeroCount + 1 : 0;
  }

  return nal;
}

static HevcHdrMetadataFallbackResult ApplyHevcHdrMetadataFallback(
  std::vector<unsigned char>& data,
  size_t& dataLength,
  const SS_HDR_METADATA& metadata,
  bool isIdr
) {
  HevcHdrMetadataFallbackResult result = { false, false, false, false, false };

  if (isIdr) {
    s_HevcMdcvAvailable = false;
    s_HevcCllAvailable = false;
    s_HevcHdrSeiInspectionFailed = false;
  }

  if (s_HevcHdrSeiInspectionFailed) {
    return result;
  }

  if (dataLength == 0 || dataLength > data.size()) {
    s_HevcHdrSeiInspectionFailed = true;
    return result;
  }

  size_t firstStartCodeOffset = 0;
  size_t firstStartCodeLength = 0;
  if (!FindAnnexBStartCode(data, dataLength, 0, firstStartCodeOffset, firstStartCodeLength)) {
    s_HevcHdrSeiInspectionFailed = true;
    return result;
  }

  bool foundMdcvInAccessUnit = false;
  bool foundCllInAccessUnit = false;
  size_t firstVclStartCodeOffset = std::numeric_limits<size_t>::max();
  size_t searchFrom = firstStartCodeOffset;

  while (searchFrom < dataLength) {
    size_t startCodeOffset = 0;
    size_t startCodeLength = 0;
    if (!FindAnnexBStartCode(data, dataLength, searchFrom, startCodeOffset, startCodeLength)) {
      break;
    }

    const size_t nalOffset = startCodeOffset + startCodeLength;
    if (nalOffset + 2 > dataLength) {
      s_HevcHdrSeiInspectionFailed = true;
      return result;
    }

    size_t nextStartCodeOffset = 0;
    size_t nextStartCodeLength = 0;
    const bool hasNextNal = FindAnnexBStartCode(
      data, dataLength, nalOffset + 2,
      nextStartCodeOffset, nextStartCodeLength);
    const size_t nalEnd = hasNextNal ? nextStartCodeOffset : dataLength;
    if (nalEnd < nalOffset + 2) {
      s_HevcHdrSeiInspectionFailed = true;
      return result;
    }

    const unsigned int nalUnitType = (data[nalOffset] >> 1) & 0x3F;

    if (nalUnitType == 39 || nalUnitType == 40) {
      if (!ParseHevcSeiNal(
            data.data() + nalOffset,
            nalEnd - nalOffset,
            foundMdcvInAccessUnit,
            foundCllInAccessUnit)) {
        // Fail closed for this coded video sequence if an existing SEI
        // cannot be parsed safely; otherwise a later fallback could duplicate it.
        s_HevcHdrSeiInspectionFailed = true;
        return result;
      }
    } else if (nalUnitType <= 31 &&
               firstVclStartCodeOffset == std::numeric_limits<size_t>::max()) {
      firstVclStartCodeOffset = startCodeOffset;
    }

    if (!hasNextNal) {
      break;
    }
    searchFrom = nextStartCodeOffset;
  }

  result.inspected = true;
  result.mdcvAvailable = s_HevcMdcvAvailable || foundMdcvInAccessUnit;
  result.cllAvailable = s_HevcCllAvailable || foundCllInAccessUnit;
  s_HevcMdcvAvailable = result.mdcvAvailable;
  s_HevcCllAvailable = result.cllAvailable;

  // Match Moonlight Qt's policy: supplement only absent metadata. An HEVC
  // MDCV SEI combines primaries and luminance, so both must be available.
  const bool metadataHasPrimaries = metadata.displayPrimaries[0].x != 0;
  const bool metadataHasMasteringLuminance = metadata.maxDisplayLuminance != 0;
  const bool canAddMdcv = metadataHasPrimaries && metadataHasMasteringLuminance;
  const bool canAddCll =
    metadata.maxContentLightLevel != 0 ||
    metadata.maxFrameAverageLightLevel != 0;

  const bool addMdcv = !s_HevcMdcvAvailable && canAddMdcv;
  const bool addCll = !s_HevcCllAvailable && canAddCll;

  if ((!addMdcv && !addCll) ||
      firstVclStartCodeOffset == std::numeric_limits<size_t>::max()) {
    return result;
  }

  const std::vector<unsigned char> seiNal =
    BuildHevcHdrSeiNal(metadata, addMdcv, addCll);

  data.insert(
    data.begin() + firstVclStartCodeOffset,
    seiNal.begin(),
    seiNal.end());
  dataLength += seiNal.size();

  if (addMdcv) {
    s_HevcMdcvAvailable = true;
    result.mdcvAvailable = true;
    result.insertedMdcv = true;
  }
  if (addCll) {
    s_HevcCllAvailable = true;
    result.cllAvailable = true;
    result.insertedCll = true;
  }

  return result;
}


static TimeStamp s_frameDuration;
static TimeStamp s_pktPts;

static TimeStamp s_ptsDiff;
static TimeStamp s_lastSec;

static std::chrono::time_point<std::chrono::steady_clock> s_firstAppend;
static std::chrono::time_point<std::chrono::steady_clock> s_lastTime;

static bool s_hasFirstFrame = false;
static bool s_FramePacingEnabled = false;

static uint32_t total_bytes = 0;
static int m_LastFrameNumber = 0;
static std::atomic<bool> s_PerformanceStatsCollecting{false};

// Fixed-size writable buffer used by FormatVideoStats().
static std::string s_StatString(2048, '\0');

static bool CalculateCaptureTimingLatencyUs(uint64_t hostTimestampUs,
                                            uint64_t clientTimestampUs,
                                            int64_t hostMinusClientOffsetUs,
                                            uint64_t* latencyUs) {
  if (latencyUs == nullptr || hostTimestampUs == 0) {
    return false;
  }

  uint64_t hostTimestampOnClientClockUs;
  if (hostMinusClientOffsetUs >= 0) {
    const uint64_t offsetUs = static_cast<uint64_t>(hostMinusClientOffsetUs);
    if (hostTimestampUs < offsetUs) {
      return false;
    }
    hostTimestampOnClientClockUs = hostTimestampUs - offsetUs;
  } else {
    // Avoid negating INT64_MIN directly.
    const uint64_t offsetMagnitudeUs =
      static_cast<uint64_t>(-(hostMinusClientOffsetUs + 1)) + 1;
    if (hostTimestampUs > std::numeric_limits<uint64_t>::max() - offsetMagnitudeUs) {
      return false;
    }
    hostTimestampOnClientClockUs = hostTimestampUs + offsetMagnitudeUs;
  }

  if (clientTimestampUs < hostTimestampOnClientClockUs) {
    return false;
  }

  *latencyUs = clientTimestampUs - hostTimestampOnClientClockUs;
  return true;
}

static VIDEO_STATS m_ActiveWndVideoStats;
static VIDEO_STATS m_LastWndVideoStats;
static RTP_AUDIO_FEC_STATS s_AudioFecWindowStats = {};
static RTP_AUDIO_FEC_STATS s_LastAudioFecStats = {};
static bool s_AudioFecStatsBaselineValid = false;

static uint32_t AudioFecCounterDelta(uint32_t current, uint32_t previous) {
  // A counter decrease means that the audio queue was reset during the session.
  return current >= previous ? current - previous : current;
}

static void UpdateAudioFecWindowStats(void) {
  s_AudioFecWindowStats = {};
  if (g_Instance == nullptr || !g_Instance->IsAudioBackendEnabled()) {
    s_LastAudioFecStats = {};
    s_AudioFecStatsBaselineValid = false;
    return;
  }

  RTP_AUDIO_FEC_STATS currentStats = {};
  LiGetRTPAudioFecStats(&currentStats);
  if (!s_AudioFecStatsBaselineValid) {
    s_LastAudioFecStats = currentStats;
    s_AudioFecStatsBaselineValid = true;
    return;
  }
  s_AudioFecWindowStats.recoveredPackets = AudioFecCounterDelta(currentStats.recoveredPackets, s_LastAudioFecStats.recoveredPackets);
  s_AudioFecWindowStats.failedBlocks = AudioFecCounterDelta(currentStats.failedBlocks, s_LastAudioFecStats.failedBlocks);
  s_AudioFecWindowStats.outOfOrderPackets = AudioFecCounterDelta(currentStats.outOfOrderPackets, s_LastAudioFecStats.outOfOrderPackets);
  s_LastAudioFecStats = currentStats;
}

MoonlightInstance::SourceListener::SourceListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::SourceListener::OnSourceOpen() {
  ClLogMessage("EMSS::OnOpen\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kOpen;
  m_Instance->m_EmssStateChanged.notify_all();
}

void MoonlightInstance::SourceListener::OnSourceOpenPending() {
  ClLogMessage("EMSS::OnOpenPending\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kOpenPending;
  m_Instance->m_EmssStateChanged.notify_all();
}

void MoonlightInstance::SourceListener::OnSourceClosed() {
  ClLogMessage("EMSS::OnClosed\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_EmssReadyState = EmssReadyState::kClosed;
  m_Instance->m_SourceClosed.store(true, std::memory_order_release);
  m_Instance->m_SourceClosedCV.notify_all();
  m_Instance->m_EmssStateChanged.notify_all();
}

MoonlightInstance::AudioTrackListener::AudioTrackListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::AudioTrackListener::OnTrackOpen() {
  ClLogMessage("AUDIO ElementaryMediaTrack::OnTrackOpen\n");
  const auto activeMode = m_Instance->m_AudioTrack.GetActiveDecodingMode();
  const int activeDecodingMode = !activeMode ? 0 :
    (*activeMode == samsung::wasm::ElementaryMediaTrack::ActiveDecodingMode::kHardware ? 1 : 2);
  m_Instance->m_AudioTrackDecodingMode.store(activeDecodingMode);
  const bool emssHardwareActive = activeDecodingMode == 1;
  if (m_Instance->m_OpusToDolbyTranscode.load()) {
    // FFmpeg has already transformed the host Opus stream into Dolby.
    // The path is software-processed regardless of EMSS's output decoder mode.
    m_Instance->m_DolbyHardwareActive.store(false);
    ClLogMessage("Opus-to-Dolby fallback: %s output track opened; active decoder mode=%s\n",
      kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (m_Instance->m_OpusPassthrough.load()) {
    m_Instance->m_OpusHardwareActive.store(emssHardwareActive);
    ClLogMessage("Opus passthrough: track opened; active decoder mode=%s\n",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
    const bool hardwareActive = !m_Instance->m_DolbySoftwareDecode.load() && emssHardwareActive;
    m_Instance->m_DolbyHardwareActive.store(hardwareActive);
    const char* decoderMode = m_Instance->m_DolbySoftwareDecode.load()
      ? "Software (FFmpeg)"
      : (hardwareActive ? "Hardware" : "Software/unknown");
    ClLogMessage("Dolby audio: track opened; active decoder mode=%s\n", decoderMode);
  } else {
    m_Instance->m_OpusHardwareActive.store(false);
    m_Instance->m_DolbyHardwareActive.store(false);
  }
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioStarted = true;
  m_Instance->m_EmssAudioStateChanged.notify_all();
}

void MoonlightInstance::AudioTrackListener::OnTrackClosed(EmssTrackCloseReason reason) {
  const char* reasonName = "unknown";
  switch (reason) {
    case EmssTrackCloseReason::kSourceClosed: reasonName = "source-closed"; break;
    case EmssTrackCloseReason::kSourceError: reasonName = "source-error"; break;
    case EmssTrackCloseReason::kSourceDetached: reasonName = "source-detached"; break;
    case EmssTrackCloseReason::kSourceSuspended: reasonName = "source-suspended"; break;
    case EmssTrackCloseReason::kTrackDisabled: reasonName = "track-disabled"; break;
    case EmssTrackCloseReason::kTrackEnded: reasonName = "track-ended"; break;
    case EmssTrackCloseReason::kTrackSeeking: reasonName = "track-seeking"; break;
    case EmssTrackCloseReason::kUnknown: reasonName = "unknown"; break;
  }
  ClLogMessage("AUDIO ElementaryMediaTrack::OnTrackClosed (reason=%s, value=%d)\\n",
    reasonName, static_cast<int>(reason));
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioStarted = false;
  m_Instance->m_OpusHardwareActive.store(false);
  m_Instance->m_DolbyHardwareActive.store(false);
  m_Instance->m_DolbySoftwareDecode.store(false);
  m_Instance->m_OpusSoftwareDecode.store(false);
  m_Instance->m_AudioTrackCodec.store(kAudioTrackCodecUnknown);
  m_Instance->m_AudioTrackChannels.store(0);
  m_Instance->m_AudioTrackDecodingMode.store(0);
}

void MoonlightInstance::AudioTrackListener::OnSessionIdChanged(samsung::wasm::SessionId new_session_id) {
  ClLogMessage("AUDIO ElementaryMediaTrack::OnSessionIdChanged\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_AudioSessionId.store(new_session_id);
}

MoonlightInstance::VideoTrackListener::VideoTrackListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::VideoTrackListener::OnTrackOpen() {
  ClLogMessage("VIDEO ElementaryMediaTrack::OnTrackOpen\n");
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    if (m_Instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
      ClLogMessage("VIDEO ElementaryMediaTrack::OnTrackOpen ignored after bootstrap cancellation\n");
      return;
    }
    m_Instance->m_VideoStarted = true;
    m_Instance->m_EmssVideoStateChanged.notify_all();
  }

  if (m_Instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
    return;
  }
  LiRequestIdrFrame();
}

void MoonlightInstance::VideoTrackListener::OnTrackClosed(EmssTrackCloseReason reason) {
  const char* reasonName = "unknown";
  switch (reason) {
    case EmssTrackCloseReason::kSourceClosed: reasonName = "source-closed"; break;
    case EmssTrackCloseReason::kSourceError: reasonName = "source-error"; break;
    case EmssTrackCloseReason::kSourceDetached: reasonName = "source-detached"; break;
    case EmssTrackCloseReason::kSourceSuspended: reasonName = "source-suspended"; break;
    case EmssTrackCloseReason::kTrackDisabled: reasonName = "track-disabled"; break;
    case EmssTrackCloseReason::kTrackEnded: reasonName = "track-ended"; break;
    case EmssTrackCloseReason::kTrackSeeking: reasonName = "track-seeking"; break;
    case EmssTrackCloseReason::kUnknown: reasonName = "unknown"; break;
  }
  ClLogMessage("VIDEO ElementaryMediaTrack::OnTrackClosed (reason=%s, value=%d)\n",
    reasonName, static_cast<int>(reason));
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    m_Instance->m_VideoStarted = false;
  }
  if (reason == EmssTrackCloseReason::kSourceError) {
    PostToJs("VideoTrackCloseErrorMsg: The media source closed because of an error.");
  }
}

MoonlightInstance::MediaElementListener::MediaElementListener(
  MoonlightInstance* instance
) : m_Instance(instance) {}

void MoonlightInstance::MediaElementListener::OnCanPlay() {
  ClLogMessage("HTMLMediaElement::OnCanPlay\n");
}

void MoonlightInstance::MediaElementListener::OnError(
  samsung::html::MediaError errorCode, const char* errorMessage
) {
  const int numericErrorCode = static_cast<int>(errorCode);
  const std::string detail = errorMessage ? errorMessage : "";
  // Detaching the already-closed EMSS source clears the persistent media element.
  // Tizen reports that empty-source transition as a format error; it is not a
  // playback failure and must not be forwarded as one after the source is detached.
  if (numericErrorCode == 4 && !m_Instance->m_SourceAttached.load()) {
    ClLogMessage("HTMLMediaElement::OnError ignored after EMSS source detach (code=%d): %s\n",
      numericErrorCode, detail.c_str());
    return;
  }
  ClLogMessage("HTMLMediaElement::OnError (code=%d): %s\n",
    numericErrorCode, detail.c_str());
  // Samsung owns errorMessage and its lifetime ends when this callback returns.
  // Copy it into the JS message immediately; the UI will display it only after teardown.
  PostToJs("MediaPipelineErrorMsg: " + std::to_string(numericErrorCode) + "|" + detail);
}

void MoonlightInstance::VideoTrackListener::OnSessionIdChanged(samsung::wasm::SessionId new_session_id) {
  ClLogMessage("VIDEO ElementaryMediaTrack::OnSessionIdChanged\n");
  std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
  m_Instance->m_VideoSessionId.store(new_session_id);
}

void MoonlightInstance::DidChangeFocus(bool got_focus) {
  // Request an IDR frame to dump the frame queue that may have
  // built up from the GL pipeline being stalled.
  if (got_focus) {
    LiRequestIdrFrame();
  }
}

static bool ExtractH264SpsCodecParameters(
  PDECODE_UNIT decodeUnit,
  uint8_t& profileIdc,
  uint8_t& constraintFlags,
  uint8_t& levelIdc
) {
  if (decodeUnit == nullptr || decodeUnit->frameType != FRAME_TYPE_IDR) {
    return false;
  }

  for (PLENTRY entry = decodeUnit->bufferList; entry != nullptr; entry = entry->next) {
    if (entry->bufferType != BUFFER_TYPE_SPS || entry->data == nullptr || entry->length <= 0) {
      continue;
    }

    const auto* bytes = reinterpret_cast<const uint8_t*>(entry->data);
    const size_t length = static_cast<size_t>(entry->length);
    size_t nalOffset = 0;
    bool foundStartCode = false;

    for (size_t i = 0; i + 3 <= length; ++i) {
      if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
        nalOffset = i + 3;
        foundStartCode = true;
        break;
      }
      if (i + 4 <= length && bytes[i] == 0 && bytes[i + 1] == 0 &&
          bytes[i + 2] == 0 && bytes[i + 3] == 1) {
        nalOffset = i + 4;
        foundStartCode = true;
        break;
      }
    }

    if (!foundStartCode || nalOffset + 4 > length ||
        (bytes[nalOffset] & 0x1F) != 7) {
      return false;
    }

    profileIdc = bytes[nalOffset + 1];
    constraintFlags = bytes[nalOffset + 2];
    levelIdc = bytes[nalOffset + 3];
