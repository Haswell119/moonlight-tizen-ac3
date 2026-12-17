using System;

namespace TizenAmbilight
{
    public static partial class VideoPlaneCapture
    {
        // Upstream per-channel ST 2084 decode. Set false to retain the previous luma-scaled path.
        public static bool LinearHdrDecode = true;
        public static string HdrSelfTestStatus = "not run";

        static double[] _pqLin;
        static double _pqLinPeak = -1.0;

        static double PqLinear(double code)
        {
            double want = HdrPeakNits;
            if (_pqLin == null || _pqLinPeak != want)
            {
                var table = new double[4081];
                double peak = want <= 0.0 ? 203.0 : want;
                for (int i = 0; i < table.Length; i++)
                    table[i] = PqNitsExact(i / 16.0) / peak;
                _pqLin = table;
                _pqLinPeak = want;
            }
            if (code <= 0.0) return 0.0;
            if (code >= 255.0) return _pqLin[4080];
            double f = code * 16.0;
            int i0 = (int)f;
            double w = f - i0;
            return _pqLin[i0] + (_pqLin[i0 + 1] - _pqLin[i0]) * w;
        }

        static double PqNitsExact(double code)
        {
            const double m1 = 2610.0 / 16384.0;
            const double m2 = 2523.0 / 4096.0 * 128.0;
            const double c1 = 3424.0 / 4096.0;
            const double c2 = 2413.0 / 4096.0 * 32.0;
            const double c3 = 2392.0 / 4096.0 * 32.0;
            double n = code / 255.0;
            double nm = Math.Pow(n, 1.0 / m2);
            double num = nm - c1;
            if (num < 0.0) num = 0.0;
            double den = c2 - c3 * nm;
            return den > 1e-9 ? 10000.0 * Math.Pow(num / den, 1.0 / m1) : 0.0;
        }

        public static void PqDecodeLinear(double rp, double gp, double bp, bool gamut709,
                                          out int r, out int g, out int b)
        {
            double rl = PqLinear(rp);
            double gl = PqLinear(gp);
            double bl = PqLinear(bp);
            if (gamut709)
            {
                double r7 = 1.6605 * rl - 0.5876 * gl - 0.0728 * bl;
                double g7 = -0.1246 * rl + 1.1329 * gl - 0.0083 * bl;
                double b7 = -0.0182 * rl - 0.1006 * gl + 1.1187 * bl;
                double lum = 0.2126 * r7 + 0.7152 * g7 + 0.0722 * b7;
                double t = Math.Max(DesatNeeded(r7, lum),
                            Math.Max(DesatNeeded(g7, lum), DesatNeeded(b7, lum)));
                if (t > 1.0) t = 1.0;
                rl = r7 + (lum - r7) * t;
                gl = g7 + (lum - g7) * t;
                bl = b7 + (lum - b7) * t;
            }
            if (rl < 0.0) rl = 0.0;
            if (gl < 0.0) gl = 0.0;
            if (bl < 0.0) bl = 0.0;
            double max = Math.Max(rl, Math.Max(gl, bl));
            if (max > 1.0) { rl /= max; gl /= max; bl /= max; }
            r = Clamp255(255.0 * Math.Pow(rl, 1.0 / 2.4));
            g = Clamp255(255.0 * Math.Pow(gl, 1.0 / 2.4));
            b = Clamp255(255.0 * Math.Pow(bl, 1.0 / 2.4));
        }

        static double DesatNeeded(double channel, double luminance)
        {
            if (channel >= 0.0) return 0.0;
            return luminance - channel > 1e-9 ? -channel / (luminance - channel) : 1.0;
        }
    }
}
