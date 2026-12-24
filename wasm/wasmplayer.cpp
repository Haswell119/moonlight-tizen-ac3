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
// One queued frame is normal while the pacer waits; more is a standing delay.
static constexpr int kMaxPacedBacklogFrames = 1;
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
// Normalized codec descriptor populated only from the received SPS/Sequence Header.
static std::atomic<uint32_t> s_VideoCodecFamily{0}; // 1=H.264, 2=HEVC, 3=AV1
static std::atomic<uint32_t> s_VideoProfileIdc{0};
static std::atomic<uint32_t> s_VideoLevelIdc{0};
static std::atomic<uint32_t> s_VideoBitDepth{0};
// Retained for the H.264 SPS constraint flags used to identify level 1b.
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
    // The SEI counts both luminances in 0.0001 cd/m2. The host reports the
    // minimum in that unit already, but the maximum in whole nits.
    AppendBigEndian32(rbsp, static_cast<uint32_t>(metadata.maxDisplayLuminance) * 10000u);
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
    // FFmpeg adapts the input codec, but EMSS still owns the output decoder.
    m_Instance->m_DolbyHardwareActive.store(emssHardwareActive);
    ClLogMessage("Opus-to-Dolby transcode: %s output track opened; active EMSS decoder mode=%s\n",
      kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (m_Instance->m_OpusPassthrough.load()) {
    m_Instance->m_OpusHardwareActive.store(emssHardwareActive);
    ClLogMessage("Opus passthrough: track opened; active decoder mode=%s\n",
      emssHardwareActive ? "Hardware" : "Software/unknown");
  } else if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
    m_Instance->m_DolbyHardwareActive.store(emssHardwareActive);
    ClLogMessage("Dolby audio: track opened; active EMSS decoder mode=%s\n",
      emssHardwareActive ? "Hardware" : "Software/unknown");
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
  ClLogMessage("AUDIO ElementaryMediaTrack::OnTrackClosed (reason=%s, value=%d)\n",
    reasonName, static_cast<int>(reason));
  bool trackWasStarted = false;
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    trackWasStarted = m_Instance->m_AudioStarted.exchange(false, std::memory_order_acq_rel);
    m_Instance->m_OpusHardwareActive.store(false);
    m_Instance->m_DolbyHardwareActive.store(false);
    m_Instance->m_DolbySoftwareDecode.store(false);
    m_Instance->m_OpusSoftwareDecode.store(false);
    m_Instance->m_AudioTrackCodec.store(kAudioTrackCodecUnknown);
    m_Instance->m_AudioTrackChannels.store(0);
    m_Instance->m_AudioTrackDecodingMode.store(0);
  }
  if (reason == EmssTrackCloseReason::kSourceClosed) {
    m_Instance->ReportUnexpectedEmssSourceClose("audio", trackWasStarted);
  }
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
  bool trackWasStarted = false;
  {
    std::unique_lock<std::mutex> lock(m_Instance->m_Mutex);
    trackWasStarted = m_Instance->m_VideoStarted.exchange(false, std::memory_order_acq_rel);
  }
  if (reason == EmssTrackCloseReason::kSourceClosed) {
    m_Instance->ReportUnexpectedEmssSourceClose("video", trackWasStarted);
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

    // The low two bits are reserved_zero_2bits in the SPS constraint byte.
    return profileIdc != 0 && levelIdc != 0 && (constraintFlags & 0x03) == 0;
  }

  return false;
}


static bool ExtractHevcSpsCodecString(PDECODE_UNIT unit, std::string& codec) {
  if (!unit || unit->frameType != FRAME_TYPE_IDR) return false;
  for (PLENTRY e = unit->bufferList; e; e = e->next) {
    if (e->bufferType != BUFFER_TYPE_SPS || !e->data || e->length < 5) continue;
    if (moonlight::hevc::ExtractHevcSpsCodecStringFromAnnexB(
          reinterpret_cast<const uint8_t*>(e->data),
          static_cast<size_t>(e->length), codec)) {
      return true;
    }
  }
  return false;
}


class Av1Bits {
  const uint8_t* p; size_t n; size_t bit = 0;
public:
  Av1Bits(const uint8_t* data, size_t size) : p(data), n(size) {}
  bool read(unsigned count, uint32_t& v) {
    if (count > 32 || bit > n*8 || count > n*8-bit) return false;
    v=0; for(unsigned i=0;i<count;++i,++bit) v=(v<<1)|((p[bit/8]>>(7-bit%8))&1);
    return true;
  }
  bool skip(unsigned count) { uint32_t v; while(count>32){if(!read(32,v))return false;count-=32;} return read(count,v); }
  bool flag(bool& v) { uint32_t b; if(!read(1,b))return false; v=b!=0; return true; }
  bool uvlc(uint32_t& v) {
    unsigned z=0; uint32_t b=0;
    while(z<32){if(!read(1,b))return false;if(b)break;++z;}
    if(z==32){v=UINT32_MAX;return true;}
    uint32_t suffix=0; if(z&&!read(z,suffix))return false;
    v=((1u<<z)-1u)+suffix; return true;
  }
};

static bool ReadAv1Leb(const std::vector<uint8_t>& d,size_t& pos,size_t& value) {
  value=0;
  for(unsigned i=0;i<8;++i){if(pos>=d.size())return false;uint8_t b=d[pos++];
    if((i==7&&(b&0xFE))||(sizeof(size_t)==4&&i>=5&&(b&0x7F)))return false;
    value|=static_cast<size_t>(b&0x7F)<<(i*7);
    if(!(b&0x80))return true;
  }
  return false;
}

static bool ParseAv1SequenceHeader(const uint8_t* p,size_t n,std::string& codec) {
  Av1Bits b(p,n); uint32_t profile=0,level=0,tier=0;
  bool still=false,reduced=false;
  if(!b.read(3,profile)||profile>2||!b.flag(still)||!b.flag(reduced))return false;
  bool decoderModel=false,initialDelay=false; uint32_t delayLen=0;
  if(reduced){if(!b.read(5,level))return false;if(level>7&&!b.read(1,tier))return false;}
  else {
    bool timing=false;
    if(!b.flag(timing))return false;
    if(timing){
      uint32_t ignored=0;bool equal=false;
      if(!b.skip(64)||!b.flag(equal)||(equal&&!b.uvlc(ignored)))return false;
    }
    if(!b.flag(decoderModel))return false;
    if(decoderModel){if(!b.read(5,delayLen)||!b.skip(42))return false;++delayLen;}
    if(!b.flag(initialDelay))return false;
    uint32_t count=0;if(!b.read(5,count))return false;
    for(uint32_t i=0;i<=count;++i){
      uint32_t op=0,l=0;bool present=false;
      if(!b.read(12,op)||!b.read(5,l))return false;
      if(i==0){level=l;if(level>7&&!b.read(1,tier))return false;}
      else if(l>7&&!b.skip(1))return false;
      if(decoderModel){if(!b.flag(present)||(present&&!b.skip(delayLen*2+1)))return false;}
      if(initialDelay){if(!b.flag(present)||(present&&!b.skip(4)))return false;}
    }
  }
  uint32_t wb=0,hb=0;
  if(!b.read(4,wb)||!b.read(4,hb)||!b.skip(wb+1)||!b.skip(hb+1))return false;
  if(!reduced){bool ids=false;if(!b.flag(ids)||(ids&&!b.skip(7)))return false;}
  bool use128=false,filter=false,edge=false;
  if(!b.flag(use128)||!b.flag(filter)||!b.flag(edge))return false;
  bool order=false;
  if(!reduced){
    bool ii=false,mc=false,wm=false,df=false;
    if(!b.flag(ii)||!b.flag(mc)||!b.flag(wm)||!b.flag(df)||!b.flag(order))return false;
    if(order&&!b.skip(2))return false;
    bool choose=false;uint32_t force=0;
    if(!b.flag(choose))return false;
    if(choose){
      // AV1 assigns SELECT_SCREEN_CONTENT_TOOLS (2) when the decoder chooses.
      force=2;
    }
    else if(!b.read(1,force))return false;
    if(force>0){
      bool chooseInt=false;
      if(!b.flag(chooseInt)||(!chooseInt&&!b.skip(1)))return false;
    }
    if(order&&!b.skip(3))return false;
  }
  if(!b.skip(3))return false;
  bool high=false,twelve=false,mono=false;
  if(!b.flag(high))return false;
  if(profile==2&&high&&!b.flag(twelve))return false;
  uint32_t depth=twelve?12:(high?10:8);
  if(profile!=1&&!b.flag(mono))return false;
  bool desc=false;uint32_t prim=2,transfer=2,matrix=2;
  if(!b.flag(desc)||(desc&&(!b.read(8,prim)||!b.read(8,transfer)||!b.read(8,matrix))))return false;
  uint32_t sx=0,sy=0,position=0;
  bool fullRange=false;
  if(mono){
    if(!b.flag(fullRange))return false;
    sx=sy=1;
    if(!b.skip(1))return false;
  }
  else if(prim==1&&transfer==13&&matrix==0){
    fullRange=true;
    if(!b.skip(1))return false;
  }
  else {
    if(!b.flag(fullRange))return false;
    if(profile==0)sx=sy=1;
    else if(profile==1)sx=sy=0;
    else if(depth==12){if(!b.read(1,sx)||(sx&&!b.read(1,sy)))return false;}
    else {sx=1;sy=0;}
    if(sx&&sy&&!b.read(2,position))return false;
    if(!b.skip(1))return false;
  }
  char out[96];
  std::snprintf(out,sizeof(out),
    "av01.%u.%02u%c.%02u.%u.%u%u%u.%02u.%02u.%02u.%u",
    profile,level,tier?'H':'M',depth,mono?1u:0u,
    sx,sy,position,prim,transfer,matrix,fullRange?1u:0u);
  codec=out; return true;
}

static bool ExtractAv1SequenceHeaderCodecString(PDECODE_UNIT unit,std::string& codec) {
  if(!unit||!unit->bufferList)return false;
  std::vector<uint8_t> data;
  for(PLENTRY e=unit->bufferList;e;e=e->next){
    if(!e->data||e->length<=0)continue;
    const auto* p=reinterpret_cast<const uint8_t*>(e->data);
    data.insert(data.end(),p,p+e->length);
  }
  size_t pos=0;
  while(pos<data.size()){
    uint8_t h=data[pos++];
    if((h&0x80)||(h&1))return false;
    uint8_t type=(h>>3)&15;bool ext=(h&4)!=0,hasSize=(h&2)!=0;
    if(ext){if(pos>=data.size())return false;++pos;}
    size_t size=data.size()-pos;
    if(hasSize&&!ReadAv1Leb(data,pos,size))return false;
    if(size>data.size()-pos)return false;
    if(type==1)return ParseAv1SequenceHeader(data.data()+pos,size,codec);
    pos+=size;if(!hasSize)break;
  }
  return false;
}

