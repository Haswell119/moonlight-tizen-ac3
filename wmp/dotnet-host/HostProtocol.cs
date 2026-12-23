using System;
using System.Diagnostics;
using System.Globalization;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Runtime.InteropServices;
using System.Threading;
using Tizen.Applications;
using Tizen.Applications.Messages;

namespace MoonlightWmpHost
{
    // Implements the existing moonlight-wmp/1 contract. The engine remains
    // the authority for running state and termination; this worker only
    // serializes lifecycle calls and forwards native events to the WebApp.
    internal static class HostProtocol
    {
        private const string Protocol = "moonlight-wmp/1";
        private const string WebAppId = "MoonLightS.MoonlightWasm";
        private const string ControlPortName = "MoonlightWmpControl";
        private const string SupervisorAppId = "MoonLightS.WmpSupervisor";
        private const string SupervisorControlPortName = "MoonlightWmpSupervisorControl";
        private const int StartupTimeoutSeconds = 15;


        private static readonly object Gate = new object();
        // Ensures an in-flight overlay sampling pass completes before a hide
        // transition is published to the WebApp.
        private static readonly object StatsCollectionGate = new object();
        private static readonly object StatsToggleGate = new object();
        private static readonly AutoResetEvent StatsStateChanged = new AutoResetEvent(false);
        // Native libgamestream HTTP state is process-global. Serialize HTTP
        // operations, while allowing cancel_request to interrupt an active call.
        private static readonly object NativeHttpGate = new object();
        // Synchronizes global cancellation with the active native open_url call.
        private static readonly object NativeHttpCancellationGate = new object();
        private static bool _nativeHttpCancellableOperationActive;
        // The native TLS identity is process-local and must be restored after every WMP restart.
        private static bool _httpInitialized;
        private static readonly object NativeHttpActivityGate = new object();
        private static readonly ManualResetEvent NativeHttpIdle = new ManualResetEvent(true);
        private static readonly ManualResetEvent HardwareMetricsEnabled = new ManualResetEvent(false);
        private static readonly ManualResetEvent HardwareMetricsStop = new ManualResetEvent(false);
        private static readonly object HardwareMetricsRequestGate = new object();
        private static Thread _hardwareMetricsThread;
        private static IntPtr _hardwareMetricsRequestContext = IntPtr.Zero;
        private static string _hardwareMetricsUrl;
        private static string _hardwareMetricsPpk;
        private static int _nativeHttpPendingOperations;
        private static MessagePort _port;
        private static EngineApi _engine;
        private sealed class SurroundUpmixPendingRequest
        {
            internal string AppId;
            internal string RemotePort;
            internal string MessageId;
            internal bool Enabled;
        }

        private sealed class NetworkTestRequest
        {
            internal string AppId;
            internal string RemotePort;
            internal string MessageId;
            internal string Token;
        }
        private sealed class NetworkTestProgressMessage
        {
            internal string AppId;
            internal string RemotePort;
            internal string EventName;
            internal string Detail;
        }
        private static readonly object NetworkTestProgressDispatchGate = new object();
        private static readonly Queue<NetworkTestProgressMessage> NetworkTestProgressMessages =
            new Queue<NetworkTestProgressMessage>();
        private static bool _networkTestProgressDispatchScheduled;
        private static readonly ManualResetEvent NetworkTestProgressIdle = new ManualResetEvent(true);
        private static void QueueNetworkTestProgress(
            string appId, string remotePort, string eventName, string detail)
        {
            lock (NetworkTestProgressDispatchGate)
            {
                NetworkTestProgressIdle.Reset();
                NetworkTestProgressMessages.Enqueue(new NetworkTestProgressMessage {
                    AppId = appId, RemotePort = remotePort,
                    EventName = eventName, Detail = detail
                });
                if (_networkTestProgressDispatchScheduled) return;
                _networkTestProgressDispatchScheduled = true;
                ThreadPool.QueueUserWorkItem(delegate
                {
                    while (true)
                    {
                        NetworkTestProgressMessage next;
                        lock (NetworkTestProgressDispatchGate)
                        {
                            if (NetworkTestProgressMessages.Count == 0)
                            {
                                _networkTestProgressDispatchScheduled = false;
                                NetworkTestProgressIdle.Set();
                                return;
                            }
                            next = NetworkTestProgressMessages.Dequeue();
                        }
                        try
                        {
                            Event(next.AppId, next.RemotePort, next.EventName, next.Detail);
                        }
                        catch (Exception ex)
                        {
                            Log.Error("WMP network-test progress dispatch failed: " + ex.Message);
                        }
                    }
                });
            }
        }

        private static readonly object NetworkTestGate = new object();
        private static NetworkTestRequest _networkTestRequest;
        private static readonly EngineApi.NetworkTestProgressFn NetworkTestProgressCallback =
            OnNetworkTestProgress;

        private static void OnNetworkTestProgress(IntPtr progressPointer, IntPtr userdata)
        {
            try
            {
                if (progressPointer == IntPtr.Zero) return;
                NetworkTestRequest request;
                lock (NetworkTestGate) request = _networkTestRequest;
                if (request == null) return;
                EngineApi.NetworkTestProgress p =
                    (EngineApi.NetworkTestProgress)Marshal.PtrToStructure(
                        progressPointer, typeof(EngineApi.NetworkTestProgress));
                string detail = "{\"event\":" + p.Event.ToString(CultureInfo.InvariantCulture) +
                    ",\"completed\":" + (p.Completed != 0 ? "true" : "false") +
                    ",\"cancelled\":" + (p.Cancelled != 0 ? "true" : "false") +
                    ",\"measurementStarted\":" + (p.MeasurementStarted != 0 ? "true" : "false") +
                    ",\"elapsedMs\":" + p.ElapsedMs.ToString("R", CultureInfo.InvariantCulture) +
                    ",\"bytes\":" + p.Bytes.ToString(CultureInfo.InvariantCulture) +
                    ",\"successfulRequests\":" + p.SuccessfulRequests.ToString(CultureInfo.InvariantCulture) +
                    ",\"failedRequests\":" + p.FailedRequests.ToString(CultureInfo.InvariantCulture) +
                    ",\"averageMbps\":" + p.AverageMbps.ToString("R", CultureInfo.InvariantCulture) +
                    ",\"averageLatencyMs\":" + (p.AverageLatencyMs < 0 || Double.IsNaN(p.AverageLatencyMs) ? "null" :
                        p.AverageLatencyMs.ToString("R", CultureInfo.InvariantCulture)) +
                    ",\"minPassMbps\":" + p.MinPassMbps.ToString("R", CultureInfo.InvariantCulture) +
                    ",\"maxPassMbps\":" + p.MaxPassMbps.ToString("R", CultureInfo.InvariantCulture) +
                    ",\"passCount\":" + p.PassCount.ToString(CultureInfo.InvariantCulture) +
                    ",\"baselineBytes\":" + p.BaselineBytes.ToString(CultureInfo.InvariantCulture) +
                    ",\"baselineAssetCount\":" + p.BaselineAssetCount.ToString(CultureInfo.InvariantCulture) +
                    ",\"baselineErrors\":" + p.BaselineErrors.ToString(CultureInfo.InvariantCulture) +
                    ",\"currentAsset\":" + p.CurrentAsset.ToString(CultureInfo.InvariantCulture) +
                    ",\"totalAssets\":" + p.TotalAssets.ToString(CultureInfo.InvariantCulture) +
                    ",\"errorCode\":" + p.ErrorCode.ToString(CultureInfo.InvariantCulture);
                if (p.ErrorMessage != IntPtr.Zero)
                    detail += ",\"errorMessage\":" + JsonQuote(Marshal.PtrToStringAnsi(p.ErrorMessage));
                detail += "}";
                QueueNetworkTestProgress(request.AppId, request.RemotePort,
                    "networkTestProgress:" + request.Token, detail);
            }
            catch (Exception ex)
            {
                Log.Error("WMP network-test progress callback failed: " + ex.Message);
            }
        }

        private static void StartNativeNetworkTest(
            EngineApi engine, string baseUrl, string uniqueId, string ppk, uint durationMs,
            string token, string appId, string remotePort, string id)
        {
            lock (NetworkTestGate)
            {
                if (_networkTestRequest != null)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"network_test_already_running\"}");
                    return;
                }
                _networkTestRequest = new NetworkTestRequest {
                    AppId = appId, RemotePort = remotePort, MessageId = id, Token = token
                };
            }

