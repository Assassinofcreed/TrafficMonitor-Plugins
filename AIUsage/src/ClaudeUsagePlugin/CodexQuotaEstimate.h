#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

// Percentages have different denominators. Learn their conversion only from
// authoritative, paired observations within unchanged active reset windows.
struct CodexQuotaObservation
{
    bool available{};
    double five_hour{};
    double seven_day{};
    long long five_hour_reset{};
    long long seven_day_reset{};
    long long five_hour_minutes{};
    long long seven_day_minutes{};
};

struct CodexQuotaSample
{
    double delta_5h{};
    double delta_7d{};
};

struct CodexQuotaEstimate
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

struct CodexQuotaPersistedState
{
    bool valid{};
    long long week_reset{};
    long long five_minutes{};
    long long week_minutes{};
    bool has_previous{};
    CodexQuotaObservation previous{};
    std::vector<CodexQuotaSample> samples;
};

// Stores raw (delta_5h, delta_7d) pairs (ring buffer of 5), rejects ratio outliers
// around the delta_7d-weighted median, and estimates the multiplier with a gently
// recency-weighted ratio of sums to cancel intermediate integer-rounding noise.
class CodexQuotaEstimator
{
public:
    static constexpr std::size_t kMaxSamples = 5;
    static constexpr std::size_t kMinSamples = 2;
    static constexpr double kDecayFactor = 0.9;

    void Reset() { *this = CodexQuotaEstimator{}; }
    // Keep the last authoritative observation so a weekly rebound after a
    // failed request also invalidates calibration; never sample across gaps.
    void Pause() { m_has_baseline = false; }

    void Observe(const CodexQuotaObservation& current, long long now)
    {
        if (!Valid(current) || !Active(current, now))
        {
            if (current.seven_day_reset > 0 && current.seven_day_reset <= now)
                Reset();
            else
                Pause();
            return;
        }

        if (m_week_reset != 0 &&
            (current.seven_day_reset != m_week_reset ||
             current.five_hour_minutes != m_five_minutes ||
             current.seven_day_minutes != m_week_minutes))
            Reset();
        if (m_has_previous && current.seven_day > m_previous.seven_day + epsilon)
            Reset();
        if (m_has_previous &&
            (current.five_hour_reset != m_previous.five_hour_reset ||
             current.five_hour > m_previous.five_hour + epsilon))
            m_has_baseline = false;

        m_week_reset = current.seven_day_reset;
        m_five_minutes = current.five_hour_minutes;
        m_week_minutes = current.seven_day_minutes;
        m_previous = current;
        m_has_previous = true;
        if (!m_has_baseline)
        {
            m_baseline = current;
            m_has_baseline = true;
            return;
        }

        // Accumulate across unchanged/rounded polls rather than treating a
        // zero weekly delta as a zero or infinite conversion ratio.
        const double five_delta = m_baseline.five_hour - current.five_hour;
        const double week_delta = m_baseline.seven_day - current.seven_day;
        if (five_delta + epsilon < 5.0 || week_delta + epsilon < 1.0)
            return;
        const double ratio = five_delta / week_delta;
        if (std::isfinite(ratio) && ratio > 0.0)
            AppendSample({five_delta, week_delta});
        m_baseline = current;
    }