int MoonlightInstance::StartupEmssVideoTrack(
  int videoFormat, int width, int height, int redrawRate,
  uint8_t h264ProfileIdc, uint8_t h264ConstraintFlags, uint8_t h264LevelIdc,
  const std::string& hevcCodecString,
  const std::string& av1CodecString
) {
  const auto emssVersionInfo = samsung::wasm::EmssVersionInfo::Create();
  const bool supportsAsyncAddTrack = emssVersionInfo.has_decoding_mode;

  {
    const char* baseMimeType = "video/mp4";
    std::string hevcMimeType;
    std::string av1MimeType;
    const bool isH264 = (videoFormat & VIDEO_FORMAT_H264) != 0;
    const char* videoCodecName =
      isH264 ? "H.264" :
      (videoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10)) ? "HEVC" :
      (videoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10)) ? "AV1" : "unknown";

    if (isH264) {
      if (h264LevelIdc == 0) {
        ClLogMessage("The first H.264 IDR did not provide a valid SPS codec identifier\n");
        return -1;
      }
    } else if (videoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10)) {
      if (hevcCodecString.empty()) {
        ClLogMessage("The first HEVC IDR did not provide a valid SPS profile_tier_level\n");
        return -1;
      }
      hevcMimeType = std::string("video/mp4; codecs=\"") + hevcCodecString + "\"";
      baseMimeType = hevcMimeType.c_str();
      ClLogMessage("Declaring HEVC SPS codec identifier %s in EMSS MIME\n", hevcCodecString.c_str());
    } else if (videoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10)) {
      if (av1CodecString.empty()) {
        ClLogMessage("The first AV1 frame did not provide a valid Sequence Header OBU\n");
        return -1;
      }
      av1MimeType = std::string("video/mp4; codecs=\"") + av1CodecString + "\"";
      baseMimeType = av1MimeType.c_str();
      ClLogMessage("Declaring AV1 Sequence Header codec identifier %s in EMSS MIME\n", av1CodecString.c_str());
    } else if (!isH264) {
      ClLogMessage("Failed to select video codec profile (videoFormat=0x%x)\n", videoFormat);
      return -1;
    }

    auto reportVideoTrackAddFailure = [&](EmssOperationResult result,
                                          const char* failedMimeType,
                                          int failedFramerate) -> int {
      const int operationResult = static_cast<int>(result);
      if (result == EmssOperationResult::kNotSupported) {
        PostToJs(std::string("VideoTrackNotSupportedMsg: ") + videoCodecName + "|" +
          failedMimeType + "|" + std::to_string(width) + "|" + std::to_string(height) + "|" +
          std::to_string(failedFramerate) + "|" + std::to_string(operationResult));
        return ERROR_VIDEO_TRACK_NOT_SUPPORTED;
      }

      const char* invalidConfigResult = nullptr;
      switch (result) {
        case EmssOperationResult::kConfigInvalidCodec:
        case EmssOperationResult::kConfigInvalidFramerate:
        case EmssOperationResult::kConfigInvalidResolution:
        case EmssOperationResult::kConfigInvalidMimeType:
        case EmssOperationResult::kConfigInvalid:
          invalidConfigResult = result == EmssOperationResult::kConfigInvalidCodec ? "kConfigInvalidCodec" :
            result == EmssOperationResult::kConfigInvalidFramerate ? "kConfigInvalidFramerate" :
            result == EmssOperationResult::kConfigInvalidResolution ? "kConfigInvalidResolution" :
            result == EmssOperationResult::kConfigInvalidMimeType ? "kConfigInvalidMimeType" :
            "kConfigInvalid";
          break;
        default:
          break;
      }
      if (invalidConfigResult) {
        PostToJs(std::string("VideoTrackConfigInvalidMsg: ") + invalidConfigResult + "|" +
          videoCodecName + "|" + failedMimeType + "|" + std::to_string(width) + "|" +
          std::to_string(height) + "|" + std::to_string(failedFramerate) + "|" +
          std::to_string(operationResult));
      } else {
        PostToJs(std::string("VideoTrackAddFailedMsg: ") + videoCodecName + "|" +
          failedMimeType + "|" + std::to_string(width) + "|" + std::to_string(height) + "|" +
          std::to_string(failedFramerate) + "|" + std::to_string(operationResult));
      }
      return ERROR_VIDEO_TRACK_ADD_FAILED;
    };

    auto tryAddVideoTrack = [&](const char* mimeType, int framerate,
                                EmssOperationResult& addResult) -> int {
      const samsung::wasm::ElementaryVideoTrackConfig videoTrackConfig {
        mimeType,
        {},
        samsung::wasm::DecodingMode::kHardware,
        static_cast<uint32_t>(width),
        static_cast<uint32_t>(height),
        static_cast<uint32_t>(framerate),
        1,
      };

      if (supportsAsyncAddTrack) {
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          g_Instance->m_VideoTrackAddCompleted = false;
          g_Instance->m_VideoTrackAddResult = -1;
        }

        auto request = g_Instance->m_Source->AddTrack(
          videoTrackConfig,
          [instance = g_Instance](
            EmssOperationResult result,
            samsung::wasm::ElementaryMediaTrack track
          ) {
            {
              std::lock_guard<std::mutex> lock(instance->m_Mutex);
              instance->m_VideoTrackAddResult = static_cast<int>(result);
              if (result == EmssOperationResult::kSuccess) {
                instance->m_VideoTrack = std::move(track);
                instance->m_VideoTrack.SetListener(&instance->m_VideoTrackListener);
              }
              instance->m_VideoTrackAddCompleted = true;
            }
            instance->m_EmssVideoTrackAdded.notify_all();
          }
        );

        if (!request) {
          addResult = request.operation_result;
          return 1;
        }

        if (!g_Instance->WaitFor(&g_Instance->m_EmssVideoTrackAdded, [] {
          return g_Instance->m_VideoTrackAddCompleted;
        }, kMediaSetupTimeout)) {
          return 2; // Fatal setup wait failure; do not retry an unresolved AddTrack.
        }

        int operationResult;
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          operationResult = g_Instance->m_VideoTrackAddResult;
        }
        addResult = static_cast<EmssOperationResult>(operationResult);
        return addResult == EmssOperationResult::kSuccess ? 0 : 1;
      }

      auto result = g_Instance->m_Source->AddTrack(videoTrackConfig);
      addResult = result.operation_result;
      if (!result) {
        return 1;
      }
      g_Instance->m_VideoTrack = std::move(*result);
      g_Instance->m_VideoTrack.SetListener(&g_Instance->m_VideoTrackListener);
      return 0;
    };

    std::vector<int> framerateAttempts = { redrawRate };
    if (isH264) {
      // The settings menu exposes 30 and 60 FPS by default, plus 90/120/144
      // when "Unlock all FPS" is enabled. Try only choices below the request.
      static constexpr int kAvailableFramerates[] = { 144, 120, 90, 60, 30 };
      for (const int candidate : kAvailableFramerates) {
        if (candidate < redrawRate) {
          framerateAttempts.push_back(candidate);
        }
      }
    }

    std::vector<uint8_t> levelAttempts = { h264LevelIdc };
    if (isH264) {
      // Standard H.264 level_idc values, ordered from highest to lowest.
      static constexpr uint8_t kH264LevelsDescending[] = {
        0x3E, 0x3D, 0x3C, 0x34, 0x33, 0x32, 0x2A, 0x29, 0x28,
        0x20, 0x1F, 0x1E, 0x16, 0x15, 0x14, 0x0D, 0x0C, 0x0B, 0x0A
      };
      for (const uint8_t candidate : kH264LevelsDescending) {
        if (candidate < h264LevelIdc) {
          levelAttempts.push_back(candidate);
        }
      }
    }

    EmssOperationResult lastAddResult = EmssOperationResult::kNotSupported;
    int fatalSetupError = 0;
    std::string lastAttemptMimeType;
    int lastAttemptFramerate = redrawRate;
    bool trackAdded = false;

    // First attempt is always the exact SPS codec identifier and requested FPS.
    // After rejection, try every lower level at that FPS before lowering FPS.
    for (const int attemptFramerate : framerateAttempts) {
      const size_t levelsToTry = isH264 ? levelAttempts.size() : 1;
      for (size_t levelIndex = 0; levelIndex < levelsToTry; ++levelIndex) {
        const uint8_t attemptLevel = isH264 ? levelAttempts[levelIndex] : h264LevelIdc;
        std::string attemptMimeType;
        if (isH264) {
          char codecString[64];
          std::snprintf(codecString, sizeof(codecString),
            "video/mp4; codecs=\"avc1.%02X%02X%02X\"",
            h264ProfileIdc, h264ConstraintFlags, attemptLevel);
          attemptMimeType = codecString;
        } else {
          attemptMimeType = baseMimeType;
        }

        lastAttemptMimeType = attemptMimeType;
        lastAttemptFramerate = attemptFramerate;
        ClLogMessage(
          "Trying EMSS video track: %s, %dx%d at %d FPS\n",
          attemptMimeType.c_str(), width, height, attemptFramerate);

        const int attemptResult = tryAddVideoTrack(
          attemptMimeType.c_str(), attemptFramerate, lastAddResult);
        if (attemptResult == 0) {
          trackAdded = true;
          ClLogMessage(
            "EMSS accepted video track: %s, %dx%d at %d FPS\n",
            attemptMimeType.c_str(), width, height, attemptFramerate);
          break;
        }
        if (attemptResult == 2) {
          fatalSetupError = MediaSetupWaitFailed("video track registration");
          return fatalSetupError;
        }

        ClLogMessage(
          "EMSS rejected video track: %s, %dx%d at %d FPS (OperationResult=%d); trying next combination\n",
          attemptMimeType.c_str(), width, height, attemptFramerate,
          static_cast<int>(lastAddResult));
      }
      if (trackAdded) {
        break;
      }
    }

    if (!trackAdded) {
      ClLogMessage(
        "EMSS rejected every video-track registration attempt; last attempt was %s at %d FPS (OperationResult=%d)\n",
        lastAttemptMimeType.c_str(), lastAttemptFramerate,
        static_cast<int>(lastAddResult));
      return reportVideoTrackAddFailure(
        lastAddResult, lastAttemptMimeType.c_str(), lastAttemptFramerate);
    }
  }

  ClLogMessage("Inb4 source open\n");
  g_Instance->m_Source->Open([](EmssOperationResult){});
  if (!g_Instance->WaitFor(&g_Instance->m_EmssStateChanged, [] {
    return g_Instance->m_EmssReadyState == EmssReadyState::kOpenPending ||
           g_Instance->m_EmssReadyState == EmssReadyState::kOpen;
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("open");
  }

  ClLogMessage("Source ready to open\n");
  g_Instance->m_MediaElement.Play([](EmssOperationResult err) {
    if (err != EmssOperationResult::kSuccess) {
      ClLogMessage("Play error\n");
    } else {
      ClLogMessage("Play success\n");
    }
  });

  ClLogMessage("Waiting for EMSS tracks to start\n");
  if (g_Instance->m_AudioBackend == AudioBackend::Emss) {
    if (!g_Instance->WaitFor(&g_Instance->m_EmssAudioStateChanged, [] {
      return g_Instance->m_AudioStarted.load();
    }, kMediaSetupTimeout)) {
      return MediaSetupWaitFailed("audio start");
    }
  }
  if (!g_Instance->WaitFor(&g_Instance->m_EmssVideoStateChanged, [] {
    return g_Instance->m_VideoStarted.load();
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("video start");
  }

  ClLogMessage("EMSS video track opened after registration negotiation\n");
  return 0;
}

int MoonlightInstance::StartupVidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  // Bind the media source to the media element
  g_Instance->m_MediaElement.SetSrc(g_Instance->m_Source.get());
  g_Instance->m_SourceAttached = true;
  ClLogMessage("Waiting to close\n");

  if (!g_Instance->WaitFor(&g_Instance->m_EmssStateChanged, [] {
    return g_Instance->m_EmssReadyState == EmssReadyState::kClosed;
  }, kMediaSetupTimeout)) {
    return MediaSetupWaitFailed("initial close");
  }
  ClLogMessage("Closed\n");

  // has_decoding_mode reports the API level 3 capability. It does not
  // describe AddTrack(callback) directly, but both features were introduced
  // at API level 3, so this is the available runtime proxy for that overload.
  const auto emssVersionInfo =
    samsung::wasm::EmssVersionInfo::Create();
  const bool supportsAsyncAddTrack = emssVersionInfo.has_decoding_mode;

  ClLogMessage(
    "WASM Player API level 3 capability (decoding_mode): %s; asynchronous AddTrack %s\n",
    emssVersionInfo.has_decoding_mode ? "available" : "unavailable",
    supportsAsyncAddTrack ? "selected" : "unavailable; using synchronous AddTrack");

  if (g_Instance->m_AudioBackend == AudioBackend::Emss &&
      g_Instance->m_AudioPlaybackMode == "WMP_PULSEAUDIO") {
    ClLogMessage("PulseAudio output mode is available only with the WMP streaming engine\n");
    return -1;
  }

  if (g_Instance->m_AudioBackend == AudioBackend::Emss) {
    if (g_Instance->m_AudioPlaybackMode == "WMP_DIRECT") {
      g_Instance->m_AudioPlaybackMode = g_Instance->m_OpticalOutputEnabled
        ? "EMSS_DOLBY_HARDWARE" : "EMSS_OPUS_HARDWARE";
    } else if (g_Instance->m_AudioPlaybackMode == "WMP_MOONLIGHT_PCM") {
      // Dolby output is always kept compressed until EMSS, even if an old
      // preference still contains the legacy Moonlight-PCM route.
      g_Instance->m_AudioPlaybackMode = g_Instance->m_OpticalOutputEnabled
        ? "EMSS_DOLBY_HARDWARE" : "EMSS_OPUS_SOFTWARE";
    }
    if (g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_SOFTWARE") {
      g_Instance->m_AudioPlaybackMode = g_Instance->m_OpticalOutputEnabled
        ? "EMSS_DOLBY_HARDWARE" : "EMSS_OPUS_SOFTWARE";
    }
    ClLogMessage("Resolved EMSS audio playback route: %s (Dolby requested=%s)\n",
      g_Instance->m_AudioPlaybackMode.c_str(),
      g_Instance->m_OpticalOutputEnabled ? "yes" : "no");

    const auto emssVersion = samsung::wasm::EmssVersionInfo::Create();
    const bool useHardwareFallback =
      g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE_FALLBACK" ||
      g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_HARDWARE_FALLBACK";
    const bool useSoftwareDecoding =
      g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_TV" ||
      g_Instance->m_AudioPlaybackMode == "EMSS_DOLBY_TV";
    if ((useHardwareFallback || useSoftwareDecoding) && !emssVersion.has_decoding_mode) {
      ClLogMessage("Selected EMSS audio processing mode is unavailable on this EMSS version\n");
      return -1;
    }
    const auto compressedDecodingMode = useHardwareFallback
      ? samsung::wasm::DecodingMode::kHardwareWithFallback
      : (useSoftwareDecoding ? samsung::wasm::DecodingMode::kSoftware
                             : samsung::wasm::DecodingMode::kHardware);
    const char* compressedDecodingModeName = useHardwareFallback
      ? "HardwareWithFallback" : (useSoftwareDecoding ? "Software" : "Hardware");
    const auto pcmDecodingMode = samsung::wasm::DecodingMode::kHardware;
    // The overlay reports the channel layout registered with EMSS. Discrete
    // layouts retain the actual payload channel count.
    auto registeredChannelCount = [](samsung::wasm::ChannelLayout channelLayout, int actualChannelCount) {
      switch (channelLayout) {
        case samsung::wasm::ChannelLayout::kStereo: return 2;
        case samsung::wasm::ChannelLayout::kSurround: return 3;
        case samsung::wasm::ChannelLayout::k3_1: return 4;
        case samsung::wasm::ChannelLayout::k5_1:
        case samsung::wasm::ChannelLayout::k5_1Back: return 6;
        case samsung::wasm::ChannelLayout::k7_1: return 8;
        default: return actualChannelCount;
      }
    };
    // The selected speaker layout is independent of the number of channels
    // negotiated with the host or present in the encoded audio payload.
    auto selectedDolbyChannelLayout = [](const std::string& value) {
      if (value == "Stereo") return samsung::wasm::ChannelLayout::kStereo;
      if (value == "Surround") return samsung::wasm::ChannelLayout::kSurround;
      if (value == "3_1") return samsung::wasm::ChannelLayout::k3_1;
      if (value == "Normal") return samsung::wasm::ChannelLayout::k5_1;
      if (value == "Back") return samsung::wasm::ChannelLayout::k5_1Back;
      if (value == "7_1") return samsung::wasm::ChannelLayout::k7_1;
      return samsung::wasm::ChannelLayout::kDiscrete;
    };
    auto registeredAudioCodec = [](samsung::wasm::SampleFormat format) {
      switch (format) {
        case samsung::wasm::SampleFormat::kS16: return kAudioTrackCodecPcm;
        case samsung::wasm::SampleFormat::kPlanarF32: return kAudioTrackCodecOpus;
        case samsung::wasm::SampleFormat::kAc3: return kAudioTrackCodecAc3;
        case samsung::wasm::SampleFormat::kEac3: return kAudioTrackCodecEac3;
        default: return kAudioTrackCodecUnknown;
      }
    };

    auto reportAudioTrackFailure = [&](const char* description, const char* emssModeName,
                                       const char* streamCodecName, const char* selectedModeName,
                                       int operationResult) {
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
        g_Instance->m_AudioTrackAddResult = operationResult;
      }
      if (operationResult == static_cast<int>(EmssOperationResult::kNotSupported)) {
        PostToJs(std::string("AudioTrackNotSupportedMsg: ") + description + "|" +
          emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
          std::to_string(operationResult));
        return ERROR_AUDIO_TRACK_NOT_SUPPORTED;
      }
      PostToJs(std::string("AudioTrackAddFailedMsg: ") + description + "|" +
        emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
        std::to_string(operationResult));
      return ERROR_AUDIO_TRACK_ADD_FAILED;
    };

    auto addAudioTrack = [&](const auto& trackConfig, const char* description, const char* emssModeName,
                             const char* streamCodecName, const char* selectedModeName) -> int {
      if (supportsAsyncAddTrack) {
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          g_Instance->m_AudioTrackAddCompleted = false;
          g_Instance->m_AudioTrackAddResult = -1;
        }

        auto request = g_Instance->m_Source->AddTrack(
          trackConfig,
          [instance = g_Instance](
            EmssOperationResult result,
            samsung::wasm::ElementaryMediaTrack track
          ) {
            {
              std::lock_guard<std::mutex> lock(instance->m_Mutex);
              instance->m_AudioTrackAddResult = static_cast<int>(result);
              if (result == EmssOperationResult::kSuccess) {
                instance->m_AudioTrack = std::move(track);
                instance->m_AudioTrack.SetListener(&instance->m_AudioTrackListener);
              }
              instance->m_AudioTrackAddCompleted = true;
            }
            instance->m_EmssAudioTrackAdded.notify_all();
          }
        );

        if (!request) {
          const int operationResult = static_cast<int>(request.operation_result);
          ClLogMessage(
            "EMSS rejected the asynchronous %s registration request (OperationResult=%d)\n",
            description, operationResult);
          return reportAudioTrackFailure(description, emssModeName, streamCodecName, selectedModeName, operationResult);
        }

        if (!g_Instance->WaitFor(&g_Instance->m_EmssAudioTrackAdded, [] {
          return g_Instance->m_AudioTrackAddCompleted;
        }, kMediaSetupTimeout)) {
          return MediaSetupWaitFailed("audio track registration");
        }

        int operationResult;
        {
          std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
          operationResult = g_Instance->m_AudioTrackAddResult;
        }
        if (operationResult != static_cast<int>(EmssOperationResult::kSuccess)) {
          ClLogMessage(
            "EMSS rejected the asynchronous %s registration (OperationResult=%d)\n",
            description, operationResult);
          return reportAudioTrackFailure(description, emssModeName, streamCodecName, selectedModeName, operationResult);
        }
      } else {
        auto result = g_Instance->m_Source->AddTrack(trackConfig);
        if (!result) {
          const int operationResult = static_cast<int>(result.operation_result);
          ClLogMessage(
            "Synchronous %s track creation failed (OperationResult=%d)\n",
            description, operationResult);
          PostToJs(std::string("AudioTrackAddFailedMsg: ") + description + "|" +
            emssModeName + "|" + streamCodecName + "|" + selectedModeName + "|" +
            std::to_string(operationResult));
          return ERROR_AUDIO_TRACK_ADD_FAILED;
        }
        g_Instance->m_AudioTrack = std::move(*result);
        g_Instance->m_AudioTrack.SetListener(&g_Instance->m_AudioTrackListener);
      }
      return 0;
    };

    auto addPcmTrack = [&](const samsung::wasm::ChannelLayout& channelLayout, int channelCount,
                           const char* streamCodecName, const char* selectedModeName) {
      const auto sampleFormat = samsung::wasm::SampleFormat::kS16;
      const int result = addAudioTrack(
        samsung::wasm::ElementaryAudioTrackConfig {
          "audio/webm; codecs=\"pcm\"",
          {},
          pcmDecodingMode,
          sampleFormat,
          channelLayout,
          kSampleRate,
        },
        "PCM audio track", "Hardware", streamCodecName, selectedModeName);
      if (result != 0) {
        ClLogMessage("PCM audio track setup failed (error=%d)\n", result);
        return result;
      }
      g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
      g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout, channelCount));
      return 0;
    };

    g_Instance->m_AudioTrackCodec.store(kAudioTrackCodecUnknown);
    g_Instance->m_AudioTrackChannels.store(0);
    g_Instance->m_AudioTrackDecodingMode.store(0);
    if (LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated()) {
      const bool isEac3 = LiIsEac3AudioNegotiated();
      const char* codecName = isEac3 ? "E-AC-3" : "AC-3";
      auto effectiveAudioConfig = g_Instance->m_AudioConfig;
      auto channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(effectiveAudioConfig);

      if (!isEac3 && channelCount == 8) {
        effectiveAudioConfig = AUDIO_CONFIGURATION_51_SURROUND;
        g_Instance->m_AudioConfig = effectiveAudioConfig;
        channelCount = 6;
        ClLogMessage("AC-3 negotiated with 7.1 selected; falling back to 5.1 for this stream\n");
      }

      samsung::wasm::ChannelLayout channelLayout;
      switch (channelCount) {
        case 2:
        case 6:
        case 8:
          channelLayout = selectedDolbyChannelLayout(g_Instance->m_DolbyChannelLayout);
          break;
        default:
          ClLogMessage("Unsupported channel count for negotiated Dolby audio: %d\n", channelCount);
          return -1;
      }

      // Keep native AC-3/E-AC-3 compressed for EMSS in every Dolby mode.
      // The selected mode controls only EMSS's DecodingMode.
      const char* mimeType = isEac3
        ? "audio/mp4; codecs=\"ec-3\"" : "audio/mp4; codecs=\"ac-3\"";
      const auto sampleFormat = isEac3
        ? samsung::wasm::SampleFormat::kEac3
        : samsung::wasm::SampleFormat::kAc3;
      ClLogMessage("Attempting compressed EMSS %s track (%d channels, decoding=%s)\n",
        codecName, channelCount, compressedDecodingModeName);
      const int addResult = addAudioTrack(
        samsung::wasm::ElementaryAudioTrackConfig {
          mimeType,
          {},
          compressedDecodingMode,
          sampleFormat,
          channelLayout,
          kSampleRate,
        },
        codecName, compressedDecodingModeName, codecName, compressedDecodingModeName);
      if (addResult != 0) {
        ClLogMessage("Failed to create the selected %s audio track (error=%d)\n",
          codecName, addResult);
        return addResult;
      }
      g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
      g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout, channelCount));
      g_Instance->m_DolbySoftwareDecode.store(false);
    } else {
      g_Instance->m_DolbySoftwareDecode.store(false);
      const int outputChannels = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(g_Instance->m_AudioConfig);
      // E-AC-3 output is limited to 5.1. The source request can remain 7.1,
      // but the registered/transcoded track must report its actual six channels.
      const int trackChannelCount = g_Instance->m_OpticalOutputEnabled &&
        kOpusDolbyTranscodeEac3 && outputChannels == 8 ? 6 : outputChannels;
      samsung::wasm::ChannelLayout channelLayout;
      switch (trackChannelCount) {
        case 2:
        case 6:
        case 8:
          channelLayout = selectedDolbyChannelLayout(g_Instance->m_DolbyChannelLayout);
          break;
        default:
          ClLogMessage("Unsupported channel count for Opus audio: %d\n", trackChannelCount);
          return -1;
      }

      // When Dolby is enabled, Opus is always converted to E-AC-3 before
      // registration, regardless of the selected EMSS decoding mode.
      if (g_Instance->m_OpticalOutputEnabled) {
        const char* targetCodecName = kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3";
        {
          const char* targetMimeType = kOpusDolbyTranscodeEac3
            ? "audio/mp4; codecs=\"ec-3\"" : "audio/mp4; codecs=\"ac-3\"";
          const auto targetSampleFormat = kOpusDolbyTranscodeEac3
            ? samsung::wasm::SampleFormat::kEac3
            : samsung::wasm::SampleFormat::kAc3;
          ClLogMessage("Adapting Opus to %s for the selected Dolby playback route (%d output channels)\n",
            targetCodecName, trackChannelCount);
          const int addResult = addAudioTrack(
            samsung::wasm::ElementaryAudioTrackConfig {
              targetMimeType,
              {},
              compressedDecodingMode,
              targetSampleFormat,
              channelLayout,
              kSampleRate,
            },
            targetCodecName, compressedDecodingModeName, "Opus", compressedDecodingModeName);
          if (addResult != 0) {
            ClLogMessage("Failed to create the selected %s transcoding track (error=%d)\n",
              targetCodecName, addResult);
            return addResult;
          }
          g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(targetSampleFormat));
          g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout, trackChannelCount));
          g_Instance->m_OpusToDolbyTranscode.store(true);
        }
      } else if (g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_HARDWARE_FALLBACK" ||
                 g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_TV") {
        ClLogMessage("Attempting compressed Opus passthrough (decoding=%s)\n",
          compressedDecodingModeName);
        const auto sampleFormat = samsung::wasm::SampleFormat::kPlanarF32;
        const int addResult = addAudioTrack(
          samsung::wasm::ElementaryAudioTrackConfig {
            "audio/webm; codecs=\"opus\"",
            {},
            compressedDecodingMode,
            sampleFormat,
            channelLayout,
            kSampleRate,
          },
          "Opus audio track", compressedDecodingModeName, "Opus", compressedDecodingModeName);
        if (addResult != 0) {
          ClLogMessage("Failed to create the Samsung-supported Opus audio track (error=%d)\n",
            addResult);
          return addResult;
        }
        g_Instance->m_AudioTrackCodec.store(registeredAudioCodec(sampleFormat));
        g_Instance->m_AudioTrackChannels.store(registeredChannelCount(channelLayout, trackChannelCount));
        g_Instance->m_OpusPassthrough.store(true);
      } else if (g_Instance->m_AudioPlaybackMode == "EMSS_OPUS_SOFTWARE") {
        ClLogMessage("Using the libopus + PCM route for Moonlight processing\n");
        g_Instance->m_OpusPassthrough.store(false);
        g_Instance->m_OpusHardwareActive.store(false);
        const int addResult = addPcmTrack(channelLayout, outputChannels, "Opus", compressedDecodingModeName);
        if (addResult != 0) return addResult;
      } else {
        ClLogMessage("Selected audio playback mode '%s' is incompatible with negotiated Opus input\n",
          g_Instance->m_AudioPlaybackMode.c_str());
        return -1;
      }
    }
  }
  // Video track registration and source opening are deferred until the first complete IDR supplies the SPS.
  return 0;
}

