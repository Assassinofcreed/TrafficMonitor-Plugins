#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

// Paired 5h and weekly remaining-percentage observations within active reset windows.
struct GeminiQuotaObservation
{
    bool available{};
    double five_hour{};
    double weekly{};
    long long five_hour_reset{};
    long long weekly_reset{};
};

struct GeminiQuotaSample
{
    double delta_5h{};
    double delta_7d{};
};

struct GeminiQuotaEstimate
{
    bool available{};
    bool estimated{};
    double usable_percent{};
    double blocked_percent{};
    double blocked_low_percent{};
    double blocked_high_percent{};
    double multiplier{};
    double multiplier_low{};
    double multiplier_high{};
    std::size_t sample_count{};
};

struct GeminiQuotaPersistedState
{
    bool valid{};
    long long week_reset{};
    bool has_previous{};
    GeminiQuotaObservation previous{};
    std::vector<GeminiQuotaSample> samples;
};

// High-precision quota estimator tailored for Gemini /usage float32 buckets:
// - Stores raw (delta_5h, delta_7d) pairs in a rolling window of up to 16 samples.
// - Uses a 0.5% deadband on 5h micro-rebounds so settlement jitter does not drop the baseline.
// - Computes a delta_7d- and recency-weighted median center to reject async/step outliers.
// - Estimates the multiplier with an exponentially decayed ratio of sums over inliers,
//   eliminating intermediate rounding drift and canceling short-interval bucket lag.
// - Exposes min/max blocked uncertainty bounds for tooltip display.
// - Persists calibration samples (never bridging a restart gap with an open baseline).
class GeminiQuotaEstimator
{
public:
    static constexpr std::size_t kMaxSamples = 16;
    static constexpr std::size_t kMinSamples = 2;
    static constexpr double kMinFiveHourDelta = 0.5;
    static constexpr double kMinWeeklyDelta = 0.1;
    static constexpr double kFiveHourReboundDeadband = 0.5;
    static constexpr double kWeeklyReboundTolerance = 0.5;
    static constexpr double kDecayFactor = 0.85;

    void Reset() { *this = GeminiQuotaEstimator{}; }

    // Keep the last authoritative observation so a weekly rebound after a
    // failed request also invalidates calibration; never sample across gaps.
    void Pause()
    {
        m_has_baseline = false;
        m_has_pending_hold = false;
    }

    void Observe(const GeminiQuotaObservation& current, long long now)
    {
        if (!Valid(current) || !Active(current, now))
        {
            if (current.weekly_reset > 0 && current.weekly_reset <= now)
                Reset();
            else
                Pause();
            return;
        }

        if (m_week_reset != 0 && current.weekly_reset != m_week_reset)
            Reset();
        if (m_has_previous && current.weekly > m_previous.weekly + kWeeklyReboundTolerance)
            Reset();
        else if (m_has_baseline && current.weekly > m_baseline.weekly + kWeeklyReboundTolerance)
            Reset();
        if (m_has_previous && current.five_hour_reset != m_previous.five_hour_reset)
        {
            m_has_baseline = false;
            m_has_pending_hold = false;
        }
        else if (m_has_previous && current.five_hour > m_previous.five_hour + kFiveHourReboundDeadband)
        {
            m_has_baseline = false;
            m_has_pending_hold = false;
        }
        else if (m_has_baseline && current.five_hour > m_baseline.five_hour + kFiveHourReboundDeadband)
        {
            m_has_baseline = false;
            m_has_pending_hold = false;
        }

        // Antigravity /usage temporarily subtracts an exact 1% (0.01f) reservation hold
        // on 5h and/or weekly while a request is in flight, then settles back to the
        // real float32 value. Defer committing exact integer-percent drops (>= 1%) for
        // one poll so transient holds neither poison samples nor cause false rebounds.
        bool confirmed_pending_hold = false;
        if (m_has_pending_hold)
        {
            if (std::abs(current.five_hour - m_pending_hold.five_hour) < 0.002 &&
                std::abs(current.weekly - m_pending_hold.weekly) < 0.002)
            {
                confirmed_pending_hold = true;
            }
            m_has_pending_hold = false;
        }

        if (!confirmed_pending_hold && m_has_previous && current.five_hour > 0.0 && current.weekly > 0.0)
        {
            const double step_5h = m_previous.five_hour - current.five_hour;
            const double step_7d = m_previous.weekly - current.weekly;
            const double base_5h = m_has_baseline ? (m_baseline.five_hour - current.five_hour) : 0.0;
            const double base_7d = m_has_baseline ? (m_baseline.weekly - current.weekly) : 0.0;
            if (IsLikelyIntegerHold(step_5h) || IsLikelyIntegerHold(step_7d) ||
                IsLikelyIntegerHold(base_5h) || IsLikelyIntegerHold(base_7d))
            {
                m_pending_hold = current;
                m_has_pending_hold = true;
                return;
            }
        }

        m_week_reset = current.weekly_reset;
        m_previous = current;
        m_has_previous = true;

        if (!m_has_baseline)
        {
            m_baseline = current;
            m_has_baseline = true;
            return;
        }

        const double five_delta = m_baseline.five_hour - current.five_hour;
        const double week_delta = m_baseline.weekly - current.weekly;
        if (five_delta + kEpsilon < kMinFiveHourDelta || week_delta + kEpsilon < kMinWeeklyDelta)
            return;

        const double ratio = five_delta / week_delta;
        if (std::isfinite(ratio) && ratio > 0.0)
        {
            AppendSample({five_delta, week_delta});
            m_baseline = current;
        }
    }

