#include "moonlight_wasm.hpp"

#include <cstdarg>
#include <cstring>
#include <string>

#include <emscripten.h>
#include <emscripten/threading.h>

void MoonlightInstance::ClStageStarting(int stage) {
  PostToJs(std::string("ProgressMsg: Starting ") + std::string(LiGetStageName(stage)) + std::string("..."));
}

void MoonlightInstance::ClStageFailed(int stage, int errorCode) {
  if (g_Instance && g_Instance->m_ConnectionCancelled) {
    return;
  }
  // Dedicated media setup errors are rendered by the stream termination transition.
  if (errorCode == ERROR_AUDIO_TRACK_NOT_SUPPORTED ||
      errorCode == ERROR_AUDIO_TRACK_ADD_FAILED ||
      errorCode == ERROR_VIDEO_TRACK_ADD_FAILED ||
      (stage == STAGE_VIDEO_STREAM_START &&
       (errorCode == ERROR_VIDEO_SETUP_FAILED || errorCode == ERROR_VIDEO_TRACK_NOT_SUPPORTED))) {
    return;
  }
  PostToJs(std::string("DialogMsg: ") + std::string(LiGetStageName(stage)) + std::string(" failed (error ") + std::to_string(errorCode) + std::string(")"));
}

void MoonlightInstance::ClConnectionStarted(void) {
  emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_V, onConnectionStarted);
}

void onConnectionStopped(int errorCode, int generationLow, int generationHigh);
void onStopStreamRequested(int generationLow, int generationHigh);

void MoonlightInstance::ClConnectionGenerationStarted(uint64_t generation) {
  if (g_Instance != nullptr) {
    g_Instance->m_ConnectionGeneration.store(generation, std::memory_order_release);
  }
}

void MoonlightInstance::ClConnectionTerminatedEx(int errorCode, uint64_t generation) {
  // Carry both halves through the Emscripten main-thread trampoline. All state
  // changes and stale-generation checks happen on the main runtime thread.
  const int generationLow = static_cast<int32_t>(static_cast<uint32_t>(generation));
  const int generationHigh = static_cast<int32_t>(static_cast<uint32_t>(generation >> 32));
  if (errorCode == ML_ERROR_GRACEFUL_TERMINATION) {
    emscripten_sync_run_in_main_runtime_thread(
      EM_FUNC_SIG_VII, onStopStreamRequested, generationLow, generationHigh);
    return;
  }
  emscripten_sync_run_in_main_runtime_thread(
    EM_FUNC_SIG_VIII, onConnectionStopped, errorCode, generationLow, generationHigh);
}

void MoonlightInstance::ClDisplayMessage(const char* message) {
  if (g_Instance && g_Instance->m_ConnectionCancelled) {
    return;
  }
  PostToJs(std::string("DialogMsg: ") + std::string(message));
}

void MoonlightInstance::ClDisplayTransientMessage(const char* message) {
  PostToJs(std::string("TransientMsg: ") + std::string(message));
}

void onConnectionStarted() {
  g_Instance->OnConnectionStarted(0);
}

void onConnectionStopped(int errorCode, int generationLow, int generationHigh) {
  const uint64_t generation =
    static_cast<uint64_t>(static_cast<uint32_t>(generationLow)) |
    (static_cast<uint64_t>(static_cast<uint32_t>(generationHigh)) << 32);
  if (g_Instance == nullptr ||
      g_Instance->m_ConnectionGeneration.load(std::memory_order_acquire) != generation) {
    return;
  }
  g_Instance->OnConnectionStopped(static_cast<uint32_t>(errorCode), generation);
}

void onStopStreamRequested(int generationLow, int generationHigh) {
  const uint64_t generation =
    static_cast<uint64_t>(static_cast<uint32_t>(generationLow)) |
    (static_cast<uint64_t>(static_cast<uint32_t>(generationHigh)) << 32);
  if (g_Instance != nullptr &&
      g_Instance->m_ConnectionGeneration.load(std::memory_order_acquire) == generation) {
    g_Instance->StopConnection();
  }
}

void MoonlightInstance::ClLogMessage(const char* format, ...) {
#if MOONLIGHT_DEBUG_MODE
  va_list va;
  char message[1024];

  va_start(va, format);
  vsnprintf(message, sizeof(message), format, va);
  va_end(va);

  // fprintf(stderr, ...) processes message in parts, so logs from different
  // threads may interleave. Send whole message at once to minimize this.
  emscripten_log(EM_LOG_CONSOLE, "%s", message);
#else
  (void)format;
#endif
}

void MoonlightInstance::ClConnectionStatusUpdate(int connectionStatus) {
  if (g_Instance->m_DisableWarningsEnabled == false) {
    switch (connectionStatus) {
      case CONN_STATUS_OKAY:
        PostToJs(std::string("NoWarningMsg: ") + std::string("Connection to PC has been improved."));
        break;
      case CONN_STATUS_POOR:
        PostToJs(std::string("WarningMsg: ") + std::string("Slow connection to PC.\nReduce your bitrate!"));
        break;
      default:
        break;
    }
  }
}

CONNECTION_LISTENER_CALLBACKS MoonlightInstance::s_ClCallbacks = {
  .stageStarting = MoonlightInstance::ClStageStarting,
  .stageFailed = MoonlightInstance::ClStageFailed,
  .connectionStarted = MoonlightInstance::ClConnectionStarted,
  .connectionTerminatedEx = MoonlightInstance::ClConnectionTerminatedEx,
  .connectionGenerationStarted = MoonlightInstance::ClConnectionGenerationStarted,
  .logMessage = MoonlightInstance::ClLogMessage,
  .rumble = MoonlightInstance::ClControllerRumble,
  .connectionStatusUpdate = MoonlightInstance::ClConnectionStatusUpdate,
};