void* MoonlightInstance::VideoBootstrapThreadFunc(void* context) {
  auto* instance = static_cast<MoonlightInstance*>(context);
  VIDEO_FRAME_HANDLE frameHandle = nullptr;
  PDECODE_UNIT decodeUnit = nullptr;

  if (!LiWaitForNextVideoFrame(&frameHandle, &decodeUnit)) {
    if (!instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
      ClLogMessage("Video bootstrap ended before receiving the first complete IDR\n");
      LiReportVideoRendererError();
    }
    return nullptr;
  }

  if (instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
    LiDiscardVideoFrame(frameHandle);
    return nullptr;
  }

  uint8_t profileIdc = 0;
  uint8_t constraintFlags = 0;
  uint8_t levelIdc = 0;
  std::string hevcCodecString;
  std::string av1CodecString;

  // Parse all supported sequence headers from the received IDR. Negotiated
  // videoFormat remains relevant to track registration, but never selects the
  // codec identity later shown by the statistics overlay.
  const bool hasH264Sps = ExtractH264SpsCodecParameters(
    decodeUnit, profileIdc, constraintFlags, levelIdc);
  const bool hasHevcSps = ExtractHevcSpsCodecString(decodeUnit, hevcCodecString);
  const bool hasAv1SequenceHeader =
    ExtractAv1SequenceHeaderCodecString(decodeUnit, av1CodecString);

  if ((s_VideoFormat & VIDEO_FORMAT_H264) && !hasH264Sps) {
    ClLogMessage("Unable to extract profile_idc, constraint flags and level_idc from the first H.264 SPS\n");
    LiDiscardVideoFrame(frameHandle);
    LiReportVideoRendererError();
    return nullptr;
  }

  if ((s_VideoFormat & (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H265_MAIN10)) && !hasHevcSps) {
    ClLogMessage("Unable to extract profile_tier_level from the first HEVC SPS\n");
    LiDiscardVideoFrame(frameHandle);
    LiReportVideoRendererError();
    return nullptr;
  }

  if ((s_VideoFormat & (VIDEO_FORMAT_AV1_MAIN8 | VIDEO_FORMAT_AV1_MAIN10)) &&
      !hasAv1SequenceHeader) {
    ClLogMessage("Unable to extract codec parameters from the AV1 Sequence Header OBU\n");
    LiDiscardVideoFrame(frameHandle);
    LiReportVideoRendererError();
    return nullptr;
  }

  const int setupResult = StartupEmssVideoTrack(
    s_VideoFormat, static_cast<int>(s_Width), static_cast<int>(s_Height),
    static_cast<int>(s_Framerate), profileIdc, constraintFlags, levelIdc,
    hevcCodecString, av1CodecString);
  if (setupResult != 0) {
    LiDiscardVideoFrame(frameHandle);
    if (!instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
      ClLogMessage("EMSS video bootstrap failed during track registration/open (error=%d)\n", setupResult);
      LiReportVideoRendererError();
    }
    return nullptr;
  }

  if (instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
    LiDiscardVideoFrame(frameHandle);
    return nullptr;
  }

  // Publish only the descriptor parsed from the actual sequence header.
  if (hasH264Sps) {
    const uint32_t codecId =
      (static_cast<uint32_t>(profileIdc) << 16) |
      (static_cast<uint32_t>(constraintFlags) << 8) |
      static_cast<uint32_t>(levelIdc);
    s_H264CodecId.store(codecId, std::memory_order_release);
    s_VideoCodecFamily.store(1, std::memory_order_release);
    s_VideoProfileIdc.store(profileIdc, std::memory_order_release);
    s_VideoLevelIdc.store(levelIdc, std::memory_order_release);
  } else if (hasHevcSps) {
    unsigned int profile = 0, level = 0;
    char tier = 0;
    if (std::sscanf(hevcCodecString.c_str(), "hev1.%*[^.].%*[^.].%c%u",
                    &tier, &level) == 2) {
      const size_t firstDot = hevcCodecString.find('.');
      const size_t secondDot = hevcCodecString.find('.', firstDot + 1);
      if (firstDot != std::string::npos && secondDot != std::string::npos) {
        std::string profileToken = hevcCodecString.substr(firstDot + 1, secondDot - firstDot - 1);
        const char* profileStart = profileToken.c_str();
        if (*profileStart >= 'A' && *profileStart <= 'C') ++profileStart;
        profile = static_cast<unsigned int>(std::strtoul(profileStart, nullptr, 10));
        s_VideoCodecFamily.store(2, std::memory_order_release);
        s_VideoProfileIdc.store(profile, std::memory_order_release);
        s_VideoLevelIdc.store(level, std::memory_order_release);
      }
    }
  } else if (hasAv1SequenceHeader) {
    unsigned int profile = 0, level = 0, depth = 0;
    char tier = 0;
    if (std::sscanf(av1CodecString.c_str(), "av01.%u.%u%c.%u",
                    &profile, &level, &tier, &depth) == 4) {
      s_VideoCodecFamily.store(3, std::memory_order_release);
      s_VideoProfileIdc.store(profile, std::memory_order_release);
      s_VideoLevelIdc.store(level, std::memory_order_release);
      s_VideoBitDepth.store(depth, std::memory_order_release);
    }
  }
  if (!LiPublishVideoBootstrapFrame(frameHandle, decodeUnit)) {
    LiDiscardVideoFrame(frameHandle);
    if (!instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
      ClLogMessage("Unable to transfer the initial IDR to the EMSS decoder gate\n");
      LiReportVideoRendererError();
    }
    return nullptr;
  }

  instance->m_StatsLayoutVideoReady.store(true, std::memory_order_release);
  instance->TryPublishPerformanceStatsLayout();
  ClLogMessage("First IDR transferred to the EMSS decoder thread\n");
  return nullptr;
}