    GeminiQuotaEstimate Estimate(const GeminiQuotaObservation& current, long long now) const
    {
        GeminiQuotaEstimate result;
        result.usable_percent = std::isfinite(current.five_hour)
            ? std::clamp(current.five_hour, 0.0, 100.0)
            : 0.0;

        if (!Valid(current) ||
            (current.five_hour_reset > 0 && current.five_hour_reset <= now) ||
            (current.weekly_reset > 0 && current.weekly_reset <= now))
        {
            return result;
        }

        if (current.weekly <= 0.0)
        {
            result.available = true;
            result.usable_percent = 0.0;
            result.blocked_percent = current.five_hour;
            result.blocked_low_percent = current.five_hour;
            result.blocked_high_percent = current.five_hour;
            return result;
        }

        if (!Active(current, now) || m_sample_count < kMinSamples || current.weekly_reset != m_week_reset)
            return result;

        struct WeightedRatio
        {
            std::size_t age_index; // 0 = oldest, m_sample_count - 1 = newest
            double ratio;
            double weight;
            double delta_5h;
            double delta_7d;
        };

        std::array<WeightedRatio, kMaxSamples> items{};
        double total_weight = 0.0;
        for (std::size_t i = 0; i < m_sample_count; ++i)
        {
            const GeminiQuotaSample& s = SampleAt(i);
            const double decay = std::pow(kDecayFactor, static_cast<double>(m_sample_count - 1 - i));
            const double w = decay * s.delta_7d;
            items[i] = {i, s.delta_5h / s.delta_7d, w, s.delta_5h, s.delta_7d};
            total_weight += w;
        }
        if (total_weight <= 0.0)
            return result;

        // Weighted median center for robust outlier rejection.
        auto sorted = items;
        std::sort(
            sorted.begin(),
            sorted.begin() + m_sample_count,
            [](const WeightedRatio& a, const WeightedRatio& b) { return a.ratio < b.ratio; });

        double cumulative = 0.0;
        double median_ratio = sorted[m_sample_count - 1].ratio;
        for (std::size_t i = 0; i < m_sample_count; ++i)
        {
            cumulative += sorted[i].weight;
            if (cumulative >= total_weight * 0.5)
            {
                median_ratio = sorted[i].ratio;
                break;
            }
        }

        std::array<bool, kMaxSamples> is_inlier{};
        std::size_t inlier_count = 0;
        if (m_sample_count >= 3)
        {
            const double low_cut = median_ratio * 0.5;
            const double high_cut = median_ratio * 2.0;
            for (std::size_t i = 0; i < m_sample_count; ++i)
            {
                if (items[i].ratio >= low_cut && items[i].ratio <= high_cut)
                {
                    is_inlier[i] = true;
                    ++inlier_count;
                }
            }
        }
        if (inlier_count < kMinSamples)
        {
            for (std::size_t i = 0; i < m_sample_count; ++i)
                is_inlier[i] = true;
        }

        double sum_w5 = 0.0;
        double sum_w7 = 0.0;
        double min_ratio = 0.0;
        double max_ratio = 0.0;
        bool has_bounds = false;
        for (std::size_t i = 0; i < m_sample_count; ++i)
        {
            if (!is_inlier[i])
                continue;
            const double decay = std::pow(kDecayFactor, static_cast<double>(m_sample_count - 1 - i));
            sum_w5 += decay * items[i].delta_5h;
            sum_w7 += decay * items[i].delta_7d;
            if (!has_bounds)
            {
                min_ratio = items[i].ratio;
                max_ratio = items[i].ratio;
                has_bounds = true;
            }
            else
            {
                min_ratio = (std::min)(min_ratio, items[i].ratio);
                max_ratio = (std::max)(max_ratio, items[i].ratio);
            }
        }
        if (sum_w7 <= 0.0 || !has_bounds)
            return result;

        const double multiplier = sum_w5 / sum_w7;
        if (!std::isfinite(multiplier) || multiplier <= 0.0)
            return result;

        result.available = true;
        result.estimated = true;
        result.sample_count = m_sample_count;
        result.multiplier = multiplier;
        result.multiplier_low = min_ratio;
        result.multiplier_high = max_ratio;
        result.usable_percent = (std::min)(current.five_hour, current.weekly * multiplier);
        result.blocked_percent = (std::max)(0.0, current.five_hour - result.usable_percent);
        result.blocked_low_percent = (std::max)(0.0, current.five_hour - (std::min)(current.five_hour, current.weekly * max_ratio));
        result.blocked_high_percent = (std::max)(0.0, current.five_hour - (std::min)(current.five_hour, current.weekly * min_ratio));
        return result;
    }

