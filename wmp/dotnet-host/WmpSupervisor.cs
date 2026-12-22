using System;
using System.Globalization;
using System.Diagnostics;
using System.Threading;
using Tizen.Applications;
using Tizen.Applications.Messages;

namespace MoonlightWmpHost
{
    // Runs as a separate Tizen ServiceApplication process, using the same
    // signed host assembly but a distinct application ID. It supervises the
    // WMP startup deadline and process lifetime independently.
    internal static class WmpSupervisor
    {
        private const string SupervisorAppId = "MoonLightS.WmpSupervisor";
        private const string WmpAppId = "MoonLightS.WmpService";
        private const string WebAppId = "MoonLightS.MoonlightWasm";
        private const string ControlPortName = "MoonlightWmpSupervisorControl";
        private const string ReplyPortName = "MoonlightWmpReply";
        private const string Protocol = "moonlight-wmp-supervisor/1";

        private static readonly object Gate = new object();
        private static ServiceApplication _application;
        private static MessagePort _port;
        private static bool _expectedExit;
        private static bool _terminationObserved;
        private static bool _suppressTerminationNotification;
        private static bool _started;
        private static string _lifecycleMode = "session-scoped";
        private static string _engineVariant = "legacy";
        private static Timer _recoveryTimer;
        private static int _recoveryAttempts;
        private static int _recoveryGeneration;
        private static bool _recoveryInProgress;
        private const int MaxRecoveryAttempts = 5;
        private const int RecoveryStartupTimeoutMs = 15000;
        private static Timer _startupWatchdog;
        private static int _startupTargetPid;
        private static int _startupTimeoutSeconds;
        private static long _startupWatchdogGeneration;
        private static void LogLifecycle(string phase, string detail)
        {
            Log.Info("WMP_SUPERVISOR phase=" + phase +
                " utc=" + DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture) +
                " pid=" + Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture) +
                " detail=" + (detail ?? String.Empty));
        }

        internal static void Start(ServiceApplication application)
        {
            lock (Gate)
            {
                if (_started) throw new InvalidOperationException("WMP supervisor already started");
                _application = application;
                _expectedExit = false;
                _terminationObserved = false;
                _started = true;
            }

            LogLifecycle("on_create_enter", "appId=" + SupervisorAppId);
            try
            {
                _port = new MessagePort(ControlPortName, true);
                _port.MessageReceived += OnControlMessage;
                _port.Listen();
                LogLifecycle("control_port_listening", ControlPortName);

                ApplicationManager.ApplicationTerminated += OnApplicationTerminated;
                LogLifecycle("termination_listener_registered", "targetAppId=" + WmpAppId);
                LogLifecycle("ready", "waiting_for_target_process_termination");
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR startup_failed " + ex);
                Shutdown();
                throw;
            }
        }

        private static void OnControlMessage(object sender, MessageReceivedEventArgs e)
        {
            try
            {
                if (e == null || e.Remote == null || e.Remote.Trusted != true ||
                    (e.Remote.AppId != WmpAppId && e.Remote.AppId != WebAppId))
                {
                    Log.Error("WMP_SUPERVISOR rejected untrusted or unexpected control sender");
                    return;
                }

                Bundle message = e.Message;
                string protocol = message != null && message.Contains("protocol")
                    ? message.GetItem<string>("protocol") : null;
                string command = message != null && message.Contains("command")
                    ? message.GetItem<string>("command") : null;
                if (protocol != Protocol)
                {
                    Log.Error("WMP_SUPERVISOR rejected invalid control protocol");
                    return;
                }

                if (command == "configure_mode" && e.Remote.AppId == WebAppId)
                {
                    string mode = message.Contains("lifecycleMode")
                        ? message.GetItem<string>("lifecycleMode") : null;
                    string variant = message.Contains("engineVariant")
                        ? message.GetItem<string>("engineVariant") : null;
                    if ((mode != "session-scoped" && mode != "application-scoped") ||
                        (variant != "legacy" && variant != "tizen10"))
                    {
                        Log.Error("WMP_SUPERVISOR rejected invalid lifecycle configuration");
                        return;
                    }
                    lock (Gate)
                    {
                        _lifecycleMode = mode;
                        _engineVariant = variant;
                        _expectedExit = false;
                        _recoveryAttempts = 0;
                    }
                    LogLifecycle("lifecycle_mode_configured",
                        "mode=" + mode + " engineVariant=" + variant);
                    SendWebAppEvent("wmpSupervisorConfigured",
                        "mode=" + mode + " engineVariant=" + variant);
                    return;
                }

                if (command == "ensure_backend" && e.Remote.AppId == WebAppId)
                {
                    string present = message.Contains("backendPresent")
                        ? message.GetItem<string>("backendPresent") : "false";
                    bool persistent;
                    lock (Gate) persistent = _lifecycleMode == "application-scoped";
                    if (!persistent)
                    {
                        LogLifecycle("ensure_backend_ignored", "mode=session-scoped");
                        return;
                    }
                    if (present == "true")
                    {
                        LogLifecycle("existing_backend_adopted", "requested_by_webapp");
                        SendWebAppEvent("wmpBackendReady", "existing_backend=true");
                    }
                    else
                    {
                        lock (Gate)
                        {
                            _recoveryAttempts = 0;
                            _recoveryInProgress = false;
                            CancelRecoveryTimerLocked();
                        }
                        LogLifecycle("backend_missing_recovery_requested", "requested_by_webapp");
                        BeginRecovery();
                    }
                    return;
                }

                if (e.Remote.AppId != WmpAppId)
                {
                    Log.Error("WMP_SUPERVISOR rejected command from non-WMP sender=" + e.Remote.AppId);
                    return;
                }

                if (command == "backend_ready")
                {
                    int generation;
                    string variant = message.Contains("engineVariant")
                        ? message.GetItem<string>("engineVariant") : null;
                    if (!message.Contains("generation") ||
                        !Int32.TryParse(message.GetItem<string>("generation"),
                            NumberStyles.Integer, CultureInfo.InvariantCulture, out generation))
                    {
                        Log.Error("WMP_SUPERVISOR rejected invalid backend_ready generation");
                        return;
                    }
                    bool accepted = false;
                    lock (Gate)
                    {
                        if (_lifecycleMode == "application-scoped" &&
                            _recoveryInProgress && generation == _recoveryGeneration &&
                            variant == _engineVariant)
                        {
                            CancelRecoveryTimerLocked();
                            _recoveryInProgress = false;
                            _recoveryAttempts = 0;
                            _terminationObserved = false;
                            accepted = true;
                        }
                    }
                    if (accepted)
                    {
                        LogLifecycle("backend_recovery_ready",
                            "generation=" + generation.ToString(CultureInfo.InvariantCulture) +
                            " engineVariant=" + variant);
                        SendWebAppEvent("wmpBackendReady",
                            "generation=" + generation.ToString(CultureInfo.InvariantCulture));
                    }
                    else
                    {
                        LogLifecycle("stale_backend_ready_ignored",
                            "generation=" + generation.ToString(CultureInfo.InvariantCulture));
                    }
                    return;
                }

                if (command == "expect_exit")
                {
                    string detail = message.Contains("detail")
                        ? message.GetItem<string>("detail") : null;
                    lock (Gate)
                    {
                        _expectedExit = true;
                        CancelStartupWatchdogLocked();
                    }
                    LogLifecycle("expected_exit_received", detail);
                    return;
                }

                if (command == "arm_startup_watchdog")
                {
                    int targetPid;
                    int timeoutSeconds;
                    if (!message.Contains("targetPid") || !message.Contains("timeoutSeconds") ||
                        !Int32.TryParse(message.GetItem<string>("targetPid"), NumberStyles.Integer,
                            CultureInfo.InvariantCulture, out targetPid) ||
                        !Int32.TryParse(message.GetItem<string>("timeoutSeconds"), NumberStyles.Integer,
                            CultureInfo.InvariantCulture, out timeoutSeconds) ||
                        targetPid <= 0 || timeoutSeconds < 1 || timeoutSeconds > 120)
                    {
                        Log.Error("WMP_SUPERVISOR rejected invalid startup watchdog parameters");
                        return;
                    }
                    ArmStartupWatchdog(targetPid, timeoutSeconds);
                    return;
                }

                if (command == "startup_ready")
                {
                    CancelStartupWatchdog();
                    LogLifecycle("startup_ready_received", "video readiness confirmed by WMP");
                    return;
                }

                if (command == "startup_finished")
                {
                    CancelStartupWatchdog();
                    LogLifecycle("startup_finished_received", "WMP completed startup failure or stop cleanup");
                    return;
                }

                Log.Error("WMP_SUPERVISOR rejected unknown control command=" + (command ?? "<null>"));
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR control message failed " + ex);
            }
        }

        private static void ArmStartupWatchdog(int targetPid, int timeoutSeconds)
        {
            long generation;
            lock (Gate)
            {
                CancelStartupWatchdogLocked();
                _expectedExit = false;
                _startupTargetPid = targetPid;
                _startupTimeoutSeconds = timeoutSeconds;
                generation = ++_startupWatchdogGeneration;
                _startupWatchdog = new Timer(
                    OnStartupWatchdogExpired, generation,
                    timeoutSeconds * 1000, Timeout.Infinite);
            }
            LogLifecycle("startup_watchdog_armed",
                "targetPid=" + targetPid.ToString(CultureInfo.InvariantCulture) +
                " timeoutSeconds=" + timeoutSeconds.ToString(CultureInfo.InvariantCulture));
        }

        private static void CancelStartupWatchdog()
        {
            lock (Gate) CancelStartupWatchdogLocked();
        }

        private static void CancelStartupWatchdogLocked()
        {
            if (_startupWatchdog != null)
            {
                _startupWatchdog.Dispose();
                _startupWatchdog = null;
            }
            _startupTargetPid = 0;
            _startupTimeoutSeconds = 0;
            _startupWatchdogGeneration++;
        }

        private static void OnStartupWatchdogExpired(object state)
        {
            int targetPid;
            int timeoutSeconds;
            lock (Gate)
            {
                long generation = (long)state;
                if (!_started || _startupWatchdog == null ||
                    generation != _startupWatchdogGeneration)
                    return;

                _startupWatchdog.Dispose();
                _startupWatchdog = null;
                targetPid = _startupTargetPid;
                timeoutSeconds = _startupTimeoutSeconds;
                _startupTargetPid = 0;
                _startupTimeoutSeconds = 0;
                _suppressTerminationNotification = true;
            }

            string detail = "ESPlusPlayer startup timed out after " +
                timeoutSeconds.ToString(CultureInfo.InvariantCulture) +
                " seconds before WMP reported video readiness";
            LogLifecycle("startup_watchdog_expired",
                "targetPid=" + targetPid.ToString(CultureInfo.InvariantCulture));

            // Notify Moonlight before terminating WMP. This is the existing
            // streamTerminated contract; the WebApp performs its normal UI recovery.
            try
            {
                var notification = new Bundle();
                notification.AddItem("protocol", "moonlight-wmp/1");
                notification.AddItem("type", "event");
                notification.AddItem("event", "streamTerminated: -1");
                notification.AddItem("detail", detail);
                if (_port == null)
                    throw new InvalidOperationException("supervisor reply port is unavailable");
                _port.Send(notification, WebAppId, ReplyPortName, true);
                LogLifecycle("startup_timeout_forwarded", "targetPid=" +
                    targetPid.ToString(CultureInfo.InvariantCulture));
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR startup_timeout_forward_failed " + ex);
            }

            // StartSessionV2 may be blocked in native code. Do not call ml_engine_stop
            // concurrently; terminate the isolated WMP process so the OS releases
            // its ESPlus handles, IPC endpoints, and native resources.
            try
            {
                using (Process target = Process.GetProcessById(targetPid))
                {
                    if (!target.HasExited)
                    {
                        target.Kill();
                        LogLifecycle("startup_timeout_wmp_kill_requested",
                            "targetPid=" + targetPid.ToString(CultureInfo.InvariantCulture));
                    }
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR startup_timeout_wmp_kill_failed pid=" +
                    targetPid.ToString(CultureInfo.InvariantCulture) + " error=" + ex);
            }
        }

        private static void OnApplicationTerminated(object sender, ApplicationTerminatedEventArgs e)
        {
            ApplicationRunningContext context = e == null ? null : e.ApplicationRunningContext;
            if (context == null || context.ApplicationId != WmpAppId) return;

            bool expected;
            bool suppressNotification;
            bool persistent;
            lock (Gate)
            {
                if (_terminationObserved) return;
                _terminationObserved = true;
                expected = _expectedExit;
                suppressNotification = _suppressTerminationNotification;
                persistent = _lifecycleMode == "application-scoped";
                _suppressTerminationNotification = false;
                CancelStartupWatchdogLocked();
            }

            string detail = "source=ApplicationManager.ApplicationTerminated" +
                " appId=" + context.ApplicationId +
                " pid=" + context.ProcessId.ToString(CultureInfo.InvariantCulture) +
                " state=" + context.State.ToString() +
                " expected=" + (expected ? "true" : "false") +
                " lifecycleMode=" + (persistent ? "application-scoped" : "session-scoped");
            LogLifecycle("target_termination_observed", detail);

            if (!expected && !suppressNotification)
                SendWebAppEvent("wmpSupervisorTerminated", detail);

            if (expected)
            {
                LogLifecycle("expected_termination_suppressed", detail);
                QueueSupervisorExit();
                return;
            }

            if (persistent)
            {
                LogLifecycle("persistent_backend_recovery_started", detail);
                BeginRecovery();
                return;
            }

            LogLifecycle("session_scoped_supervisor_exit", detail);
            QueueSupervisorExit();
        }

        private static void QueueSupervisorExit()
        {
            ThreadPool.QueueUserWorkItem(delegate(object state)
            {
                Thread.Sleep(250);
                try
                {
                    ServiceApplication app;
                    lock (Gate) app = _application;
                    if (app != null) app.Exit();
                }
                catch (Exception ex)
                {
                    Log.Error("WMP_SUPERVISOR exit_after_target_termination_failed " + ex);
                }
            });
        }

        private static void SendWebAppEvent(string eventName, string detail)
        {
            try
            {
                var notification = new Bundle();
                notification.AddItem("protocol", "moonlight-wmp/1");
                notification.AddItem("type", "event");
                notification.AddItem("event", eventName);
                notification.AddItem("detail", detail ?? String.Empty);
                if (_port == null)
                    throw new InvalidOperationException("supervisor reply port is unavailable");
                _port.Send(notification, WebAppId, ReplyPortName, true);
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR event_forward_failed event=" + eventName + " " + ex);
            }
        }

        private static void BeginRecovery()
        {
            int delay;
            lock (Gate)
            {
                if (!_started || _lifecycleMode != "application-scoped" || _expectedExit ||
                    _recoveryInProgress)
                    return;
                if (_recoveryAttempts >= MaxRecoveryAttempts)
                {
                    LogLifecycle("backend_recovery_exhausted",
                        "attempts=" + _recoveryAttempts.ToString(CultureInfo.InvariantCulture));
                    return;
                }
                _recoveryInProgress = true;
                _recoveryGeneration++;
                _recoveryAttempts++;
                delay = _recoveryAttempts == 1 ? 0 :
                    Math.Min(16000, 1000 << (_recoveryAttempts - 2));
                CancelRecoveryTimerLocked();
                _recoveryTimer = new Timer(OnRecoveryTimer,
                    _recoveryGeneration, delay, Timeout.Infinite);
            }
            LogLifecycle("backend_recovery_scheduled",
                "attempt=" + _recoveryAttempts.ToString(CultureInfo.InvariantCulture) +
                " delayMs=" + delay.ToString(CultureInfo.InvariantCulture) +
                " generation=" + _recoveryGeneration.ToString(CultureInfo.InvariantCulture));
        }

        private static void OnRecoveryTimer(object state)
        {
            int generation = (int)state;
            string variant;
            lock (Gate)
            {
                if (!_started || !_recoveryInProgress ||
                    generation != _recoveryGeneration ||
                    _lifecycleMode != "application-scoped")
                    return;
                CancelRecoveryTimerLocked();
                variant = _engineVariant;
                _terminationObserved = false;
            }

            try
            {
                var control = new AppControl();
                control.ApplicationId = WmpAppId;
                control.ExtraData.Add("lifecycleMode", "application-scoped");
                control.ExtraData.Add("engineVariant", variant);
                control.ExtraData.Add("generation",
                    generation.ToString(CultureInfo.InvariantCulture));
                LogLifecycle("backend_recovery_launch_requested",
                    "generation=" + generation.ToString(CultureInfo.InvariantCulture) +
                    " engineVariant=" + variant);
                AppControl.SendLaunchRequest(control);

                lock (Gate)
                {
                    if (!_started || generation != _recoveryGeneration) return;
                    _recoveryTimer = new Timer(OnRecoveryTimeout, generation,
                        RecoveryStartupTimeoutMs, Timeout.Infinite);
                }
            }
            catch (Exception ex)
            {
                Log.Error("WMP_SUPERVISOR backend_recovery_launch_failed generation=" +
                    generation.ToString(CultureInfo.InvariantCulture) + " " + ex);
                ScheduleRecoveryRetry(generation);
            }
        }

        private static void OnRecoveryTimeout(object state)
        {
            int generation = (int)state;
            lock (Gate)
            {
                if (!_recoveryInProgress || generation != _recoveryGeneration) return;
                CancelRecoveryTimerLocked();
            }
            LogLifecycle("backend_recovery_timeout",
                "generation=" + generation.ToString(CultureInfo.InvariantCulture));
            ScheduleRecoveryRetry(generation);
        }

        private static void ScheduleRecoveryRetry(int generation)
        {
            int delay;
            lock (Gate)
            {
                if (!_started || !_recoveryInProgress ||
                    generation != _recoveryGeneration ||
                    _lifecycleMode != "application-scoped")
                    return;
                if (_recoveryAttempts >= MaxRecoveryAttempts)
                {
                    _recoveryInProgress = false;
                    LogLifecycle("backend_recovery_exhausted",
                        "attempts=" + _recoveryAttempts.ToString(CultureInfo.InvariantCulture));
                    return;
                }
                _recoveryAttempts++;
                delay = Math.Min(16000, 1000 << (_recoveryAttempts - 2));
                _recoveryTimer = new Timer(OnRecoveryTimer, generation,
                    delay, Timeout.Infinite);
            }
            LogLifecycle("backend_recovery_retry_scheduled",
                "attempt=" + _recoveryAttempts.ToString(CultureInfo.InvariantCulture) +
                " delayMs=" + delay.ToString(CultureInfo.InvariantCulture));
        }

        private static void CancelRecoveryTimerLocked()
        {
            if (_recoveryTimer == null) return;
            _recoveryTimer.Dispose();
            _recoveryTimer = null;
        }

        internal static void ReportUnhandledProcessException(object exceptionObject)
        {
            Log.Error("WMP_SUPERVISOR unhandled_process_exception " +
                (exceptionObject == null ? "unknown" : exceptionObject.ToString()));
        }

        internal static void Shutdown()
        {
            lock (Gate)
            {
                if (!_started) return;
                _started = false;
                CancelStartupWatchdogLocked();
                CancelRecoveryTimerLocked();
                _recoveryInProgress = false;
            }

            LogLifecycle("on_terminate_enter", null);
            try { ApplicationManager.ApplicationTerminated -= OnApplicationTerminated; }
            catch (Exception ex) { Log.Error("WMP_SUPERVISOR listener_remove_failed " + ex); }

            if (_port != null)
            {
                try { _port.MessageReceived -= OnControlMessage; } catch { }
                try { _port.StopListening(); } catch (Exception ex) {
                    Log.Error("WMP_SUPERVISOR port_stop_failed " + ex);
                }
                try { _port.Dispose(); } catch (Exception ex) {
                    Log.Error("WMP_SUPERVISOR port_dispose_failed " + ex);
                }
                _port = null;
            }

            lock (Gate) _application = null;
            LogLifecycle("shutdown_complete", null);
        }
    }
}
