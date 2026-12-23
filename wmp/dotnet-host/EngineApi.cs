using System;
using System.Globalization;
using System.Runtime.InteropServices;

namespace MoonlightWmpHost
{
    // Frozen managed view of the public C ABI in wmp/upstream/mlclient/mlengine.h.
    // All delegates must remain rooted for the lifetime of the loaded engine.
    internal sealed class EngineApi
    {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
        internal struct SessionConfig
        {
            public int StructSize;
            [MarshalAs(UnmanagedType.LPStr)] public string Host;
            public int Width, Height, Fps, BitrateKbps;
            [MarshalAs(UnmanagedType.LPStr)] public string RikeyHex;
            public int RikeyId;
            [MarshalAs(UnmanagedType.LPStr)] public string AppVersion;
            [MarshalAs(UnmanagedType.LPStr)] public string GfeVersion;
            [MarshalAs(UnmanagedType.LPStr)] public string RtspUrl;
            public int ServerCodecModeSupport;
            [MarshalAs(UnmanagedType.LPStr)] public string VideoCodec;
            public int Hdr;
            [MarshalAs(UnmanagedType.LPStr)] public string AudioConfig;
            public int FullRange, AudioEnabled, GameMode, DebugMode;
            public int DolbyPassthroughEnabled;
            public int PerformanceStatsEnabled, ConnectionWarningsEnabled;
            public int AudioPlaybackMode;
            public int LegacyModeEnabled;
            public int ReservedFramePacingAbi;
            public int VideoSyncEnabled;
            public int AudioSyncEnabled;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct Stats
        {
            public int StructSize;
            public int Running;
            public int DepthMs;
            public int AudioDepthMs;
            public uint PlayingMs;
            public uint Submitted;
            public uint DroppedLate;
            public uint DroppedFull;
            public uint FpsSubmitted;
            public uint Underruns;
            public uint Overruns;
            public uint Errors;
            public uint LastError;
            public uint Recoveries;
            public int RecoveryState;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct NudgeDiagnostic
        {
            public int StructSize;
            public int State;
            public int Severity;
            public int Candidate;
            public int ErrorMs;
            public int CorrectionMs;
            public uint WindowSecs;
            public uint DroppedRecords;
            public uint Epoch;
            public uint CatchupCompleted;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct StreamInfo
        {
            public int StructSize;
            public uint VideoFormat;
            public uint VideoWidth;
            public uint VideoHeight;
            public uint VideoFps;
            public uint H264LevelIdc;
            public uint AudioCodec;
            public uint AudioChannels;
            public uint AudioSampleRate;
            public uint AudioInputChannels;
            public uint AudioTranscodeLatencyUs;
            public uint VideoBitrateKbps;
            public uint AudioBitrateKbps;
            public uint AudioOutputBitrateKbps;
            public uint NetworkRttMs;
            public uint NetworkVarianceMs;
            public float VideoFpsReceived;
            public float VideoFpsDecoded;
            public float VideoFpsRendered;
            public uint NetworkDroppedPercentX100;
            public uint AverageReassemblyUs;
            public uint AverageDecodeUs;
            public uint AverageRenderUs;
            public uint HostLatencyMinTenthsMs;
            public uint HostLatencyMaxTenthsMs;
            public uint HostLatencyAvgTenthsMs;
            public uint VideoDroppedFramesInterval;
            public uint AudioFecRecovered;
            public uint AudioFecFailed;
            public uint AudioFecOutOfOrder;
            public float VideoFpsTotal;
            public int EncryptionStatus;
            public uint VideoHdrActive;
            public uint AudioInputCodec;
            public uint AverageFrameQueueDelayUs;
            public uint FrameQueueDelaySampleCount;
            public uint VideoCodecFamily, VideoProfileIdc, VideoLevelIdc, VideoConstraintFlags;
        }

        // Layout mirrors wmp/service/src/wmp_esplus_abi.h. Function pointers are
        // opaque: managed code only asks the native probe to inspect them.
        [StructLayout(LayoutKind.Sequential)]
        internal struct CaptureTimingInfo
        {
            public int StructSize;
            public uint Supported;
            public uint Synchronized;
            public uint SampleCount;
            public ulong MinLatencyUs;
            public ulong MaxLatencyUs;
            public ulong AverageLatencyUs;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct EsplusApi
        {
            public IntPtr Library;
            public IntPtr Create;
            public IntPtr Open;
            public IntPtr Close;
            public IntPtr Destroy;
            public IntPtr PrepareAsync;
            public IntPtr Start;
            public IntPtr Stop;
            public IntPtr SubmitPacket;
            // Reserved ABI slot; not an exposed ESPlus capability.
            public IntPtr SubmitEosPacket;
            // Keep these optional ABI-discovery entries in the same position as
            // wmp_esplus_api_t. Native probe/close write the complete structure.
            public IntPtr GetSizeOfEsPacket;
            public IntPtr GetSizeOfEsTzPacket;
            // Reserved ABI slot; not an exposed ESPlus capability.
            public IntPtr SetDisplayEcoreSubsurface;
            public IntPtr SetEcoreDisplay;
            public IntPtr SetDisplayMode;
            public IntPtr GetPlayingTime;
            public IntPtr Seek;
            // Keep every optional native field, including SET-only controls,
            // even though managed code treats these function pointers as opaque.
            public IntPtr Flush;
            public IntPtr SetFlushDoneCb;
            public IntPtr SetLowLatencyMode;
            public IntPtr GetErrorString;
            public IntPtr SetVideoStreamInfo;
            public IntPtr SetAudioStreamInfo;
            public IntPtr AddVideoStreamInfo;
            public IntPtr AddAudioStreamInfo;
            public int SelectedFamily;
        }

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void StageCallbackFn(int stage, [MarshalAs(UnmanagedType.LPStr)] string name);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SetStageCallbackFn(StageCallbackFn callback);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void ConnectionStatusCallbackFn(int status);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SetConnectionStatusCallbackFn(ConnectionStatusCallbackFn callback);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void LogCallbackFn(IntPtr line);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SetLogCallbackFn(LogCallbackFn callback);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int RunningFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int VideoReadyFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int VideoStartCompletedFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void StopFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SendKeyFn(int keyCode, int keyAction, int modifiers);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SendMouseMoveFn(int deltaX, int deltaY);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SendMouseButtonFn(int button, int pressed);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SendMouseScrollFn(int amount);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GamepadArrivalFn(int index, int activeMask, int type,
            uint supportedButtons, int capabilities);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GamepadStateFn(int index, int activeMask, int buttons,
            int leftTrigger, int rightTrigger, int lsX, int lsY, int rsX, int rsY);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int ActiveAudioCodecFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int AudioProcessingRouteFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int SurroundUpmixStatusFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int SurroundUpmixFailureCodeFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int SurroundUpmixFailureDiagnosticFn(
            out int failureCode, out int failureStage, out int failureAvError);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int SetSurroundUpmixEnabledFn(int enabled, ulong requestId);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SurroundUpmixCallbackFn(ulong requestId, int enabled, int success);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SetSurroundUpmixCallbackFn(SurroundUpmixCallbackFn callback);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int AudioQualityFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate uint TakeOpusSoftwareDecodeAverageUsFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GetStatsFn(ref Stats stats);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GetNudgeDiagnosticFn(ref NudgeDiagnostic diagnostic);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GetStreamInfoFn(ref StreamInfo info);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GetCaptureTimingInfoFn(ref CaptureTimingInfo info);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GetEncryptionStatusFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int LowLatencyModeActiveFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int GameModeActiveFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int LegacyModeActiveFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int VideoSyncStatusFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void SetPerformanceStatsEnabledFn(int enabled);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int LastErrorFn([Out] byte[] buffer, int capacity);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int StartSessionConfigFn(ref SessionConfig config);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int MakeCertFn(out IntPtr certPem, out IntPtr keyPem);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int HttpInitFn(string certPem, string keyPem, string uniqueId);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int OpenUrlFn(string url, string ppk, out IntPtr output, out int outputLength);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int OpenUrlWithTimeoutsFn(string url, string ppk, int connectTimeoutMs,
            int requestTimeoutMs, out IntPtr output, out int outputLength);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate IntPtr HttpRequestContextCreateFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void HttpRequestContextActionFn(IntPtr context);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int OpenUrlWithContextFn(string url, string ppk, IntPtr context,
            int timeoutMs, out IntPtr output, out int outputLength);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int PairFn(int serverMajor, string address, int httpPort, string pin,
            out IntPtr serverCertPem);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void CancelRequestFn();

        [StructLayout(LayoutKind.Sequential)]
        internal struct NetworkTestProgress
        {
            internal int Event;
            internal int Completed;
            internal int Cancelled;
            internal int MeasurementStarted;
            internal double ElapsedMs;
            internal ulong Bytes;
            internal ulong SuccessfulRequests;
            internal ulong FailedRequests;
            internal double AverageMbps;
            internal double AverageLatencyMs;
            internal double MinPassMbps;
            internal double MaxPassMbps;
            internal ulong PassCount;
            internal ulong BaselineBytes;
            internal uint BaselineAssetCount;
            internal uint BaselineErrors;
            internal uint CurrentAsset;
            internal uint TotalAssets;
            internal int ErrorCode;
            internal IntPtr ErrorMessage;
        }

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void NetworkTestProgressFn(IntPtr progress, IntPtr userdata);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int NetworkTestRunFn(string baseUrlHttps, string uniqueId, string ppk,
            uint durationMs, NetworkTestProgressFn progress, IntPtr userdata);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void NetworkTestCancelFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void NetworkTestPrepareFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void ResetCancelRequestFn();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int StunFn(out IntPtr externalIpv4);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int WakeOnLanFn(string macAddress);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        internal delegate int ProbeHostFn(string address, int port, int timeoutMs);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate void FreeFn(IntPtr pointer);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int EsplusProbeFn(ref EsplusApi api, [Out] byte[] report, uint capacity);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate IntPtr EsplusNameFn(int value);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate void EsplusCloseFn(ref EsplusApi api);

        private static readonly StageCallbackFn NativeStageCallback = HostProtocol.NativeStageStarting;
        private static readonly ConnectionStatusCallbackFn NativeConnectionStatusCallback = HostProtocol.NativeConnectionStatusUpdate;
        private static readonly LogCallbackFn NativeLogCallback = HostProtocol.NativeLogLine;
        private static readonly LogCallbackFn NativeDiagnosticCallback = HostProtocol.NativeDiagnosticMarkerLine;
        private static readonly SurroundUpmixCallbackFn NativeSurroundUpmixCallback = HostProtocol.NativeSurroundUpmixCompleted;
        private readonly SetSurroundUpmixCallbackFn _setSurroundUpmixCallback;
        private readonly SetStageCallbackFn _setStageCallback;
        private readonly SetConnectionStatusCallbackFn _setConnectionStatusCallback;
        private readonly SetLogCallbackFn _setLogCallback;
        private readonly SetLogCallbackFn _setDiagnosticCallback;

        internal void EnableStageCallbacks()
        {
            _setStageCallback(NativeStageCallback);
            _setConnectionStatusCallback(NativeConnectionStatusCallback);
            _setLogCallback(NativeLogCallback);
            _setDiagnosticCallback(NativeDiagnosticCallback);
            _setSurroundUpmixCallback(NativeSurroundUpmixCallback);
        }

        internal readonly RunningFn Running;
        internal readonly VideoReadyFn VideoReady;
        internal readonly VideoStartCompletedFn VideoStartCompleted;
        internal readonly StopFn Stop;
        internal readonly SendKeyFn SendKey;
        internal readonly SendMouseMoveFn SendMouseMove;
        internal readonly SendMouseButtonFn SendMouseButton;
        internal readonly SendMouseScrollFn SendMouseScroll;
        internal readonly GamepadArrivalFn GamepadArrival;
        internal readonly GamepadStateFn GamepadState;
        internal readonly ActiveAudioCodecFn GetActiveAudioCodec;
        internal readonly AudioProcessingRouteFn GetAudioProcessingRoute;
        internal readonly SurroundUpmixStatusFn GetSurroundUpmixStatus;
        internal readonly SurroundUpmixFailureCodeFn GetSurroundUpmixFailureCode;
        internal readonly SurroundUpmixFailureDiagnosticFn GetSurroundUpmixFailureDiagnostic;
        internal readonly SetSurroundUpmixEnabledFn SetSurroundUpmixEnabled;
        internal readonly AudioQualityFn GetRequestedAudioQuality;
        internal readonly AudioQualityFn GetHostReportedAudioQuality;
        internal readonly TakeOpusSoftwareDecodeAverageUsFn TakeOpusSoftwareDecodeAverageUs;
        internal readonly GetStatsFn GetStats;
        internal readonly GetNudgeDiagnosticFn GetNudgeDiagnostic;
        internal readonly GetStreamInfoFn GetStreamInfo;
        internal readonly GetCaptureTimingInfoFn GetCaptureTimingInfo;
        internal readonly GetEncryptionStatusFn GetEncryptionStatus;
        internal readonly LowLatencyModeActiveFn GetLowLatencyModeActive;
        internal readonly GameModeActiveFn GetGameModeActive;
        internal readonly LegacyModeActiveFn GetLegacyModeActive;
        internal readonly VideoSyncStatusFn VideoSyncStatus;
        internal readonly SetPerformanceStatsEnabledFn SetPerformanceStatsEnabled;
        internal readonly LastErrorFn LastError;
        internal readonly StartSessionConfigFn StartSessionConfig;
        internal readonly MakeCertFn MakeCert;
        internal readonly HttpInitFn HttpInit;
        internal readonly OpenUrlFn OpenUrl;
        internal readonly OpenUrlWithTimeoutsFn OpenUrlWithTimeouts;
        internal readonly HttpRequestContextCreateFn CreateHttpRequestContext;
        internal readonly HttpRequestContextActionFn CancelHttpRequestContext;
        internal readonly HttpRequestContextActionFn ResetHttpRequestContext;
        internal readonly HttpRequestContextActionFn FreeHttpRequestContext;
        internal readonly OpenUrlWithContextFn OpenUrlWithContext;
        internal readonly PairFn Pair;
        internal readonly CancelRequestFn CancelRequest;
        internal readonly ResetCancelRequestFn ResetCancelRequest;
        internal readonly StunFn Stun;
        internal readonly WakeOnLanFn WakeOnLan;
        internal readonly ProbeHostFn ProbeHost;
        internal readonly FreeFn Free;
        internal readonly NetworkTestRunFn NetworkTestRun;
        internal readonly NetworkTestPrepareFn NetworkTestPrepare;
        internal readonly NetworkTestCancelFn NetworkTestCancel;

        private readonly EsplusProbeFn _esplusProbe;
        private readonly EsplusNameFn _esplusProbeResultName;
        private readonly EsplusNameFn _esplusFamilyName;
        private readonly EsplusCloseFn _esplusClose;
        private EsplusApi _esplusApi;
        private bool _esplusProbeCached;
        private bool _esplusPlaybackClockAvailable;

        internal bool EsplusPlaybackClockAvailable
        {
            get { return _esplusPlaybackClockAvailable; }
        }
        private int _esplusProbeResult;
        private string _esplusFamily = String.Empty;
        private string _esplusReport = String.Empty;

        // resolve must resolve symbols from the loaded libmlengine image, including
        // symbols in the manually mapped ELF image. No direct DllImport is used.
        internal EngineApi(Func<string, IntPtr> resolve)
        {
            if (resolve == null) throw new ArgumentNullException("resolve");

            _setStageCallback = Bind<SetStageCallbackFn>(resolve, "ml_engine_set_stage_cb");
            _setConnectionStatusCallback = Bind<SetConnectionStatusCallbackFn>(
                resolve, "ml_engine_set_connection_status_cb");
            _setLogCallback = Bind<SetLogCallbackFn>(resolve, "ml_engine_set_log_cb");
            _setDiagnosticCallback = Bind<SetLogCallbackFn>(resolve, "ml_engine_set_diag_cb");
            Running = Bind<RunningFn>(resolve, "ml_engine_running");
            VideoReady = Bind<VideoReadyFn>(resolve, "ml_engine_video_ready");
            VideoStartCompleted = Bind<VideoStartCompletedFn>(resolve, "ml_engine_video_start_completed");
            Stop = Bind<StopFn>(resolve, "ml_engine_stop");
            SendKey = Bind<SendKeyFn>(resolve, "ml_engine_send_key");
            SendMouseMove = Bind<SendMouseMoveFn>(resolve, "ml_engine_send_mouse_move");
            SendMouseButton = Bind<SendMouseButtonFn>(resolve, "ml_engine_send_mouse_button");
            SendMouseScroll = Bind<SendMouseScrollFn>(resolve, "ml_engine_send_mouse_scroll");
            GamepadArrival = Bind<GamepadArrivalFn>(resolve, "ml_engine_gamepad_arrival");
            GamepadState = Bind<GamepadStateFn>(resolve, "ml_engine_gamepad_state");
            GetActiveAudioCodec = Bind<ActiveAudioCodecFn>(
                resolve, "ml_engine_get_active_audio_codec");
            GetAudioProcessingRoute = Bind<AudioProcessingRouteFn>(
                resolve, "ml_engine_get_audio_processing_route");
            GetSurroundUpmixStatus = Bind<SurroundUpmixStatusFn>(
                resolve, "ml_engine_get_surround_upmix_status");
            GetSurroundUpmixFailureCode = BindOptional<SurroundUpmixFailureCodeFn>(
                resolve, "ml_engine_get_surround_upmix_failure_code");
            GetSurroundUpmixFailureDiagnostic = BindOptional<SurroundUpmixFailureDiagnosticFn>(
                resolve, "ml_engine_get_surround_upmix_failure_diagnostic");
            SetSurroundUpmixEnabled = Bind<SetSurroundUpmixEnabledFn>(
                resolve, "ml_engine_set_surround_upmix_enabled");
            _setSurroundUpmixCallback = Bind<SetSurroundUpmixCallbackFn>(
                resolve, "ml_engine_set_surround_upmix_callback");
            GetRequestedAudioQuality = Bind<AudioQualityFn>(
                resolve, "ml_engine_get_requested_audio_quality");
            GetHostReportedAudioQuality = Bind<AudioQualityFn>(
                resolve, "ml_engine_get_host_reported_audio_quality");
            TakeOpusSoftwareDecodeAverageUs = Bind<TakeOpusSoftwareDecodeAverageUsFn>(
                resolve, "ml_engine_take_opus_software_decode_average_us");
            GetStats = Bind<GetStatsFn>(resolve, "ml_engine_get_stats");
            GetNudgeDiagnostic = BindOptional<GetNudgeDiagnosticFn>(
                resolve, "ml_engine_get_nudge_diagnostic");
            GetStreamInfo = Bind<GetStreamInfoFn>(resolve, "ml_engine_get_stream_info");
            GetCaptureTimingInfo = Bind<GetCaptureTimingInfoFn>(
                resolve, "ml_engine_get_capture_timing_info");
            GetEncryptionStatus = Bind<GetEncryptionStatusFn>(
                resolve, "ml_engine_get_encryption_status");
            GetLowLatencyModeActive = Bind<LowLatencyModeActiveFn>(
                resolve, "ml_engine_low_latency_mode_active");
            GetGameModeActive = Bind<GameModeActiveFn>(
                resolve, "ml_engine_game_mode_active");
            GetLegacyModeActive = Bind<LegacyModeActiveFn>(
                resolve, "ml_engine_legacy_mode_active");
            VideoSyncStatus = Bind<VideoSyncStatusFn>(
                resolve, "ml_engine_video_sync_status");
            SetPerformanceStatsEnabled = Bind<SetPerformanceStatsEnabledFn>(
                resolve, "ml_engine_set_performance_stats_enabled");
            LastError = Bind<LastErrorFn>(resolve, "ml_engine_last_error");
            StartSessionConfig = Bind<StartSessionConfigFn>(
                resolve, "ml_engine_start_session_config");
            MakeCert = Bind<MakeCertFn>(resolve, "ml_engine_make_cert");
            HttpInit = Bind<HttpInitFn>(resolve, "ml_engine_http_init");
            OpenUrl = Bind<OpenUrlFn>(resolve, "ml_engine_open_url");
            OpenUrlWithTimeouts = Bind<OpenUrlWithTimeoutsFn>(resolve, "ml_engine_open_url_with_timeouts");
            CreateHttpRequestContext = BindOptional<HttpRequestContextCreateFn>(
                resolve, "ml_engine_http_request_context_create");
            CancelHttpRequestContext = BindOptional<HttpRequestContextActionFn>(
                resolve, "ml_engine_http_request_context_cancel");
            ResetHttpRequestContext = BindOptional<HttpRequestContextActionFn>(
                resolve, "ml_engine_http_request_context_reset");
            FreeHttpRequestContext = BindOptional<HttpRequestContextActionFn>(
                resolve, "ml_engine_http_request_context_free");
            OpenUrlWithContext = BindOptional<OpenUrlWithContextFn>(
                resolve, "ml_engine_open_url_with_context");
            Pair = Bind<PairFn>(resolve, "ml_engine_pair");
            CancelRequest = Bind<CancelRequestFn>(resolve, "ml_engine_cancel_request");
            ResetCancelRequest = Bind<ResetCancelRequestFn>(resolve, "ml_engine_reset_cancel_request");
            Stun = Bind<StunFn>(resolve, "ml_engine_stun");
            WakeOnLan = Bind<WakeOnLanFn>(resolve, "ml_engine_wake_on_lan");
            ProbeHost = Bind<ProbeHostFn>(resolve, "ml_engine_probe_host_ipv4");
            Free = Bind<FreeFn>(resolve, "ml_engine_free");
            NetworkTestRun = Bind<NetworkTestRunFn>(resolve, "ml_engine_network_test_run");
            NetworkTestPrepare = Bind<NetworkTestPrepareFn>(resolve, "ml_engine_network_test_prepare");
            NetworkTestCancel = Bind<NetworkTestCancelFn>(resolve, "ml_engine_network_test_cancel");

            // ESPlus discovery is deliberately delegated to the existing native
            // implementation. C# never resolves or calls proprietary ESPlus APIs.
            _esplusProbe = Bind<EsplusProbeFn>(resolve, "wmp_esplus_probe");
            _esplusProbeResultName = Bind<EsplusNameFn>(
                resolve, "wmp_esplus_probe_result_name");
            _esplusFamilyName = Bind<EsplusNameFn>(
                resolve, "wmp_esplus_family_name");
            _esplusClose = Bind<EsplusCloseFn>(resolve, "wmp_esplus_close");
        }

        internal string ProbeEsplus(out string family, out string report)
        {
            // This probe is for service status only. The streaming engine
            // performs its own probe and owns a separate ESPlus handle during
            // playback, so release this temporary discovery handle immediately.
            if (!_esplusProbeCached)
            {
                ValidateEsplusApiLayout();
                var bytes = new byte[2048];
                try
                {
                    _esplusProbeResult = _esplusProbe(
                        ref _esplusApi, bytes, (uint)bytes.Length);
                    _esplusReport = ReadUtf8(bytes);
                    _esplusFamily = PtrString(
                        _esplusFamilyName(_esplusApi.SelectedFamily));
                    _esplusPlaybackClockAvailable = _esplusApi.GetPlayingTime != IntPtr.Zero;
                }
                finally
                {
                    _esplusClose(ref _esplusApi);
                }
                _esplusProbeCached = true;
            }

            family = _esplusFamily;
            report = _esplusReport;
            return PtrString(_esplusProbeResultName(_esplusProbeResult));
        }

        private static void ValidateEsplusApiLayout()
        {
            // wmp_esplus_api_t contains 25 pointers followed by its family enum.
            // Check both the enum offset and the final padded size before native
            // code writes the structure through ref EsplusApi.
            int expectedFamilyOffset = 25 * IntPtr.Size;
            int expectedSize = (expectedFamilyOffset + sizeof(int) + IntPtr.Size - 1) &
                ~(IntPtr.Size - 1);
            int actualFamilyOffset = Marshal.OffsetOf(
                typeof(EsplusApi), "SelectedFamily").ToInt32();
            int actualSize = Marshal.SizeOf(typeof(EsplusApi));
            if (actualFamilyOffset != expectedFamilyOffset || actualSize != expectedSize)
            {
                throw new InvalidOperationException(
                    "ESPlus ABI layout mismatch: family offset " +
                    actualFamilyOffset.ToString(CultureInfo.InvariantCulture) +
                    " (expected " + expectedFamilyOffset.ToString(CultureInfo.InvariantCulture) +
                    "), structure size " + actualSize.ToString(CultureInfo.InvariantCulture) +
                    " (expected " + expectedSize.ToString(CultureInfo.InvariantCulture) + ")");
            }
        }

        internal int StartConfiguredSession(ref SessionConfig config)
        {
            config.StructSize = Marshal.SizeOf(typeof(SessionConfig));
            return StartSessionConfig(ref config);
        }

        internal int ReadLastError(out string diagnostic)
        {
            var bytes = new byte[2048];
            int code = LastError(bytes, bytes.Length);
            diagnostic = ReadUtf8(bytes);
            return code;
        }

        // Newer native engines expose code, stage and the original FFmpeg error.
        // Fall back to the legacy code-only getter for older packaged engines.
        internal string GetSurroundUpmixFailureDetail()
        {
            int legacyCode = GetSurroundUpmixFailureCode != null
                ? GetSurroundUpmixFailureCode() : 0;
            if (legacyCode == 0)
                return "0";

            if (GetSurroundUpmixFailureDiagnostic != null)
            {
                int code, stage, avError;
                if (GetSurroundUpmixFailureDiagnostic(
                        out code, out stage, out avError) == 0 &&
                    code == legacyCode && stage > 0)
                {
                    return code.ToString(CultureInfo.InvariantCulture) + ":" +
                        stage.ToString(CultureInfo.InvariantCulture) + ":" +
                        avError.ToString(CultureInfo.InvariantCulture);
                }
            }
            return legacyCode.ToString(CultureInfo.InvariantCulture);
        }

        private static T Bind<T>(Func<string, IntPtr> resolve, string name)
            where T : class
        {
            IntPtr address = resolve(name);
            if (address == IntPtr.Zero)
                throw new EntryPointNotFoundException(name);
            return (T)(object)Marshal.GetDelegateForFunctionPointer(address, typeof(T));
        }

        private static T BindOptional<T>(Func<string, IntPtr> resolve, string name)
            where T : class
        {
            IntPtr address = resolve(name);
            return address == IntPtr.Zero
                ? null
                : (T)(object)Marshal.GetDelegateForFunctionPointer(address, typeof(T));
        }

        private static string ReadUtf8(byte[] bytes)
        {
            int length = Array.IndexOf(bytes, (byte)0);
            if (length < 0) length = bytes.Length;
            return System.Text.Encoding.UTF8.GetString(bytes, 0, length);
        }

        private static string PtrString(IntPtr value)
        {
            return value == IntPtr.Zero ? String.Empty : Marshal.PtrToStringAnsi(value);
        }
    }
}