void MoonlightInstance::VidDecStop(void) {
  if (g_Instance == nullptr) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(g_Instance->m_Mutex);
    g_Instance->m_VideoBootstrapCancelled.store(true, std::memory_order_release);
    g_Instance->m_VideoStarted.store(false, std::memory_order_release);
  }
  // Cancel the common decoder gate before joining the bootstrap worker. This
  // closes the publish-vs-stop race for an IDR already extracted by bootstrap.
  LiCancelVideoBootstrap();

  g_Instance->m_EmssStateChanged.notify_all();
  g_Instance->m_EmssAudioStateChanged.notify_all();
  g_Instance->m_EmssVideoStateChanged.notify_all();
  g_Instance->m_EmssVideoTrackAdded.notify_all();

  // Wake the bootstrap worker if it is waiting for the first queued decode unit.
  LiWakeWaitForVideoFrame();

  if (g_Instance->m_VideoBootstrapThreadStarted.exchange(false, std::memory_order_acq_rel)) {
    pthread_join(g_Instance->m_VideoBootstrapThread, nullptr);
    g_Instance->m_VideoBootstrapThread = 0;
  }
}

int MoonlightInstance::VidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  ClLogMessage("Video decoding setup has started.\n");

  // Resize the decode buffer based on initial decode buffer length
  s_DecodeBuffer.resize(INITIAL_DECODE_BUFFER_LEN);

  // Set the video format, video resolution and video frame rate based on the input parameters
  s_VideoFormat = videoFormat;
  s_H264CodecId.store(0, std::memory_order_release);
  s_VideoCodecFamily.store(0, std::memory_order_release);
  s_VideoProfileIdc.store(0, std::memory_order_release);
  s_VideoLevelIdc.store(0, std::memory_order_release);
  s_VideoBitDepth.store(0, std::memory_order_release);
  s_Width = width;
  s_Height = height;
  s_Framerate = redrawRate;

  // Calculate frame duration from the frame rate
  s_frameDuration = TimeStamp(1.0 / (float)redrawRate);

  // Initialize packet timestamp to zero
  s_pktPts = 0s;

  // Flag indicating whether this is the first frame of video to be decoded
  s_hasFirstFrame = false;

  // Reset HDR SEI tracking for the new stream.
  s_HevcMdcvAvailable = false;
  s_HevcCllAvailable = false;
  s_HevcHdrSeiInspectionFailed = false;
  s_HdrMetadataFallbackStatusLogged = false;
  s_HdrMetadataFallbackInspectionWarningLogged = false;

  // Initialize the last second timestamp to zero
  s_lastSec = 0s;

  // Initialize the timestamp difference to zero
  s_ptsDiff = 0s;

  // Set the frame pacing flag based on instance configuration
  s_FramePacingEnabled = g_Instance->m_FramePacingEnabled;

  // Preallocate space for the performance stats string
  s_StatString.resize(1000);

  // Clear active window video statistics to start fresh
  memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));

  // Clear last window video statistics from previous session
  memset(&m_LastWndVideoStats, 0, sizeof(m_LastWndVideoStats));

  // Reset last frame number to prevent massive integer underflow on subsequent streams
  m_LastFrameNumber = 0;
  s_PerformanceStatsCollecting = false;

  // Reset received video and audio byte counts for the new stream.
  total_bytes = 0;
  g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
  s_AudioFecWindowStats = {};
  s_LastAudioFecStats = {};
  s_AudioFecStatsBaselineValid = false;

  g_Instance->m_VideoBootstrapCancelled.store(false, std::memory_order_release);
  g_Instance->m_VideoStarted.store(false, std::memory_order_release);
  g_Instance->m_VideoBootstrapThreadStarted.store(false, std::memory_order_release);
  g_Instance->m_StatsLayoutVideoReady.store(false, std::memory_order_release);

  // Base source and audio setup remain synchronous. Video registration waits for the first IDR/SPS.
  int initVidDec = StartupVidDecSetup(videoFormat, width, height, redrawRate, context, drFlags);

  // Check and handle errors from video decoding configuration and propagating failures
  if (initVidDec != 0) {
    ClLogMessage("Initialization of video decoding configuration failed: %d\n", initVidDec);
    return initVidDec;
  }

  const int threadResult = pthread_create(
    &g_Instance->m_VideoBootstrapThread, nullptr,
    MoonlightInstance::VideoBootstrapThreadFunc, g_Instance);
  if (threadResult != 0) {
    ClLogMessage("Unable to create the EMSS video bootstrap thread (pthread error=%d)\n", threadResult);
    return -1;
  }
  g_Instance->m_VideoBootstrapThreadStarted.store(true, std::memory_order_release);
  return DR_OK;
}

void MoonlightInstance::VidDecCleanup(void) {
  VidDecStop();
  // Clear the decode buffer
  s_DecodeBuffer.clear();

  // Shrink the decode buffer to fit its contents
  s_DecodeBuffer.shrink_to_fit();
}