    GeminiQuotaPersistedState ExportState() const
    {
        GeminiQuotaPersistedState state;
        if (m_week_reset <= 0)
            return state;
        state.valid = true;
        state.week_reset = m_week_reset;
        state.has_previous = m_has_previous;
        state.previous = m_previous;
        state.samples.reserve(m_sample_count);
        for (std::size_t i = 0; i < m_sample_count; ++i)
            state.samples.push_back(SampleAt(i));
        return state;
    }

    // Restores learned samples for the same active weekly window while keeping
    // the open baseline paused so downtime across restarts never creates a fake sample.
    bool ImportState(const GeminiQuotaPersistedState& state, long long current_week_reset, long long now)
    {
        Reset();
        if (!state.valid || state.week_reset <= 0 || state.week_reset != current_week_reset || state.week_reset <= now)
            return false;

        m_week_reset = state.week_reset;
        if (state.has_previous && Valid(state.previous) && state.previous.weekly_reset == m_week_reset)
        {
            m_previous = state.previous;
            m_has_previous = true;
        }
        for (const GeminiQuotaSample& s : state.samples)
        {
            if (std::isfinite(s.delta_5h) && std::isfinite(s.delta_7d) && s.delta_5h > 0.0 && s.delta_7d > 0.0)
                AppendSample(s);
        }
        m_has_baseline = false;
        return m_sample_count > 0 || m_has_previous;
    }

private:
    void AppendSample(const GeminiQuotaSample& sample)
    {
        if (m_sample_count < kMaxSamples)
        {
            m_samples[(m_head + m_sample_count) % kMaxSamples] = sample;
            ++m_sample_count;
        }
        else
        {
            m_samples[m_head] = sample;
            m_head = (m_head + 1) % kMaxSamples;
        }
    }

    const GeminiQuotaSample& SampleAt(std::size_t logical_index) const
    {
        return m_samples[(m_head + logical_index) % kMaxSamples];
    }

    static bool IsLikelyIntegerHold(double delta)
    {
        return delta >= 0.995 && std::abs(delta - std::round(delta)) < 0.002;
    }

    static bool Valid(const GeminiQuotaObservation& current)
    {
        return current.available &&
            std::isfinite(current.five_hour) &&
            std::isfinite(current.weekly) &&
            current.five_hour >= 0.0 && current.five_hour <= 100.0 &&
            current.weekly >= 0.0 && current.weekly <= 100.0;
    }

    static bool Active(const GeminiQuotaObservation& current, long long now)
    {
        return current.five_hour_reset > now && current.weekly_reset > now &&
            current.five_hour_reset > 0 && current.weekly_reset > 0;
    }

    static constexpr double kEpsilon = 1e-9;
    bool m_has_baseline{};
    bool m_has_previous{};
    bool m_has_pending_hold{};
    GeminiQuotaObservation m_baseline{};
    GeminiQuotaObservation m_previous{};
    GeminiQuotaObservation m_pending_hold{};
    long long m_week_reset{};
    std::array<GeminiQuotaSample, kMaxSamples> m_samples{};
    std::size_t m_head{};
    std::size_t m_sample_count{};
};
