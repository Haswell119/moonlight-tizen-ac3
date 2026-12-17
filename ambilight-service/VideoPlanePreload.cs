using System;
using System.IO;
using System.Runtime.InteropServices;

namespace TizenAmbilight
{
    public static partial class VideoPlaneCapture
    {
        const string TzLib = "libtzcapturec.so";
        const int RTLD_GLOBAL = 0x00100;

        public static string StubDir;
        public static string PreloadStatus = "not attempted";

        static void PreloadImpl()
        {
            if (string.IsNullOrEmpty(StubDir))
            {
                PreloadStatus = "skipped (no resource directory)";
                return;
            }

            string found = FindImplLibs();
            dlerror();
            IntPtr tz = dlopen(TzLib, RTLD_LAZY | RTLD_GLOBAL);
            string tzState = "system";
            if (tz == IntPtr.Zero)
            {
                string systemError = DlErr();
                string stubPath = Path.Combine(StubDir, TzLib);
                if (!File.Exists(stubPath))
                {
                    PreloadStatus = "tzcapturec system unavailable; packaged stub missing: " + found;
                    return;
                }
                tz = dlopen(stubPath, RTLD_NOW | RTLD_GLOBAL);
                tzState = tz != IntPtr.Zero
                    ? "stub (system: " + systemError + ")"
                    : "stub failed: " + DlErr();
                if (tz == IntPtr.Zero)
                {
                    PreloadStatus = "tzcapturec " + tzState + " found=[" + found + "]";
                    return;
                }
            }

            string[] candidates = {
                "/prd/usr/lib/libvideo-capture-impl-sec.so",
                "libvideo-capture-impl-sec.so.0.1.0",
                "libvideo-capture-impl-sec.so",
                "/usr/lib/libvideo-capture-impl-sec.so.0.1.0",
                "/usr/lib/libvideo-capture-impl-sec.so",
                "/prd/usr/lib/libvideo-capture-impl-sec.so.0.1.0"
            };
            string tries = "";
            foreach (string candidate in candidates)
            {
                dlerror();
                IntPtr impl = dlopen(candidate, RTLD_NOW | RTLD_GLOBAL);
                if (impl != IntPtr.Zero)
                {
                    tries += candidate + "=loaded";
                    break;
                }
                tries += candidate + "=" + DlErr() + "; ";
            }
            PreloadStatus = "tzcapturec " + tzState + ", impl-sec " + tries + " found=[" + found + "]";
        }

        static string FindImplLibs()
        {
            string result = "";
            foreach (string directory in new[] {
                "/usr/lib", "/prd/usr/lib", "/lib", "/usr/lib/arm-linux-gnueabi"
            })
            {
                try
                {
                    if (!Directory.Exists(directory)) continue;
                    foreach (string file in Directory.GetFiles(directory))
                    {
                        string name = Path.GetFileName(file);
                        if (name.Contains("video-capture") || name.Contains("tzcapture"))
                            result += file + " ";
                    }
                }
                catch (IOException e) { result += directory + ":" + e.GetType().Name + " "; }
                catch (UnauthorizedAccessException e) { result += directory + ":" + e.GetType().Name + " "; }
            }
            return result.Length == 0 ? "none" : result.Trim();
        }

        static string DlErr()
        {
            IntPtr message = dlerror();
            return message == IntPtr.Zero ? "?" : Marshal.PtrToStringAnsi(message);
        }
    }
}