void MoonlightInstance::TryPublishPerformanceStatsLayout() {
  if (!m_StatsLayoutAudioReady.load(std::memory_order_acquire) ||
      !m_StatsLayoutVideoReady.load(std::memory_order_acquire) ||
      m_StatsLayoutSessionId == 0 ||
      m_StatsLayoutSent.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  CAPTURE_TIMING_INFO captureTimingInfo = {};
  const bool captureTimingSupported = m_HostUsageStatsEnabled &&
    LiGetCaptureTimingInfo(&captureTimingInfo) && captureTimingInfo.supported;

  const bool audioEnabled = m_AudioBackend != AudioBackend::Disabled;
  const int registeredAudioCodec = m_AudioTrackCodec.load(std::memory_order_acquire);
  const bool audioTrackRegistered = registeredAudioCodec != kAudioTrackCodecUnknown;
  const bool opusToDolbyFallback = audioEnabled &&
    m_OpusToDolbyTranscode.load(std::memory_order_acquire);
  const bool inputIsAc3 = LiIsAc3AudioNegotiated();
  const bool inputIsEac3 = LiIsEac3AudioNegotiated();
  const int inputCodec = inputIsEac3 ? kAudioTrackCodecEac3 :
    inputIsAc3 ? kAudioTrackCodecAc3 : kAudioTrackCodecOpus;
  const bool audioInputPresent = audioEnabled && audioTrackRegistered &&
    inputCodec != registeredAudioCodec;

  std::vector<std::string> layoutRows = {
    "videoStream"
  };
  if (audioEnabled && audioTrackRegistered) {
    layoutRows.push_back("audioStream");
    if (audioInputPresent) {
      layoutRows.push_back("audioInput");
    }
  }
  layoutRows.push_back("videoFps");
  if (audioEnabled) {
    layoutRows.push_back("audioBitrate");
    if (opusToDolbyFallback) {
      layoutRows.push_back("audioInputBitrate");
      layoutRows.push_back("audioTranscode");
    }
    layoutRows.push_back("audioFec");
  }
  layoutRows.insert(layoutRows.end(), {
    "frameRates", "incomingBitrate", "framesMissing", "networkLatency",
    "decodingTime", "frameQueueDelay", "rendererSubmitTime"
  });
  if (captureTimingSupported) {
    layoutRows.push_back("captureTiming");
  }

  std::string rowsJson = "[";
  for (size_t i = 0; i < layoutRows.size(); ++i) {
    if (i != 0) rowsJson += ",";
    rowsJson += "\"" + layoutRows[i] + "\"";
  }
  rowsJson += "]";

  const std::string layoutMessage =
    std::string("StatsLayoutMsg: {\"version\":1,\"sessionId\":") +
    std::to_string(m_StatsLayoutSessionId) +
    ",\"complete\":true,\"engine\":\"EMSS\",\"audioEnabled\":" +
    (audioEnabled ? "true" : "false") +
    ",\"slowOpusActive\":" +
    (m_SlowOpusDecoderActive.load(std::memory_order_relaxed) ? "true" : "false") +
    ",\"captureTimingSupported\":" +
    (captureTimingSupported ? "true" : "false") +
    ",\"hardwareMetricsSupported\":" +
    (m_HardwareMetricsSupported ? "true" : "false") +
    ",\"rows\":" + rowsJson +
    ",\"indicators\":[\"slowOpus\",\"engine\",\"emss\",\"wmp\",\"h264\",\"hevc\",\"av1\",\"hdr\",\"opus\",\"dd\",\"ddplus\",\"pcm\",\"harddec\",\"softdec\",\"stereo\",\"51\",\"71\",\"wifi\",\"eth\",\"game\"]," +
    "\"graphs\":[\"network\"" +
    (m_HostUsageStatsEnabled ? ",\"hostLatency\"" : "") +
    (captureTimingSupported ? ",\"captureTiming\"" : "") + "]," +
    "\"auxiliary\":[\"separatorBeforeFramesMissing\",\"encryptionStatus\"]}";
  PostToJsAsync(layoutMessage);
}

bool MoonlightInstance::TryBeginPerformanceStatsCallback() {
  constexpr uint32_t kEnabled = 0x80000000u;
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  uint32_t state = m_PerformanceStatsCallbackState.load(std::memory_order_acquire);
  while (state & kEnabled) {
    if ((state & kActiveMask) == kActiveMask) return false;
    if (m_PerformanceStatsCallbackState.compare_exchange_weak(
            state, state + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

void MoonlightInstance::EndPerformanceStatsCallback() {
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  const uint32_t previous =
      m_PerformanceStatsCallbackState.fetch_sub(1, std::memory_order_acq_rel);
  if ((previous & kActiveMask) == 1) {
    std::lock_guard<std::mutex> lock(m_PerformanceStatsCallbackDrainMutex);
    m_PerformanceStatsCallbacksDrained.notify_all();
  }
}

void MoonlightInstance::DisableAndDrainPerformanceStatsCallbacks() {
  constexpr uint32_t kEnabled = 0x80000000u;
  constexpr uint32_t kActiveMask = 0x7fffffffu;
  // Clearing the enabled bit and admitting a callback are serialized by the
  // same atomic word. A callback either increments the active count first and
  // is drained here, or observes the disabled bit and does no overlay work.
  m_PerformanceStatsCallbackState.fetch_and(~kEnabled, std::memory_order_acq_rel);
  std::unique_lock<std::mutex> lock(m_PerformanceStatsCallbackDrainMutex);
  m_PerformanceStatsCallbacksDrained.wait(lock, [&]() {
    return (m_PerformanceStatsCallbackState.load(std::memory_order_acquire) &
            kActiveMask) == 0;
  });
}

int MoonlightInstance::VidDecSubmitDecodeUnit(PDECODE_UNIT decodeUnit) {
  // Check if video playback has not started
  if (!g_Instance->m_VideoStarted) {
    return DR_OK;
  }

  // Admission is atomic with the hide transition. If collection has been
  // disabled, this callback performs no overlay-only measurements. If it was
  // already admitted, the hide request waits for this callback to leave.
  const bool collectPerformanceStats = g_Instance->TryBeginPerformanceStatsCallback();
  struct PerformanceStatsCallbackGuard {
    MoonlightInstance* instance;
    bool active;
    ~PerformanceStatsCallbackGuard() {
      if (active) instance->EndPerformanceStatsCallback();
    }
  } performanceStatsCallbackGuard{g_Instance, collectPerformanceStats};

  // Measure only the interval from the host-provided processing timestamp to
  // entry into this renderer callback. This is not decode-completion or display latency.
  bool captureTimingLatencyValid = false;
  uint64_t captureTimingLatencyUs = 0;
  if (collectPerformanceStats && g_Instance->m_HostUsageStatsEnabled &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      decodeUnit->hostCaptureTimeUs != 0) {
    CAPTURE_TIMING_INFO captureTimingInfo = {};
    if (LiGetCaptureTimingInfo(&captureTimingInfo) &&
        captureTimingInfo.supported && captureTimingInfo.synchronized) {
      const uint64_t clientTimestampUs = LiGetMicroseconds();
      captureTimingLatencyValid = CalculateCaptureTimingLatencyUs(
        decodeUnit->hostCaptureTimeUs,
        clientTimestampUs,
        captureTimingInfo.clockOffsetUs,
        &captureTimingLatencyUs);
    }
  }

  if (collectPerformanceStats &&
      g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
      !s_PerformanceStatsCollecting.load(std::memory_order_relaxed)) {
    // Start with a clean measurement window when statistics are enabled mid-stream.
    memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));
    memset(&m_LastWndVideoStats, 0, sizeof(m_LastWndVideoStats));
    m_LastFrameNumber = 0;
    total_bytes = 0;
    g_Instance->m_AudioBytesReceived.store(0, std::memory_order_relaxed);
    g_Instance->m_AudioBytesOutput.store(0, std::memory_order_relaxed);
    s_PerformanceStatsCollecting.store(true, std::memory_order_relaxed);
  } else if (!g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
  }

  // Declare variables for entry data, offset, and total length
  PLENTRY entry;
  unsigned int offset;
  unsigned int totalLength;

  // Build one packet from multiple data chunks
  totalLength = decodeUnit->fullLength;

  // Check if the frame type from the decoding unit is IDR frame
  if (decodeUnit->frameType == FRAME_TYPE_IDR) {
    // Add some extra space in case we need to do an SPS fixup
    totalLength += MAX_SPS_EXTRA_SIZE;
  }

  // Ensure the decode buffer is large enough to hold the full packet
  if (totalLength > s_DecodeBuffer.size()) {
    // Resize decode buffer to accommodate the larger data
    s_DecodeBuffer.resize(totalLength);
  }

  // Initialize the entry pointer to the start of the buffer list
  entry = decodeUnit->bufferList;

  // Initialize the offset to 0 before starting to copy data
  offset = 0;

  // Iterate through the buffer list of video data entries
  while (entry != NULL) {
    // Copy the data of the current entry to the decode buffer at the specified offset
    memcpy(&s_DecodeBuffer[offset], entry->data, entry->length);
    // Update the offset based on the length of the copied data
    offset += entry->length;
    // Move to the next entry in the buffer list
    entry = entry->next;
  }

  
  // Supplement HEVC Main10 access units with Sunshine HDR metadata only when
  // the corresponding SEI is not already available in the original bitstream.
  if (s_VideoFormat & VIDEO_FORMAT_H265_MAIN10) {
    SS_HDR_METADATA hdrMetadata = {};
    if (LiGetHdrMetadata(&hdrMetadata)) {
      size_t packetLength = offset;
      const auto fallback = ApplyHevcHdrMetadataFallback(
        s_DecodeBuffer,
        packetLength,
        hdrMetadata,
        decodeUnit->frameType == FRAME_TYPE_IDR);

      if (packetLength > std::numeric_limits<unsigned int>::max()) {
        ClLogMessage("HEVC packet size overflow after HDR metadata insertion\n");
        return DR_NEED_IDR;
      }
      offset = static_cast<unsigned int>(packetLength);

      if (!fallback.inspected && !s_HdrMetadataFallbackInspectionWarningLogged) {
        ClLogMessage(
          "HEVC HDR metadata fallback: unable to inspect the Annex-B access unit; injection skipped.\n");
        s_HdrMetadataFallbackInspectionWarningLogged = true;
      }

      if (fallback.inspected && !s_HdrMetadataFallbackStatusLogged) {
        ClLogMessage(
          "HEVC HDR metadata: MDCV=%s%s, CLL=%s%s\n",
          fallback.mdcvAvailable ? "available" : "missing",
          fallback.insertedMdcv ? " (fallback inserted)" : "",
          fallback.cllAvailable ? "available" : "missing",
          fallback.insertedCll ? " (fallback inserted)" : "");
        s_HdrMetadataFallbackStatusLogged = true;
      }
    }
  }

  // Get the current time
  auto now = std::chrono::steady_clock::now();

  // Check if this is the first video frame
  if (!s_hasFirstFrame) {
    // Record the time of the first frame
    s_firstAppend = std::chrono::steady_clock::now();
    // Update the flag to indicate that the first frame has been processed
    s_hasFirstFrame = true;
  }

  // Measure pacing duration only when it will be used by the statistics overlay.
  uint32_t pacingStart = 0;
  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    pacingStart = LiGetMillis();
  }

  // Check if the frame pacing is enabled
  if (s_FramePacingEnabled) {
    // Calculate the time elapsed since the first frame
    TimeStamp fromStart = now - s_firstAppend;
    // Frames released at exactly the stream rate can never absorb a backlog, so
    // frames queued during startup would delay the whole session. Rebase the
    // pacing clock on this frame, which submits it now, until the queue drains.
    if (LiGetPendingVideoFrames() > kMaxPacedBacklogFrames) {
      s_ptsDiff = fromStart - s_pktPts;
    }
    // Wait until the packet timestamp is within the frame time margin
    while (s_pktPts > fromStart - s_ptsDiff + kFrameTimeMargin) {
      // Calculate the remaining wait time until the packet timestamp is within the frame time margin
      TimeStamp waitTime = s_pktPts - (fromStart - s_ptsDiff + kFrameTimeMargin);
      // Sleep through most of the wait to free up the CPU for the other streaming threads,
      // and only spin for the final stretch in case the sleep wakes up late
      if (waitTime > kPacingSpinTime) {
        usleep(std::chrono::duration_cast<std::chrono::microseconds>(waitTime - kPacingSpinTime).count());
      }
      // Update the current time and recalculate the elapsed time
      now = std::chrono::steady_clock::now();
      fromStart = now - s_firstAppend;
    }
    // Synchronize packet presentation timing every time window
    if (fromStart > s_lastSec + kTimeWindow) {
      // Update the last second to the current time plus the time window
      s_lastSec += kTimeWindow;
      // Update the time difference to synchronize with the packet presentation time
      s_ptsDiff = fromStart - s_pktPts;
    }
  }

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Measure total pacer time based on calculated pacing duration.
    const uint32_t pacingEnd = LiGetMillis();
    m_ActiveWndVideoStats.totalPacerTime += pacingEnd - pacingStart;
  }

  // Update the timestamp of the last packet append
  s_lastTime = now;

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Track the total number of bytes received by the decoding unit.
    total_bytes += decodeUnit->fullLength;

    // Start performance stats collection if this is the first measured frame.
    if (!m_LastFrameNumber) {
      m_ActiveWndVideoStats.measurementStartTimestamp = LiGetMillis();
      m_LastFrameNumber = decodeUnit->frameNumber;
    } else {
      // Any frame number greater than the last frame number + 1 represents a dropped frame.
      // Frame counters can reset or wrap. Treat non-increasing values as a new
      // baseline instead of allowing unsigned underflow into diagnostic counters.
      if (decodeUnit->frameNumber > m_LastFrameNumber) {
        const uint32_t missingFrames = decodeUnit->frameNumber - m_LastFrameNumber - 1;
        m_ActiveWndVideoStats.networkDroppedFrames += missingFrames;
        m_ActiveWndVideoStats.totalFrames += missingFrames;
      }
      m_LastFrameNumber = decodeUnit->frameNumber;
    }

    const uint32_t nowMs = LiGetMillis();

    // Flip the performance stats window roughly every second.
    if (m_ActiveWndVideoStats.measurementStartTimestamp != 0 &&
        nowMs > m_ActiveWndVideoStats.measurementStartTimestamp &&
        nowMs - m_ActiveWndVideoStats.measurementStartTimestamp > 1000) {
      const uint32_t statsIntervalMs = nowMs - m_ActiveWndVideoStats.measurementStartTimestamp;
      const uint64_t audioBytesReceived =
        g_Instance->m_AudioBytesReceived.exchange(0, std::memory_order_relaxed);
      const uint64_t audioBytesOutput =
        g_Instance->m_AudioBytesOutput.exchange(0, std::memory_order_relaxed);
      const float audioBitrateKbps = statsIntervalMs > 0
        ? (static_cast<float>(audioBytesReceived) * 8.0f) / statsIntervalMs
        : 0.0f;
      const float audioOutputBitrateKbps = statsIntervalMs > 0
        ? (static_cast<float>(audioBytesOutput) * 8.0f) / statsIntervalMs
        : 0.0f;

      // Transfer the completed measurement window to the statistics worker.
      // The video callback only snapshots counters and resets its next window.
      PerformanceStatsSnapshot snapshot{};
      snapshot.previousWindow = m_LastWndVideoStats;
      snapshot.activeWindow = m_ActiveWndVideoStats;
      snapshot.intervalMs = statsIntervalMs;
      snapshot.videoBytes = total_bytes;
      snapshot.audioBytesReceived = audioBytesReceived;
      snapshot.audioBytesOutput = audioBytesOutput;
      snapshot.generation = g_Instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lock(g_Instance->m_PerformanceStatsMutex);
        if (!g_Instance->m_PerformanceStatsThreadStop &&
            g_Instance->m_PerformanceStatsThreadStarted &&
            g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
          g_Instance->m_PerformanceStatsSnapshot = snapshot;
          g_Instance->m_PerformanceStatsSnapshotPending = true;
          g_Instance->m_PerformanceStatsChanged.notify_one();
        }
      }

      total_bytes = 0;
      memcpy(&m_LastWndVideoStats, &m_ActiveWndVideoStats, sizeof(m_ActiveWndVideoStats));
      memset(&m_ActiveWndVideoStats, 0, sizeof(m_ActiveWndVideoStats));
      m_ActiveWndVideoStats.measurementStartTimestamp = LiGetMillis();
    }
  }

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Host processing latency is part of the optional host-usage statistics.
    if (g_Instance->m_HostUsageStatsEnabled &&
        decodeUnit->frameHostProcessingLatency != 0) {
      if (m_ActiveWndVideoStats.minHostProcessingLatency != 0) {
        m_ActiveWndVideoStats.minHostProcessingLatency =
          MIN(m_ActiveWndVideoStats.minHostProcessingLatency, decodeUnit->frameHostProcessingLatency);
      } else {
        m_ActiveWndVideoStats.minHostProcessingLatency = decodeUnit->frameHostProcessingLatency;
      }
      m_ActiveWndVideoStats.framesWithHostProcessingLatency += 1;
    }

    if (g_Instance->m_HostUsageStatsEnabled) {
      m_ActiveWndVideoStats.maxHostProcessingLatency =
        MAX(m_ActiveWndVideoStats.maxHostProcessingLatency, decodeUnit->frameHostProcessingLatency);
      m_ActiveWndVideoStats.totalHostProcessingLatency += decodeUnit->frameHostProcessingLatency;
    }

    if (captureTimingLatencyValid) {
      if (m_ActiveWndVideoStats.framesWithCaptureTimingLatency == 0 ||
          captureTimingLatencyUs < m_ActiveWndVideoStats.minCaptureTimingLatencyUs) {
        m_ActiveWndVideoStats.minCaptureTimingLatencyUs = captureTimingLatencyUs;
      }
      m_ActiveWndVideoStats.maxCaptureTimingLatencyUs =
        MAX(m_ActiveWndVideoStats.maxCaptureTimingLatencyUs, captureTimingLatencyUs);
      if (std::numeric_limits<uint64_t>::max() - m_ActiveWndVideoStats.totalCaptureTimingLatencyUs >= captureTimingLatencyUs) {
        m_ActiveWndVideoStats.totalCaptureTimingLatencyUs += captureTimingLatencyUs;
        m_ActiveWndVideoStats.framesWithCaptureTimingLatency++;
      }
    }

    m_ActiveWndVideoStats.receivedFrames++;
    m_ActiveWndVideoStats.totalFrames++;
  }

  // Create an ElementaryMediaPacket and start decoding with the decoded video data
  samsung::wasm::ElementaryMediaPacket pkt {
    s_pktPts, // presentation timestamp
    s_pktPts, // decoding timestamp
    s_frameDuration, // packet duration
    decodeUnit->frameType == FRAME_TYPE_IDR, // packet of frame type
    offset, // packet size
    s_DecodeBuffer.data(), // pointer to packet payload
    s_Width, // packet of width
    s_Height, // packet of height
    s_Framerate, // packet of framerate numerator
    1, // packet of framerate denominator
    g_Instance->m_VideoSessionId.load() // session identifier
  };

  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    // Track time spent reassembling and decoding this frame.
    m_ActiveWndVideoStats.totalReassemblyTime +=
      (uint32_t)MAX(0, (int32_t)((decodeUnit->enqueueTimeUs - decodeUnit->receiveTimeUs) / 1000));
    m_ActiveWndVideoStats.totalDecodeTime +=
      (uint32_t)MAX(0, (int32_t)((LiGetMicroseconds() - decodeUnit->enqueueTimeUs) / 1000));
    m_ActiveWndVideoStats.decodedFrames++;
  }

  // Attempt to append the packet to the video track for rendering.
  uint32_t beforeRender = 0;
  if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
    beforeRender = LiGetMillis();
  }

  if (g_Instance->m_VideoTrack.AppendPacket(pkt)) {
    // Increment packet timestamp for next frame.
    s_pktPts += s_frameDuration;
    if (collectPerformanceStats && g_Instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed)) {
      const uint32_t afterRender = LiGetMillis();
      m_ActiveWndVideoStats.totalRenderTime += afterRender - beforeRender;
      m_ActiveWndVideoStats.renderedFrames++;
    }
  } else {
    ClLogMessage("Append video packet failed\n");
    return DR_NEED_IDR;
  }

  return DR_OK;
}

