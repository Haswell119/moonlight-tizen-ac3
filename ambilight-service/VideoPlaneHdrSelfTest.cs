using System;

namespace TizenAmbilight
{
    /// <summary>Deterministic regression vectors ported from upstream's decoder self-test.
    /// These validate the software transfer/matrix path, not TV capture or panel calibration.</summary>
    internal static class VideoPlaneHdrSelfTest
    {
        sealed class Patch
        {
            public string Name;
            public double Y, U, V;
            public int R, G, B, Tolerance;
        }

        public static string Run()
        {
            bool oldLinear = VideoPlaneCapture.LinearHdrDecode;
            double oldPeak = VideoPlaneCapture.HdrPeakNits;
            int passed = 0;
            int failed = 0;
            string firstFailure = null;
            try
            {
                VideoPlaneCapture.LinearHdrDecode = true;
                VideoPlaneCapture.HdrPeakNits = 203.0;
                Patch[] patches = {
                    new Patch { Name="white", Y=148.0, U=128, V=128, R=255, G=255, B=255, Tolerance=6 },
                    new Patch { Name="grey 50%", Y=106.0, U=128, V=128, R=128, G=128, B=128, Tolerance=2 },
                    new Patch { Name="grey 25%", Y=71.0, U=128, V=128, R=64, G=64, B=64, Tolerance=2 },
                    new Patch { Name="red", Y=95.73, U=107, V=154, R=255, G=0, B=0, Tolerance=40 },
                    new Patch { Name="green", Y=125.03, U=104, V=117, R=0, G=255, B=0, Tolerance=45 },
                    new Patch { Name="blue", Y=70.76, U=168, V=136, R=0, G=0, B=255, Tolerance=62 },
                    new Patch { Name="yellow", Y=141.09, U=101, V=130.38, R=255, G=255, B=0, Tolerance=28 }
                };

                foreach (Patch p in patches)
                {
                    byte r, g, b;
                    VideoPlaneCapture.YuvToRgb((int)Math.Round(p.Y), (int)Math.Round(p.U),
                        (int)Math.Round(p.V), 1.0, 1.0, 1.0, 1.0, true, true, true, 2,
                        out r, out g, out b);
                    int error = Math.Max(Math.Abs(r - p.R),
                                Math.Max(Math.Abs(g - p.G), Math.Abs(b - p.B)));
                    if (error <= p.Tolerance) passed++;
                    else
                    {
                        failed++;
                        if (firstFailure == null)
                            firstFailure = p.Name + " got " + r + "," + g + "," + b +
                                           " expected " + p.R + "," + p.G + "," + p.B +
                                           " tolerance " + p.Tolerance;
                    }
                }

                // Regression guards for the measured Q60T vectors: saturated primaries must
                // remain distinct after the BT.2020-PQ -> BT.709 linear-light conversion.
                byte rr, rg, rb, gr, gg, gb, br, bg, bb;
                VideoPlaneCapture.YuvToRgb(95, 107, 155, 1, 1, 1, 1, true, true, true, 2, out rr, out rg, out rb);
                VideoPlaneCapture.YuvToRgb(135, 103, 117, 1, 1, 1, 1, true, true, true, 2, out gr, out gg, out gb);
                VideoPlaneCapture.YuvToRgb(62, 172, 136, 1, 1, 1, 1, true, true, true, 2, out br, out bg, out bb);
                if (rr >= 240 && rg <= 40 && rb <= 10) passed++; else { failed++; if (firstFailure == null) firstFailure = "Q60T red saturation regression"; }
                if (gg >= 200 && gg - Math.Max(gr, gb) >= 100) passed++; else { failed++; if (firstFailure == null) firstFailure = "Q60T green saturation regression"; }
                if (bb >= 200 && bb - Math.Max(br, bg) >= 100) passed++; else { failed++; if (firstFailure == null) firstFailure = "Q60T blue saturation regression"; }

                return failed == 0 ? "PASS " + passed + " HDR vectors" :
                    "FAIL " + failed + "/" + (passed + failed) + " HDR vectors: " + firstFailure;
            }
            catch (Exception e)
            {
                return "FAIL HDR self-test: " + e.GetType().Name + ": " + e.Message;
            }
            finally
            {
                VideoPlaneCapture.LinearHdrDecode = oldLinear;
                VideoPlaneCapture.HdrPeakNits = oldPeak;
            }
        }
    }
}
