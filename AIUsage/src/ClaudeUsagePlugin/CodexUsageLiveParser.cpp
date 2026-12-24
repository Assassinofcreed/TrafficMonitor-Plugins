#include "CodexUsageLiveParser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace
{
size_t SkipWhitespace(const std::string& text, size_t position)
{
    while (position < text.size())
    {
        const unsigned char ch = static_cast<unsigned char>(text[position]);
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            break;
        ++position;
    }
    return position;
}

bool DecodeJsonString(const std::string& text, size_t position, std::string& value, size_t& end_position)
{
    if (position >= text.size() || text[position] != '"')
        return false;

    value.clear();
    bool escaped = false;
    for (size_t index = position + 1; index < text.size(); ++index)
    {
        const char ch = text[index];
        if (escaped)
        {
            switch (ch)
            {
            case '"': value.push_back('"'); break;
            case '\\': value.push_back('\\'); break;
            case '/': value.push_back('/'); break;
            case 'b': value.push_back('\b'); break;
            case 'f': value.push_back('\f'); break;
            case 'n': value.push_back('\n'); break;
            case 'r': value.push_back('\r'); break;
            case 't': value.push_back('\t'); break;
            default:
                // Endpoint property names are ASCII. Reject unknown escape
                // sequences instead of accepting malformed quota JSON.
                return false;
            }
            escaped = false;
            continue;
        }

        if (ch == '\\')
        {
            escaped = true;
            continue;
        }
        if (ch == '"')
        {
            end_position = index + 1;
            return true;
        }
        if (static_cast<unsigned char>(ch) < 0x20)
            return false;
        value.push_back(ch);
    }

    return false;
}

size_t FindMatchingBracket(const std::string& text, size_t open_position, char open_char, char close_char)
{
    bool in_string = false;
    bool escaped = false;
    int depth = 0;
    for (size_t index = open_position; index < text.size(); ++index)
    {
        const char ch = text[index];
        if (in_string)
        {
            if (escaped)
                escaped = false;
            else if (ch == '\\')
                escaped = true;
            else if (ch == '"')
                in_string = false;
            continue;
        }

        if (ch == '"')
        {
            in_string = true;
            continue;
        }
        if (ch == open_char)
            ++depth;
        else if (ch == close_char)
        {
            --depth;
            if (depth == 0)
                return index;
        }
    }
    return std::string::npos;
}

size_t SkipJsonValue(const std::string& text, size_t position)
{
    position = SkipWhitespace(text, position);
    if (position >= text.size())
        return std::string::npos;

    if (text[position] == '"')
    {
        std::string ignored;
        size_t end_position{};
        return DecodeJsonString(text, position, ignored, end_position) ? end_position : std::string::npos;
    }

    if (text[position] == '{')
    {
        const size_t end_position = FindMatchingBracket(text, position, '{', '}');
        return end_position == std::string::npos ? end_position : end_position + 1;
    }
    if (text[position] == '[')
    {
        const size_t end_position = FindMatchingBracket(text, position, '[', ']');
        return end_position == std::string::npos ? end_position : end_position + 1;
    }

    size_t end_position = position;
    while (end_position < text.size() && text[end_position] != ',' && text[end_position] != '}' && text[end_position] != ']')
        ++end_position;
    return end_position;
}

bool FindJsonProperty(const std::string& object_json, const char* key, size_t& value_position)
{
    const size_t object_start = SkipWhitespace(object_json, 0);
    if (object_start >= object_json.size() || object_json[object_start] != '{')
        return false;

    const size_t object_end = FindMatchingBracket(object_json, object_start, '{', '}');
    if (object_end == std::string::npos)
        return false;

    size_t position = object_start + 1;
    while (position < object_end)
    {
        position = SkipWhitespace(object_json, position);
        if (position < object_end && object_json[position] == ',')
        {
            ++position;
            position = SkipWhitespace(object_json, position);
        }
        if (position >= object_end)
            break;

        std::string property_name;
        size_t after_name{};
        if (!DecodeJsonString(object_json, position, property_name, after_name))
            return false;
        position = SkipWhitespace(object_json, after_name);
        if (position >= object_end || object_json[position] != ':')
            return false;
        position = SkipWhitespace(object_json, position + 1);
        if (position >= object_end)
            return false;

        if (property_name == key)
        {
            value_position = position;
            return true;
        }

        position = SkipJsonValue(object_json, position);
        if (position == std::string::npos)
            return false;
    }

    return false;
}

bool HasJsonProperty(const std::string& object_json, const char* key)
{
    size_t value_position{};
    return FindJsonProperty(object_json, key, value_position);
}

bool TryGetJsonObject(const std::string& object_json, std::initializer_list<const char*> keys, std::string& value)
{
    for (const char* key : keys)
    {
        size_t value_position{};
        if (!FindJsonProperty(object_json, key, value_position) || value_position >= object_json.size() || object_json[value_position] != '{')
            continue;

        const size_t end_position = FindMatchingBracket(object_json, value_position, '{', '}');
        if (end_position == std::string::npos)
            return false;
        value = object_json.substr(value_position, end_position - value_position + 1);
        return true;
    }
    return false;
}

bool TryGetJsonArray(const std::string& object_json, std::initializer_list<const char*> keys, std::string& value)
{
    for (const char* key : keys)
    {
        size_t value_position{};
        if (!FindJsonProperty(object_json, key, value_position) || value_position >= object_json.size() || object_json[value_position] != '[')
            continue;

        const size_t end_position = FindMatchingBracket(object_json, value_position, '[', ']');
        if (end_position == std::string::npos)
            return false;
        value = object_json.substr(value_position, end_position - value_position + 1);
        return true;
    }
    return false;
}

bool TryGetJsonString(const std::string& object_json, std::initializer_list<const char*> keys, std::string& value)
{
    for (const char* key : keys)
    {
        size_t value_position{};
        if (!FindJsonProperty(object_json, key, value_position))
            continue;

        size_t end_position{};
        if (DecodeJsonString(object_json, value_position, value, end_position))
            return true;
    }
    return false;
}

bool TryGetJsonDouble(const std::string& object_json, std::initializer_list<const char*> keys, double& value)
{
    for (const char* key : keys)
    {
        size_t value_position{};
        if (!FindJsonProperty(object_json, key, value_position))
            continue;

        char* end_pointer{};
        value = std::strtod(object_json.c_str() + value_position, &end_pointer);
        if (end_pointer != object_json.c_str() + value_position && std::isfinite(value))
            return true;
    }
    return false;
}

bool TryGetJsonInt64(const std::string& object_json, std::initializer_list<const char*> keys, long long& value)
{
    double numeric_value{};
    if (TryGetJsonDouble(object_json, keys, numeric_value) &&
        numeric_value >= static_cast<double>(std::numeric_limits<long long>::min()) &&
        numeric_value <= static_cast<double>(std::numeric_limits<long long>::max()))
    {
        value = static_cast<long long>(numeric_value);
        return true;
    }

    std::string string_value;
    if (!TryGetJsonString(object_json, keys, string_value))
        return false;
    char* end_pointer{};
    const long long parsed = std::strtoll(string_value.c_str(), &end_pointer, 10);
    if (end_pointer == string_value.c_str() || *end_pointer != '\0')
        return false;
    value = parsed;
    return true;
}

bool TryGetJsonBool(const std::string& object_json, std::initializer_list<const char*> keys, bool& value)
{
    for (const char* key : keys)
    {
        size_t value_position{};
        if (!FindJsonProperty(object_json, key, value_position))
            continue;

        if (object_json.compare(value_position, 4, "true") == 0)
        {
            value = true;
            return true;
        }
        if (object_json.compare(value_position, 5, "false") == 0)
        {
            value = false;
            return true;
        }
    }
    return false;
}

bool ExtractArrayObjects(const std::string& array_json, std::vector<std::string>& objects)
{
    const size_t array_start = SkipWhitespace(array_json, 0);
    if (array_start >= array_json.size() || array_json[array_start] != '[')
        return false;
    const size_t array_end = FindMatchingBracket(array_json, array_start, '[', ']');
    if (array_end == std::string::npos)
        return false;

    size_t position = array_start + 1;
    while (position < array_end)
    {
        position = SkipWhitespace(array_json, position);
        if (position < array_end && array_json[position] == ',')
        {
            ++position;
            position = SkipWhitespace(array_json, position);
        }
        if (position >= array_end)
            break;
        if (array_json[position] != '{')
        {
            position = SkipJsonValue(array_json, position);
            if (position == std::string::npos)
                return false;
            continue;
        }

        const size_t object_end = FindMatchingBracket(array_json, position, '{', '}');
        if (object_end == std::string::npos || object_end > array_end)
            return false;
        objects.push_back(array_json.substr(position, object_end - position + 1));
        position = object_end + 1;
    }
    return true;
}

bool ExtractObjectMembers(
    const std::string& object_json,
    std::vector<std::pair<std::string, std::string>>& members)
{
    members.clear();
    const size_t object_start = SkipWhitespace(object_json, 0);
    if (object_start >= object_json.size() || object_json[object_start] != '{')
        return false;

    const size_t object_end = FindMatchingBracket(object_json, object_start, '{', '}');
    if (object_end == std::string::npos)
        return false;

    size_t position = object_start + 1;
    while (position < object_end)
    {
        position = SkipWhitespace(object_json, position);
        if (position < object_end && object_json[position] == ',')
        {
            ++position;
            position = SkipWhitespace(object_json, position);
        }
        if (position >= object_end)
            break;

        std::string member_name;
        size_t after_name{};
        if (!DecodeJsonString(object_json, position, member_name, after_name))
            return false;
        position = SkipWhitespace(object_json, after_name);
        if (position >= object_end || object_json[position] != ':')
            return false;
        const size_t value_start = SkipWhitespace(object_json, position + 1);
        const size_t value_end = SkipJsonValue(object_json, value_start);
        if (value_start >= object_end || value_end == std::string::npos || value_end > object_end)
            return false;

        members.emplace_back(member_name, object_json.substr(value_start, value_end - value_start));
        position = value_end;
    }
    return true;
}

double ClampRemaining(double remaining, double minimum)
{
    if (!std::isfinite(remaining))
        return minimum;
    return std::min(std::max(remaining, minimum), 100.0);
}

bool ParseWindowMetric(
    const std::string& window_json,
    bool is_reserve,
    bool allowed,
    CCodexUsageData::Metric& metric,
    double& used_percent)
{
    if (!TryGetJsonDouble(window_json, { "used_percent", "usedPercent" }, used_percent) || !std::isfinite(used_percent))
        return false;

    used_percent = std::min(std::max(used_percent, 0.0), 100.0);
    metric = CCodexUsageData::Metric{};
    metric.available = true;
    metric.percentage = ClampRemaining(100.0 - used_percent, is_reserve && allowed ? 1.0 : 0.0);

    long long window_seconds{};
    if (TryGetJsonInt64(window_json, { "limit_window_seconds", "window_duration_seconds", "windowDurationSeconds" }, window_seconds) && window_seconds > 0)
    {
        metric.has_window_minutes = true;
        metric.window_minutes = (window_seconds + 30) / 60;
    }
    else
    {
        long long window_minutes{};
        if (TryGetJsonInt64(window_json, { "window_minutes", "window_duration_mins", "windowDurationMins" }, window_minutes) && window_minutes > 0)
        {
            metric.has_window_minutes = true;
            metric.window_minutes = window_minutes;
        }
    }

    long long reset_at{};
    if (TryGetJsonInt64(window_json, { "reset_at", "resets_at", "resetsAt" }, reset_at) && reset_at > 0)
    {
        metric.has_reset_time = true;
        metric.reset_at_unix_seconds = reset_at;
    }
    return true;
}

struct ParsedWindow
{
    bool found{};
    CCodexUsageData::Metric metric;
    double used_percent{};
};

ParsedWindow ParseNamedWindow(const std::string& rate_limit_json, std::initializer_list<const char*> keys, bool is_reserve, bool allowed)
{
    ParsedWindow result;
    std::string window_json;
    if (!TryGetJsonObject(rate_limit_json, keys, window_json))
        return result;
    result.found = ParseWindowMetric(window_json, is_reserve, allowed, result.metric, result.used_percent);
    return result;
}

bool SelectOfficialReset(const ParsedWindow& primary, const ParsedWindow& secondary, long long& reset_at)
{
    bool found = false;
    double highest_used_percent = -1.0;
    long long selected_reset_at = 0;
    const ParsedWindow windows[]{ primary, secondary };
    for (const ParsedWindow& window : windows)
    {
        if (!window.found || !window.metric.has_reset_time)
            continue;

        if (!found || window.used_percent > highest_used_percent ||
            (std::fabs(window.used_percent - highest_used_percent) < 1e-9 && window.metric.reset_at_unix_seconds > selected_reset_at))
        {
            found = true;
            highest_used_percent = window.used_percent;
            selected_reset_at = window.metric.reset_at_unix_seconds;
        }
    }

    if (!found)
        return false;
    reset_at = selected_reset_at;
    return true;
}

bool ParseOfficialWindowMetric(const std::string& window_json, CCodexUsageData::Metric& metric)
{
    double used_percent{};
    if (!TryGetJsonDouble(window_json, { "usedPercent", "used_percent" }, used_percent) ||
        !std::isfinite(used_percent))
    {
        return false;
    }

    used_percent = std::min(std::max(used_percent, 0.0), 100.0);
    metric = CCodexUsageData::Metric{};
    metric.available = true;
    metric.percentage = ClampRemaining(100.0 - used_percent, 0.0);

    long long window_minutes{};
    if (TryGetJsonInt64(window_json, { "windowDurationMins", "window_duration_mins", "window_minutes" }, window_minutes) &&
        window_minutes > 0)
    {
        metric.has_window_minutes = true;
        metric.window_minutes = window_minutes;
    }

    long long reset_at{};
    if (TryGetJsonInt64(window_json, { "resetsAt", "resets_at", "reset_at" }, reset_at) && reset_at > 0)
    {
        metric.has_reset_time = true;
        metric.reset_at_unix_seconds = reset_at;
    }
    return true;
}

struct OfficialParsedWindow
{
    bool found{};
    CCodexUsageData::Metric metric;
};

OfficialParsedWindow ParseOfficialNamedWindow(
    const std::string& bucket_json,
    std::initializer_list<const char*> keys)
{
    OfficialParsedWindow result;
    std::string window_json;
    if (!TryGetJsonObject(bucket_json, keys, window_json))
        return result;
    result.found = ParseOfficialWindowMetric(window_json, result.metric);
    return result;
}

enum class OfficialBucketKind
{
    Unknown,
    Standard,
    LunaReserve,
};

std::string LowerAscii(std::string value)
{
    for (char& ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

OfficialBucketKind ClassifyOfficialBucket(
    const std::string& bucket_json,
    const std::string& map_key)
{
    std::string limit_id;
    std::string limit_name;
    TryGetJsonString(bucket_json, { "limitId", "limit_id" }, limit_id);
    TryGetJsonString(bucket_json, { "limitName", "limit_name" }, limit_name);
    const std::string id = LowerAscii(limit_id.empty() ? map_key : limit_id);
    const std::string name = LowerAscii(limit_name);

    if (id == "codex" || name == "codex")
        return OfficialBucketKind::Standard;
    if (name == "gpt-reserve" || name == "gpt_reserve" ||
        id == "gpt-reserve" || id == "gpt_reserve" ||
        id == "base_model_inference" ||
        id.find("luna") != std::string::npos ||
        name.find("luna") != std::string::npos)
    {
        return OfficialBucketKind::LunaReserve;
    }
    return OfficialBucketKind::Unknown;
}

bool ParseOfficialBucket(
    const std::string& bucket_json,
    const std::string& map_key,
    CCodexUsageData::Snapshot& snapshot)
{
    const OfficialBucketKind kind = ClassifyOfficialBucket(bucket_json, map_key);
    if (kind == OfficialBucketKind::Unknown)
        return false;

    const OfficialParsedWindow primary = ParseOfficialNamedWindow(
        bucket_json,
        { "primary", "primaryWindow", "primary_window" });
    const OfficialParsedWindow secondary = ParseOfficialNamedWindow(
        bucket_json,
        { "secondary", "secondaryWindow", "secondary_window" });
    if (!primary.found && !secondary.found)
        return false;

    if (kind == OfficialBucketKind::LunaReserve)
    {
        if (!snapshot.luna_reserve.available)
            snapshot.luna_reserve = primary.found ? primary.metric : secondary.metric;
        return true;
    }

    bool assigned = false;
    const OfficialParsedWindow windows[]{ primary, secondary };
    for (const OfficialParsedWindow& window : windows)
    {
        if (!window.found || !window.metric.has_window_minutes)
            continue;
        snapshot.has_declared_window = true;
        if (window.metric.window_minutes == 300)
        {
            snapshot.rolling_5h = window.metric;
            assigned = true;
        }
        else if (window.metric.window_minutes == 10080)
        {
            snapshot.rolling_7d = window.metric;
            assigned = true;
        }
    }

    // A few older app-server builds omitted windowDurationMins. Retain a
    // positional compatibility fallback only for that case.
    if (!assigned)
    {
        if (primary.found)
        {
            snapshot.rolling_5h = primary.metric;
            assigned = true;
        }
        if (secondary.found)
            snapshot.rolling_7d = secondary.metric;
    }
    return assigned;
}
}

namespace CodexUsageLiveParser
{
bool ParseAppServerRateLimitsJson(const std::string& json, CCodexUsageData::Snapshot& snapshot)
{
    snapshot = CCodexUsageData::Snapshot{};

    const size_t root_start = SkipWhitespace(json, 0);
    if (root_start >= json.size() || json[root_start] != '{')
        return false;
    const size_t root_end = FindMatchingBracket(json, root_start, '{', '}');
    if (root_end == std::string::npos || SkipWhitespace(json, root_end + 1) != json.size())
        return false;

    std::string result_json;
    if (!TryGetJsonObject(json, { "result" }, result_json))
        return false;

    bool parsed = false;
    std::string buckets_json;
    if (TryGetJsonObject(result_json, { "rateLimitsByLimitId" }, buckets_json))
    {
        std::vector<std::pair<std::string, std::string>> buckets;
        if (!ExtractObjectMembers(buckets_json, buckets))
            return false;
        for (const auto& bucket : buckets)
            parsed = ParseOfficialBucket(bucket.second, bucket.first, snapshot) || parsed;
    }

    if (!parsed)
    {
        std::string rate_limits_json;
        if (!TryGetJsonObject(result_json, { "rateLimits" }, rate_limits_json))
            return false;
        parsed = ParseOfficialBucket(rate_limits_json, std::string(), snapshot);
    }

    if (!parsed)
        return false;
    snapshot.is_live = true;
    return true;
}

bool ParseLiveUsageJson(const std::string& json, CCodexUsageData::Snapshot& snapshot)
{
    snapshot = CCodexUsageData::Snapshot{};

    const size_t root_start = SkipWhitespace(json, 0);
    if (root_start >= json.size() || json[root_start] != '{')
        return false;
    const size_t root_end = FindMatchingBracket(json, root_start, '{', '}');
    if (root_end == std::string::npos || SkipWhitespace(json, root_end + 1) != json.size())
        return false;

    std::string rate_limit_json;
    if (!TryGetJsonObject(json, { "rate_limit", "rateLimit" }, rate_limit_json))
        return false;

    bool main_allowed{};
    TryGetJsonBool(rate_limit_json, { "allowed" }, main_allowed);
    const ParsedWindow primary = ParseNamedWindow(rate_limit_json, { "primary_window", "primaryWindow", "primary" }, false, main_allowed);
    const ParsedWindow secondary = ParseNamedWindow(rate_limit_json, { "secondary_window", "secondaryWindow", "secondary" }, false, main_allowed);
    if (!primary.found && !secondary.found)
        return false;

    if (primary.found)
        snapshot.rolling_5h = primary.metric;
    if (secondary.found)
        snapshot.rolling_7d = secondary.metric;
    snapshot.has_declared_window =
        (primary.found && primary.metric.has_window_minutes) ||
        (secondary.found && secondary.metric.has_window_minutes);

    std::string additional_json;
    const bool has_additional_limits =
        HasJsonProperty(json, "additional_rate_limits") ||
        HasJsonProperty(json, "additionalRateLimits");
    if (has_additional_limits && !TryGetJsonArray(json, { "additional_rate_limits", "additionalRateLimits" }, additional_json))
        return false;

    if (has_additional_limits)
    {
        std::vector<std::string> additional_limits;
        if (!ExtractArrayObjects(additional_json, additional_limits))
            return false;

        for (const std::string& additional_limit : additional_limits)
        {
            std::string limit_name;
            if (!TryGetJsonString(additional_limit, { "limit_name", "limitName" }, limit_name) || limit_name != "gpt-reserve")
                continue;

            std::string reserve_rate_limit_json;
            if (!TryGetJsonObject(additional_limit, { "rate_limit", "rateLimit" }, reserve_rate_limit_json))
                return false;

            bool reserve_allowed{};
            TryGetJsonBool(reserve_rate_limit_json, { "allowed" }, reserve_allowed);
            const ParsedWindow reserve_primary = ParseNamedWindow(
                reserve_rate_limit_json,
                { "primary_window", "primaryWindow", "primary" },
                true,
                reserve_allowed);
            if (!reserve_primary.found)
                return false;

            snapshot.luna_reserve = reserve_primary.metric;
            long long official_reset_at{};
            if (SelectOfficialReset(primary, secondary, official_reset_at))
            {
                snapshot.luna_reserve.has_reset_time = true;
                snapshot.luna_reserve.reset_at_unix_seconds = official_reset_at;
            }
            break;
        }
    }

    return true;
}
}