void MoonlightInstance::AddVideoStats(VIDEO_STATS& src, VIDEO_STATS& dst) {
  // Statistics are best-effort diagnostics. Missing or inconsistent measurements
  // must never abort the video callback or affect the streaming session.
  dst.receivedFrames += src.receivedFrames;
  dst.decodedFrames += src.decodedFrames;
  dst.renderedFrames += src.renderedFrames;
  dst.totalFrames += src.totalFrames;
  dst.networkDroppedFrames += src.networkDroppedFrames;
  dst.totalReassemblyTime += src.totalReassemblyTime;
  dst.totalDecodeTime += src.totalDecodeTime;
  dst.totalPacerTime += src.totalPacerTime;
  dst.totalRenderTime += src.totalRenderTime;

  if (src.minHostProcessingLatency != 0) {
    dst.minHostProcessingLatency = dst.minHostProcessingLatency == 0
      ? src.minHostProcessingLatency
      : MIN(dst.minHostProcessingLatency, src.minHostProcessingLatency);
  }
  dst.maxHostProcessingLatency = MAX(dst.maxHostProcessingLatency, src.maxHostProcessingLatency);
  dst.totalHostProcessingLatency += src.totalHostProcessingLatency;
  dst.framesWithHostProcessingLatency += src.framesWithHostProcessingLatency;

  if (src.framesWithCaptureTimingLatency > 0) {
    if (dst.framesWithCaptureTimingLatency == 0 ||
        src.minCaptureTimingLatencyUs < dst.minCaptureTimingLatencyUs) {
      dst.minCaptureTimingLatencyUs = src.minCaptureTimingLatencyUs;
    }
    dst.maxCaptureTimingLatencyUs =
      MAX(dst.maxCaptureTimingLatencyUs, src.maxCaptureTimingLatencyUs);
    if (std::numeric_limits<uint64_t>::max() - dst.totalCaptureTimingLatencyUs >= src.totalCaptureTimingLatencyUs) {
      dst.totalCaptureTimingLatencyUs += src.totalCaptureTimingLatencyUs;
      dst.framesWithCaptureTimingLatency += src.framesWithCaptureTimingLatency;
    }
  }

  uint32_t rtt = 0;
  uint32_t rttVariance = 0;
  if (LiGetEstimatedRttInfo(&rtt, &rttVariance) && rtt > 0) {
    dst.lastRtt = rtt;
    dst.lastRttVariance = rttVariance;
  } else {
    dst.lastRtt = 0;
    dst.lastRttVariance = 0;
  }

  const uint32_t now = LiGetMillis();
  if (dst.measurementStartTimestamp == 0 ||
      (src.measurementStartTimestamp != 0 &&
       src.measurementStartTimestamp < dst.measurementStartTimestamp)) {
    dst.measurementStartTimestamp = src.measurementStartTimestamp;
  }

  const uint32_t elapsedMs = dst.measurementStartTimestamp != 0 &&
    now >= dst.measurementStartTimestamp ? now - dst.measurementStartTimestamp : 0;
  if (elapsedMs > 0) {
    const float elapsedSeconds = static_cast<float>(elapsedMs) / 1000.0f;
    dst.totalFps = static_cast<float>(dst.totalFrames) / elapsedSeconds;
    dst.receivedFps = static_cast<float>(dst.receivedFrames) / elapsedSeconds;
    dst.decodedFps = static_cast<float>(dst.decodedFrames) / elapsedSeconds;
    dst.renderedFps = static_cast<float>(dst.renderedFrames) / elapsedSeconds;
  } else {
    dst.totalFps = dst.receivedFps = dst.decodedFps = dst.renderedFps = 0.0f;
  }
}

static const char* GetH264LevelName(uint8_t levelIdc, uint8_t constraintFlags) {
  switch (levelIdc) {
    case 10: return "1.0";
    case 11: return (constraintFlags & 0x10) != 0 ? "1b" : "1.1";
    case 12: return "1.2";
    case 13: return "1.3";
    case 20: return "2.0";
    case 21: return "2.1";
    case 22: return "2.2";
    case 30: return "3.0";
    case 31: return "3.1";
    case 32: return "3.2";
    case 40: return "4.0";
    case 41: return "4.1";
    case 42: return "4.2";
    case 50: return "5.0";
    case 51: return "5.1";
    case 52: return "5.2";
    case 60: return "6.0";
    case 61: return "6.1";
    case 62: return "6.2";
    default: return nullptr;
  }
}

void MoonlightInstance::FormatVideoSessionInfo(char* output, int length) {
  if (output == nullptr || length <= 0) return;
  output[0] = '\0';
  int offset = 0;
  auto append = [&](const char* format, auto... args) -> bool {
    if (offset < 0 || offset >= length) return false;
    const int remaining = length - offset;
    const int written = snprintf(output + offset, static_cast<size_t>(remaining), format, args...);
    if (written < 0 || written >= remaining) {
      output[length - 1] = '\0';
      return false;
    }
    offset += written;
    return true;
  };

  std::string videoCodecStorage;
  const char* videoCodec = "UNKNOWN";
  const uint32_t family = s_VideoCodecFamily.load(std::memory_order_acquire);
  const uint32_t profile = s_VideoProfileIdc.load(std::memory_order_acquire);
  const uint32_t level = s_VideoLevelIdc.load(std::memory_order_acquire);
  const uint32_t bitDepth = s_VideoBitDepth.load(std::memory_order_acquire);
  if (family == 1) {
    const uint32_t codecId = s_H264CodecId.load(std::memory_order_acquire);
    const uint8_t constraints = static_cast<uint8_t>((codecId >> 8) & 0xFF);
    const char* profileName = profile == 66 ? "Baseline" : profile == 77 ? "Main" :
      profile == 88 ? "Extended" : profile == 100 ? "High" :
      profile == 110 ? "High 10" : profile == 122 ? "High 4:2:2" :
      profile == 244 ? "High 4:4:4" : nullptr;
    videoCodecStorage = "H.264 ";
    videoCodecStorage += profileName ? profileName : "Profile " + std::to_string(profile);
    if (level) {
      const char* levelName = GetH264LevelName(static_cast<uint8_t>(level), constraints);
      videoCodecStorage += " L";
      videoCodecStorage += levelName ? levelName : std::to_string(level);
    }
    videoCodec = videoCodecStorage.c_str();
  } else if (family == 2) {
    const char* profileName = profile == 1 ? "Main" : profile == 2 ? "Main 10" :
      profile == 3 ? "Main Still Picture" : nullptr;
    videoCodecStorage = "HEVC ";
    videoCodecStorage += profileName ? profileName : "Profile " + std::to_string(profile);
    if (level) {
      videoCodecStorage += " L";
      videoCodecStorage += std::to_string(level / 30);
      videoCodecStorage += ".";
      videoCodecStorage += std::to_string((level % 30) / 3);
    }
    videoCodec = videoCodecStorage.c_str();
  } else if (family == 3) {
    const char* profileName = profile == 0 ? "Main" : profile == 1 ? "High" :
      profile == 2 ? "Professional" : nullptr;
    videoCodecStorage = "AV1 ";
    videoCodecStorage += profileName ? profileName : "Profile " + std::to_string(profile);
    if (level) {
      videoCodecStorage += " L";
      videoCodecStorage += std::to_string(level);
    }
    if (bitDepth) {
      videoCodecStorage += " ";
      videoCodecStorage += std::to_string(bitDepth);
      videoCodecStorage += "-bit";
    }
    videoCodec = videoCodecStorage.c_str();
  }
  append("Video stream: %ux%u (Codec: %s)\n",
    s_Width, s_Height, videoCodec);

  const bool audioEnabled =
    g_Instance != nullptr && g_Instance->m_AudioBackend != AudioBackend::Disabled;
  if (!audioEnabled) {
    append("Audio stream: -\n");
    return;
  }

  const int registeredAudioCodec = g_Instance->m_AudioTrackCodec.load();
  const int channels = g_Instance->m_AudioTrackChannels.load();
  const bool opusToDolbyFallback = g_Instance->m_OpusToDolbyTranscode.load();
  const bool ac3Negotiated = LiIsAc3AudioNegotiated();
  const bool eac3Negotiated = LiIsEac3AudioNegotiated();
  const char* audioCodec = opusToDolbyFallback
    ? (kOpusDolbyTranscodeEac3 ? "E-AC-3" : "AC-3")
    : (registeredAudioCodec == kAudioTrackCodecPcm ? "PCM" :
      registeredAudioCodec == kAudioTrackCodecOpus ? "OPUS" :
      registeredAudioCodec == kAudioTrackCodecAc3 ? "AC-3" :
      registeredAudioCodec == kAudioTrackCodecEac3 ? "E-AC-3" : "UNKNOWN");
  const int activeDecodingMode = g_Instance->m_AudioTrackDecodingMode.load();
  const char* decodingMode = activeDecodingMode == 1 ? "Hardware"
    : activeDecodingMode == 2 ? "Software"
    : "Unknown";
  const char* layout = channels == 2 ? "Stereo" :
    channels == 3 ? "3.0" :
    channels == 4 ? "3.1" :
    channels == 6 ? "5.1" : channels == 8 ? "7.1" : "-";
  const bool highQualityRequested = LiGetRequestedAudioQuality() == 1;
  const int hostReportedQuality = LiGetHostReportedAudioQuality();
  const char* qualityMarker = highQualityRequested
    ? (hostReportedQuality == 1 ? "|HQG" : (hostReportedQuality < 0 ? "|HQ" : ""))
    : "";
  append("Audio stream: %s%s [%s] (%s, %d channels)\n",
    audioCodec, qualityMarker, decodingMode, layout, channels);
  const bool inputIsAc3 = ac3Negotiated;
  const bool inputIsEac3 = eac3Negotiated;
  const int inputCodec = inputIsEac3 ? kAudioTrackCodecEac3 :
    inputIsAc3 ? kAudioTrackCodecAc3 : kAudioTrackCodecOpus;
  if (registeredAudioCodec != kAudioTrackCodecUnknown &&
      inputCodec != registeredAudioCodec) {
    const char* audioInputCodec = inputIsEac3 ? "E-AC-3" :
      inputIsAc3 ? "AC-3" : "OPUS";
    append("Audio input: %s\n", audioInputCodec);
  }
}

