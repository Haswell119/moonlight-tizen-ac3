using System;
using System.IO;
using System.Globalization;
using System.Diagnostics;
using System.Threading;
using Tizen.Applications;

namespace MoonlightWmpHost
{
    internal sealed class App : ServiceApplication
    {
        private static EngineApi _engine;
        private static App _instance;
        private static readonly object ExitGate = new object();
        private static bool _exitDeferred;
        private static bool _exitPending;
        private static bool _exitRequested;
        private static bool _persistentLifetime;
        private static bool _isSupervisorProcess;
        private static readonly object EngineLoadGate = new object();
        private static string _loadedEngineVariant;

        private static void Lifecycle(string phase, string detail)
        {
            try
            {
                Log.Info("WMP_LIFECYCLE phase=" + phase +
                    " utc=" + DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture) +
                    " pid=" + Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture) +
                    " state={" + HostProtocol.GetLifecycleSnapshot() + "}" +
                    " detail=" + (detail ?? String.Empty));
            }
            catch (Exception ex)
            {
                Log.Error("WMP_LIFECYCLE logging failed at " + phase + ": " + ex.Message);
            }
        }

        private static void InitializeDiagnosticStorage()
        {
            try
            {
                string dataDirectory = Application.Current.DirectoryInfo.Data;
                if (String.IsNullOrEmpty(dataDirectory))
                    throw new InvalidOperationException("Tizen returned an empty application data directory");

                string diagnosticDirectory = Path.Combine(dataDirectory, "wmp-diagnostics");
                Directory.CreateDirectory(diagnosticDirectory);
                HostProtocol.InitializeDiagnosticStorage(diagnosticDirectory);

                Lifecycle("diagnostic_storage_ready",
                    "directory=" + diagnosticDirectory);
            }
            catch (Exception ex)
            {
                Lifecycle("diagnostic_storage_failed", ex.ToString());
                Log.Error("WMP diagnostic storage initialization failed: " + ex);
            }
        }

        // A stream-scoped WMP process is kept alive until /release_session so
        // Moonlight can finish native HTTP cancellation. On Tizen 5.0/5.5 the
        // same process instead belongs to the whole WebApp lifetime.
        internal static void SetPersistentLifetime(bool persistent)
        {
            lock (ExitGate)
            {
                _persistentLifetime = persistent;
                // Enabling or explicitly ending the application lifetime starts
                // a fresh exit policy; do not carry a previous stream's deferral
                // into the final WebApp shutdown.
                _exitDeferred = false;
                _exitPending = false;
            }
            Lifecycle("persistent_lifetime_configured", persistent ? "enabled" : "disabled");
        }

        internal static void SetExitDeferred(bool deferred)
        {
            lock (ExitGate)
            {
                _exitDeferred = deferred;
                _exitPending = false;
            }
            Lifecycle("exit_deferral_configured", deferred ? "enabled" : "disabled");
        }

        internal static void RequestExitAfterSession()
        {
            bool scheduleExit = false;
            lock (ExitGate)
            {
                if (_exitRequested)
                {
                    Lifecycle("exit_request_ignored_duplicate", null);
                    return;
                }

                if (_persistentLifetime)
                {
                    Lifecycle("exit_request_suppressed", "webapp_lifetime_backend");
                    return;
                }

                if (_exitDeferred)
                {
                    _exitPending = true;
                    Lifecycle("exit_request_deferred", "waiting_for_webapp_release");
                    return;
                }

                _exitRequested = true;
                scheduleExit = true;
            }

            if (scheduleExit) ScheduleExitAfterSession();
        }

        internal static void ReleaseExitAfterSession()
        {
            bool scheduleExit = false;
            lock (ExitGate)
            {
                _exitDeferred = false;
                if (_persistentLifetime)
                {
                    _exitPending = false;
                }
                else if (_exitPending && !_exitRequested)
                {
                    _exitRequested = true;
                    scheduleExit = true;
                }
            }

            Lifecycle("exit_deferral_released", scheduleExit
                ? "pending_exit_scheduled" : (_persistentLifetime
                    ? "backend_retained_for_webapp_lifetime" : "no_pending_exit"));
            if (scheduleExit) ScheduleExitAfterSession();
        }

        private static void ScheduleExitAfterSession()
        {
            Lifecycle("exit_request_scheduled", "delay_ms=1500");
            HostProtocol.NotifySupervisorExpectedExit("WMP orderly exit requested after session termination");
            ThreadPool.QueueUserWorkItem(delegate(object state)
            {
                Thread.Sleep(1500);
                App app = _instance;
                if (app == null)
                {
                    Lifecycle("exit_request_abandoned", "application_instance_missing");
                    return;
                }
                try
                {
                    Lifecycle("exit_call_begin", null);
                    app.Exit();
                    Lifecycle("exit_call_returned", null);
                }
                catch (Exception ex)
                {
                    Log.Error("WMP service exit request failed: " + ex);
                }
            });
        }

        protected override void OnCreate()
        {
            base.OnCreate();
            string applicationId = Application.Current.ApplicationInfo.ApplicationId;
            _isSupervisorProcess = applicationId == "MoonLightS.WmpSupervisor";
            Lifecycle("on_create_enter", "service_application_started appId=" + applicationId);

            if (_isSupervisorProcess)
            {
                WmpSupervisor.Start(this);
                Lifecycle("supervisor_on_create_complete", null);
                return;
            }

            InitializeDiagnosticStorage();

            try
            {
                Lifecycle("control_port_start_begin", null);
                // Publish the trusted port before the ELF loader runs. The
                // WebApp can connect immediately and observe initialization
                // status instead of racing the service's startup work.
                HostProtocol.Start();
                Lifecycle("control_port_start_complete", null);
            }
            catch (Exception ex)
            {
                Lifecycle("control_port_start_failed", ex.ToString());
                Log.Error("WMP control port initialization failed: " + ex);
            }

            // WMP is started as the permanent application backend on Tizen
            // 5.0/5.5, or on demand as an optional stream engine on later Tizen
            // versions. The WebApp has already fixed the application-backend
            // decision; this service waits for its explicit native lifecycle.
            HostProtocol.UpdateEngine(null, "pending", "none", null);
            Lifecycle("on_create_complete", "engine=pending_native_lifecycle");
        }

        // The WebApp's startup platform probe selects one ABI variant. Every
        // native command carries that same cached variant; this guard prevents
        // a running service from silently switching native engine binaries.
        internal static bool InitializeEngine(string engineVariant)
        {
            lock (EngineLoadGate)
            {
                if (_engine != null)
                    return String.Equals(_loadedEngineVariant, engineVariant, StringComparison.Ordinal);

                if (engineVariant != "legacy" && engineVariant != "tizen10")
                {
                    HostProtocol.UpdateEngine(null, "invalid_backend", "none",
                        "Unsupported native engine backend: " + (engineVariant ?? "<null>"));
                    return false;
                }

                string fileName = engineVariant == "tizen10"
                    ? "libmlengine_tizen10.so"
                    : "libmlengine_legacy.so";
                string probeState = "library_missing";
                string family = "none";
                string loadError = null;

                try
                {
                    string assemblyDirectory = Path.GetDirectoryName(
                        typeof(App).Assembly.Location);
                    string[] candidates =
                    {
                        Path.Combine(assemblyDirectory, "res", "lib", fileName),
                        Path.Combine(assemblyDirectory, "..", "lib", fileName),
                        Path.Combine(Application.Current.DirectoryInfo.Resource, "lib", fileName)
                    };

                    string enginePath = Array.Find(candidates, File.Exists);
                    if (enginePath == null)
                        throw new FileNotFoundException(
                            fileName + " not found. Searched: " +
                            String.Join("; ", candidates));

                    Lifecycle("engine_load_begin", "variant=" + engineVariant + " image=" + enginePath);
                    ManualLoader.ManualImage image =
                        ManualLoader.Load(File.ReadAllBytes(enginePath));
                    _engine = new EngineApi(image.Resolve);
                    _engine.EnableStageCallbacks();

                    Lifecycle("esplus_probe_begin", "variant=" + engineVariant);
                    string report;
                    probeState = _engine.ProbeEsplus(out family, out report);
                    Lifecycle("esplus_probe_complete",
                        "variant=" + engineVariant + " state=" + probeState + " family=" + family);
                    if (!String.IsNullOrEmpty(report))
                        Log.Info(report);

                    _loadedEngineVariant = engineVariant;
                }
                catch (Exception ex)
                {
                    _engine = null;
                    _loadedEngineVariant = null;
                    loadError = ex.GetType().Name + ": " + ex.Message;
                    Lifecycle("engine_initialization_failed",
                        "variant=" + engineVariant + " error=" + ex);
                    Log.Error("WMP engine initialization failed: " + ex);
                }

                HostProtocol.UpdateEngine(_engine, probeState, family, loadError);
                Lifecycle("engine_initialization_published",
                    "variant=" + engineVariant + " engine=" +
                    (_engine != null ? "loaded" : "unavailable") +
                    " esplus=" + probeState + " family=" + family);
                return _engine != null;
            }
        }

        protected override void OnAppControlReceived(AppControlReceivedEventArgs e)
        {
            base.OnAppControlReceived(e);
            if (_isSupervisorProcess || e == null || e.ReceivedAppControl == null)
                return;

            try
            {
                ReceivedAppControl control = e.ReceivedAppControl;
                if (control.CallerApplicationId != "MoonLightS.WmpSupervisor")
                    return;

                string lifecycleMode = control.ExtraData.Get<string>("lifecycleMode");
                string engineVariant = control.ExtraData.Get<string>("engineVariant");
                string generationText = control.ExtraData.Get<string>("generation");
                int generation;
                if (lifecycleMode != "application-scoped" ||
                    (engineVariant != "legacy" && engineVariant != "tizen10") ||
                    !Int32.TryParse(generationText, NumberStyles.Integer,
                        CultureInfo.InvariantCulture, out generation) || generation <= 0)
                    throw new InvalidOperationException("Invalid supervisor recovery AppControl");

                Lifecycle("recovery_appcontrol_received",
                    "generation=" + generation.ToString(CultureInfo.InvariantCulture) +
                    " engineVariant=" + engineVariant);
                SetPersistentLifetime(true);
                if (!InitializeEngine(engineVariant))
                    throw new InvalidOperationException("Native engine initialization failed during backend recovery");

                HostProtocol.NotifySupervisorBackendReady(engineVariant, generation);
            }
            catch (Exception ex)
            {
                Lifecycle("recovery_appcontrol_failed", ex.ToString());
                Log.Error("WMP recovery AppControl failed: " + ex);
            }
        }

        protected override void OnTerminate()
        {
            Lifecycle("on_terminate_enter", "service_application_termination_callback");
            try
            {
                if (_isSupervisorProcess)
                {
                    WmpSupervisor.Shutdown();
                    Lifecycle("supervisor_shutdown_complete", null);
                }
                else
                {
                    // HostProtocol owns worker, engine, and MessagePort teardown.
                    // Do not stop the engine a second time here.
                    HostProtocol.Shutdown();
                    Lifecycle("host_shutdown_complete", null);
                }
            }
            catch (Exception ex)
            {
                Lifecycle("host_shutdown_failed", ex.ToString());
                Log.Error("WMP host cleanup failed: " + ex);
            }
            Lifecycle("base_on_terminate_begin", null);
            base.OnTerminate();
            Lifecycle("on_terminate_returned", null);
        }

        private static void Main(string[] args)
        {
            Lifecycle("main_enter", "process_start");
            AppDomain.CurrentDomain.ProcessExit += delegate(object sender, EventArgs eventArgs)
            {
                Lifecycle("process_exit_event", "CLR ProcessExit callback");
            };
            AppDomain.CurrentDomain.UnhandledException += delegate(
                object sender, UnhandledExceptionEventArgs eventArgs)
            {
                Lifecycle("unhandled_exception", "isTerminating=" + eventArgs.IsTerminating +
                    " exception=" + (eventArgs.ExceptionObject == null ? "null" :
                    eventArgs.ExceptionObject.GetType().FullName + ": " + eventArgs.ExceptionObject));
                try
                {
                    if (_isSupervisorProcess)
                        WmpSupervisor.ReportUnhandledProcessException(eventArgs.ExceptionObject);
                    else
                        HostProtocol.ReportUnhandledProcessException(eventArgs.ExceptionObject);
                }
                catch (Exception reportError)
                {
                    Log.Error("WMP fatal exception reporting failed: " + reportError);
                }
            };

            _instance = new App();
            Lifecycle("run_enter", "ServiceApplication.Run");
            try
            {
                _instance.Run(args);
                Lifecycle("run_returned", "ServiceApplication.Run returned normally");
            }
            catch (Exception ex)
            {
                Lifecycle("run_threw", ex.ToString());
                throw;
            }
        }
    }
}