            try { engine.NetworkTestPrepare(); }
            catch (Exception ex)
            {
                lock (NetworkTestGate) _networkTestRequest = null;
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"network_test_prepare_failed\",\"message\":" +
                    JsonQuote(ex.Message) + "}");
                return;
            }

            BeginNativeHttpOperation();
            Thread worker = new Thread(delegate()
            {
                int code = -1;
                try
                {
                    // Keep the host's HTTP operations serialized, but the
                    // network-test cancellation command bypasses this gate and
                    // cancels only the test's private HTTP context.
                    lock (NativeHttpGate)
                    {
                        code = engine.NetworkTestRun(baseUrl, uniqueId, ppk, durationMs,
                            NetworkTestProgressCallback, IntPtr.Zero);
                    }
                    // Preserve ordering: deliver the final progress/result event
                    // before resolving the request that lets JavaScript dispose
                    // its token callback.
                    NetworkTestProgressIdle.WaitOne();
                    Respond(appId, remotePort, id, code == 0 || code == 1 ? "ok" : "error",
                        "{\"code\":" + code.ToString(CultureInfo.InvariantCulture) + "}");
                }
                catch (Exception ex)
                {
                    Log.Error("WMP shared network test failed: " + ex);
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"network_test_failed\",\"message\":" +
                        JsonQuote(ex.Message) + "}");
                }
                finally
                {
                    lock (NetworkTestGate) _networkTestRequest = null;
                    EndNativeHttpOperation();
                }
            });
            worker.IsBackground = true;
            worker.Name = "WMP-NetworkTest";
            try { worker.Start(); }
            catch (Exception ex)
            {
                lock (NetworkTestGate) _networkTestRequest = null;
                EndNativeHttpOperation();
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"network_test_worker_start_failed\",\"message\":" +
                    JsonQuote(ex.Message) + "}");
            }
        }

        private static void CancelNativeNetworkTest(
            string token, string appId, string remotePort, string id)
        {
            EngineApi engine = _engine;
            bool active;
            lock (NetworkTestGate) active = _networkTestRequest != null &&
                String.Equals(_networkTestRequest.Token, token, StringComparison.Ordinal);
            if (active && engine != null)
            {
                try { engine.NetworkTestCancel(); }
                catch (Exception ex) { Log.Error("WMP network-test cancellation failed: " + ex.Message); }
            }
            Respond(appId, remotePort, id, "ok",
                "{\"cancelled\":" + (active ? "true" : "false") + "}");
        }

        private static readonly object SurroundUpmixRequestGate = new object();
        private static readonly Dictionary<ulong, SurroundUpmixPendingRequest> SurroundUpmixRequests =
            new Dictionary<ulong, SurroundUpmixPendingRequest>();
        private static readonly SurroundUpmixFailureCoordinator SurroundUpmixFailure =
            new SurroundUpmixFailureCoordinator();
        private static long _nextSurroundUpmixRequestId;
        private static Thread _worker;
        private static bool _workerActive;
        private static bool _stopRequested;
        private static bool _statsEnabled;
        private static bool _statsSnapshotPending;
        private static bool _ready;
        private static string _esplusState = "unknown";
        private static string _esplusFamily = "none";
        private static string _loadError;
        private static string _diagnosticTracePath;
        private static readonly Queue<string> StageMessages = new Queue<string>();
        private static readonly Queue<string> ConnectionStatusMessages = new Queue<string>();
        private static bool _connectionStatusDispatchScheduled;
        private static readonly Queue<string> DiagnosticLogs = new Queue<string>();
        private const int DiagnosticLogCapacity = 256;
        private const int DiagnosticLogLineLimit = 384;
        private static long _diagnosticLogSequence;
        private static long _diagnosticLogSentSequence;
        // Native callbacks only enqueue diagnostics. A ThreadPool worker forwards
        // them over MessagePort so no IPC or blocking work runs on native threads.
        private static int _diagnosticDispatchScheduled;
        // Serializes snapshot-and-send so concurrent timer, callback and request drains
        // cannot overtake one another after advancing the per-queue sent cursors.
        private static readonly object DiagnosticDispatchGate = new object();
        private static readonly Queue<string> NativeDiagnosticLogs = new Queue<string>();
        private const int NativeDiagnosticLogCapacity = 512;
        private static long _nativeDiagnosticLogDroppedCount;
        private const int NativeDiagnosticLogLineLimit = 512;
        private static long _nativeDiagnosticLogSequence;
        private static long _nativeDiagnosticLogSentSequence;
        // This queue is intentionally protected by a different lock from Gate.
        // It remains readable when the ordinary native-log callback is blocked.
        private static readonly object NativeDiagnosticMarkerGate = new object();
        private static readonly Queue<string> NativeDiagnosticMarkerLogs = new Queue<string>();
        private const int NativeDiagnosticMarkerCapacity = 512;
        private static long _nativeDiagnosticMarkerDroppedCount;
        private static long _nativeDiagnosticMarkerSequence;
        private static long _nativeDiagnosticMarkerSentSequence;
        private static bool _stageDispatchScheduled;
        private static string _stageAppId;
        private static string _stageRemotePort;
        private static string _activeSessionAppId;
        private static string _activeSessionRemotePort;
        private static uint _activeSessionId;
        private static bool _activeDebugMode;

        // Native callbacks only enqueue bounded records. This file is written by
        // the managed diagnostic dispatcher, never from a packet/native callback.
        internal static void InitializeDiagnosticStorage(string directory)
        {
            if (String.IsNullOrEmpty(directory)) return;
            try
            {
                Directory.CreateDirectory(directory);
                _diagnosticTracePath = Path.Combine(directory, "esplus-startup.log");
                File.WriteAllText(_diagnosticTracePath,
                    "=== WMP service diagnostic session " +
                    DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture) +
                    " pid=" + Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture) +
                    " ===" + Environment.NewLine, Encoding.UTF8);
            }
            catch (Exception ex)
            {
                _diagnosticTracePath = null;
                Log.Error("WMP persistent diagnostic trace initialization failed: " + ex);
            }
        }

        private const int DiagnosticLogMaxBytes = 2 * 1024 * 1024;
        private static readonly object DiagnosticFileGate = new object();

        private static void AppendBoundedDiagnosticLog(string path, byte[] appendBytes)
        {
            if (appendBytes == null || appendBytes.Length == 0) return;
            lock (DiagnosticFileGate)
            {
                try
                {
                    long currentLength = File.Exists(path) ? new FileInfo(path).Length : 0;
                    if (currentLength + appendBytes.Length <= DiagnosticLogMaxBytes)
                    {
                        using (FileStream stream = new FileStream(
                            path, FileMode.Append, FileAccess.Write, FileShare.Read))
                            stream.Write(appendBytes, 0, appendBytes.Length);
                        return;
                    }

                    byte[] existingBytes = File.Exists(path) ? File.ReadAllBytes(path) : new byte[0];
                    byte[] combined = new byte[existingBytes.Length + appendBytes.Length];
                    Buffer.BlockCopy(existingBytes, 0, combined, 0, existingBytes.Length);
                    Buffer.BlockCopy(appendBytes, 0, combined, existingBytes.Length, appendBytes.Length);

                    byte[] marker = Encoding.UTF8.GetBytes(
                        "[WMP] Earlier diagnostic lines truncated to enforce the 2 MiB log limit." +
                        Environment.NewLine);
                    int keepLength = DiagnosticLogMaxBytes - marker.Length;
                    int start = Math.Max(0, combined.Length - keepLength);
                    while (start < combined.Length && start > 0 && combined[start - 1] != (byte)'\n')
                        start++;

                    int tailLength = combined.Length - start;
                    byte[] bounded = new byte[marker.Length + tailLength];
                    Buffer.BlockCopy(marker, 0, bounded, 0, marker.Length);
                    Buffer.BlockCopy(combined, start, bounded, marker.Length, tailLength);
                    File.WriteAllBytes(path, bounded);
                }
                catch (Exception ex)
                {
                    Log.Error("WMP persistent diagnostic trace bounded append failed: " + ex.Message);
                }
            }
        }

        private static void PersistDiagnosticLines(string source, string[] lines, int start)
        {
            string path = _diagnosticTracePath;
            if (String.IsNullOrEmpty(path) || lines == null || start >= lines.Length) return;
            try
            {
                StringBuilder output = new StringBuilder();
                for (int i = Math.Max(0, start); i < lines.Length; i++)
                    output.Append('[').Append(source).Append("] ").Append(lines[i])
                        .Append(Environment.NewLine);
                if (output.Length != 0)
                    AppendBoundedDiagnosticLog(path, Encoding.UTF8.GetBytes(output.ToString()));
            }
            catch (Exception ex)
            {
                Log.Error("WMP persistent diagnostic trace append failed: " + ex.Message);
            }
        }

        private sealed class StartRequest
        {
            internal string Host;
            internal string EngineVariant;
            internal string Rikey;
            internal string AppVersion;
            internal string GfeVersion;
            internal string RtspUrl;
            internal string HardwareMetricsUrl;
            internal string HardwareMetricsPpk;
            internal bool HostUsageStatsEnabled;
            internal bool HardwareMetricsSupported;
            internal string VideoCodec;
            internal string AudioConfig;
            internal int AudioEnabled;
            internal int Width;
            internal int Height;
            internal int Fps;
            internal int Bitrate;
            internal int RikeyId;
            internal int CodecMode;
            internal int Hdr;
            internal int FullRange;
            internal int OpticalOutputEnabled;
            internal int AudioPlaybackMode;
            internal int AudioSyncEnabled;
            internal int VideoSyncEnabled;
            internal int LegacyModeEnabled;
            internal int PerformanceStats;
            internal int GameMode;
            internal int DisableWarnings;
            internal int DebugMode;
            internal int DeferExitUntilReleased;
            internal uint SessionId;
        }

        internal static bool NotifySupervisorStartupWatchdog(int timeoutSeconds)
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "arm_startup_watchdog");
                message.AddItem("targetPid", Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture));
                message.AddItem("timeoutSeconds", timeoutSeconds.ToString(CultureInfo.InvariantCulture));
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_armed timeout_seconds=" +
                    timeoutSeconds.ToString(CultureInfo.InvariantCulture));
                return true;
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_arm_failed " + ex);
                return false;
            }
        }

        internal static bool NotifySupervisorStartupReady()
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "startup_ready");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_disarmed");
                return true;
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_disarm_failed " + ex);
                return false;
            }
        }

        private static void NotifySupervisorStartupFinished()
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "startup_finished");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_startup_watchdog_cancelled_after_cleanup");
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_startup_watchdog_cancel_failed " + ex);
            }
        }

        internal static void NotifySupervisorExpectedExit(string reason)
        {
            try
            {
                if (_port == null)
                {
                    Log.Error("WMP_LIFECYCLE supervisor_expected_exit_not_sent reason=control_port_unavailable");
                    return;
                }
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "expect_exit");
                message.AddItem("detail", reason ?? "WMP requested orderly process exit");
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_expected_exit_sent detail=" +
                    (reason ?? "WMP requested orderly process exit"));
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_expected_exit_send_failed " + ex);
            }
        }

        internal static void NotifySupervisorBackendReady(string engineVariant, int generation)
        {
            try
            {
                if (_port == null)
                    throw new InvalidOperationException("WMP control port is unavailable");
                var message = new Bundle();
                message.AddItem("protocol", "moonlight-wmp-supervisor/1");
                message.AddItem("command", "backend_ready");
                message.AddItem("engineVariant", engineVariant);
                message.AddItem("generation", generation.ToString(CultureInfo.InvariantCulture));
                _port.Send(message, SupervisorAppId, SupervisorControlPortName, true);
                Log.Info("WMP_LIFECYCLE supervisor_backend_ready_sent generation=" +
                    generation.ToString(CultureInfo.InvariantCulture) +
                    " engineVariant=" + engineVariant);
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE supervisor_backend_ready_send_failed " + ex);
            }
        }

        internal static string GetLifecycleSnapshot()
        {
            lock (Gate)
            {
                return "ready=" + (_ready ? "1" : "0") +
                    ",engineLoaded=" + (_engine != null ? "1" : "0") +
                    ",workerActive=" + (_workerActive ? "1" : "0") +
                    ",stopRequested=" + (_stopRequested ? "1" : "0");
            }
        }

        internal static void Start()
        {
            Log.Info("WMP_LIFECYCLE control_port_start_enter");
            _ready = false;
            _httpInitialized = false;
            _port = new MessagePort(ControlPortName, true);
            _port.MessageReceived += OnMessage;
            _port.Listen();
            Log.Info("WMP_LIFECYCLE control_port_listening name=" + ControlPortName);
        }

        internal static void UpdateEngine(
            EngineApi engine, string esplusState, string esplusFamily, string loadError)
        {
            lock (Gate)
            {
                _engine = engine;
                _httpInitialized = false;
                _esplusState = esplusState ?? "unknown";
                _esplusFamily = esplusFamily ?? "none";
                _loadError = loadError;
                _ready = true;
            }
            Log.Info("WMP_LIFECYCLE engine_status_published engine=" +
                (engine != null ? "loaded" : "unavailable") +
                " esplus=" + _esplusState + " family=" + _esplusFamily +
                " loadError=" + (_loadError ?? "<none>"));
        }

        // Last-chance managed exception reporting. Normal session exceptions
        // are handled by RunSession; this covers unhandled managed failures
        // elsewhere while the process and MessagePort are still available.
        internal static void ReportUnhandledProcessException(object exceptionObject)
        {
            string detail = exceptionObject == null
                ? "Unknown unhandled managed exception"
                : exceptionObject.ToString();
            Log.Error("WMP unhandled process exception: " + detail);

            string appId = _activeSessionAppId;
            string remotePort = _activeSessionRemotePort;
            if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
            {
                try
                {
                    Event(appId, remotePort, "streamTerminated: -1",
                        "WMP host process terminated after an unhandled managed exception: " + detail);
                }
                catch (Exception reportError)
                {
                    Log.Error("WMP unhandled exception could not be forwarded to Moonlight: " +
                        reportError);
                }
            }
        }

        internal static void Shutdown()
        {
            _ready = false;
            Thread worker;
            lock (Gate)
            {
                _stopRequested = true;
                worker = _worker;
            }

            if (worker != null && worker.IsAlive)
                worker.Join();

            lock (NativeHttpGate) _httpInitialized = false;

            // RunSession owns engine shutdown on every session exit path.
            // OnTerminate only joins the worker and releases the control port.

            if (_port != null)
            {
                try { _port.StopListening(); }
                catch (Exception ex) { Log.Error("control port stop failed: " + ex.Message); }
                try { _port.Dispose(); }
                catch (Exception ex) { Log.Error("control port dispose failed: " + ex.Message); }
                _port = null;
            }
        }

        private static string Item(Bundle bundle, string key)
        {
            return bundle != null && bundle.Contains(key)
                ? bundle.GetItem<string>(key)
                : null;
        }

        private static string Arg(Bundle bundle, string name)
        {
            return Item(bundle, "arg_" + name);
        }

        private static bool TryInt(string value, out int result)
        {
            return Int32.TryParse(value, NumberStyles.Integer,
                CultureInfo.InvariantCulture, out result);
        }

        private static bool TryUInt(string value, out uint result)
        {
            return UInt32.TryParse(value, NumberStyles.Integer,
                CultureInfo.InvariantCulture, out result);
        }

        private static void HandleInputCommand(string command, Bundle bundle)
        {
            if (_engine == null || _engine.Running() == 0) return;
            int a, b, c, d, e, f, g, h, i;
            uint buttons;
            if (command == "input_key")
            {
                if (TryInt(Arg(bundle, "keyCode"), out a) &&
                    TryInt(Arg(bundle, "keyAction"), out b) &&
                    TryInt(Arg(bundle, "modifiers"), out c))
                    _engine.SendKey(a, b, c);
                return;
            }
            if (command == "mouse_move")
            {
                if (TryInt(Arg(bundle, "deltaX"), out a) &&
                    TryInt(Arg(bundle, "deltaY"), out b))
                    _engine.SendMouseMove(a, b);
                return;
            }
            if (command == "mouse_button")
            {
                if (TryInt(Arg(bundle, "button"), out a) &&
                    TryInt(Arg(bundle, "pressed"), out b))
                    _engine.SendMouseButton(a, b != 0 ? 1 : 0);
                return;
            }
            if (command == "mouse_scroll")
            {
                if (TryInt(Arg(bundle, "amount"), out a))
                    _engine.SendMouseScroll(a);
                return;
            }
            if (command == "gamepad_arrival")
            {
                if (TryInt(Arg(bundle, "index"), out a) &&
                    TryInt(Arg(bundle, "activeMask"), out b) &&
                    TryInt(Arg(bundle, "type"), out c) &&
                    TryUInt(Arg(bundle, "supportedButtons"), out buttons) &&
                    TryInt(Arg(bundle, "capabilities"), out d))
                    _engine.GamepadArrival(a, b, c, buttons, d);
                return;
            }
            if (command == "gamepad_state")
            {
                if (TryInt(Arg(bundle, "index"), out a) &&
                    TryInt(Arg(bundle, "activeMask"), out b) &&
                    TryInt(Arg(bundle, "buttons"), out c) &&
                    TryInt(Arg(bundle, "leftTrigger"), out d) &&
                    TryInt(Arg(bundle, "rightTrigger"), out e) &&
                    TryInt(Arg(bundle, "lsX"), out f) &&
                    TryInt(Arg(bundle, "lsY"), out g) &&
                    TryInt(Arg(bundle, "rsX"), out h) &&
                    TryInt(Arg(bundle, "rsY"), out i))
                    _engine.GamepadState(a, b, c, d, e, f, g, h, i);
            }
        }

        private static bool TryBool(string value, out int result)
        {
            if (value == "true" || value == "1") { result = 1; return true; }
            if (value == "false" || value == "0") { result = 0; return true; }
            result = 0;
            return false;
        }

        private static bool IsHexKey(string value)
        {
            if (value == null || value.Length != 32) return false;
            for (int i = 0; i < value.Length; i++)
            {
                char c = value[i];
                if (!((c >= '0' && c <= '9') ||
                      (c >= 'a' && c <= 'f') ||
                      (c >= 'A' && c <= 'F')))
                    return false;
            }
            return true;
        }

        private static bool ParseStart(Bundle bundle, out StartRequest request, out string invalidField)
        {
            request = null;
            invalidField = null;
            var value = new StartRequest();
            value.Host = Arg(bundle, "host");
            value.EngineVariant = Arg(bundle, "engineVariant");
            value.Rikey = Arg(bundle, "rikey");
            value.AppVersion = Arg(bundle, "appVer") ?? String.Empty;
            value.GfeVersion = Arg(bundle, "gfeVer") ?? String.Empty;
            value.RtspUrl = Arg(bundle, "rtspUrl");
            int hostUsageStatsEnabledValue;
            if (!TryBool(Arg(bundle, "hostUsageStatsEnabled"),
                         out hostUsageStatsEnabledValue))
                hostUsageStatsEnabledValue = 0;
            value.HostUsageStatsEnabled = hostUsageStatsEnabledValue != 0;
            if (value.HostUsageStatsEnabled)
            {
                value.HardwareMetricsUrl = Arg(bundle, "hardwareMetricsUrl");
                value.HardwareMetricsPpk = Arg(bundle, "hardwareMetricsPpk");
                int hardwareMetricsSupportedValue;
                if (!TryBool(Arg(bundle, "hardwareMetricsSupported"),
                             out hardwareMetricsSupportedValue))
                    hardwareMetricsSupportedValue = 0;
                value.HardwareMetricsSupported = hardwareMetricsSupportedValue != 0;
            }
            if (value.HardwareMetricsSupported &&
                (String.IsNullOrEmpty(value.HardwareMetricsUrl) ||
                 !value.HardwareMetricsUrl.StartsWith("https://", StringComparison.OrdinalIgnoreCase) ||
                 String.IsNullOrEmpty(value.HardwareMetricsPpk)))
            {
                value.HardwareMetricsSupported = false;
                value.HardwareMetricsUrl = null;
                value.HardwareMetricsPpk = null;
            }
            value.VideoCodec = Arg(bundle, "videoCodec");
            value.AudioConfig = Arg(bundle, "audioConfig");

            if (value.EngineVariant != "legacy" && value.EngineVariant != "tizen10")
                invalidField = "engineVariant";
            else if (!TryUInt(Arg(bundle, "sessionId"), out value.SessionId) || value.SessionId == 0)
                invalidField = "sessionId";
            else if (!TryBool(Arg(bundle, "audioEnabled"), out value.AudioEnabled))
                invalidField = "audioEnabled";
            else if (String.IsNullOrEmpty(value.Host)) invalidField = "host";
            else if (!IsHexKey(value.Rikey)) invalidField = "rikey";
            else if (String.IsNullOrEmpty(value.RtspUrl)) invalidField = "rtspUrl";
            else if (String.IsNullOrEmpty(value.VideoCodec)) invalidField = "videoCodec";
            else if (String.IsNullOrEmpty(value.AudioConfig)) invalidField = "audioConfig";
            else if (!TryInt(Arg(bundle, "w"), out value.Width)) invalidField = "w";
            else if (!TryInt(Arg(bundle, "h"), out value.Height)) invalidField = "h";
            else if (!TryInt(Arg(bundle, "fps"), out value.Fps)) invalidField = "fps";
            else if (!TryInt(Arg(bundle, "bitrate"), out value.Bitrate)) invalidField = "bitrate";
            else if (!TryInt(Arg(bundle, "rikeyid"), out value.RikeyId)) invalidField = "rikeyid";
            else if (!TryInt(Arg(bundle, "codecMode"), out value.CodecMode)) invalidField = "codecMode";
            else if (!TryBool(Arg(bundle, "hdr"), out value.Hdr)) invalidField = "hdr";
            else if (!TryBool(Arg(bundle, "fullRange"), out value.FullRange)) invalidField = "fullRange";
            else if (!TryBool(Arg(bundle, "opticalOutputEnabled"), out value.OpticalOutputEnabled))
                invalidField = "opticalOutputEnabled";
            else if (!TryBool(Arg(bundle, "performanceStats"), out value.PerformanceStats))
                invalidField = "performanceStats";
            else if (value.Width <= 0) invalidField = "w";
            else if (value.Height <= 0) invalidField = "h";
            else if (value.Fps <= 0) invalidField = "fps";
            else if (value.Bitrate <= 0) invalidField = "bitrate";
            else if (value.CodecMode < 0) invalidField = "codecMode";
            else if (value.VideoCodec != "H264" && value.VideoCodec != "HEVC" &&
                     value.VideoCodec != "AV1") invalidField = "videoCodec";
            else if (value.AudioConfig != "Stereo" && value.AudioConfig != "51Surround" &&
                     value.AudioConfig != "71Surround") invalidField = "audioConfig";

            if (invalidField == null)
            {
                string gameMode = Arg(bundle, "gameMode");
                if (!String.IsNullOrEmpty(gameMode) &&
                    !TryBool(gameMode, out value.GameMode))
                    invalidField = "gameMode";
            }

            if (invalidField == null)
            {
                string audioSync = Arg(bundle, "audioSync");
                value.AudioSyncEnabled = 1; // Preserve the previous ESPlus mask for older clients.
                if (!String.IsNullOrEmpty(audioSync) &&
                    !TryBool(audioSync, out value.AudioSyncEnabled))
                    invalidField = "audioSync";
            }

            if (invalidField == null)
            {
                string legacyMode = Arg(bundle, "legacyMode");
                value.LegacyModeEnabled = 0; // Older clients always use modern mode.
                if (!String.IsNullOrEmpty(legacyMode) &&
                    !TryBool(legacyMode, out value.LegacyModeEnabled))
                    invalidField = "legacyMode";
            }

            if (invalidField == null)
            {
                string videoSync = Arg(bundle, "videoSync");
                value.VideoSyncEnabled = 1; // Preserve synchronization for older clients.
                if (!String.IsNullOrEmpty(videoSync) &&
                    !TryBool(videoSync, out value.VideoSyncEnabled))
                    invalidField = "videoSync";
            }

            if (invalidField == null)
            {
                string playbackMode = Arg(bundle, "audioPlaybackMode");
                if (String.IsNullOrEmpty(playbackMode) || playbackMode == "WMP_DIRECT")
                    value.AudioPlaybackMode = 0;
                else if (playbackMode == "WMP_MOONLIGHT_PCM")
                    value.AudioPlaybackMode = 1;
                else if (playbackMode == "WMP_PULSEAUDIO")
                    value.AudioPlaybackMode = 3;
                else if (playbackMode == "DISABLED")
                {
                    value.AudioPlaybackMode = 2;
                    value.AudioEnabled = 0;
                }
                else
                {
                    // Older clients may still send an EMSS-specific selector value.
                    // WMP has no matching EMSS mode; preserve backward compatibility
                    // by treating it as direct ESPlusPlayer delivery.
                    value.AudioPlaybackMode = 0;
                }
            }

            if (!TryBool(Arg(bundle, "disableWarnings"), out value.DisableWarnings))
                value.DisableWarnings = 0;

            if (!TryBool(Arg(bundle, "debugMode"), out value.DebugMode))
                value.DebugMode = 0; // Optional: older Web clients do not send this field.
            if (!TryBool(Arg(bundle, "deferExitUntilReleased"), out value.DeferExitUntilReleased))
                value.DeferExitUntilReleased = 0; // Optional: older Web clients retain automatic exit.
            if (invalidField != null) return false;
            request = value;
            return true;
        }

        private static string JsonQuote(string value)
        {
            if (value == null) return "null";
            return "\"" + value.Replace("\\", "\\\\")
                .Replace("\"", "\\\"")
                .Replace("\r", "\\r")
                .Replace("\n", "\\n") + "\"";
        }

        private static void Send(Bundle message, string appId, string remotePort)
        {
            if (_port == null || String.IsNullOrEmpty(appId) ||
                String.IsNullOrEmpty(remotePort)) return;
            try { _port.Send(message, appId, remotePort, true); }
            catch (Exception ex) { Log.Error("trusted MessagePort send failed: " + ex.Message); }
        }

        private static void Respond(string appId, string remotePort, string id,
                                     string status, string payload)
        {
            var message = new Bundle();
            message.AddItem("protocol", Protocol);
            message.AddItem("id", id ?? String.Empty);
            message.AddItem("type", "response");
            message.AddItem("status", status ?? "error");
            message.AddItem("payload", payload ?? "{}");
            Send(message, appId, remotePort);
        }

        // HTTP binary payloads are Base64 ASCII. Keep each MessagePort Bundle
        // below Tizen's 4 KB message limit, including its protocol metadata.
        private static void RespondChunked(string appId, string remotePort, string id,
                                           string status, string payload)
        {
            payload = payload ?? "{}";
            const int chunkPayloadSize = 2800;
            if (payload.Length <= chunkPayloadSize)
            {
                Respond(appId, remotePort, id, status, payload);
                return;
            }

            int chunkCount = (payload.Length + chunkPayloadSize - 1) / chunkPayloadSize;
            for (int chunkIndex = 0; chunkIndex < chunkCount; chunkIndex++)
            {
                int offset = chunkIndex * chunkPayloadSize;
                int length = Math.Min(chunkPayloadSize, payload.Length - offset);
                var message = new Bundle();
                message.AddItem("protocol", Protocol);
                message.AddItem("id", id ?? String.Empty);
                message.AddItem("type", "response_chunk");
                message.AddItem("status", status ?? "error");
                message.AddItem("chunkIndex", chunkIndex.ToString(CultureInfo.InvariantCulture));
                message.AddItem("chunkCount", chunkCount.ToString(CultureInfo.InvariantCulture));
                message.AddItem("payloadChunk", payload.Substring(offset, length));
                Send(message, appId, remotePort);
            }
        }

        private static void Event(string appId, string remotePort, string name, string detail)
        {
            var message = new Bundle();
            message.AddItem("protocol", Protocol);
            message.AddItem("type", "event");
            message.AddItem("event", name);
            if (!String.IsNullOrEmpty(detail)) message.AddItem("detail", detail);
            Send(message, appId, remotePort);
        }

        // Native MLT_TRACE lines are copied into a bounded in-memory ring.
        // No file I/O or MessagePort send occurs on the native callback thread.
        internal static void NativeLogLine(IntPtr line)
        {
            try
            {
                if (line == IntPtr.Zero) return;
                string value = Marshal.PtrToStringAnsi(line);
                bool trace = value != null &&
                    value.IndexOf("video stream registration status=", StringComparison.Ordinal) >= 0;
                if (trace)
                    RecordNativeDiagnosticMarker("HostProtocol.NativeLogLine ENTER; next operation acquires Gate");
                RecordNativeDiagnostic(value);
                if (trace)
                    RecordNativeDiagnosticMarker("HostProtocol.NativeLogLine RETURN; target log enqueued");
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP native log callback failed: " + ex.Message);
            }
        }

        // Called by ml_diag_cb. This path never acquires HostProtocol.Gate and
        // never performs MessagePort I/O on the native thread.
        internal static void NativeDiagnosticMarkerLine(IntPtr line)
        {
            try
            {
                if (line == IntPtr.Zero) return;
                RecordNativeDiagnosticMarker(Marshal.PtrToStringAnsi(line));
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP native diagnostic marker callback failed: " + ex.Message);
            }
        }

        private static void RecordNativeDiagnosticMarker(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > NativeDiagnosticLogLineLimit)
                value = value.Substring(0, NativeDiagnosticLogLineLimit) + " [truncated]";
            lock (NativeDiagnosticMarkerGate)
            {
                while (NativeDiagnosticMarkerLogs.Count >= NativeDiagnosticMarkerCapacity)
                {
                    NativeDiagnosticMarkerLogs.Dequeue();
                    _nativeDiagnosticMarkerDroppedCount++;
                }
                NativeDiagnosticMarkerLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                _nativeDiagnosticMarkerSequence++;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void RecordDiagnostic(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > DiagnosticLogLineLimit)
                value = value.Substring(0, DiagnosticLogLineLimit) + " [truncated]";
            lock (Gate)
            {
                while (DiagnosticLogs.Count >= DiagnosticLogCapacity)
                    DiagnosticLogs.Dequeue();
                DiagnosticLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                _diagnosticLogSequence++;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void RecordNativeDiagnostic(string value)
        {
            if (String.IsNullOrEmpty(value)) return;
            if (value.Length > NativeDiagnosticLogLineLimit)
                value = value.Substring(0, NativeDiagnosticLogLineLimit) + " [truncated]";
            bool trace = value.IndexOf("video stream registration status=", StringComparison.Ordinal) >= 0;
            long sequence;
            lock (Gate)
            {
                while (NativeDiagnosticLogs.Count >= NativeDiagnosticLogCapacity)
                {
                    NativeDiagnosticLogs.Dequeue();
                    _nativeDiagnosticLogDroppedCount++;
                }
                NativeDiagnosticLogs.Enqueue(DateTime.UtcNow.ToString("HH:mm:ss.fff",
                    CultureInfo.InvariantCulture) + " " + value);
                sequence = ++_nativeDiagnosticLogSequence;
            }
            ScheduleDiagnosticDispatch();
        }

        private static void ScheduleDiagnosticDispatch()
        {
            string appId = _activeSessionAppId;
            string remotePort = _activeSessionRemotePort;
            if (String.IsNullOrEmpty(appId) || String.IsNullOrEmpty(remotePort)) return;
            if (Interlocked.Exchange(ref _diagnosticDispatchScheduled, 1) != 0) return;

            if (!ThreadPool.QueueUserWorkItem(delegate(object state)
            {
                try
                {
                    string targetAppId = _activeSessionAppId;
                    string targetRemotePort = _activeSessionRemotePort;
                    if (!String.IsNullOrEmpty(targetAppId) &&
                        !String.IsNullOrEmpty(targetRemotePort))
                        SendNewNativeDiagnosticLogs(targetAppId, targetRemotePort);
                }
                catch (Exception ex)
                {
                    Log.Error("WMP_DIAGNOSTICS asynchronous dispatch failed: " + ex);
                }
                finally
                {
                    Interlocked.Exchange(ref _diagnosticDispatchScheduled, 0);
                    // Close the enqueue-vs-dispatch race: if another callback
                    // appended a line while this worker was sending, schedule
                    // one more pass instead of waiting for the periodic fallback.
                    if (HasPendingDiagnosticDispatch())
                        ScheduleDiagnosticDispatch();
                }
            }))
            {
                Interlocked.Exchange(ref _diagnosticDispatchScheduled, 0);
                Log.Error("WMP_DIAGNOSTICS could not schedule asynchronous dispatch");
            }
        }

        private static bool HasPendingDiagnosticDispatch()
        {
            lock (Gate)
            {
                if (_nativeDiagnosticLogSentSequence < _nativeDiagnosticLogSequence ||
                    _diagnosticLogSentSequence < _diagnosticLogSequence)
                    return true;
            }
            lock (NativeDiagnosticMarkerGate)
            {
                return _nativeDiagnosticMarkerSentSequence < _nativeDiagnosticMarkerSequence;
            }
        }

        // Periodic worker snapshots have no request to acknowledge.
        private static void SendNewNativeDiagnosticLogs(string appId, string remotePort)
        {
            SendNewNativeDiagnosticLogs(appId, remotePort, null);
        }

        // Snapshot bounded diagnostic queues and send their new entries over the
        // trusted reply port. Native callbacks never call this method directly;
        // they only schedule the ThreadPool dispatcher after enqueueing a line.
        private static void SendNewNativeDiagnosticLogs(string appId, string remotePort, string id)
        {
            lock (DiagnosticDispatchGate)
            {
                SendNewNativeDiagnosticLogsLocked(appId, remotePort, id);
            }
        }

        private static void SendNewNativeDiagnosticLogsLocked(string appId, string remotePort, string id)
        {
            string[] snapshot = new string[0];
            string[] hostSnapshot = new string[0];
            int start = 0;
            int hostStart = 0;
            long sequence = -1;
            long dropped = -1;
            long hostSequence = -1;
            bool gateBusy = !Monitor.TryEnter(Gate);
            if (!gateBusy)
            {
                try
                {
                    snapshot = NativeDiagnosticLogs.ToArray();
                    long oldestSequence = _nativeDiagnosticLogSequence - snapshot.Length + 1;
                    long firstSequence = Math.Max(_nativeDiagnosticLogSentSequence + 1, oldestSequence);
                    start = (int)Math.Max(0, firstSequence - oldestSequence);
                    _nativeDiagnosticLogSentSequence = _nativeDiagnosticLogSequence;
                    sequence = _nativeDiagnosticLogSequence;
                    dropped = _nativeDiagnosticLogDroppedCount;

                    hostSnapshot = DiagnosticLogs.ToArray();
                    long oldestHostSequence = _diagnosticLogSequence - hostSnapshot.Length + 1;
                    long firstHostSequence = Math.Max(_diagnosticLogSentSequence + 1, oldestHostSequence);
                    hostStart = (int)Math.Max(0, firstHostSequence - oldestHostSequence);
                    _diagnosticLogSentSequence = _diagnosticLogSequence;
                    hostSequence = _diagnosticLogSequence;
                }
                finally { Monitor.Exit(Gate); }
            }

            string[] markerSnapshot;
            int markerStart;
            long markerSequence, markerDropped;
            lock (NativeDiagnosticMarkerGate)
            {
                markerSnapshot = NativeDiagnosticMarkerLogs.ToArray();
                long oldestMarkerSequence = _nativeDiagnosticMarkerSequence - markerSnapshot.Length + 1;
                long firstMarkerSequence = Math.Max(_nativeDiagnosticMarkerSentSequence + 1, oldestMarkerSequence);
                markerStart = (int)Math.Max(0, firstMarkerSequence - oldestMarkerSequence);
                _nativeDiagnosticMarkerSentSequence = _nativeDiagnosticMarkerSequence;
                markerSequence = _nativeDiagnosticMarkerSequence;
                markerDropped = _nativeDiagnosticMarkerDroppedCount;
            }

            // Persist each newly drained slice before advancing beyond the current
            // dispatch. This runs on the managed worker, not on native callbacks.
            if (!gateBusy)
            {
                PersistDiagnosticLines("NATIVE", snapshot, start);
                PersistDiagnosticLines("HOST", hostSnapshot, hostStart);
            }
            PersistDiagnosticLines("ESPLUS", markerSnapshot, markerStart);

            // A request is acknowledged before forwarding the event burst. The
            // same routine is also called asynchronously whenever a log is queued.
            if (!String.IsNullOrEmpty(id))
            {
                Respond(appId, remotePort, id, "ok",
                    "{\"sent\":" + (gateBusy ? 0 : snapshot.Length - start).ToString(CultureInfo.InvariantCulture) +
                ",\"sequence\":" + sequence.ToString(CultureInfo.InvariantCulture) +
                ",\"buffered\":" + snapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"dropped\":" + dropped.ToString(CultureInfo.InvariantCulture) +
                ",\"gateBusy\":" + (gateBusy ? "true" : "false") +
                ",\"hostSent\":" + (gateBusy ? 0 : hostSnapshot.Length - hostStart).ToString(CultureInfo.InvariantCulture) +
                ",\"hostSequence\":" + hostSequence.ToString(CultureInfo.InvariantCulture) +
                ",\"hostBuffered\":" + hostSnapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"markerSent\":" + (markerSnapshot.Length - markerStart).ToString(CultureInfo.InvariantCulture) +
                ",\"markerSequence\":" + markerSequence.ToString(CultureInfo.InvariantCulture) +
                ",\"markerBuffered\":" + markerSnapshot.Length.ToString(CultureInfo.InvariantCulture) +
                ",\"markerDropped\":" + markerDropped.ToString(CultureInfo.InvariantCulture) + "}");
            }

            for (int i = markerStart; i < markerSnapshot.Length; i++)
                Event(appId, remotePort, "wmpNativeDiag", markerSnapshot[i]);
            if (!gateBusy)
            {
                for (int i = start; i < snapshot.Length; i++)
                    Event(appId, remotePort, "wmpNativeLog", snapshot[i]);
                for (int i = hostStart; i < hostSnapshot.Length; i++)
                    Event(appId, remotePort, "wmpHostDiagnostic", hostSnapshot[i]);
            }
        }

        internal static void NativeStageStarting(int stage, string name)
        {
            try
            {
                if (String.IsNullOrEmpty(name)) return;
                lock (Gate)
                {
                    if (!_workerActive || _stopRequested ||
                        String.IsNullOrEmpty(_stageAppId) || String.IsNullOrEmpty(_stageRemotePort))
                        return;

                    StageMessages.Enqueue("ProgressMsg: Starting " + name + "...");
                    if (!_stageDispatchScheduled)
                    {
                        _stageDispatchScheduled = true;
                        if (!ThreadPool.QueueUserWorkItem(DrainStageMessages))
                            _stageDispatchScheduled = false;
                    }
                }
            }
            catch (Exception ex)
            {
                // Never allow a managed exception to cross the native callback ABI.
                Log.Error("WMP stage callback failed: " + ex.Message);
            }
        }

        // Common C callbacks may run on packet-processing threads. Queue the
        // shared EMSS message strings and send them from a managed worker instead.
        internal static void NativeConnectionStatusUpdate(int status)
        {
            try
            {
                string message = status == 0
                    ? "NoWarningMsg: Connection to PC has been improved."
                    : status == 1
                        ? "WarningMsg: Slow connection to PC.\nReduce your bitrate!"
                        : null;
                if (message == null) return;

                lock (Gate)
                {
                    if (!_workerActive || _stopRequested ||
                        String.IsNullOrEmpty(_stageAppId) || String.IsNullOrEmpty(_stageRemotePort))
                        return;

                    ConnectionStatusMessages.Enqueue(message);
                    if (!_connectionStatusDispatchScheduled)
                    {
                        _connectionStatusDispatchScheduled = true;
                        if (!ThreadPool.QueueUserWorkItem(DrainConnectionStatusMessages))
                            _connectionStatusDispatchScheduled = false;
                    }
                }
            }
            catch (Exception ex)
            {
                // Never allow managed exceptions to cross the native callback ABI.
                Log.Error("WMP connection-status callback failed: " + ex.Message);
            }
        }

        private static void DrainConnectionStatusMessages(object state)
        {
            while (true)
            {
                string message;
                string appId;
                string remotePort;
                lock (Gate)
                {
                    if (ConnectionStatusMessages.Count == 0)
                    {
                        _connectionStatusDispatchScheduled = false;
                        return;
                    }
                    message = ConnectionStatusMessages.Dequeue();
                    appId = _stageAppId;
                    remotePort = _stageRemotePort;
                }
                if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
                    Event(appId, remotePort, message, null);
            }
        }

        private static void DrainStageMessages(object state)
        {
            while (true)
            {
                string message;
                string appId;
                string remotePort;
                lock (Gate)
                {
                    if (StageMessages.Count == 0)
                    {
                        _stageDispatchScheduled = false;
                        return;
                    }
                    message = StageMessages.Dequeue();
                    appId = _stageAppId;
                    remotePort = _stageRemotePort;
                }
                if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort))
                    Event(appId, remotePort, message, null);
            }
        }

        private static void OnMessage(object sender, MessageReceivedEventArgs e)
        {
            // Keep the response route outside the try block so dispatcher-level
            // exceptions can still be returned to the originating JavaScript call.
            string appId = null;
            string remotePort = null;
            string id = null;
            try
            {
                if (e == null || e.Remote == null ||
                    e.Remote.Trusted != true || e.Remote.AppId != WebAppId)
                {
                    Log.Error("rejected untrusted or unexpected WMP MessagePort sender");
                    return;
                }

                Bundle bundle = e.Message;
                appId = e.Remote.AppId;
                remotePort = e.Remote.PortName;
                string protocol = Item(bundle, "protocol");
                id = Item(bundle, "id");
                string command = Item(bundle, "command");
                string payload = Item(bundle, "payload");

                if (protocol != Protocol)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"unsupported_protocol\"}");
                    return;
                }
                if (String.IsNullOrEmpty(command))
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"invalid_request\"}");
                    return;
                }
                bool inputCommand = command == "input_key" ||
                    command == "mouse_move" || command == "mouse_button" ||
                    command == "mouse_scroll" || command == "gamepad_arrival" ||
                    command == "gamepad_state";
                if (String.IsNullOrEmpty(id) && !inputCommand)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"invalid_request\"}");
                    return;
                }
                if (payload != null && payload.Length > 2048)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"payload_too_large\"}");
                    return;
                }

                if (command == "start_session" || command == "stop_session")
                    {
                        Log.Info("WMP_LIFECYCLE command_received command=" + command +
                            " requestId=" + (id ?? "<missing>") +
                            " sender=" + appId + " remotePort=" + remotePort);
                    }

                switch (command)
                {
                    case "input_key":
                    case "mouse_move":
                    case "mouse_button":
                    case "mouse_scroll":
                    case "gamepad_arrival":
                    case "gamepad_state":
                        HandleInputCommand(command, bundle);
                        return;
                    case "ping":
                        Respond(appId, remotePort, id, "ok",
                            "{\"pong\":true,\"service\":" +
                            JsonQuote(_ready ? "ready" : "initializing") + "}");
                        return;
                    case "get_status":
                        SendStatus(appId, remotePort, id);
                        return;
                    case "probe_esplus":
                        if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
                        {
                            Respond(appId, remotePort, id, "error",
                                "{\"error\":\"native_engine_unavailable\",\"detail\":" +
                                JsonQuote(_loadError) + "}");
                            return;
                        }
                        SendStatus(appId, remotePort, id);
                        return;
                    case "get_logs":
                        // Historical replay is forbidden: every diagnostic entry is
                        // delivered only through the shared incremental sent cursors.
                        SendNewNativeDiagnosticLogs(appId, remotePort, id);
                        return;
                    case "get_new_logs":
                        // Acknowledge before forwarding log events: a large event burst
                        // must not hold the request response behind MessagePort sends.
                        SendNewNativeDiagnosticLogs(appId, remotePort, id);
                        return;
                    case "toggle_stats":
                        ToggleStats(appId, remotePort, id);
                        return;
                    case "get_surround_upmix_status":
                        GetSurroundUpmixStatus(bundle, appId, remotePort, id);
                        return;
                    case "set_surround_upmix_enabled":
                        SetSurroundUpmixEnabled(bundle, appId, remotePort, id);
                        return;
                    case "make_cert":
                    case "http_init":
                    case "open_url":
                    case "network_test":
                    case "cancel_network_test":
                    case "pair":
                    case "cancel_request":
                        HandleNativeHttpCommand(command, bundle, appId, remotePort, id);
                        return;
                    case "stun":
                    case "wake_on_lan":
                        HandleNativeUtilityCommand(command, bundle, appId, remotePort, id);
                        return;
                    case "probe_host":
                        HandleNativeHostProbe(bundle, appId, remotePort, id);
                        return;
                    case "start_session":
                        StartSession(bundle, appId, remotePort, id);
                        return;
                    case "stop_session":
                        StopSession(appId, remotePort, id);
                        return;
                    case "release_session":
                        ReleaseSession(appId, remotePort, id);
                        return;
                    case "set_app_lifetime":
                        SetApplicationLifetime(bundle, appId, remotePort, id);
                        return;
                    case "shutdown_app":
                        ShutdownApplication(appId, remotePort, id);
                        return;
                    default:
                        Respond(appId, remotePort, id, "error",
                            "{\"error\":\"unsupported_command\"}");
                        return;
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP MessagePort request failed: " + ex);
                if (!String.IsNullOrEmpty(appId) && !String.IsNullOrEmpty(remotePort) &&
                    !String.IsNullOrEmpty(id))
                {
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"message_dispatch_failed\",\"message\":" +
                        JsonQuote(ex.ToString()) + "}");
                }
            }
        }

        private static void HandleNativeHttpCommand(
            string command, Bundle bundle, string appId, string remotePort, string id)
        {
            if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
            {
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"native_engine_unavailable\",\"detail\":" +
                    JsonQuote(_loadError ?? "native engine initialization failed") + "}");
                return;
            }
            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"native_engine_unavailable\",\"detail\":" +
                    JsonQuote(_loadError ?? "native engine is not loaded") + "}");
                return;
            }

            if (command == "network_test")
            {
                string baseUrl = Arg(bundle, "baseUrlHttps");
                string uniqueId = Arg(bundle, "uniqueId");
                string ppk = Arg(bundle, "ppk");
                string token = Arg(bundle, "token");
                uint duration = 30000;
                int parsedDuration;
                if (String.IsNullOrEmpty(baseUrl) || String.IsNullOrEmpty(uniqueId) ||
                    String.IsNullOrEmpty(ppk) || String.IsNullOrEmpty(token) || token.Length > 64 || uniqueId.Length > 128 ||
                    !TryInt(Arg(bundle, "durationMs"), out parsedDuration) ||
                    parsedDuration < 1000 || parsedDuration > 120000)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"invalid_network_test_request\"}");
                    return;
                }
                if (!_httpInitialized)
                {
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"http_not_initialized\"}");
                    return;
                }
                duration = (uint)parsedDuration;
                StartNativeNetworkTest(engine, baseUrl, uniqueId, ppk, duration,
                    token, appId, remotePort, id);
                return;
            }
            if (command == "cancel_network_test")
            {
                CancelNativeNetworkTest(Arg(bundle, "token"), appId, remotePort, id);
                return;
            }

            // Cancellation must not wait for the serialization gate: it is specifically
            // intended to interrupt an in-flight native HTTP request.
            if (command == "cancel_request")
            {
                try
                {
                    bool cancelled = false;
                    lock (NativeHttpCancellationGate)
                    {
                        if (_nativeHttpCancellableOperationActive)
                        {
                            engine.CancelRequest();
                            cancelled = true;
                        }
                    }
                    Respond(appId, remotePort, id, "ok",
                        "{\"cancelled\":" + (cancelled ? "true" : "false") + "}");
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native HTTP cancellation failed: " + ex);
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"native_call_failed\",\"message\":" +
                        JsonQuote(ex.ToString()) + "}");
                }
                return;
            }

            // Copy MessagePort arguments before leaving the callback: the worker
            // must not depend on the lifetime of the received Bundle.
            string certPemArg = Arg(bundle, "certPem");
            string keyPemArg = Arg(bundle, "keyPem");
            string uniqueIdArg = Arg(bundle, "uniqueId");
            string urlArg = Arg(bundle, "url");
            string ppkArg = Arg(bundle, "ppk");
            string addressArg = Arg(bundle, "address");
            string pinArg = Arg(bundle, "pin");
            int serverMajorArg = 0, httpPortArg = 0;
            int connectTimeoutMsArg = 0, requestTimeoutMsArg = 0;
            TryInt(Arg(bundle, "connectTimeoutMs"), out connectTimeoutMsArg);
            TryInt(Arg(bundle, "timeoutMs"), out requestTimeoutMsArg);
            bool pairNumbersValid = TryInt(Arg(bundle, "serverMajor"), out serverMajorArg) &&
                TryInt(Arg(bundle, "httpPort"), out httpPortArg);

            // Native HTTP calls may block on network I/O. Never run them on the
            // MessagePort callback thread or on the session lifecycle worker.
            // Track queued as well as running operations so release_session cannot
            // overtake a request that has not acquired NativeHttpGate yet.
            BeginNativeHttpOperation();
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    lock (NativeHttpGate)
                    {
                        if (command == "make_cert")
                        {
                            IntPtr certPointer = IntPtr.Zero;
                            IntPtr keyPointer = IntPtr.Zero;
                            try
                            {
                                int code = engine.MakeCert(out certPointer, out keyPointer);
                                if (code != 0 || certPointer == IntPtr.Zero || keyPointer == IntPtr.Zero)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"make_cert_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                string cert = Marshal.PtrToStringAnsi(certPointer);
                                string key = Marshal.PtrToStringAnsi(keyPointer);
                                Respond(appId, remotePort, id, "ok",
                                    "{\"certPem\":" + JsonQuote(cert) +
                                    ",\"keyPem\":" + JsonQuote(key) + "}");
                            }
                            finally
                            {
                                if (certPointer != IntPtr.Zero) engine.Free(certPointer);
                                if (keyPointer != IntPtr.Zero) engine.Free(keyPointer);
                            }
                            return;
                        }

                        if (command == "http_init")
                        {
                            string cert = certPemArg;
                            string key = keyPemArg;
                            string uniqueId = uniqueIdArg;
                            _httpInitialized = false;
                            if (String.IsNullOrEmpty(cert) || String.IsNullOrEmpty(key) ||
                                String.IsNullOrEmpty(uniqueId) || cert.Length > 32768 ||
                                key.Length > 32768 || uniqueId.Length > 128)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            _httpInitialized = false;
                            int code = engine.HttpInit(cert, key, uniqueId);
                            if (code == 0) _httpInitialized = true;
                            Respond(appId, remotePort, id, code == 0 ? "ok" : "error",
                                "{\"code\":" + code.ToString(CultureInfo.InvariantCulture) +
                                (code == 0 ? "}" : ",\"error\":\"http_init_failed\"}"));
                            return;
                        }

                        if (command == "open_url")
                        {
                            if (!_httpInitialized)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"http_not_initialized\",\"code\":-1}");
                                return;
                            }
                            string url = urlArg;
                            string ppk = ppkArg;
                            if (String.IsNullOrEmpty(url) || url.Length > 32768 ||
                                (ppk != null && ppk.Length > 32768) ||
                                connectTimeoutMsArg <= 0 || requestTimeoutMsArg <= 0 ||
                                connectTimeoutMsArg > requestTimeoutMsArg || requestTimeoutMsArg > 60000)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            IntPtr output = IntPtr.Zero;
                            int outputLength = 0;
                            int code;
                            // Reset and publish the active operation atomically with
                            // respect to cancel_request. libcurl enforces the shared deadline;
                            // the JS watchdog mirrors it and holds its queue until native completion.
                            lock (NativeHttpCancellationGate)
                            {
                                engine.ResetCancelRequest();
                                _nativeHttpCancellableOperationActive = true;
                            }
                            try
                            {
                                code = engine.OpenUrlWithTimeouts(url, ppk, connectTimeoutMsArg,
                                    requestTimeoutMsArg, out output, out outputLength);
                            }
                            finally
                            {
                                lock (NativeHttpCancellationGate)
                                    _nativeHttpCancellableOperationActive = false;
                            }
                            try
                            {
                                if (code != 0)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"open_url_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                if (outputLength < 0 ||
                                    (outputLength > 0 && output == IntPtr.Zero))
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"invalid_native_response\"}");
                                    return;
                                }
                                byte[] bytes = new byte[outputLength];
                                if (outputLength > 0) Marshal.Copy(output, bytes, 0, outputLength);
                                string encoded = Convert.ToBase64String(bytes);
                                RespondChunked(appId, remotePort, id, "ok",
                                    "{\"dataBase64\":" + JsonQuote(encoded) +
                                    ",\"length\":" + outputLength.ToString(CultureInfo.InvariantCulture) + "}");
                            }
                            finally
                            {
                                if (output != IntPtr.Zero) engine.Free(output);
                            }
                            return;
                        }

                        if (command == "pair")
                        {
                            if (!_httpInitialized)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"http_not_initialized\",\"code\":-1}");
                                return;
                            }
                            int serverMajor = serverMajorArg;
                            int httpPort = httpPortArg;
                            string address = addressArg;
                            string pin = pinArg;
                            if (!pairNumbersValid || serverMajor <= 0 ||
                                httpPort <= 0 || httpPort > 65535 ||
                                String.IsNullOrEmpty(address) || address.Length > 1024 ||
                                String.IsNullOrEmpty(pin) || pin.Length > 128)
                            {
                                Respond(appId, remotePort, id, "error",
                                    "{\"error\":\"invalid_request\"}");
                                return;
                            }
                            IntPtr certPointer = IntPtr.Zero;
                            try
                            {
                                int code;
                                lock (NativeHttpCancellationGate)
                                {
                                    engine.ResetCancelRequest();
                                    _nativeHttpCancellableOperationActive = true;
                                }
                                try
                                {
                                    code = engine.Pair(serverMajor, address, httpPort, pin,
                                        out certPointer);
                                }
                                finally
                                {
                                    lock (NativeHttpCancellationGate)
                                        _nativeHttpCancellableOperationActive = false;
                                }
                                if (code != 0)
                                {
                                    Respond(appId, remotePort, id, "error",
                                        "{\"error\":\"pair_failed\",\"code\":" +
                                        code.ToString(CultureInfo.InvariantCulture) + "}");
                                    return;
                                }
                                string cert = certPointer == IntPtr.Zero
                                    ? String.Empty : Marshal.PtrToStringAnsi(certPointer);
                                Respond(appId, remotePort, id, "ok",
                                    "{\"serverCertPem\":" + JsonQuote(cert) + "}");
                            }
                            finally
                            {
                                if (certPointer != IntPtr.Zero) engine.Free(certPointer);
                            }
                        }
                    }
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native HTTP command failed command=" + command + ": " + ex);
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"native_call_failed\",\"message\":" +
                        JsonQuote(ex.ToString()) + "}");
                }
                finally
                {
                    EndNativeHttpOperation();
                }
            });
        }

        private static void HandleNativeUtilityCommand(
            string command, Bundle bundle, string appId, string remotePort, string id)
        {
            if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            string macAddress = Arg(bundle, "macAddress");
            if (command == "wake_on_lan" &&
                (String.IsNullOrEmpty(macAddress) || macAddress.Length > 32))
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"invalid_request\"}");
                return;
            }

            BeginNativeHttpOperation();
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    if (command == "stun")
                    {
                        IntPtr addressPointer = IntPtr.Zero;
                        try
                        {
                            int code = engine.Stun(out addressPointer);
                            string address = code == 0 && addressPointer != IntPtr.Zero
                                ? Marshal.PtrToStringAnsi(addressPointer) : String.Empty;
                            Respond(appId, remotePort, id, "ok",
                                "{\"address\":" + JsonQuote(address ?? String.Empty) + "}");
                        }
                        finally
                        {
                            if (addressPointer != IntPtr.Zero) engine.Free(addressPointer);
                        }
                        return;
                    }

                    int wakeCode = engine.WakeOnLan(macAddress);
                    Respond(appId, remotePort, id, wakeCode == 0 ? "ok" : "error",
                        wakeCode == 0 ? "{\"sent\":true}" :
                        "{\"error\":\"wake_on_lan_failed\",\"code\":" +
                        wakeCode.ToString(CultureInfo.InvariantCulture) + "}");
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native utility command failed command=" + command + ": " + ex);
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"native_call_failed\"}");
                }
                finally
                {
                    EndNativeHttpOperation();
                }
            });
        }

        private static void HandleNativeHostProbe(
            Bundle bundle, string appId, string remotePort, string id)
        {
            if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            string address = Arg(bundle, "address");
            int port, timeoutMs;
            if (String.IsNullOrEmpty(address) || address.Length > 64 ||
                !TryInt(Arg(bundle, "port"), out port) || port <= 0 || port > 65535 ||
                !TryInt(Arg(bundle, "timeoutMs"), out timeoutMs) ||
                timeoutMs <= 0 || timeoutMs > 10000)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"invalid_request\"}");
                return;
            }

            BeginNativeHttpOperation();
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    int code = engine.ProbeHost(address, port, timeoutMs);
                    Respond(appId, remotePort, id, "ok",
                        "{\"reachable\":" + (code == 0 ? "true" : "false") + "}");
                }
                catch (Exception ex)
                {
                    Log.Error("WMP native host reachability probe failed: " + ex);
                    RespondChunked(appId, remotePort, id, "error",
                        "{\"error\":\"native_probe_failed\",\"message\":" +
                        JsonQuote(ex.ToString()) + "}");
                }
                finally
                {
                    EndNativeHttpOperation();
                }
            });
        }

        private static void GetSurroundUpmixStatus(Bundle bundle, string appId, string remotePort, string id)
        {
            if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }
            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }
            int status = engine.GetSurroundUpmixStatus();
            Respond(appId, remotePort, id, "ok", "{\"status\":" + status.ToString(CultureInfo.InvariantCulture) + "}");
        }

        private static void SetSurroundUpmixEnabled(Bundle bundle, string appId, string remotePort, string id)
        {
            if (!App.InitializeEngine(Arg(bundle, "engineVariant")))
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }
            EngineApi engine = _engine;
            if (engine == null)
            {
                Respond(appId, remotePort, id, "error", "{\"error\":\"native_engine_unavailable\"}");
                return;
            }

            bool enabled = String.Equals(Arg(bundle, "enabled"), "true", StringComparison.OrdinalIgnoreCase) ||
                Arg(bundle, "enabled") == "1";
            ulong requestId = unchecked((ulong)Interlocked.Increment(ref _nextSurroundUpmixRequestId));
            var pending = new SurroundUpmixPendingRequest
            {
                AppId = appId,
                RemotePort = remotePort,
                MessageId = id,
                Enabled = enabled
            };

            lock (SurroundUpmixRequestGate)
                SurroundUpmixRequests[requestId] = pending;

            int accepted = engine.SetSurroundUpmixEnabled(enabled ? 1 : 0, requestId);
            if (accepted == 0)
            {
                lock (SurroundUpmixRequestGate)
                    SurroundUpmixRequests.Remove(requestId);
                Respond(appId, remotePort, id, "error", "{\"error\":\"upmix_unavailable\"}");
            }
            // No response yet: the audio processing callback completes this request
            // only after the audio processing route has accepted a packet using the requested state.
        }

        internal static void NativeSurroundUpmixCompleted(ulong requestId, int enabled, int success)
        {
            // The native callback may run on the audio thread. It only queues work;
            // dictionary access, native status queries and MessagePort sends happen
            // on a managed ThreadPool worker.
            ThreadPool.QueueUserWorkItem(delegate(object state)
            {
                var completion = (SurroundUpmixCompletion)state;
                SurroundUpmixPendingRequest request = null;
                string responseStatus = "error";
                string responsePayload = "{\"error\":\"audio_processing_rejected\"}";
                bool requestRemoved = false;
                bool responseAttempted = false;
                try
                {
                    lock (SurroundUpmixRequestGate)
                    {
                        // Lookup and removal are one atomic ownership transfer. A
                        // second completion or FAILED poll cannot claim this request.
                        if (!SurroundUpmixRequests.TryGetValue(completion.RequestId, out request))
                            return;

                        EngineApi engine = _engine;
                        int status = engine != null ? engine.GetSurroundUpmixStatus() : 16;
                        bool finalSuccess = engine != null &&
                            SurroundUpmixFailure.CompletionSucceeded(completion.Success, status) &&
                            request.Enabled == (completion.Enabled != 0);
                        SurroundUpmixRequests.Remove(completion.RequestId);
                        requestRemoved = true;

                        if (finalSuccess)
                        {
                            responseStatus = "ok";
                            responsePayload = "{\"status\":" +
                                status.ToString(CultureInfo.InvariantCulture) + "}";
                        }
                    }

                    // MessagePort delivery is outside the gate; it cannot stall
                    // ownership transfer for other requests or the FAILED poll.
                    responseAttempted = true;
                    Respond(request.AppId, request.RemotePort, request.MessageId,
                        responseStatus, responsePayload);
                }
                catch (Exception ex)
                {
                    if (!responseAttempted)
                    {
                        if (!requestRemoved)
                        {
                            lock (SurroundUpmixRequestGate)
                            {
                                if (SurroundUpmixRequests.TryGetValue(completion.RequestId, out request))
                                {
                                    SurroundUpmixRequests.Remove(completion.RequestId);
                                    requestRemoved = true;
                                }
                                else
                                {
                                    request = null;
                                }
                            }
                        }
                        if (request != null)
                        {
                            try
                            {
                                responseAttempted = true;
                                Respond(request.AppId, request.RemotePort, request.MessageId, "error",
                                    "{\"error\":\"audio_processing_rejected\"}");
                            }
                            catch (Exception responseException)
                            {
                                Log.Error("WMP surround upmix completion error response failed: " +
                                    responseException.Message);
                            }
                        }
                    }
                    Log.Error("WMP surround upmix completion callback failed: " + ex.Message);
                }
            }, new SurroundUpmixCompletion(requestId, enabled, success));
        }

        private sealed class SurroundUpmixCompletion
        {
            internal readonly ulong RequestId;
            internal readonly int Enabled;
            internal readonly int Success;

            internal SurroundUpmixCompletion(ulong requestId, int enabled, int success)
            {
                RequestId = requestId;
                Enabled = enabled;
                Success = success;
            }
        }

        private static void ResolvePendingSurroundUpmixRequestsAsFailed()
        {
            List<SurroundUpmixPendingRequest> failedRequests;
            lock (SurroundUpmixRequestGate)
            {
                failedRequests = new List<SurroundUpmixPendingRequest>(SurroundUpmixRequests.Values);
                SurroundUpmixRequests.Clear();
            }

            // MessagePort delivery can block or throw. Never hold the request gate
            // while responding; the dispatcher attempts every claimed request and
            // isolates each delivery exception so the FAILED event is still emitted.
            SurroundUpmixPendingRequestDispatcher.Dispatch(
                failedRequests,
                delegate(SurroundUpmixPendingRequest request)
                {
                    Respond(request.AppId, request.RemotePort, request.MessageId, "error",
                        "{\"error\":\"audio_processing_rejected\"}");
                },
                delegate(SurroundUpmixPendingRequest request, Exception ex)
                {
                    Log.Error("WMP could not reject pending surround upmix request: " + ex.Message);
                });
        }


        private static void ToggleStats(string appId, string remotePort, string id)
        {
            bool enabled;
            lock (StatsToggleGate)
            {
                lock (Gate) enabled = !_statsEnabled;

                if (enabled)
                {
                    // Keep the worker out until the enabled state and its initial
                    // notification have been published in order.
                    lock (StatsCollectionGate)
                    {
                        lock (Gate)
                        {
                            _statsEnabled = true;
                            _statsSnapshotPending = true;
                            StatsStateChanged.Set();
                            if (_engine != null) _engine.SetPerformanceStatsEnabled(1);
                            SetHardwareMetricsPollingEnabled(true);

                            Event(appId, remotePort, "StatsStateMsg: 1", null);
                        }
                    }
                }
                else
                {
                    // Publish the disabled flag immediately. The sampling loop and
                    // every event sender check it before doing further overlay work.
                    lock (Gate)
                    {
                        _statsEnabled = false;
                        _statsSnapshotPending = false;
                        StatsStateChanged.Set();
                    }
                    if (_engine != null) _engine.SetPerformanceStatsEnabled(0);
                    SetHardwareMetricsPollingEnabled(false);

                    // Drain any sampling pass that was already in progress before
                    // publishing the hide transition to the WebApp.
                    lock (StatsCollectionGate)
                    {
                        lock (Gate)
                        {
                            Event(appId, remotePort, "StatsStateMsg: 0", null);
                            Event(appId, remotePort, "NoStatMsg: ", null);
                        }
                    }
                }
            }
            Respond(appId, remotePort, id, "ok",
                "{\"enabled\":" + (enabled ? "true" : "false") + "}");
        }

        private static bool SendStatsEventIfEnabled(string appId, string remotePort,
                                                    string eventName, string detail)
        {
            lock (Gate)
            {
                if (!_statsEnabled) return false;
                Event(appId, remotePort, eventName, detail);
                return true;
            }
        }

        private static bool SendStatsUpdateIfEnabled(string appId, string remotePort, string detail)
        {
            lock (Gate)
            {
                if (!_statsEnabled) return false;
                Event(appId, remotePort, "StatMsg: " + detail, null);
                return true;
            }
        }

        private static void SendStatsSnapshotCompleteIfEnabled(string appId, string remotePort,
                                                                    bool hasStatisticsValues)
        {
            lock (Gate)
            {
                if (!_statsEnabled || !_statsSnapshotPending) return;
                Event(appId, remotePort, "StatsSnapshotMsg: " + (hasStatisticsValues ? "1" : "0"), null);
                _statsSnapshotPending = false;
            }
        }

        private static string FormatSessionInfo(StartRequest request, EngineApi.StreamInfo stream,
                                                int requestedAudioQuality, int hostReportedAudioQuality)
        {
            var text = new System.Text.StringBuilder(256);
            string codec = "UNKNOWN";
            if (stream.VideoCodecFamily == 1)
            {
                string profile = stream.VideoProfileIdc == 66 ? "Baseline" :
                    stream.VideoProfileIdc == 77 ? "Main" :
                    stream.VideoProfileIdc == 88 ? "Extended" :
                    stream.VideoProfileIdc == 100 ? "High" :
                    stream.VideoProfileIdc == 110 ? "High 10" :
                    stream.VideoProfileIdc == 122 ? "High 4:2:2" :
                    stream.VideoProfileIdc == 244 ? "High 4:4:4" : "Profile " +
                    stream.VideoProfileIdc.ToString(CultureInfo.InvariantCulture);
                codec = "H.264 " + profile;
                if (stream.VideoLevelIdc != 0)
                {
                    string level = stream.VideoLevelIdc == 11 && (stream.VideoConstraintFlags & 0x10u) != 0
                        ? "1b" : (stream.VideoLevelIdc / 10).ToString(CultureInfo.InvariantCulture) + "." +
                          (stream.VideoLevelIdc % 10).ToString(CultureInfo.InvariantCulture);
                    codec += " L" + level;
                }
            }
            else if (stream.VideoCodecFamily == 2)
            {
                string profile = stream.VideoProfileIdc == 1 ? "Main" :
                    stream.VideoProfileIdc == 2 ? "Main 10" :
                    stream.VideoProfileIdc == 3 ? "Main Still Picture" :
                    "Profile " + stream.VideoProfileIdc.ToString(CultureInfo.InvariantCulture);
                codec = "HEVC " + profile;
                if (stream.VideoLevelIdc != 0)
                    codec += " L" + (stream.VideoLevelIdc / 30).ToString(CultureInfo.InvariantCulture) + "." +
                        ((stream.VideoLevelIdc % 30) / 3).ToString(CultureInfo.InvariantCulture);
            }

            text.Append("Video stream: ")
                .Append(stream.VideoWidth.ToString(CultureInfo.InvariantCulture)).Append('x')
                .Append(stream.VideoHeight.ToString(CultureInfo.InvariantCulture));
            text.Append(" (Codec: ").Append(codec).Append(")\n");

            if (request.AudioEnabled == 0 || stream.AudioCodec == 0)
            {
                text.Append("Audio stream: -\n");
                return text.ToString();
            }

            // Current StreamInfo.AudioCodec values mirror the registered output:
            // 1=OPUS, 2=AC-3, 3=E-AC-3, 4=PCM. Legacy aliases remain readable below.
            string audioCodec = stream.AudioCodec == 3 || stream.AudioCodec == 5 ? "E-AC-3" :
                stream.AudioCodec == 2 ? "AC-3" :
                stream.AudioCodec == 1 ? "OPUS" :
                stream.AudioCodec == 4 || stream.AudioCodec == 6 || stream.AudioCodec == 7 ? "PCM" : "UNKNOWN";
            string layout = stream.AudioChannels == 2 ? "Stereo" :
                stream.AudioChannels == 6 ? "5.1" :
                stream.AudioChannels == 8 ? "7.1" : "-";
            string audioQualityMarker = requestedAudioQuality == 1
                ? (hostReportedAudioQuality == 1 ? "|HQG" :
                   (hostReportedAudioQuality < 0 ? "|HQ" : String.Empty))
                : String.Empty;
            text.Append("Audio stream: ").Append(audioCodec).Append(audioQualityMarker);
            text.Append(" (").Append(layout)
                .Append(", ").Append(stream.AudioChannels.ToString(CultureInfo.InvariantCulture))
                .Append(" channels)\n");

            string audioInputCodec = stream.AudioInputCodec == 1 ? "OPUS" :
                stream.AudioInputCodec == 2 ? "AC-3" :
                stream.AudioInputCodec == 3 ? "E-AC-3" : null;
            if (audioInputCodec != null && audioInputCodec != audioCodec)
                text.Append("Audio input: ").Append(audioInputCodec).Append("\n");
            return text.ToString();
        }

        private static string FormatStats(StartRequest request, EngineApi.StreamInfo stream,
                                          uint opusSoftwareDecodeAverageUs)
        {
            var text = new System.Text.StringBuilder(512);

            
                text.Append("Video FPS: ")
                    .Append(stream.VideoFpsTotal >= 0
                        ? stream.VideoFpsTotal.ToString("0.00", CultureInfo.InvariantCulture)
                        : "-")
                    .Append("\n");

                if (request.AudioEnabled != 0 && stream.AudioCodec != 0)
                {
                    uint displayedAudioBitrate = stream.AudioCodec == 5
                        ? stream.AudioOutputBitrateKbps : stream.AudioBitrateKbps;
                    text.Append("Audio bitrate: ")
                        .Append(displayedAudioBitrate.ToString(CultureInfo.InvariantCulture))
                        .Append(" kbps\n");
                    if (stream.AudioCodec == 5)
                        text.Append("Audio input bitrate: ")
                            .Append(stream.AudioBitrateKbps.ToString(CultureInfo.InvariantCulture))
                            .Append(" kbps\n");
                }

                if (stream.AudioCodec == 5)
                    text.Append("Audio transcode: ")
                        .Append((stream.AudioTranscodeLatencyUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                        .Append(" ms avg\n");
                if (request.AudioEnabled != 0)
                    text.Append("Audio FEC: ")
                        .Append(stream.AudioFecRecovered.ToString(CultureInfo.InvariantCulture)).Append(" recovered · ")
                        .Append(stream.AudioFecFailed.ToString(CultureInfo.InvariantCulture)).Append(" failed · ")
                        .Append(stream.AudioFecOutOfOrder.ToString(CultureInfo.InvariantCulture)).Append(" out-of-order\n");

                text.Append("Frame rates: ")
                    .Append(stream.VideoFpsReceived >= 0
                        ? stream.VideoFpsReceived.ToString("0.00", CultureInfo.InvariantCulture) : "-").Append(" Recv | ")
                    .Append(stream.VideoFpsDecoded >= 0
                        ? stream.VideoFpsDecoded.ToString("0.00", CultureInfo.InvariantCulture) : "-").Append(" Dec | ")
                    .Append(stream.VideoFpsRendered >= 0
                        ? stream.VideoFpsRendered.ToString("0.00", CultureInfo.InvariantCulture) : "-").Append(" Accepted\n");

                text.Append("Incoming bitrate from network: ")
                    .Append((stream.VideoBitrateKbps / 1000.0).ToString("0.00", CultureInfo.InvariantCulture))
                    .Append(" Mbps\n");
            

            
                text.Append("Frames missing from stream: ")
                    .Append(stream.VideoFpsReceived > 0 && stream.NetworkDroppedPercentX100 >= 0 && stream.NetworkDroppedPercentX100 <= 10000
                        ? (stream.NetworkDroppedPercentX100 / 100.0).ToString("0.00", CultureInfo.InvariantCulture) + "%"
                        : "-")
                    .Append("\n");

                text.Append("Average network latency: ");
                if (stream.NetworkRttMs != 0)
                    text.Append(stream.NetworkRttMs.ToString(CultureInfo.InvariantCulture)).Append(" ms (variance: ")
                        .Append(stream.NetworkVarianceMs.ToString(CultureInfo.InvariantCulture)).Append(" ms)\n");
                else
                    text.Append("N/A\n");

                text.Append("Average decoding time: ")
                    .Append(stream.VideoFpsDecoded > 0
                        ? (stream.AverageDecodeUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture) + " ms"
                        : "-").Append("\n");
                text.Append("Average frame queue delay: ")
                    .Append(stream.FrameQueueDelaySampleCount > 0
                        ? (stream.AverageFrameQueueDelayUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture) + " ms"
                        : "-")
                    .Append("\n");
                text.Append("Average renderer submit time: ")
                    .Append(stream.VideoFpsRendered > 0
                        ? (stream.AverageRenderUs / 1000.0).ToString("0.00", CultureInfo.InvariantCulture) + " ms"
                        : "-")
                    .Append("\n");
            

            return text.ToString();
        }

        private static void SendStatus(string appId, string remotePort, string id)
        {
            bool running = false;
            bool workerActive;
            lock (Gate) workerActive = _workerActive;
            int statsResult = -1;
            int lastErrorCode = 0;
            var stats = new EngineApi.Stats();
            stats.StructSize = Marshal.SizeOf(typeof(EngineApi.Stats));
            string lastErrorDiagnostic;
            try
            {
                if (_engine != null)
                {
                    running = _engine.Running() != 0;
                    statsResult = _engine.GetStats(ref stats);
                    lastErrorCode = _engine.ReadLastError(out lastErrorDiagnostic);
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP status snapshot failed: " + ex.Message);
            }

            string payload = "{\"service\":" + JsonQuote(_ready ? "ready" : "stopping") +
                ",\"engine\":" + JsonQuote(_engine != null ? "libmlengine" : "unavailable") +
                ",\"sessionState\":" + JsonQuote(running ? "running" : workerActive ? "connecting" : "idle") +
                ",\"running\":" + (running ? "true" : "false") +
                ",\"workerActive\":" + (workerActive ? "true" : "false") +
                ",\"playbackClockAvailable\":" + (_engine != null && _engine.EsplusPlaybackClockAvailable ? "true" : "false") +
                ",\"libraryLoaded\":" + (_engine != null ? "true" : "false") +
                ",\"esplus\":" + JsonQuote(_esplusState) +
                ",\"streamApi\":" + JsonQuote(_esplusFamily) +
                ",\"loadError\":" + JsonQuote(_loadError) +
                ",\"statsAvailable\":" + (statsResult == 0 ? "true" : "false") +
                ",\"submitted\":" + (statsResult == 0 ? stats.Submitted.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"fpsSubmitted\":" + (statsResult == 0 ? stats.FpsSubmitted.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"depthMs\":" + (statsResult != 0 || stats.DepthMs == Int32.MinValue
                    ? "null" : stats.DepthMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"audioDepthMs\":" + (statsResult != 0 || stats.AudioDepthMs == Int32.MinValue
                    ? "null" : stats.AudioDepthMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"playingMs\":" + (statsResult != 0 || stats.PlayingMs == UInt32.MaxValue
                    ? "null" : stats.PlayingMs.ToString(CultureInfo.InvariantCulture)) +
                ",\"playerErrors\":" + (statsResult == 0 ? stats.Errors.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"lastPlayerError\":" + (statsResult == 0 ? stats.LastError.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"videoQueueEmptyEvents\":" + (statsResult == 0 ? stats.Underruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"videoQueueFullEvents\":" + (statsResult == 0 ? stats.Overruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"underruns\":" + (statsResult == 0 ? stats.Underruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"overruns\":" + (statsResult == 0 ? stats.Overruns.ToString(CultureInfo.InvariantCulture) : "0") +
                ",\"lastErrorCode\":" + lastErrorCode.ToString(CultureInfo.InvariantCulture) + "}";
            Respond(appId, remotePort, id, "ok", payload);
        }

        private static string DiagnosticArgument(Bundle bundle, string name, bool sensitive)
        {
            string value = Arg(bundle, name);
            if (value == null) return "<missing>";
            if (sensitive) return "<redacted>";
            return value.Replace("\r", "\\r").Replace("\n", "\n");
        }

        private static void LogStartArguments(Bundle bundle)
        {
            int debugMode;
            if (!TryBool(Arg(bundle, "debugMode"), out debugMode) || debugMode == 0)
                return;

            // DEBUG_MODE diagnostics deliberately redact host addresses and session secrets.
            Log.Info("WMP start_session arguments (DEBUG_MODE): " +
                "host=" + DiagnosticArgument(bundle, "host", true) +
                ", w=" + DiagnosticArgument(bundle, "w", false) +
                ", h=" + DiagnosticArgument(bundle, "h", false) +
                ", fps=" + DiagnosticArgument(bundle, "fps", false) +
                ", bitrate=" + DiagnosticArgument(bundle, "bitrate", false) +
                ", rikey=" + DiagnosticArgument(bundle, "rikey", true) +
                ", rikeyid=" + DiagnosticArgument(bundle, "rikeyid", false) +
                ", appVer=" + DiagnosticArgument(bundle, "appVer", false) +
                ", gfeVer=" + DiagnosticArgument(bundle, "gfeVer", false) +
                ", rtspUrl=" + DiagnosticArgument(bundle, "rtspUrl", true) +
                ", videoCodec=" + DiagnosticArgument(bundle, "videoCodec", false) +
                ", audioConfig=" + DiagnosticArgument(bundle, "audioConfig", false) +
                ", audioEnabled=" + DiagnosticArgument(bundle, "audioEnabled", false) +
                ", codecMode=" + DiagnosticArgument(bundle, "codecMode", false) +
                ", hdr=" + DiagnosticArgument(bundle, "hdr", false) +
                ", fullRange=" + DiagnosticArgument(bundle, "fullRange", false) +
                ", gameMode=" + DiagnosticArgument(bundle, "gameMode", false) +
                ", audioSync=" + DiagnosticArgument(bundle, "audioSync", false) +
                ", videoSync=" + DiagnosticArgument(bundle, "videoSync", false) +
                ", opticalOutputEnabled=" + DiagnosticArgument(bundle, "opticalOutputEnabled", false) +
                ", engineVariant=" + DiagnosticArgument(bundle, "engineVariant", false) +
                ", audioPlaybackMode=" + DiagnosticArgument(bundle, "audioPlaybackMode", false) +
                ", debugMode=" + DiagnosticArgument(bundle, "debugMode", false) +
                ", deferExitUntilReleased=" + DiagnosticArgument(bundle, "deferExitUntilReleased", false));
        }

        private static void StartSession(Bundle bundle, string appId,
                                         string remotePort, string id)
        {
            Log.Info("WMP_LIFECYCLE start_session_validation_begin requestId=" + id);
            LogStartArguments(bundle);

            if (!_ready)
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=service_not_ready");
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"service_not_ready\"}");
                return;
            }

            StartRequest request;
            string invalidField;
            if (!ParseStart(bundle, out request, out invalidField))
            {
                // Log only the rejected field name; never expose session secrets.
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=invalid_start_arguments field=" + invalidField);
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"invalid_start_arguments\",\"field\":" +
                    JsonQuote(invalidField) + "}");
                return;
            }

            // The main WebApp selects the ABI from the platform-version probe.
            // Load exactly that packaged image only after the request reaches the
            // already-listening service, then keep that image fixed for this process.
            if (!App.InitializeEngine(request.EngineVariant))
            {
                string detail = _loadError ?? "requested backend does not match the loaded engine";
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=engine_unavailable backend=" +
                    request.EngineVariant + " detail=" + detail);
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"engine_unavailable\",\"detail\":" + JsonQuote(detail) + "}");
                return;
            }
            if (_engine == null)
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=engine_unavailable detail=" + (_loadError ?? "<none>"));
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"engine_unavailable\",\"detail\":" + JsonQuote(_loadError) + "}");
                return;
            }
            lock (NativeHttpGate)
            {
                if (!_httpInitialized)
                {
                    Log.Error("WMP_LIFECYCLE start_session_rejected reason=http_not_initialized");
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"http_not_initialized\"}");
                    return;
                }
            }

            if (_esplusState != "symbols_detected")
            {
                Log.Error("WMP_LIFECYCLE start_session_rejected reason=esplus_unavailable state=" + _esplusState);
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"esplus_unavailable\"}");
                return;
            }

            Thread worker;
            lock (Gate)
            {
                if (_workerActive)
                {
                    Log.Error("WMP_LIFECYCLE start_session_rejected reason=engine_busy");
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"engine_busy\"}");
                    return;
                }

                _workerActive = true;
                SurroundUpmixFailure.Reset();
                _activeSessionId = request.SessionId;
                _activeDebugMode = request.DebugMode != 0;
                _stopRequested = false;
                _statsEnabled = false;
                _statsSnapshotPending = false;
                ConnectionStatusMessages.Clear();
                _connectionStatusDispatchScheduled = false;
                Event(appId, remotePort, "StatsStateMsg: " + (request.PerformanceStats != 0 ? "1" : "0"), null);
                _stageAppId = appId;
                _stageRemotePort = remotePort;
                StageMessages.Clear();
                DiagnosticLogs.Clear();
                worker = new Thread(delegate() { RunSession(request, appId, remotePort); });
                worker.IsBackground = true;
                _worker = worker;
            }

            App.SetExitDeferred(request.DeferExitUntilReleased != 0);
            Log.Info("WMP_LIFECYCLE worker_created requestId=" + id);
            Respond(appId, remotePort, id, "ok", "{\"accepted\":true}");
            Log.Info("WMP_LIFECYCLE start_session_accepted requestId=" + id);
            try
            {
                Log.Info("WMP_LIFECYCLE worker_start_begin");
                worker.Start();
                Log.Info("WMP_LIFECYCLE worker_start_returned");
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE worker_start_failed " + ex);
                lock (Gate)
                {
                    _workerActive = false; _worker = null;
                    _activeSessionId = 0;
                    _stageAppId = null; _stageRemotePort = null;
                    StageMessages.Clear();
                }
                Event(appId, remotePort, "streamTerminated: -1",
                    "WMP worker start failed: " + ex.Message);
                App.RequestExitAfterSession();
            }
        }


        private static void StopSession(string appId, string remotePort, string id)
        {
            Log.Info("WMP_LIFECYCLE stop_session_begin requestId=" + id);
            RecordDiagnostic("session_stop_requested reason=stop_session_command requestId=" +
                (id ?? "<missing>"));
            bool active;
            lock (Gate)
            {
                active = _workerActive;
                if (active) _stopRequested = true;
            }

            if (active)
            {
                Log.Info("WMP_LIFECYCLE stop_session_queued requestId=" + id);
                Respond(appId, remotePort, id, "ok", "{\"stopQueued\":true}");
                return;
            }

            try
            {
                Log.Info("WMP_LIFECYCLE idle_engine_stop_begin");
                if (_engine != null) _engine.Stop();
                Log.Info("WMP_LIFECYCLE idle_engine_stop_complete");
            }
            catch (Exception ex) { Log.Error("WMP_LIFECYCLE idle_engine_stop_failed " + ex); }
            Respond(appId, remotePort, id, "ok", "{\"stopped\":true}");
            Event(appId, remotePort, "streamTerminated: 0", null);
            App.RequestExitAfterSession();
        }

        private static void ReleaseSession(string appId, string remotePort, string id)
        {
            // Run the release barrier away from the MessagePort callback thread.
            // It must not allow WMP to exit while the session worker or any native
            // HTTP operation submitted before this command is still active.
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    Thread worker;
                    lock (Gate) worker = _worker;
                    if (worker != null && worker != Thread.CurrentThread && worker.IsAlive)
                        worker.Join();

                    NativeHttpIdle.WaitOne();
                    Respond(appId, remotePort, id, "ok", "{\"released\":true}");
                    Log.Info("WMP_LIFECYCLE deferred_exit_released after_session_and_native_http_idle");
                    App.ReleaseExitAfterSession();
                }
                catch (Exception ex)
                {
                    Log.Error("WMP_LIFECYCLE deferred_exit_release_failed " + ex);
                    Respond(appId, remotePort, id, "error", "{\"error\":\"release_failed\"}");
                }
            });
        }

        private static void SetApplicationLifetime(
            Bundle bundle, string appId, string remotePort, string id)
        {
            string value = Arg(bundle, "persistent");
            // Application-lifetime ownership is a one-way promotion. The only
            // supported downgrade is the explicit shutdown_app teardown path.
            if (value != "true")
            {
                Respond(appId, remotePort, id, "error",
                    "{\"error\":\"invalid_request\"}");
                return;
            }

            App.SetPersistentLifetime(true);
            Respond(appId, remotePort, id, "ok", "{\"persistent\":true}");
        }

        private static void ShutdownApplication(string appId, string remotePort, string id)
        {
            // This is the explicit WebApp-lifetime teardown path. Stop an active
            // stream first, then wait for all queued native HTTP work before
            // allowing the service and its supervisor to terminate.
            ThreadPool.QueueUserWorkItem(delegate
            {
                try
                {
                    Thread worker;
                    bool sessionWasActive;
                    lock (Gate)
                    {
                        worker = _worker;
                        sessionWasActive = _workerActive;
                        if (sessionWasActive) _stopRequested = true;
                    }

                    if (worker != null && worker != Thread.CurrentThread && worker.IsAlive)
                        worker.Join();

                    NativeHttpIdle.WaitOne();
                    // RunSession owns Stop() when it had to terminate an active
                    // stream. Only stop directly when the service was already idle.
                    if (!sessionWasActive && _engine != null)
                    {
                        try { _engine.Stop(); }
                        catch (Exception ex) { Log.Error("WMP application shutdown engine stop failed: " + ex); }
                    }

                    App.SetPersistentLifetime(false);
                    Respond(appId, remotePort, id, "ok", "{\"shutdown\":true}");
                    App.RequestExitAfterSession();
                }
                catch (Exception ex)
                {
                    Log.Error("WMP application-lifetime shutdown failed: " + ex);
                    Respond(appId, remotePort, id, "error",
                        "{\"error\":\"shutdown_failed\"}");
                }
            });
        }

        private static void BeginNativeHttpOperation()
        {
            lock (NativeHttpActivityGate)
            {
                _nativeHttpPendingOperations++;
                NativeHttpIdle.Reset();
            }
        }

        private static void EndNativeHttpOperation()
        {
            lock (NativeHttpActivityGate)
            {
                if (_nativeHttpPendingOperations > 0)
                    _nativeHttpPendingOperations--;
                if (_nativeHttpPendingOperations == 0)
                    NativeHttpIdle.Set();
            }
        }

        private static void StartHardwareMetricsWorker(StartRequest request, string appId, string remotePort)
        {
            if (request == null || !request.HostUsageStatsEnabled ||
                !request.HardwareMetricsSupported)
                return;
            if (String.IsNullOrEmpty(request.HardwareMetricsUrl) ||
                String.IsNullOrEmpty(request.HardwareMetricsPpk) || _engine == null ||
                _engine.CreateHttpRequestContext == null ||
                _engine.CancelHttpRequestContext == null ||
                _engine.ResetHttpRequestContext == null ||
                _engine.FreeHttpRequestContext == null ||
                _engine.OpenUrlWithContext == null)
            {
                request.HardwareMetricsSupported = false;
                return;
            }

            lock (HardwareMetricsRequestGate)
            {
                _hardwareMetricsUrl = request.HardwareMetricsUrl;
                _hardwareMetricsPpk = request.HardwareMetricsPpk;
                _hardwareMetricsRequestContext = IntPtr.Zero;
            }
            HardwareMetricsEnabled.Reset();
            HardwareMetricsStop.Reset();
            try
            {
                _hardwareMetricsThread = new Thread(delegate()
                {
                    RunHardwareMetricsLoop(appId, remotePort, request.SessionId);
                });
                _hardwareMetricsThread.IsBackground = true;
                _hardwareMetricsThread.Priority = ThreadPriority.BelowNormal;
                _hardwareMetricsThread.Name = "WMP-HardwareMetrics";
                _hardwareMetricsThread.Start();
            }
            catch (Exception ex)
            {
                _hardwareMetricsThread = null;
                request.HardwareMetricsSupported = false;
                Log.Error("WMP hardware metrics worker could not start: " + ex.Message);
            }
        }

        private static void SetHardwareMetricsPollingEnabled(bool enabled)
        {
            if (enabled)
            {
                if (_hardwareMetricsThread != null && _hardwareMetricsThread.IsAlive)
                    HardwareMetricsEnabled.Set();
                return;
            }

            HardwareMetricsEnabled.Reset();
            lock (HardwareMetricsRequestGate)
            {
                if (_hardwareMetricsRequestContext != IntPtr.Zero && _engine != null)
                {
                    try { _engine.CancelHttpRequestContext(_hardwareMetricsRequestContext); }
                    catch (Exception ex) { Log.Error("WMP hardware metrics cancellation failed: " + ex.Message); }
                }
            }
        }

        private static void StopHardwareMetricsWorker()
        {
            HardwareMetricsEnabled.Reset();
            HardwareMetricsStop.Set();
            lock (HardwareMetricsRequestGate)
            {
                if (_hardwareMetricsRequestContext != IntPtr.Zero && _engine != null)
                {
                    try { _engine.CancelHttpRequestContext(_hardwareMetricsRequestContext); }
                    catch (Exception ex) { Log.Error("WMP hardware metrics shutdown cancellation failed: " + ex.Message); }
                }
            }

            Thread worker = _hardwareMetricsThread;
            if (worker != null && worker != Thread.CurrentThread && worker.IsAlive)
                worker.Join();
            _hardwareMetricsThread = null;
            lock (HardwareMetricsRequestGate)
            {
                _hardwareMetricsRequestContext = IntPtr.Zero;
                _hardwareMetricsUrl = null;
                _hardwareMetricsPpk = null;
            }
        }

        private static int ReadHardwareMetricsInterval(string json)
        {
            if (String.IsNullOrEmpty(json)) return 1000;
            int key = json.IndexOf("\"interval_ms\"", StringComparison.Ordinal);
            if (key < 0) return 1000;
            int colon = json.IndexOf(':', key);
            if (colon < 0) return 1000;
            int end = colon + 1;
            while (end < json.Length && Char.IsWhiteSpace(json[end])) end++;
            int start = end;
            while (end < json.Length && Char.IsDigit(json[end])) end++;
            int value;
            if (end == start || !Int32.TryParse(json.Substring(start, end - start), out value))
                return 1000;
            return Math.Max(500, Math.Min(10000, value));
        }

        private static void RunHardwareMetricsLoop(string appId, string remotePort, uint sessionId)
        {
            int intervalMs = 1000;
            WaitHandle[] waitHandles = new WaitHandle[] { HardwareMetricsStop, HardwareMetricsEnabled };
            EngineApi engine = _engine;
            if (engine == null) return;

            // Match EMSS: one context (and one libcurl easy handle/connection cache)
            // belongs to this worker for its entire lifetime.
            IntPtr context = engine.CreateHttpRequestContext();
            if (context == IntPtr.Zero)
            {
                Log.Error("WMP hardware metrics HTTP context could not be created");
                return;
            }

            lock (HardwareMetricsRequestGate)
            {
                _hardwareMetricsRequestContext = context;
            }

            try
            {
                while (true)
                {
                    int state = WaitHandle.WaitAny(waitHandles);
                    if (state == 0 || HardwareMetricsStop.WaitOne(0)) break;
                    if (!HardwareMetricsEnabled.WaitOne(0)) continue;

                    string url;
                    string ppk;
                    lock (HardwareMetricsRequestGate)
                    {
                        // Serialize reset against cancellation from hide/stop. A
                        // cancellation that follows this reset must remain effective.
                        if (HardwareMetricsStop.WaitOne(0) ||
                            !HardwareMetricsEnabled.WaitOne(0))
                            continue;
                        engine.ResetHttpRequestContext(context);
                        url = _hardwareMetricsUrl;
                        ppk = _hardwareMetricsPpk;
                    }

                    IntPtr output = IntPtr.Zero;
                    int outputLength = 0;
                    int result = -1;
                    string response = null;
                    try
                    {
                        if (HardwareMetricsEnabled.WaitOne(0) && !HardwareMetricsStop.WaitOne(0))
                        {
                            result = engine.OpenUrlWithContext(
                                url, ppk, context, 2500, out output, out outputLength);
                            if (result == 0 && output != IntPtr.Zero && outputLength > 0 &&
                                outputLength <= 65536)
                            {
                                byte[] bytes = new byte[outputLength];
                                Marshal.Copy(output, bytes, 0, outputLength);
                                response = Encoding.UTF8.GetString(bytes);
                            }
                        }
                    }
                    catch (Exception ex)
                    {
                        Log.Error("WMP hardware metrics request failed: " + ex.Message);
                    }
                    finally
                    {
                        if (output != IntPtr.Zero)
                        {
                            try { engine.Free(output); }
                            catch (Exception ex) { Log.Error("WMP hardware metrics response release failed: " + ex.Message); }
                        }
                    }

                    if (!HardwareMetricsStop.WaitOne(0) &&
                        HardwareMetricsEnabled.WaitOne(0) &&
                        !String.IsNullOrEmpty(response) &&
                        response.IndexOf("\"version\"", StringComparison.Ordinal) >= 0 &&
                        response.IndexOf("\"gpus\"", StringComparison.Ordinal) >= 0)
                    {
                        intervalMs = ReadHardwareMetricsInterval(response);
                        SendStatsEventIfEnabled(appId, remotePort,
                            "HardwareMetricsMsg: " +
                            sessionId.ToString(CultureInfo.InvariantCulture) + "|" + response, null);
                    }

                    if (HardwareMetricsStop.WaitOne(intervalMs)) break;
                    // The enabled event is reset immediately on hide. Returning to the
                    // top waits for a new overlay request instead of issuing background polls.
                }
            }
            finally
            {
                lock (HardwareMetricsRequestGate)
                {
                    if (_hardwareMetricsRequestContext == context)
                        _hardwareMetricsRequestContext = IntPtr.Zero;
                }
                try { engine.FreeHttpRequestContext(context); }
                catch (Exception ex) { Log.Error("WMP hardware metrics context release failed: " + ex.Message); }
            }
        }

        private static bool StopWasRequested()
        {
            lock (Gate) return _stopRequested;
        }

        // Performance sampling, formatting and MessagePort delivery run independently
        // from the session lifecycle worker. No engine statistics are queried while the
        // overlay is disabled; the native ESPlus playback-clock sampler remains untouched.
        private static void RunPerformanceStatsLoop(StartRequest request, string appId,
                                                    string remotePort, ManualResetEvent stop)
        {
            DateTime nextStatsMessage = DateTime.UtcNow;
            uint lastReportedPlayerErrors = 0;
            string lastSessionInfoMessage = null;
            int lastSessionRequestedAudioQuality = Int32.MinValue;
            int lastSessionHostReportedAudioQuality = Int32.MinValue;
            WaitHandle[] waitHandles = new WaitHandle[] { stop, StatsStateChanged };
            while (true)
            {
                bool collectStats;
                lock (Gate) collectStats = _statsEnabled;
                if (!collectStats)
                {
                    int idleWaitResult = WaitHandle.WaitAny(waitHandles, 250);
                    if (idleWaitResult == 0)
                        break;
                    if (idleWaitResult == 1)
                    {
                        nextStatsMessage = DateTime.UtcNow;
                        continue;
                    }
                    nextStatsMessage = DateTime.UtcNow;
                    continue;
                }

                int waitMilliseconds = (int)Math.Max(0,
                    Math.Min(Int32.MaxValue, (nextStatsMessage - DateTime.UtcNow).TotalMilliseconds));
                int waitResult = WaitHandle.WaitAny(waitHandles, waitMilliseconds);
                if (waitResult == 0)
                    break;
                if (waitResult == 1)
                    continue;
                try
                {
                    lock (StatsCollectionGate)
                    {
                    // The loop may have passed its outer enabled check just before
                    // ToggleStats() acquired StatsCollectionGate and disabled collection.
                    // Recheck under the gate before querying any overlay-only engine data.
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (_engine == null || _engine.Running() == 0) break;
                    var stats = new EngineApi.Stats();
                    stats.StructSize = Marshal.SizeOf(typeof(EngineApi.Stats));
                    if (_engine.GetStats(ref stats) != 0)
                    {
                        nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
                        continue;
                    }

                    // NUDGE diagnostics are sampled independently of the visible
                    // statistics rows and never change the native correction policy.
                    if (_engine.GetLegacyModeActive != null && _engine.GetLegacyModeActive() != 0 && _engine.GetNudgeDiagnostic != null)
                    {
                        var nudgeDiagnostic = new EngineApi.NudgeDiagnostic();
                        nudgeDiagnostic.StructSize =
                            Marshal.SizeOf(typeof(EngineApi.NudgeDiagnostic));
                        if (_engine.GetNudgeDiagnostic(ref nudgeDiagnostic) == 0)
                        {
                            string nudgeMessage = "WmpNudgeDiagnostic: v1|" +
                                nudgeDiagnostic.State.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.Severity.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.Candidate.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.ErrorMs.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.CorrectionMs.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.WindowSecs.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.DroppedRecords.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.Epoch.ToString(CultureInfo.InvariantCulture) + "|" +
                                nudgeDiagnostic.CatchupCompleted.ToString(CultureInfo.InvariantCulture);
                            SendStatsEventIfEnabled(appId, remotePort, nudgeMessage, null);
                        }
                    }

                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (stats.Errors > lastReportedPlayerErrors)
                    {
                        lastReportedPlayerErrors = stats.Errors;
                        string playerError = "ESPlus player error 0x" +
                            stats.LastError.ToString("X", CultureInfo.InvariantCulture);
                        RecordDiagnostic("player error callback observed: " + playerError +
                            ", total=" + stats.Errors.ToString(CultureInfo.InvariantCulture));
                        SendStatsEventIfEnabled(appId, remotePort,
                            "wmpPlayerError: " + stats.LastError.ToString(CultureInfo.InvariantCulture),
                            playerError);
                    }

                    var streamInfo = new EngineApi.StreamInfo();
                    streamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                    if (_engine.GetStreamInfo(ref streamInfo) != 0)
                        streamInfo = new EngineApi.StreamInfo();
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    uint opusSoftwareDecodeAverageUs = streamInfo.AudioCodec == 4
                        ? _engine.TakeOpusSoftwareDecodeAverageUs() : 0;
                    var captureTiming = new EngineApi.CaptureTimingInfo();
                    captureTiming.StructSize = Marshal.SizeOf(typeof(EngineApi.CaptureTimingInfo));
                    if (request.HostUsageStatsEnabled &&
                        _engine.GetCaptureTimingInfo(ref captureTiming) != 0)
                        captureTiming = new EngineApi.CaptureTimingInfo();

                    // Only publish a session snapshot after the registered video
                    // stream is known. Audio absence is definitive only when audio
                    // was explicitly disabled; otherwise wait for accepted audio metadata.
                    if (streamInfo.VideoFormat != 0 &&
                        (request.AudioEnabled == 0 || streamInfo.AudioCodec != 0))
                    {
                        // Stream metadata is immutable after registration. Build and
                        // publish its snapshot once; only audio-quality negotiation may
                        // justify a later refresh of the HQ marker.
                        int requestedAudioQuality = _engine.GetRequestedAudioQuality();
                        int hostReportedAudioQuality = _engine.GetHostReportedAudioQuality();
                        if (lastSessionInfoMessage == null ||
                            requestedAudioQuality != lastSessionRequestedAudioQuality ||
                            hostReportedAudioQuality != lastSessionHostReportedAudioQuality)
                        {
                            string sessionInfo = "StatsSessionInfoMsg: v2|" +
                                request.SessionId.ToString(CultureInfo.InvariantCulture) + "|" +
                                (request.HostUsageStatsEnabled && captureTiming.Supported != 0 ? "1|0|" : "0|0|") +
                                (streamInfo.VideoHdrActive != 0 ? "1\n" : "0\n") +
                                FormatSessionInfo(request, streamInfo,
                                    requestedAudioQuality, hostReportedAudioQuality);
                            if (SendStatsEventIfEnabled(appId, remotePort, sessionInfo, null))
                            {
                                lastSessionInfoMessage = sessionInfo;
                                lastSessionRequestedAudioQuality = requestedAudioQuality;
                                lastSessionHostReportedAudioQuality = hostReportedAudioQuality;
                            }
                        }
                    }

                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    string formattedStats = FormatStats(request, streamInfo, opusSoftwareDecodeAverageUs);
                    SendStatsUpdateIfEnabled(appId, remotePort, formattedStats);

                    if (stop.WaitOne(0)) break;
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    if (streamInfo.HostLatencyMaxTenthsMs != 0)
                    {
                        string hostLatency = "HostLatencyMsg: " +
                            (streamInfo.HostLatencyMinTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture) + "," +
                            (streamInfo.HostLatencyMaxTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture) + "," +
                            (streamInfo.HostLatencyAvgTenthsMs / 10.0).ToString("0.0", CultureInfo.InvariantCulture);
                        SendStatsEventIfEnabled(appId, remotePort, hostLatency, null);
                    }
                    lock (Gate) collectStats = _statsEnabled;
                    if (!collectStats) { nextStatsMessage = DateTime.UtcNow; continue; }

                    string graphMessage = "GraphMsg: " +
                        streamInfo.NetworkRttMs.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.NetworkVarianceMs.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.VideoDroppedFramesInterval.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecRecovered.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecFailed.ToString(CultureInfo.InvariantCulture) + "," +
                        streamInfo.AudioFecOutOfOrder.ToString(CultureInfo.InvariantCulture);
                    if (request.HostUsageStatsEnabled)
                    {
                        graphMessage += "," +
                            captureTiming.SampleCount.ToString(CultureInfo.InvariantCulture) + "," +
                            captureTiming.MinLatencyUs.ToString(CultureInfo.InvariantCulture) + "," +
                            captureTiming.MaxLatencyUs.ToString(CultureInfo.InvariantCulture) + "," +
                            captureTiming.AverageLatencyUs.ToString(CultureInfo.InvariantCulture);
                    }
                    SendStatsEventIfEnabled(appId, remotePort, graphMessage, null);

                    // Match EMSS: the first snapshot is reveal-ready only when it contains
                    // at least one measured statistics value, not merely because it was sent.
                    bool hasStatisticsValues =
                        streamInfo.VideoFpsReceived > 0 ||
                        streamInfo.VideoFpsDecoded > 0 ||
                        streamInfo.VideoFpsRendered > 0 ||
                        streamInfo.VideoFpsTotal > 0 ||
                        streamInfo.VideoDroppedFramesInterval > 0 ||
                        streamInfo.NetworkRttMs > 0 ||
                        streamInfo.HostLatencyMaxTenthsMs > 0 ||
                        (request.HostUsageStatsEnabled && captureTiming.SampleCount > 0) ||
                        streamInfo.AudioFecRecovered > 0 ||
                        streamInfo.AudioFecFailed > 0 ||
                        streamInfo.AudioFecOutOfOrder > 0;
                    SendStatsSnapshotCompleteIfEnabled(appId, remotePort, hasStatisticsValues);
                    }
                }
                catch (Exception ex)
                {
                    Log.Error("WMP performance statistics worker failed: " + ex.Message);
                }
                nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
            }
        }

        private static void RunSession(StartRequest request, string appId, string remotePort)
        {
            Log.Info("WMP_LIFECYCLE session_worker_enter thread=" +
                Thread.CurrentThread.ManagedThreadId.ToString(CultureInfo.InvariantCulture));
            _activeSessionAppId = appId;
            _activeSessionRemotePort = remotePort;
            int result = -1;
            bool videoReady = false;
            bool startupWatchdogRearmedAtVideoStart = false;
            bool startupTimedOut = false;
            DateTime startupDeadline = DateTime.MaxValue;
            int lastAudioCodec = -1;
            int lastAudioProcessingRoute = -1;
            string diagnostic = null;
            int terminationCode = 0;
            DateTime nextDiagnosticLog = DateTime.UtcNow.AddSeconds(1);
            DateTime nextStatsMessage = DateTime.UtcNow;
            bool encryptionStatusPublished = false;
            bool statsLayoutPublished = false;
            ManualResetEvent statsStop = new ManualResetEvent(false);
            Thread statsThread = null;

            try
            {
                RecordDiagnostic("host session starting: video=" + request.VideoCodec + " " +
                    request.Width.ToString(CultureInfo.InvariantCulture) + "x" +
                    request.Height.ToString(CultureInfo.InvariantCulture) + "@" +
                    request.Fps.ToString(CultureInfo.InvariantCulture) +
                    "; bitrateKbps=" + request.Bitrate.ToString(CultureInfo.InvariantCulture) +
                    "; audio=" + (request.AudioEnabled != 0 ? "enabled" : "disabled") +
                    "; gameMode=" + (request.GameMode != 0 ? "on" : "off"));
                RecordDiagnostic("native ESPlus startup sync, NUDGE and catch-up are gated by effective DisablePreroll");
                startupDeadline = DateTime.UtcNow.AddSeconds(StartupTimeoutSeconds);
                if (!NotifySupervisorStartupWatchdog(StartupTimeoutSeconds))
                {
                    diagnostic = "WMP could not arm the independent startup watchdog";
                    RecordDiagnostic(diagnostic);
                    Log.Error("WMP_LIFECYCLE startup_aborted_watchdog_unavailable");
                    _engine.Stop();
                    Event(appId, remotePort, "streamTerminated: -1", diagnostic);
                    return;
                }
                Log.Info("WMP_LIFECYCLE native_start_call_begin timeout_seconds=" +
                    StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture));
                var nativeConfig = new EngineApi.SessionConfig();
                nativeConfig.Host = request.Host;
                nativeConfig.Width = request.Width;
                nativeConfig.Height = request.Height;
                nativeConfig.Fps = request.Fps;
                nativeConfig.BitrateKbps = request.Bitrate;
                nativeConfig.RikeyHex = request.Rikey;
                nativeConfig.RikeyId = request.RikeyId;
                nativeConfig.AppVersion = request.AppVersion;
                nativeConfig.GfeVersion = request.GfeVersion;
                nativeConfig.RtspUrl = request.RtspUrl;
                nativeConfig.ServerCodecModeSupport = request.CodecMode;
                nativeConfig.VideoCodec = request.VideoCodec;
                nativeConfig.Hdr = request.Hdr;
                nativeConfig.AudioConfig = request.AudioConfig;
                nativeConfig.FullRange = request.FullRange;
                nativeConfig.AudioEnabled = request.AudioEnabled;
                nativeConfig.DebugMode = request.DebugMode;
                nativeConfig.DolbyPassthroughEnabled = request.OpticalOutputEnabled;
                nativeConfig.PerformanceStatsEnabled = 0;
                nativeConfig.ConnectionWarningsEnabled = request.DisableWarnings == 0 ? 1 : 0;
                nativeConfig.AudioPlaybackMode = request.AudioPlaybackMode;
                nativeConfig.GameMode = request.GameMode;
                nativeConfig.LegacyModeEnabled = request.LegacyModeEnabled;
                nativeConfig.AudioSyncEnabled = request.AudioSyncEnabled;
                nativeConfig.VideoSyncEnabled = request.VideoSyncEnabled;
                result = _engine.StartConfiguredSession(ref nativeConfig);

                RecordDiagnostic("host StartSessionConfig returned " + result.ToString(CultureInfo.InvariantCulture));
                // Deliver startup diagnostics immediately after the blocking native
                // startup call returns; do not wait for the periodic fallback.
                SendNewNativeDiagnosticLogs(appId, remotePort);
                // The Debug Mode WebApp can now retrieve the native startup trace,
                // including ESPlus window/display and prepare diagnostics.
                Event(appId, remotePort, "wmpDiagnosticReady", null);
                if (result != 0)
                {
                    Log.Error("WMP_LIFECYCLE native_start_failed result=" + result.ToString(CultureInfo.InvariantCulture));
                    int nativeCode = _engine.ReadLastError(out diagnostic);
                    if (nativeCode == 0) nativeCode = result;
                    RecordDiagnostic("native startup failure: code=" +
                        nativeCode.ToString(CultureInfo.InvariantCulture) +
                        (String.IsNullOrEmpty(diagnostic) ? String.Empty : ", diagnostic=" + diagnostic));
                    Log.Info("WMP_LIFECYCLE native_start_failure_stop_begin");
                    _engine.Stop();
                    Log.Info("WMP_LIFECYCLE native_start_failure_stop_complete");
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: " +
                        nativeCode.ToString(CultureInfo.InvariantCulture),
                        String.IsNullOrEmpty(diagnostic)
                            ? "WMP engine start failed (code " + nativeCode.ToString(CultureInfo.InvariantCulture) + ")"
                            : diagnostic);
                    return;
                }

                bool gameModeActive = _engine.GetGameModeActive != null &&
                    _engine.GetGameModeActive() != 0;
                bool legacyModeActive = _engine.GetLegacyModeActive != null &&
                    _engine.GetLegacyModeActive() != 0;
                Event(appId, remotePort, "GameModeStatus: " +
                    (gameModeActive ? "1" : "0"), null);

                if (DateTime.UtcNow >= startupDeadline)
                {
                    startupTimedOut = true;
                    diagnostic = "ESPlusPlayer startup timed out after " +
                        StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture) +
                        " seconds before video became ready";
                    RecordDiagnostic(diagnostic);
                    Log.Error("WMP_LIFECYCLE startup_timeout_before_session_loop");
                    Log.Info("WMP_LIFECYCLE startup_timeout_cleanup_begin");
                    _engine.Stop();
                    Log.Info("WMP_LIFECYCLE startup_timeout_cleanup_complete");
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: -1", diagnostic);
                    return;
                }

                if (StopWasRequested())
                {
                    _engine.Stop();
                    NotifySupervisorStartupFinished();
                    Event(appId, remotePort, "streamTerminated: 0", null);
                    return;
                }

                // The hardware worker waits idle until the statistics overlay is requested.
                // Its HTTPS request path has independent cancellation and does not use the
                // serialized native HTTP gate used by session-control operations.
                StartHardwareMetricsWorker(request, appId, remotePort);

                // The layout is published later, once both video readiness and the
                // effective audio codec are known. Keep startup independent of stats collection.
                Event(appId, remotePort, "Connection Established", null);
                bool startupSyncApplicable = legacyModeActive;
                bool startupSyncDegradedReported = false;
                int lastStartupSyncStatus = -1;
                if (startupSyncApplicable)
                    Event(appId, remotePort,
                        "StartupSyncMsg: Synchronizing the stream startup...", null);

                while (_engine.Running() != 0)
                {
                    if (StopWasRequested()) break;

                    int syncStatus = _engine.VideoSyncStatus();
                    if (startupSyncApplicable && syncStatus != lastStartupSyncStatus)
                    {
                        if (syncStatus == 3 && !startupSyncDegradedReported)
                        {
                            Event(appId, remotePort, "StartupSyncDegradedMsg:", null);
                            startupSyncDegradedReported = true;
                        }
                        else if (syncStatus == 1)
                        {
                            Event(appId, remotePort,
                                startupSyncDegradedReported
                                    ? "StartupSyncRecoveredMsg:"
                                    : "StartupSyncDoneMsg:", null);
                            startupSyncDegradedReported = false;
                        }
                        lastStartupSyncStatus = syncStatus;
                    }

                    // Failure is persistent in the native processor. Poll only while
                    // the control MessagePort exists; no native callback performs IPC.
                    SurroundUpmixFailure.PollDetailed(_port != null,
                        delegate { return _engine.GetSurroundUpmixStatus(); },
                        delegate { return _engine.GetSurroundUpmixFailureDetail(); },
                        ResolvePendingSurroundUpmixRequestsAsFailed,
                        delegate(string detail)
                        {
                            Event(appId, remotePort, "surroundUpmixFailed", detail);
                        });
                    if (!startupWatchdogRearmedAtVideoStart && _engine.VideoStartCompleted() != 0)
                    {
                        startupDeadline = DateTime.UtcNow.AddSeconds(StartupTimeoutSeconds);
                        if (!NotifySupervisorStartupWatchdog(StartupTimeoutSeconds))
                        {
                            startupTimedOut = true;
                            terminationCode = -1;
                            diagnostic = "WMP could not rearm the independent startup watchdog at ESPlus start";
                            RecordDiagnostic(diagnostic);
                            Log.Error("WMP_LIFECYCLE startup_failed_watchdog_rearm");
                            break;
                        }
                        startupWatchdogRearmedAtVideoStart = true;
                        Log.Info("WMP_LIFECYCLE startup_watchdog_rearmed_at_esplus_start timeout_seconds=" +
                            StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture));
                    }
                    if (!videoReady && DateTime.UtcNow >= startupDeadline)
                    {
                        startupTimedOut = true;
                        terminationCode = -1;
                        diagnostic = "ESPlusPlayer startup timed out after " +
                            StartupTimeoutSeconds.ToString(CultureInfo.InvariantCulture) +
                            " seconds waiting for video readiness";
                        RecordDiagnostic(diagnostic);
                        Log.Error("WMP_LIFECYCLE startup_timeout_waiting_for_video_ready");
                        break;
                    }

                    int audioCodec = lastAudioCodec;
                    if (lastAudioCodec < 0 ||
                        (request.AudioEnabled != 0 && lastAudioCodec == 0))
                    {
                        if (request.AudioEnabled == 0)
                        {
                            audioCodec = 0;
                        }
                        else
                        {
                            // Wait for the registered stream metadata, then latch it.
                            // The registered codec and input codec cannot change later.
                            var audioStreamInfo = new EngineApi.StreamInfo();
                            audioStreamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                            if (_engine.GetStreamInfo(ref audioStreamInfo) == 0 &&
                                audioStreamInfo.AudioCodec != 0)
                            {
                                audioCodec = (int)audioStreamInfo.AudioCodec;
                                uint inputCodec = audioStreamInfo.AudioInputCodec;
                                string inputCodecName = inputCodec == 1 ? "OPUS" :
                                    inputCodec == 2 ? "AC-3" :
                                    inputCodec == 3 ? "E-AC-3" : null;
                                if (inputCodecName != null)
                                    Event(appId, remotePort, "wmpAudioInputCodec: " + inputCodecName, null);
                            }
                            else
                            {
                                audioCodec = 0;
                            }
                        }
                    }
                    if (audioCodec != lastAudioCodec)
                    {
                        string codec = audioCodec == 3 || audioCodec == 5 ? "E-AC-3" :
                            audioCodec == 2 ? "AC-3" :
                            audioCodec == 1 ? "OPUS" :
                            audioCodec == 4 || audioCodec == 6 || audioCodec == 7 ? "PCM" : "PENDING";
                        Event(appId, remotePort, "wmpAudioCodec: " + codec, null);
                        lastAudioCodec = audioCodec;
                    }

                    int audioProcessingRoute = _engine.GetAudioProcessingRoute();
                    if (audioProcessingRoute != lastAudioProcessingRoute)
                    {
                        if (audioProcessingRoute == 1)
                            Event(appId, remotePort, "wmpAudioProcessing: Hardware", null);
                        else if (audioProcessingRoute == 2)
                            Event(appId, remotePort, "wmpAudioProcessing: Software", null);
                        lastAudioProcessingRoute = audioProcessingRoute;
                    }

                    int nativeVideoReady = _engine.VideoReady();
                    if (!videoReady && nativeVideoReady != 0)
                    {
                        if (!NotifySupervisorStartupReady())
                        {
                            startupTimedOut = true;
                            terminationCode = -1;
                            diagnostic = "WMP could not disarm the independent startup watchdog after video readiness";
                            RecordDiagnostic(diagnostic);
                            Log.Error("WMP_LIFECYCLE startup_failed_watchdog_disarm");
                            break;
                        }
                        videoReady = true;
                        Log.Info("WMP ESPlus video readiness confirmed by startup IDR/clock synchronization");

                        // Publish the profile only after the native decoder has accepted video.
                        // VideoHdrActive is latched from the actual decode-unit HDR state; the
                        // requested HDR toggle alone is not sufficient to select the PQ path.
                        var ambilightStreamInfo = new EngineApi.StreamInfo();
                        ambilightStreamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                        if (_engine.GetStreamInfo(ref ambilightStreamInfo) == 0)
                        {
                            bool ambilightHdr = ambilightStreamInfo.VideoHdrActive != 0;
                            bool ambilightHevc = (ambilightStreamInfo.VideoFormat & 0x0F00u) != 0;
                            int ambilightColorSpace = request.Hdr != 0 && ambilightHevc ? 2 : 1;
                            bool ambilightFullRange = request.FullRange != 0;
                            Event(appId, remotePort, "AmbilightProfile: " +
                                (ambilightHdr ? "1" : "0") + "|" +
                                ambilightColorSpace.ToString(CultureInfo.InvariantCulture) + "|" +
                                (ambilightFullRange ? "1" : "0"), null);
                        }
                        // Reveal video immediately after native video readiness is confirmed.
                        Event(appId, remotePort, "displayVideo", null);


                        statsStop.Reset();
                        statsThread = new Thread(delegate()
                        {
                            RunPerformanceStatsLoop(request, appId, remotePort, statsStop);
                        });
                        statsThread.IsBackground = true;
                        statsThread.Name = "WMP-PerformanceStats";
                        statsThread.Start();
                    }
                    if (videoReady && !statsLayoutPublished &&
                        (request.AudioEnabled == 0 || audioCodec != 0))
                    {
                        var layoutStreamInfo = new EngineApi.StreamInfo();
                        layoutStreamInfo.StructSize = Marshal.SizeOf(typeof(EngineApi.StreamInfo));
                        if (_engine.GetStreamInfo(ref layoutStreamInfo) == 0 &&
                            layoutStreamInfo.VideoFormat != 0 &&
                            (request.AudioEnabled == 0 || layoutStreamInfo.AudioCodec != 0))
                        {
                            bool layoutAudioEnabled = request.AudioEnabled != 0;
                            int outputCodec = (int)layoutStreamInfo.AudioCodec;
                            string outputCodecName = outputCodec == 1 ? "OPUS" :
                                outputCodec == 2 ? "AC-3" :
                                outputCodec == 3 || outputCodec == 5 ? "E-AC-3" :
                                outputCodec == 4 || outputCodec == 6 || outputCodec == 7 ? "PCM" : null;
                            string inputCodecName = layoutStreamInfo.AudioInputCodec == 1 ? "OPUS" :
                                layoutStreamInfo.AudioInputCodec == 2 ? "AC-3" :
                                layoutStreamInfo.AudioInputCodec == 3 ? "E-AC-3" : null;
                            var layoutRows = new List<string>();
                            layoutRows.Add("videoStream");
                            if (layoutAudioEnabled)
                            {
                                layoutRows.Add("audioStream");
                                if (inputCodecName != null && inputCodecName != outputCodecName)
                                    layoutRows.Add("audioInput");
                            }
                            layoutRows.Add("videoFps");
                            if (layoutAudioEnabled)
                            {
                                if (outputCodecName != null)
                                    layoutRows.Add("audioBitrate");
                                if (outputCodec == 5)
                                {
                                    layoutRows.Add("audioInputBitrate");
                                    layoutRows.Add("audioTranscode");
                                }
                                else if (outputCodec == 6 || outputCodec == 7)
                                    layoutRows.Add("dolbyDecode");
                                else if (outputCodec == 4 && layoutStreamInfo.AudioInputCodec == 1)
                                    layoutRows.Add("audioDelay");
                                layoutRows.Add("audioFec");
                            }
                            layoutRows.Add("frameRates");
                            layoutRows.Add("incomingBitrate");
                            layoutRows.Add("framesMissing");
                            layoutRows.Add("networkLatency");
                            layoutRows.Add("decodingTime");
                            layoutRows.Add("frameQueueDelay");
                            layoutRows.Add("rendererSubmitTime");

                            var layoutCaptureTiming = new EngineApi.CaptureTimingInfo();
                            layoutCaptureTiming.StructSize = Marshal.SizeOf(typeof(EngineApi.CaptureTimingInfo));
                            if (request.HostUsageStatsEnabled &&
                                _engine.GetCaptureTimingInfo(ref layoutCaptureTiming) != 0)
                                layoutCaptureTiming = new EngineApi.CaptureTimingInfo();
                            bool captureTimingSupported = request.HostUsageStatsEnabled &&
                                layoutCaptureTiming.Supported != 0;
                            if (captureTimingSupported)
                                layoutRows.Add("captureTiming");

                            string layoutMessage = "StatsLayoutMsg: {\"version\":1,\"sessionId\":" +
                                request.SessionId.ToString(CultureInfo.InvariantCulture) +
                                ",\"complete\":true,\"engine\":\"WMP\",\"nudgeActive\":" +
                                (legacyModeActive ? "true" : "false") +
                                ",\"audioEnabled\":" +
                                (layoutAudioEnabled ? "true" : "false") +
                                ",\"slowOpusActive\":false" +
                                ",\"captureTimingSupported\":" +
                                (captureTimingSupported ? "true" : "false") +
                                ",\"hardwareMetricsSupported\":" +
                                (request.HardwareMetricsSupported ? "true" : "false") +
                                ",\"rows\":[\"" + string.Join("\",\"", layoutRows.ToArray()) + "\"]," +
                                "\"indicators\":[\"slowOpus\",\"engine\",\"emss\",\"wmp\",\"h264\",\"hevc\",\"av1\",\"hdr\",\"opus\",\"dd\",\"ddplus\",\"pcm\",\"harddec\",\"softdec\",\"stereo\",\"51\",\"71\",\"wifi\",\"eth\",\"game\"]," +
                                "\"graphs\":[\"network\"" +
                                (request.HostUsageStatsEnabled ? ",\"hostLatency\"" : "") +
                                (captureTimingSupported ? ",\"captureTiming\"" : "") + "]," +
                                "\"auxiliary\":[\"separatorBeforeFramesMissing\",\"encryptionStatus\"]}";
                            Event(appId, remotePort, layoutMessage, null);
                            statsLayoutPublished = true;
                        }
                    }


                    if (DateTime.UtcNow >= nextStatsMessage)
                    {
                        // Encryption status belongs to the stream transition, not to
                        // the optional performance overlay. Publish it independently
                        // so the native engine shows the same transition indicator as EMSS.
                        if (!encryptionStatusPublished)
                        {
                            int encryptionStatus = _engine.GetEncryptionStatus();
                            if (encryptionStatus >= 0)
                            {
                                Event(appId, remotePort,
                                    "EncryptionStatusMsg: " + encryptionStatus.ToString(CultureInfo.InvariantCulture), null);
                                encryptionStatusPublished = true;
                            }
                        }

                        // Performance statistics are collected by the dedicated worker.
                        nextStatsMessage = DateTime.UtcNow.AddSeconds(1);
                    }

                    if (DateTime.UtcNow >= nextDiagnosticLog)
                    {
                        // Refresh the native ring buffer after each lifecycle snapshot so
                        // callbacks emitted after startup (prepare_async_done/start) are visible.
                        SendNewNativeDiagnosticLogs(appId, remotePort);
                        nextDiagnosticLog = DateTime.UtcNow.AddSeconds(1);
                    }

                    Thread.Sleep(200);
                }

                Log.Info("WMP_LIFECYCLE engine_running_loop_exited");
                if (!videoReady && !StopWasRequested())
                {
                    if (!startupTimedOut)
                    {
                        terminationCode = -1;
                        diagnostic = "WMP stream ended before ESPlusPlayer video became ready";
                        RecordDiagnostic(diagnostic);
                    }
                }
                else
                {
                    terminationCode = _engine.ReadLastError(out diagnostic);
                }
                Log.Info("WMP_LIFECYCLE terminal_error_read code=" +
                    terminationCode.ToString(CultureInfo.InvariantCulture) +
                    " diagnostic=" + (diagnostic ?? "<none>"));
                RecordDiagnostic("host session ended: code=" + terminationCode.ToString(CultureInfo.InvariantCulture) +
                    (String.IsNullOrEmpty(diagnostic) ? String.Empty : ", diagnostic=" + diagnostic));
                statsStop.Set();
                if (statsThread != null && statsThread.IsAlive) statsThread.Join();
                StopHardwareMetricsWorker();
                Log.Info("WMP_LIFECYCLE engine_stop_after_loop_begin");
                _engine.Stop();
                Log.Info("WMP_LIFECYCLE engine_stop_after_loop_complete");
                if (!videoReady) NotifySupervisorStartupFinished();
                Event(appId, remotePort, "streamTerminated: " +
                    terminationCode.ToString(CultureInfo.InvariantCulture), diagnostic);
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE session_worker_exception " + ex);
                statsStop.Set();
                if (statsThread != null) statsThread.Join();
                StopHardwareMetricsWorker();
                try { _engine.Stop(); } catch (Exception stopError) {
                    Log.Error("WMP_LIFECYCLE engine_stop_after_exception_failed " + stopError);
                }
                if (!videoReady) NotifySupervisorStartupFinished();
                RecordDiagnostic("host worker exception: " + ex.GetType().Name + ": " + ex.Message);
                Event(appId, remotePort, "streamTerminated: -1",
                    "WMP host session worker failed: " + ex.Message);
                Log.Error("session worker failed: " + ex);
            }
            finally
            {
                statsStop.Set();
                if (statsThread != null && statsThread.IsAlive) statsThread.Join();
                StopHardwareMetricsWorker();
                Log.Info("WMP_LIFECYCLE session_worker_finally_begin");
                lock (Gate)
                {
                    _workerActive = false;
                    _worker = null;
                    _activeSessionId = 0;
                    _stopRequested = false;
                    _statsEnabled = false;
                    _statsSnapshotPending = false;
                    if (_engine != null) _engine.SetPerformanceStatsEnabled(0);
                    _stageAppId = null;
                    _stageRemotePort = null;
                    StageMessages.Clear();
                    ConnectionStatusMessages.Clear();
                    _connectionStatusDispatchScheduled = false;
                }
                // Deliver the final buffered host/native diagnostics before the
                // orderly process-exit handshake closes this MessagePort.
                SendNewNativeDiagnosticLogs(appId, remotePort);
                Event(appId, remotePort, "wmpDiagnosticReady", null);
                Log.Info("WMP_LIFECYCLE session_worker_bookkeeping_cleared");
                App.RequestExitAfterSession();
                _activeSessionAppId = null;
                _activeSessionRemotePort = null;
                Log.Info("WMP_LIFECYCLE session_worker_finally_complete");
            }
        }
    }
}