void MoonlightInstance::FormatVideoStats(VIDEO_STATS& stats, char* output, int length) {
  if (output == nullptr || length <= 0) return;
  output[0] = '\0';
  int offset = 0;
  auto append = [&](const char* format, auto... args) -> bool {
    if (offset < 0 || offset >= length) return false;
    const int remaining = length - offset;
    const int written = snprintf(output + offset, static_cast<size_t>(remaining), format, args...);
    if (written < 0 || written >= remaining) {
      output[length - 1] = '\0';
      return false;
    }
    offset += written;
    return true;
  };

  const bool audioEnabled =
    g_Instance != nullptr && g_Instance->m_AudioBackend != AudioBackend::Disabled;
  const bool opusToDolbyFallback = audioEnabled &&
    g_Instance->m_OpusToDolbyTranscode.load();

  
    if (std::isfinite(stats.totalFps) && stats.totalFps >= 0) {
      append("Video FPS: %.2f\n", stats.totalFps);
    } else {
      append("Video FPS: -\n");
    }

    const float audioBitrate = opusToDolbyFallback
      ? stats.receivedAudioOutputBitrateKbps : stats.receivedAudioBitrateKbps;
    if (audioEnabled && std::isfinite(audioBitrate) && audioBitrate >= 0) {
      append("Audio bitrate: %.0f kbps\n", audioBitrate);
      if (opusToDolbyFallback) {
        if (std::isfinite(stats.receivedAudioBitrateKbps) &&
            stats.receivedAudioBitrateKbps >= 0) {
          append("Audio input bitrate: %.0f kbps\n", stats.receivedAudioBitrateKbps);
        } else {
          append("Audio input bitrate: - kbps\n");
        }
      }
    } else if (audioEnabled) {
      append("Audio bitrate: - kbps\n");
    }
    const bool emssUpmixActive = audioEnabled &&
      g_Instance->m_AudioBackend == AudioBackend::Emss &&
      g_Instance->m_SurroundUpmixEnabled.load(std::memory_order_relaxed);
    if (opusToDolbyFallback || emssUpmixActive) {
      const double transcodeAverage = opusToDolbyFallback
        ? g_Instance->m_OpusDolbyTranscodeLatencyMs.load(std::memory_order_relaxed)
        : 0.0;
      const double callbackMaximumMs =
        static_cast<double>(g_Instance->m_EmssAudioCallbackTiming.MaxNs()) / 1000000.0;
      const double callbackP99Ms =
        static_cast<double>(g_Instance->m_EmssAudioCallbackTiming.Percentile99Ns()) / 1000000.0;
      const double appendMaximumMs =
        static_cast<double>(g_Instance->m_EmssAppendPacketTiming.MaxNs()) / 1000000.0;
      const double appendP99Ms =
        static_cast<double>(g_Instance->m_EmssAppendPacketTiming.Percentile99Ns()) / 1000000.0;
      if (opusToDolbyFallback) {
        append("Audio transcode: %.2f | A(max/p99) %.2f/%.2f | "
               "AP(max/p99) %.2f/%.2f | F %llu\n",
          transcodeAverage, callbackMaximumMs, callbackP99Ms,
          appendMaximumMs, appendP99Ms,
          static_cast<unsigned long long>(
            g_Instance->m_EmssAppendPacketFailures.load(std::memory_order_relaxed)));
      } else {
        append("Audio transcode: - | A(max/p99) %.2f/%.2f | "
               "AP(max/p99) %.2f/%.2f | F %llu\n",
          callbackMaximumMs, callbackP99Ms, appendMaximumMs, appendP99Ms,
          static_cast<unsigned long long>(
            g_Instance->m_EmssAppendPacketFailures.load(std::memory_order_relaxed)));
      }
    }

    if (audioEnabled) {
      append("Audio FEC: %u recovered · %u failed · %u out-of-order\n",
        s_AudioFecWindowStats.recoveredPackets,
        s_AudioFecWindowStats.failedBlocks,
        s_AudioFecWindowStats.outOfOrderPackets);
    }

    char receivedFps[24], decodedFps[24], renderedFps[24];
    if (!std::isfinite(stats.receivedFps) || stats.receivedFps < 0) {
      snprintf(receivedFps, sizeof(receivedFps), "-");
    } else {
      snprintf(receivedFps, sizeof(receivedFps), "%.2f", stats.receivedFps);
    }
    if (!std::isfinite(stats.decodedFps) || stats.decodedFps < 0) {
      snprintf(decodedFps, sizeof(decodedFps), "-");
    } else {
      snprintf(decodedFps, sizeof(decodedFps), "%.2f", stats.decodedFps);
    }
    if (!std::isfinite(stats.renderedFps) || stats.renderedFps < 0) {
      snprintf(renderedFps, sizeof(renderedFps), "-");
    } else {
      snprintf(renderedFps, sizeof(renderedFps), "%.2f", stats.renderedFps);
    }
    append("Frame rates: %s Recv | %s Dec | %s Accepted\n",
      receivedFps, decodedFps, renderedFps);

    if (std::isfinite(stats.receivedBitrate) && stats.receivedBitrate >= 0) {
      append("Incoming bitrate from network: %.2f Mbps\n", stats.receivedBitrate);
    } else {
      append("Incoming bitrate from network: -\n");
    }
  

  
    char rttBuffer[64];
    const char* rttString = "N/A";
    if (stats.lastRtt > 0) {
      snprintf(rttBuffer, sizeof(rttBuffer), "%u ms (variance: %u ms)",
        stats.lastRtt, stats.lastRttVariance);
      rttString = rttBuffer;
    }

    if (stats.totalFrames > 0 && stats.networkDroppedFrames <= stats.totalFrames) {
      append("Frames missing from stream: %.2f%%\n",
        100.0 * static_cast<double>(stats.networkDroppedFrames) /
        static_cast<double>(stats.totalFrames));
    } else {
      append("Frames missing from stream: -\n");
    }
    append("Average network latency: %s\n", rttString);

    if (stats.decodedFrames > 0) {
      append("Average decoding time: %.2f ms\n",
        static_cast<double>(stats.totalDecodeTime) / stats.decodedFrames);
    } else {
      append("Average decoding time: -\n");
    }
    if (stats.renderedFrames > 0) {
      append("Average frame queue delay: %.2f ms\n",
        static_cast<double>(stats.totalPacerTime) / stats.renderedFrames);
      append("Average renderer submit time: %.2f ms\n",
        static_cast<double>(stats.totalRenderTime) / stats.renderedFrames);
    } else {
      append("Average frame queue delay: -\n");
      append("Average renderer submit time: -\n");
    }
  
}

void* MoonlightInstance::PerformanceStatsThreadFunc(void* context) {
  MoonlightInstance* instance = static_cast<MoonlightInstance*>(context);
  uint32_t lastGeneration = UINT32_MAX;

  for (;;) {
    PerformanceStatsSnapshot snapshot{};
    {
      std::unique_lock<std::mutex> lock(instance->m_PerformanceStatsMutex);
      instance->m_PerformanceStatsChanged.wait(lock, [&]() {
        return instance->m_PerformanceStatsThreadStop ||
          instance->m_PerformanceStatsSnapshotPending;
      });
      if (instance->m_PerformanceStatsThreadStop) {
        return nullptr;
      }
      snapshot = instance->m_PerformanceStatsSnapshot;
      instance->m_PerformanceStatsSnapshotPending = false;
    }

    // If a disable request arrives during a snapshot, let the current worker
    // pass finish before the UI is told that the overlay has been hidden.
    // Once TogglePerformanceStats() returns with stats disabled, no worker
    // calculations remain in flight.
    std::lock_guard<std::mutex> workerLock(instance->m_PerformanceStatsWorkerMutex);

    auto snapshotIsCurrent = [&]() {
      return instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) &&
        instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed) ==
          snapshot.generation;
    };
    auto postIfCurrent = [&](const std::string& message) {
      std::lock_guard<std::mutex> lock(instance->m_PerformanceStatsDispatchMutex);
      if (
          !instance->m_PerformanceStatsEnabled.load(std::memory_order_relaxed) ||
          instance->m_PerformanceStatsGeneration.load(std::memory_order_relaxed) !=
            snapshot.generation) {
        return false;
      }
      PostToJsAsync(message);
      return true;
    };
    if (!snapshotIsCurrent()) {
      continue;
    }

    // Reset cumulative FEC baselines on each enable/disable transition.
    if (lastGeneration != snapshot.generation) {
      lastGeneration = snapshot.generation;
      s_AudioFecStatsBaselineValid = false;
      s_AudioFecWindowStats = {};
    }
    if (!snapshotIsCurrent()) continue;
    UpdateAudioFecWindowStats();
    if (!snapshotIsCurrent()) continue;

    VIDEO_STATS stats{};
    stats.receivedBitrate = snapshot.intervalMs > 0
      ? (static_cast<double>(snapshot.videoBytes) * 8.0) /
        (static_cast<double>(snapshot.intervalMs) * 1000.0)
      : 0.0;
    AddVideoStats(snapshot.previousWindow, stats);
    AddVideoStats(snapshot.activeWindow, stats);
    stats.receivedAudioBitrateKbps = snapshot.intervalMs > 0
      ? (static_cast<float>(snapshot.audioBytesReceived) * 8.0f) / snapshot.intervalMs
      : 0.0f;
    stats.receivedAudioOutputBitrateKbps = snapshot.intervalMs > 0
      ? (static_cast<float>(snapshot.audioBytesOutput) * 8.0f) / snapshot.intervalMs
      : 0.0f;

    if (!snapshotIsCurrent()) continue;
    if (!instance->m_PerformanceStatsSessionInfoSent.load(std::memory_order_relaxed) &&
        instance->m_StatsLayoutVideoReady.load(std::memory_order_acquire)) {
      char sessionInfo[1024] = {};
      FormatVideoSessionInfo(sessionInfo, sizeof(sessionInfo));
      CAPTURE_TIMING_INFO captureTimingInfo = {};
      const bool captureTimingSupported = instance->m_HostUsageStatsEnabled &&
        LiGetCaptureTimingInfo(&captureTimingInfo) && captureTimingInfo.supported;
      const std::string sessionInfoMessage =
        std::string("StatsSessionInfoMsg: v2|") +
        std::to_string(instance->m_StatsLayoutSessionId) + "|" +
        (captureTimingSupported ? "1|" : "0|") +
        (instance->m_SlowOpusDecoderActive.load(std::memory_order_relaxed) ? "1|" : "0|") +
        (LiGetCurrentHostDisplayHdrMode() ? "1\n" : "0\n") +
        sessionInfo;
      if (!postIfCurrent(sessionInfoMessage)) continue;
      instance->m_PerformanceStatsSessionInfoSent.store(true, std::memory_order_relaxed);
    }

    std::fill(s_StatString.begin(), s_StatString.end(), '\0');
    FormatVideoStats(stats, s_StatString.data(), static_cast<int>(s_StatString.size()));
    if (!snapshotIsCurrent()) continue;
    if (!postIfCurrent(std::string("StatMsg: ") + s_StatString.data())) continue;

    if (instance->m_HostUsageStatsEnabled &&
        stats.framesWithHostProcessingLatency > 0) {
      char hostLatencyMessage[128];
      const int hostLatencyMessageLength = snprintf(
        hostLatencyMessage, sizeof(hostLatencyMessage),
        "HostLatencyMsg: %.1f,%.1f,%.1f",
        (float)stats.minHostProcessingLatency / 10,
        (float)stats.maxHostProcessingLatency / 10,
        (float)stats.totalHostProcessingLatency / 10 /
          stats.framesWithHostProcessingLatency
      );
      if (snapshotIsCurrent() && hostLatencyMessageLength > 0 &&
          hostLatencyMessageLength < (int)sizeof(hostLatencyMessage)) {
        if (!postIfCurrent(hostLatencyMessage)) continue;
      }
    }

    const uint64_t captureTimingAverageUs =
      stats.framesWithCaptureTimingLatency > 0
        ? stats.totalCaptureTimingLatencyUs / stats.framesWithCaptureTimingLatency
        : 0;
    char graphMessage[256];
    const int graphMessageLength = instance->m_HostUsageStatsEnabled
      ? snprintf(
          graphMessage, sizeof(graphMessage),
          "GraphMsg: %u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu",
          stats.lastRtt,
          stats.lastRttVariance,
          snapshot.activeWindow.networkDroppedFrames,
          s_AudioFecWindowStats.recoveredPackets,
          s_AudioFecWindowStats.failedBlocks,
          s_AudioFecWindowStats.outOfOrderPackets,
          stats.framesWithCaptureTimingLatency,
          static_cast<unsigned long long>(stats.minCaptureTimingLatencyUs),
          static_cast<unsigned long long>(stats.maxCaptureTimingLatencyUs),
          static_cast<unsigned long long>(captureTimingAverageUs))
      : snprintf(
          graphMessage, sizeof(graphMessage),
          "GraphMsg: %u,%u,%u,%u,%u,%u",
          stats.lastRtt,
          stats.lastRttVariance,
          snapshot.activeWindow.networkDroppedFrames,
          s_AudioFecWindowStats.recoveredPackets,
          s_AudioFecWindowStats.failedBlocks,
          s_AudioFecWindowStats.outOfOrderPackets);
    if (snapshotIsCurrent() && graphMessageLength > 0 &&
        graphMessageLength < (int)sizeof(graphMessage)) {
      if (!postIfCurrent(graphMessage)) continue;
    }

    const bool hasStatisticsValues =
      stats.receivedFrames > 0 ||
      stats.decodedFrames > 0 ||
      stats.renderedFrames > 0 ||
      stats.totalFrames > 0 ||
      stats.networkDroppedFrames > 0 ||
      stats.lastRtt > 0 ||
      stats.framesWithHostProcessingLatency > 0 ||
      stats.framesWithCaptureTimingLatency > 0 ||
      snapshot.audioBytesReceived > 0;
    if (snapshotIsCurrent()) {
      if (!postIfCurrent(std::string("StatsSnapshotMsg: ") +
          (hasStatisticsValues ? "1" : "0"))) continue;
    }
  }
}