    CodexQuotaEstimate Estimate(const CodexQuotaObservation& current, long long now) const
    {
        CodexQuotaEstimate result;
        result.usable_percent = std::isfinite(current.five_hour)
            ? (std::min)(100.0, (std::max)(0.0, current.five_hour)) : 0.0;
        if (!Valid(current) ||
            (current.five_hour_reset > 0 && current.five_hour_reset <= now) ||
            (current.seven_day_reset > 0 && current.seven_day_reset <= now))
            return result;
        if (current.seven_day <= 0.0)
        {
            result.available = true;
            result.usable_percent = 0.0;
            result.blocked_percent = current.five_hour;
            result.blocked_low_percent = current.five_hour;
            result.blocked_high_percent = current.five_hour;
            return result;
        }
        if (!Active(current, now) || m_sample_count < kMinSamples ||
            current.seven_day_reset != m_week_reset ||
            current.five_hour_minutes != m_five_minutes ||
            current.seven_day_minutes != m_week_minutes)
            return result;

        struct WeightedSample
        {
            double ratio;
            double weight;
            double delta_5h;
            double delta_7d;
        };

        std::array<WeightedSample, kMaxSamples> items{};
        double total_weight = 0.0;
        for (std::size_t i = 0; i < m_sample_count; ++i)
        {
            const CodexQuotaSample& s = SampleAt(i);
            const double decay = std::pow(kDecayFactor, static_cast<double>(m_sample_count - 1 - i));
            const double w = decay * s.delta_7d;
            items[i] = {s.delta_5h / s.delta_7d, w, s.delta_5h, s.delta_7d};
            total_weight += w;
        }
        if (total_weight <= 0.0)
            return result;

        auto sorted = items;
        std::sort(sorted.begin(), sorted.begin() + m_sample_count,
            [](const WeightedSample& a, const WeightedSample& b) { return a.ratio < b.ratio; });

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

        result.multiplier = sum_w5 / sum_w7;
        if (!std::isfinite(result.multiplier) || result.multiplier <= 0.0)
            return result;
        result.multiplier_low = min_ratio;
        result.multiplier_high = max_ratio;
        result.available = true;
        result.estimated = true;
        result.sample_count = m_sample_count;
        result.usable_percent = (std::min)(current.five_hour, current.seven_day * result.multiplier);
        result.blocked_percent = (std::max)(0.0, current.five_hour - result.usable_percent);
        result.blocked_low_percent = (std::max)(0.0, current.five_hour - (std::min)(current.five_hour, current.seven_day * max_ratio));
        result.blocked_high_percent = (std::max)(0.0, current.five_hour - (std::min)(current.five_hour, current.seven_day * min_ratio));
        return result;
    }

    CodexQuotaPersistedState ExportState() const
    {
        CodexQuotaPersistedState state;
        if (m_week_reset <= 0)
            return state;
        state.valid = true;
        state.week_reset = m_week_reset;
        state.five_minutes = m_five_minutes;
        state.week_minutes = m_week_minutes;
        state.has_previous = m_has_previous;
        state.previous = m_previous;
        state.samples.reserve(m_sample_count);
        for (std::size_t i = 0; i < m_sample_count; ++i)
            state.samples.push_back(SampleAt(i));
        return state;
    }

    // Restores learned samples for the matching active weekly window and durations
    // while keeping the open baseline paused so downtime never creates a fake sample.
    bool ImportState(const CodexQuotaPersistedState& state,
        long long current_week_reset, long long current_five_minutes, long long current_week_minutes, long long now)
    {
        Reset();
        if (!state.valid || state.week_reset <= 0 || state.week_reset != current_week_reset ||
            state.week_reset <= now || state.five_minutes != current_five_minutes ||
            state.week_minutes != current_week_minutes)
            return false;

        m_week_reset = state.week_reset;
        m_five_minutes = state.five_minutes;
        m_week_minutes = state.week_minutes;
        if (state.has_previous && Valid(state.previous) &&
            state.previous.seven_day_reset == m_week_reset &&
            state.previous.five_hour_minutes == m_five_minutes &&
            state.previous.seven_day_minutes == m_week_minutes)
        {
            m_previous = state.previous;
            m_has_previous = true;
        }
        for (const CodexQuotaSample& s : state.samples)
        {
            if (std::isfinite(s.delta_5h) && std::isfinite(s.delta_7d) && s.delta_5h > 0.0 && s.delta_7d > 0.0)
                AppendSample(s);
        }
        m_has_baseline = false;
        return m_sample_count > 0 || m_has_previous;
    }

private:
    void AppendSample(const CodexQuotaSample& sample)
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

    const CodexQuotaSample& SampleAt(std::size_t logical_index) const
    {
        return m_samples[(m_head + logical_index) % kMaxSamples];
    }

    static bool Valid(const CodexQuotaObservation& current)
    {
        return current.available && std::isfinite(current.five_hour) &&
            std::isfinite(current.seven_day) && current.five_hour >= 0.0 &&
            current.five_hour <= 100.0 && current.seven_day >= 0.0 && current.seven_day <= 100.0;
    }
    static bool Active(const CodexQuotaObservation& current, long long now)
    {
        return current.five_hour_reset > now && current.seven_day_reset > now &&
            current.five_hour_reset > 0 && current.seven_day_reset > 0;
    }

    static constexpr double epsilon = 1e-9;
    bool m_has_baseline{};
    bool m_has_previous{};
    CodexQuotaObservation m_baseline{};
    CodexQuotaObservation m_previous{};
    long long m_week_reset{};
    long long m_five_minutes{};
    long long m_week_minutes{};
    std::array<CodexQuotaSample, kMaxSamples> m_samples{};
    std::size_t m_head{};
    std::size_t m_sample_count{};
};
