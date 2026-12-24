#include <windows.h>

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>

#include "GeminiQuotaEstimate.h"
#include "RoundedUsageBar.h"

namespace
{
int g_failures = 0;

void Check(bool ok, const char* msg)
{
    if (!ok)
    {
        ++g_failures;
        std::cerr << "FAIL: " << msg << '\n';
    }
}

bool Near(double a, double b, double tol = 1e-4)
{
    return std::abs(a - b) <= tol;
}

GeminiQuotaObservation Obs(double five, double week, long long five_reset = 10000, long long week_reset = 20000)
{
    return {true, five, week, five_reset, week_reset};
}

void LearnTwo(GeminiQuotaEstimator& estimator)
{
    estimator.Observe(Obs(99.0, 5.0), 100);
    estimator.Observe(Obs(92.3, 4.33), 101); // d5=6.7, d7=0.67 => exact 10.0 (realistic fractional values)
    estimator.Observe(Obs(85.6, 3.66), 102); // d5=6.7, d7=0.67 => exact 10.0
}

void EstimatorTests()
{
    GeminiQuotaEstimator est;

    // Cold start & minimum 2 samples
    auto e = est.Estimate(Obs(69.0, 2.0), 100);
    Check(!e.available && Near(e.usable_percent, 69.0), "cold start leaves bar unchanged");

    est.Observe(Obs(99.0, 5.0), 100);
    est.Observe(Obs(98.7, 4.95), 101);
    est.Observe(Obs(98.2, 4.88), 102);
    e = est.Estimate(Obs(98.2, 4.88), 102);
    Check(!e.available, "one accumulated sample is not yet enough");

    est.Observe(Obs(97.6, 4.73), 103);
    e = est.Estimate(Obs(97.6, 4.73), 103);
    Check(e.available && e.estimated && e.sample_count == 2, "two float samples produce estimate");

    // Exact replay of real Gemini trace (2026-12-19 19:09-20:17)
    // Transient -1.0000% holds at 19:13:06 and 20:03:20 must be deferred, not committed.
    est.Reset();
    est.Observe(Obs(95.001, 4.734), 100);
    est.Observe(Obs(95.0785, 4.33092), 170);        // +0.0775% micro-rebound within 0.5% deadband
    est.Observe(Obs(94.0785, 4.33092), 309);        // transient -1.0000% 5h hold => deferred
    est.Observe(Obs(93.481308, 4.181628), 533);     // settled sample 1: d5=1.5197, d7=0.5524
    est.Observe(Obs(89.542848, 3.625783), 600);     // settled sample 2: d5=3.9385, d7=0.5558
    e = est.Estimate(Obs(89.542848, 3.625783), 600);
    Check(e.available && e.estimated && e.sample_count == 2, "real Gemini trace converges in 2 settled samples");

    // Direct 20:02 -> 20:03 (exact -1%/-1% hold) -> 20:04 -> 20:17 settled trace:
    // Verifies the fake 0.999999/0.999999 hold is NEVER recorded as a 1:1 sample.
    est.Reset();
    est.Observe(Obs(89.5428478717804, 3.62578332424164), 200);
    est.Observe(Obs(88.5428488254547, 2.62578334659338), 260);   // fake -0.999999 / -1.000000 hold => deferred!
    Check(est.Estimate(Obs(88.5428488254547, 2.62578334659338), 260).sample_count == 0,
        "fake -1%/-1% hold is deferred and not saved as a sample");
    est.Observe(Obs(88.74791264534, 2.99827996641397), 320);     // settled back (d5=0.7949, d7=0.6275, NOT 1:1)
    est.Observe(Obs(87.5819981098175, 2.70680170506239), 400);   // settled sample: exact 4.0000
    e = est.Estimate(Obs(87.5819981098175, 2.70680170506239), 400);
    const auto hold_state = est.ExportState();
    Check(e.available && e.estimated && hold_state.samples.size() == 2 &&
        !Near(hold_state.samples[0].delta_7d, 1.0, 0.01) &&
        Near(hold_state.samples[1].delta_5h / hold_state.samples[1].delta_7d, 4.0, 0.001),
        "integer hold filter blocks fake 1:1 sample and keeps settled 4.0 sample");

    // Clean settled points across 19:16:39 -> 19:16:50 -> 20:04:27 -> 20:17:30 yield exact 4.0000
    est.Reset();
    est.Observe(Obs(94.07848024368286, 4.330921545624733), 100);
    est.Observe(Obs(93.48130822181702, 4.181628301739693), 111);
    est.Observe(Obs(88.74791264534, 2.99827996641397), 320);
    est.Observe(Obs(87.5819981098175, 2.70680170506239), 400);
    e = est.Estimate(Obs(87.5819981098175, 2.70680170506239), 400);
    Check(e.available && e.estimated && e.sample_count == 3 && Near(e.multiplier, 4.0, 0.001),
        "settled Gemini points converge to exact 4.0000");

    // Genuine integer 1.0000% drop confirmed flat on next poll is still accepted
    est.Reset();
    est.Observe(Obs(90.0, 5.0), 100);
    est.Observe(Obs(89.0, 4.0), 160); // deferred once
    Check(est.Estimate(Obs(89.0, 4.0), 160).sample_count == 0, "first exact integer drop is deferred");
    est.Observe(Obs(89.0, 4.0), 220); // confirmed flat => committed
    est.Observe(Obs(88.0, 3.0), 280); // deferred once
    est.Observe(Obs(88.0, 3.0), 340); // confirmed flat => committed
    e = est.Estimate(Obs(88.0, 3.0), 340);
    Check(e.available && e.sample_count == 2 && Near(e.multiplier, 1.0), "confirmed flat integer drops still commit");

    // Larger 5h rebound (> 0.5%) resets baseline without polluting samples
    est.Reset();
    est.Observe(Obs(95.0, 5.0), 100);
    est.Observe(Obs(96.0, 4.8), 101); // +1.0% > 0.5% deadband => new baseline
    est.Observe(Obs(95.2, 4.6), 102); // d5=0.8, d7=0.2 => r=4.0
    est.Observe(Obs(94.4, 4.4), 103); // d5=0.8, d7=0.2 => r=4.0
    e = est.Estimate(Obs(94.4, 4.4), 103);
    Check(e.available && Near(e.multiplier, 4.0), "large 5h rebound resets baseline cleanly");

    // Weekly zero, elapsed resets, invalid values
    e = est.Estimate(Obs(69.0, 0.0), 106);
    Check(e.available && !e.estimated && Near(e.blocked_percent, 69.0) && Near(e.usable_percent, 0.0), "weekly zero blocks all 5h");
    Check(!est.Estimate(Obs(69.0, 2.0), 10000).available, "elapsed 5h reset clears estimate");
    Check(!est.Estimate(Obs(69.0, 0.0), 20000).available, "elapsed weekly reset clears exhaustion");

    auto invalid = Obs(69.0, 2.0);
    invalid.available = false;
    Check(!est.Estimate(invalid, 100).available, "unavailable observation clears estimate");
    invalid.available = true;
    invalid.five_hour = std::numeric_limits<double>::quiet_NaN();
    Check(!est.Estimate(invalid, 100).available, "NaN observation clears estimate");

    // Failure gap, 5h reset, weekly reset, weekly rebound
    est.Reset();
    LearnTwo(est);
    est.Pause();
    est.Observe(Obs(59.0, 1.0), 107);
    Check(est.Estimate(Obs(59.0, 1.0), 107).sample_count == 2, "failure gap does not add sample");

    est.Observe(Obs(100.0, 1.0, 11000), 108);
    Check(est.Estimate(Obs(100.0, 1.0, 11000), 108).sample_count == 2, "5h reset keeps ratio and resets baseline");

    est.Observe(Obs(100.0, 100.0, 11000, 21000), 109);
    Check(!est.Estimate(Obs(100.0, 100.0, 11000, 21000), 109).available, "weekly reset clears calibration");

    // Small weekly settlement jitter (+0.19% observed live) does not wipe calibration
    est.Reset();
    LearnTwo(est);
    est.Observe(Obs(85.6, 3.85), 103);
    Check(est.Estimate(Obs(85.6, 3.85), 103).available && est.Estimate(Obs(85.6, 3.85), 103).sample_count == 2,
        "small weekly jitter keeps calibration intact");
    est.Observe(Obs(85.6, 4.5), 104); // +0.65% > 0.5% clears calibration
    Check(!est.Estimate(Obs(85.6, 4.5), 104).available, "meaningful weekly rebound clears calibration");

    LearnTwo(est);
    est.Pause();
    est.Observe(Obs(89.0, 4.5), 110); // +0.84% > 0.5% clears calibration
    Check(!est.Estimate(Obs(89.0, 4.5), 110).available, "weekly rebound after failure clears calibration");

    // Outlier rejection + weighted ratio-of-sums (confirm integer steps flat)
    est.Reset();
    est.Observe(Obs(100.0, 20.0), 100);
    est.Observe(Obs(90.0, 19.0), 101);  est.Observe(Obs(90.0, 19.0), 102);  // r=10
    est.Observe(Obs(40.0, 18.0), 103);  est.Observe(Obs(40.0, 18.0), 104);  // r=50 (outlier)
    est.Observe(Obs(30.0, 17.0), 105);  est.Observe(Obs(30.0, 17.0), 106);  // r=10
    e = est.Estimate(Obs(30.0, 17.0), 106);
    Check(e.sample_count == 3 && Near(e.multiplier, 10.0) && Near(e.multiplier_low, 10.0) && Near(e.multiplier_high, 10.0),
        "weighted median rejects outlier and keeps tight inlier bounds");

    // Intermediate rounding cancels in ratio-of-sums vs biased median-of-ratios
    est.Reset();
    est.Observe(Obs(100.0, 20.0), 100);
    est.Observe(Obs(91.0, 19.0), 101);  est.Observe(Obs(91.0, 19.0), 102);  // r=9
    est.Observe(Obs(80.0, 18.0), 103);  est.Observe(Obs(80.0, 18.0), 104);  // r=11
    est.Observe(Obs(70.0, 17.0), 105);  est.Observe(Obs(70.0, 17.0), 106);  // r=10
    e = est.Estimate(Obs(70.0, 17.0), 106);
    Check(e.multiplier > 9.9 && e.multiplier < 10.15, "ratio of sums smooths alternating rounding errors");

    // Recency exponential decay adapts to capacity shift
    est.Reset();
    est.Observe(Obs(100.0, 20.0), 100);
    double f = 100.0, w = 20.0;
    for (int i = 0; i < 4; ++i) { f -= 4.0; w -= 0.5; est.Observe(Obs(f, w), 101 + i * 2); est.Observe(Obs(f, w), 102 + i * 2); } // r=8
    for (int i = 0; i < 6; ++i) { f -= 2.0; w -= 0.5; est.Observe(Obs(f, w), 120 + i * 2); est.Observe(Obs(f, w), 121 + i * 2); } // r=4
    e = est.Estimate(Obs(f, w), 140);
    Check(e.multiplier > 4.0 && e.multiplier < 5.0, "recency decay pulls multiplier toward 4.0 faster than equal weight (5.6)");

    // Persistence round-trip and restart gap safety
    const GeminiQuotaPersistedState saved = est.ExportState();
    GeminiQuotaEstimator restored;
    Check(restored.ImportState(saved, 20000, 150), "ImportState restores same active weekly window");
    auto e_restored = restored.Estimate(Obs(f, w), 150);
    Check(e_restored.available && Near(e_restored.multiplier, e.multiplier), "restored estimate matches saved state");
    restored.Observe(Obs(f - 5.0, w - 0.5), 160); // gap across restart must NOT become a sample
    Check(restored.Estimate(Obs(f - 5.0, w - 0.5), 160).sample_count == e.sample_count, "restart gap does not create fake sample");
    Check(!restored.ImportState(saved, 20001, 150), "ImportState rejects mismatched weekly reset");
    Check(!restored.ImportState(saved, 20000, 20000), "ImportState rejects expired weekly reset");

    // Rolling cap of 16 samples
    est.Reset();
    est.Observe(Obs(100.0, 30.0), 100);
    f = 100.0;
    w = 30.0;
    for (int i = 0; i < 20; ++i)
    {
        f -= 1.0;
        w -= 0.25;
        est.Observe(Obs(f, w), 101 + i * 2);
        est.Observe(Obs(f, w), 102 + i * 2);
    }
    Check(est.Estimate(Obs(f, w), 200).sample_count == GeminiQuotaEstimator::kMaxSamples, "sample buffer caps at 16");
}

void IconTests()
{
    RoundedUsageBar bar;
    const COLORREF track = RGB(74, 74, 74);
    const COLORREF accent = RGB(238, 238, 238);
    const COLORREF border = RGB(94, 94, 94);
    const COLORREF red = RGB(255, 90, 90);

    auto read_pixels = [](HICON icon, int w, int h, std::vector<std::uint32_t>& out) {
        ICONINFO info{};
        Check(GetIconInfo(icon, &info) != FALSE, "GetIconInfo succeeds");
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        out.assign(static_cast<std::size_t>(w * h), 0);
        HDC dc = GetDC(nullptr);
        Check(GetDIBits(dc, info.hbmColor, 0, h, out.data(), &bi, DIB_RGB_COLORS) == h, "GetDIBits reads pixels");
        ReleaseDC(nullptr, dc);
        DeleteObject(info.hbmColor);
        DeleteObject(info.hbmMask);
    };

    HICON icon = bar.GetFractional(100, 6, 0.60, 0.20, track, accent, border, red);
    Check(icon != nullptr, "fractional segmented icon creates");
    Check(icon == bar.GetFractional(100, 6, 0.60, 0.20, track, accent, border, red), "fractional icon reuses cache");
    std::vector<std::uint32_t> pixels;
    read_pixels(icon, 100, 6, pixels);
    Check((pixels[2 * 100 + 10] & 0xffffff) == 0xff5a5a, "fractional left blocked segment is red");
    Check((pixels[2 * 100 + 35] & 0xffffff) == 0xeeeeee, "fractional middle usable segment is accent");
    Check((pixels[2 * 100 + 75] & 0xffffff) == 0x4a4a4a, "fractional right consumed segment is track");

    // Tiny blocked ratio (0.8%) on narrow 43px bar still shows visible red pixel(s)
    HICON tiny = bar.GetFractional(43, 6, 0.90, 0.008, track, accent, border, red);
    Check(tiny != nullptr && tiny != icon, "tiny blocked icon creates and invalidates cache");
    read_pixels(tiny, 43, 6, pixels);
    bool has_red = false;
    for (int x = 0; x < 10; ++x)
    {
        const std::uint32_t c = pixels[2 * 43 + x];
        const unsigned r = (c >> 16) & 0xff;
        const unsigned g = (c >> 8) & 0xff;
        const unsigned b = c & 0xff;
        if (r > g + 40 && r > b + 40)
            has_red = true;
    }
    Check(has_red, "0.8% blocked on 43px bar keeps visible red indicator");

    // Legacy integer Get path does not collide with fractional cache
    HICON legacy = bar.Get(43, 6, 39, track, accent, border, 39, red);
    Check(legacy != nullptr && legacy != tiny, "legacy Get does not reuse fractional cache");
}
} // namespace

int main()
{
    EstimatorTests();
    IconTests();
    if (g_failures == 0)
        std::cout << "PASS: Optimized GeminiQuotaEstimator and RoundedUsageBar tests\n";
    return g_failures == 0 ? 0 : 1;
}