static uint32_t GetHardwareMetricsIntervalMs(const char* json, size_t length) {
  if (json == nullptr || length == 0) return 1000;
  const char* key = std::strstr(json, "\"interval_ms\"");
  if (key == nullptr || key >= json + length) return 1000;
  const char* colon = std::strchr(key, ':');
  if (colon == nullptr || colon >= json + length) return 1000;
  char* end = nullptr;
  long value = std::strtol(colon + 1, &end, 10);
  if (end == colon + 1 || value < 500) return 500;
  if (value > 10000) return 10000;
  return static_cast<uint32_t>(value);
}

bool MoonlightInstance::StartHardwareMetricsThread() {
  if (!m_HardwareMetricsSupported || m_HardwareMetricsThreadStarted) return true;
  {
    std::lock_guard<std::mutex> lock(m_HardwareMetricsMutex);
    m_HardwareMetricsStop = false;
    m_HardwareMetricsPollingEnabled = false;
    m_HardwareMetricsRequestContext = nullptr;
  }
  const int result = pthread_create(
    &m_HardwareMetricsThread, nullptr,
    MoonlightInstance::HardwareMetricsThreadFunc, this);
  if (result != 0) {
    m_HardwareMetricsThread = 0;
    ClLogMessage("Unable to start the hardware metrics worker (pthread_create=%d)\n", result);
    return false;
  }
  m_HardwareMetricsThreadStarted = true;
  return true;
}

void MoonlightInstance::SetHardwareMetricsPollingEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(m_HardwareMetricsMutex);
  if (!m_HardwareMetricsThreadStarted || m_HardwareMetricsStop) return;
  m_HardwareMetricsPollingEnabled = enabled && m_HardwareMetricsSupported;
  if (!m_HardwareMetricsPollingEnabled && m_HardwareMetricsRequestContext != nullptr) {
    http_request_context_cancel(
      static_cast<HTTP_REQUEST_CONTEXT*>(m_HardwareMetricsRequestContext));
  }
  m_HardwareMetricsChanged.notify_all();
}

void MoonlightInstance::StopHardwareMetricsThread() {
  if (!m_HardwareMetricsThreadStarted) return;
  {
    std::lock_guard<std::mutex> lock(m_HardwareMetricsMutex);
    m_HardwareMetricsStop = true;
    m_HardwareMetricsPollingEnabled = false;
    if (m_HardwareMetricsRequestContext != nullptr) {
      http_request_context_cancel(
        static_cast<HTTP_REQUEST_CONTEXT*>(m_HardwareMetricsRequestContext));
    }
    m_HardwareMetricsChanged.notify_all();
  }
  if (!pthread_equal(pthread_self(), m_HardwareMetricsThread)) {
    pthread_join(m_HardwareMetricsThread, nullptr);
  }
  m_HardwareMetricsThread = 0;
  m_HardwareMetricsThreadStarted = false;
}

void* MoonlightInstance::HardwareMetricsThreadFunc(void* context) {
  MoonlightInstance* instance = static_cast<MoonlightInstance*>(context);
  HTTP_REQUEST_CONTEXT* requestContext = http_request_context_create();
  if (requestContext == nullptr) {
    ClLogMessage("Unable to create the hardware metrics HTTP context\\n");
    return nullptr;
  }

  std::unique_lock<std::mutex> lock(instance->m_HardwareMetricsMutex);
  uint32_t intervalMs = 1000;
  bool loggedFirstHardwareMetricsResponse = false;

  while (!instance->m_HardwareMetricsStop) {
    instance->m_HardwareMetricsChanged.wait(lock, [&]() {
      return instance->m_HardwareMetricsStop ||
        instance->m_HardwareMetricsPollingEnabled;
    });
    if (instance->m_HardwareMetricsStop) break;
    if (!instance->m_HardwareMetricsPollingEnabled) continue;

    // The context (and its CURL easy handle/connection cache) belongs to this
    // worker for its entire lifetime. Reset cancellation before each new poll.
    http_request_context_reset(requestContext);
    instance->m_HardwareMetricsRequestContext = requestContext;
    const std::string url = instance->m_HardwareMetricsUrl;
    const std::string ppk = instance->m_HardwareMetricsPpk;
    lock.unlock();

    const auto requestStarted = std::chrono::steady_clock::now();
    PHTTP_DATA data = http_create_data();
    int result = data != nullptr
      ? http_request_with_context(url.c_str(), ppk.c_str(), data, requestContext, 2500)
      : -1;
    const auto requestFinished = std::chrono::steady_clock::now();
    const auto requestDurationMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
        requestFinished - requestStarted).count();

    std::string response;
    if (result == 0 && data != nullptr && data->size > 0) {
      response.assign(data->memory, data->size);
    }
    const size_t responseSize = data != nullptr ? data->size : 0;
    if (data != nullptr) http_free_data(data);

#if defined(MOONLIGHT_DEBUG_MODE) && MOONLIGHT_DEBUG_MODE
    // Hardware metrics payloads are diagnostic data: never print them in
    // Release builds. The compile-time guard removes this logging entirely.
    if (!response.empty() && !loggedFirstHardwareMetricsResponse &&
        response.find("\"version\"") != std::string::npos) {
      ClLogMessage("Hardware metrics first response JSON: %s\n", response.c_str());
      ClLogMessage(
        "Hardware metrics first response timing: duration=%lld ms, bytes=%zu\n",
        static_cast<long long>(requestDurationMs), responseSize);
      loggedFirstHardwareMetricsResponse = true;
    }
#endif

    if (!response.empty() &&
        response.find("\"interval_ms\"") != std::string::npos) {
      intervalMs = GetHardwareMetricsIntervalMs(response.c_str(), response.size());
    }

    lock.lock();
    const bool mayPublish = !instance->m_HardwareMetricsStop &&
      instance->m_HardwareMetricsPollingEnabled;
    if (instance->m_HardwareMetricsRequestContext == requestContext) {
      instance->m_HardwareMetricsRequestContext = nullptr;
    }
    lock.unlock();

    if (mayPublish && !response.empty() &&
        response.find("\"version\"") != std::string::npos) {
      PostToJsAsync(std::string("HardwareMetricsMsg: ") +
        std::to_string(instance->m_StatsLayoutSessionId) + "|" + response);
    }

    lock.lock();
    if (!instance->m_HardwareMetricsStop && instance->m_HardwareMetricsPollingEnabled) {
      instance->m_HardwareMetricsChanged.wait_for(
        lock, std::chrono::milliseconds(intervalMs), [&]() {
          return instance->m_HardwareMetricsStop ||
            !instance->m_HardwareMetricsPollingEnabled;
        });
    }
  }

  instance->m_HardwareMetricsRequestContext = nullptr;
  lock.unlock();
  http_request_context_free(requestContext);
  return nullptr;
}

void MoonlightInstance::TogglePerformanceStats() {
  // Keep concurrent UI toggles ordered, but publish a hide request before
  // waiting for an in-flight statistics worker pass to drain.
  std::lock_guard<std::mutex> toggleLock(m_PerformanceStatsToggleMutex);
  const bool enabled = !m_PerformanceStatsEnabled.load(std::memory_order_relaxed);

  if (enabled) {
    // Enabling is serialized with the worker so an older snapshot cannot run
    // concurrently with the new collection generation.
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
    {
      std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
      std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
      m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
      m_PerformanceStatsEnabled.store(true, std::memory_order_relaxed);
      m_PerformanceStatsSnapshotPending = false;
    }
    m_PerformanceStatsCallbackState.store(0x80000000u, std::memory_order_release);
    LiSetPerformanceStatsEnabled(true);
    SetHardwareMetricsPollingEnabled(true);
    PostToJs("StatsStateMsg: 1");

    if (!StartPerformanceStatsThread()) {
      {
        std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
        std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
        m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
        m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
        m_PerformanceStatsSnapshotPending = false;
        s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
      }
      DisableAndDrainPerformanceStatsCallbacks();
      SetHardwareMetricsPollingEnabled(false);
      LiSetPerformanceStatsEnabled(false);
      PostToJs("StatsStateMsg: 0");
      PostToJs("NoStatMsg: ");
      ClLogMessage("Unable to start the performance statistics worker\n");
      m_PerformanceStatsChanged.notify_all();
      return;
    }

    m_PerformanceStatsChanged.notify_all();
    return;
  }

  // Disable collection first. The worker's generation checks now prevent any
  // further calculations from being published; then wait for its current pass
  // to finish before telling the UI that the overlay is hidden.
  {
    std::lock_guard<std::mutex> dispatchLock(m_PerformanceStatsDispatchMutex);
    std::lock_guard<std::mutex> stateLock(m_PerformanceStatsMutex);
    m_PerformanceStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    m_PerformanceStatsEnabled.store(false, std::memory_order_relaxed);
    m_PerformanceStatsSnapshotPending = false;
    s_PerformanceStatsCollecting.store(false, std::memory_order_relaxed);
  }
  DisableAndDrainPerformanceStatsCallbacks();
  SetHardwareMetricsPollingEnabled(false);
  LiSetPerformanceStatsEnabled(false);
  {
    std::lock_guard<std::mutex> workerLock(m_PerformanceStatsWorkerMutex);
  }
  m_PerformanceStatsChanged.notify_all();
  PostToJs("StatsStateMsg: 0");
  PostToJs("NoStatMsg: ");
}

bool MoonlightInstance::WaitFor(std::condition_variable* variable, std::function<bool()> condition, std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(m_Mutex);
  variable->wait_for(lock, timeout, [&]() {
    return m_ConnectionCancelled.load() ||
      m_VideoBootstrapCancelled.load(std::memory_order_acquire) || condition();
  });
  return !m_ConnectionCancelled.load() &&
    !m_VideoBootstrapCancelled.load(std::memory_order_acquire) && condition();
}

int MoonlightInstance::MediaSetupWaitFailed(const char* step) {
  if (g_Instance->m_ConnectionCancelled ||
      g_Instance->m_VideoBootstrapCancelled.load(std::memory_order_acquire)) {
    ClLogMessage("Connection cancelled during %s wait\n", step);
    return -1;
  }
  ClLogMessage("Timed out after %lld ms during %s wait\n", (long long)kMediaSetupTimeout.count(), step);
  return ERROR_VIDEO_SETUP_FAILED;
}

DECODER_RENDERER_CALLBACKS MoonlightInstance::s_DrCallbacks = {
  .setup = MoonlightInstance::VidDecSetup,
  .stop = MoonlightInstance::VidDecStop,
  .cleanup = MoonlightInstance::VidDecCleanup,
  .submitDecodeUnit = MoonlightInstance::VidDecSubmitDecodeUnit,
  .capabilities = CAPABILITY_VIDEO_BOOTSTRAP | CAPABILITY_SLICES_PER_FRAME(4),
};
