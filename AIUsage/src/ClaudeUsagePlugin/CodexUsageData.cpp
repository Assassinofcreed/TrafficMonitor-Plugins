#include "pch.h"
#include "CodexAppServerClient.h"
#include "CodexUsageData.h"
#include "CodexUsageLiveParser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <climits>
#include <bcrypt.h>
#include <iomanip>
#include <locale>
#include <share.h>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace
{
CodexQuotaObservation QuotaObservation(const CCodexUsageData::Snapshot& snapshot)
{
    const auto& five = snapshot.rolling_5h;
    const auto& week = snapshot.rolling_7d;
    return { five.available && week.available, five.percentage, week.percentage,
        five.has_reset_time ? five.reset_at_unix_seconds : 0,
        week.has_reset_time ? week.reset_at_unix_seconds : 0,
        five.has_window_minutes ? five.window_minutes : 0,
        week.has_window_minutes ? week.window_minutes : 0 };
}

// The App Server pushes rate-limit notifications, but notifications are only
// a wake-up hint. Keep a modest reconciliation poll so a dropped notification
// cannot leave the tray stale for a full minute.
constexpr unsigned long long REFRESH_INTERVAL_MS = 15ULL * 1000ULL;
constexpr unsigned long long ACTIVE_REFRESH_INTERVAL_MS = 5ULL * 1000ULL;
constexpr unsigned long long RETRY_INTERVAL_MS = 5ULL * 1000ULL;
constexpr unsigned long long LARGE_FILE_TAIL_CHUNK_BYTES = 8ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_LIVE_RESPONSE_BYTES = 1024ULL * 1024ULL;
constexpr long long RECENT_EVENT_WINDOW_SECONDS = 15LL * 60LL;
constexpr long long FIVE_HOUR_WINDOW_MINUTES = 5LL * 60LL;
constexpr long long SEVEN_DAY_WINDOW_MINUTES = 7LL * 24LL * 60LL;
constexpr wchar_t CODEX_SESSION_DIR_NAME[] = L"sessions";

enum class RateLimitBucket
{
    Standard,
    LunaReserve,
    GptReserve,
};

struct SessionFileCandidate
{
    std::wstring path;
    FILETIME last_write_time{};
    unsigned long long file_size{};
};

struct SessionSnapshotCandidate
{
    CCodexUsageData::Snapshot snapshot;
    std::string event_timestamp;
    bool has_event_unix_seconds{};
    long long event_unix_seconds{};
    FILETIME file_last_write_time{};
    std::wstring file_path;
};

struct MetricSelection
{
    bool found{};
    CCodexUsageData::Metric metric;
    std::string event_timestamp;
};

std::wstring TrimString(const std::wstring& value)
{
    size_t start{};
    while (start < value.size() && iswspace(value[start]))
        ++start;

    size_t end = value.size();
    while (end > start && iswspace(value[end - 1]))
        --end;

    return value.substr(start, end - start);
}

std::wstring GetEnvVar(const wchar_t* name)
{
    const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
    if (length <= 1)
        return std::wstring();

    std::wstring value(length - 1, L'\0');
    GetEnvironmentVariableW(name, &value[0], length);
    return value;
}

std::wstring JoinPath(const std::wstring& left, const std::wstring& right)
{
    if (left.empty())
        return right;
    if (left.back() == L'\\' || left.back() == L'/')
        return left + right;
    return left + L'\\' + right;
}

bool EndsWithIgnoreCase(const std::wstring& value, const wchar_t* suffix)
{
    const size_t suffix_length = wcslen(suffix);
    if (value.size() < suffix_length)
        return false;

    const size_t start = value.size() - suffix_length;
    for (size_t index = 0; index < suffix_length; ++index)
    {
        if (towlower(value[start + index]) != towlower(suffix[index]))
            return false;
    }
    return true;
}

std::wstring NormalizePossibleWslPath(const std::wstring& path)
{
    if (path.size() >= 7 && path[0] == L'/' && path[1] == L'm' && path[2] == L'n' && path[3] == L't' && path[4] == L'/' && iswalpha(path[5]) && path[6] == L'/')
    {
        std::wstring converted;
        converted.push_back(static_cast<wchar_t>(towupper(path[5])));
        converted += L":";
        converted += path.substr(6);
        std::replace(converted.begin(), converted.end(), L'/', L'\\');
        return converted;
    }

    return path;
}

std::wstring ExpandEnvironmentVariables(const std::wstring& text)
{
    if (text.find(L'%') == std::wstring::npos)
        return text;

    const DWORD required_size = ExpandEnvironmentStringsW(text.c_str(), nullptr, 0);
    if (required_size <= 1)
        return text;

    std::wstring expanded(required_size, L'\0');
    if (ExpandEnvironmentStringsW(text.c_str(), &expanded[0], required_size) == 0)
        return text;

    if (!expanded.empty() && expanded.back() == L'\0')
        expanded.pop_back();
    return expanded;
}

std::wstring GetCodexConfigDir()
{
    const std::wstring override_dir = NormalizePossibleWslPath(ExpandEnvironmentVariables(TrimString(GetEnvVar(L"CODEX_HOME"))));
    if (!override_dir.empty())
        return override_dir;

    const std::wstring home = TrimString(GetEnvVar(L"USERPROFILE"));
    if (home.empty())
        return std::wstring();

    return JoinPath(home, L".codex");
}

bool DirectoryExists(const std::wstring& path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool ReadUtf8Line(FILE* file, std::string& line)
{
    line.clear();
    if (file == nullptr)
        return false;

    char buffer[8192];
    bool read_any = false;
    while (fgets(buffer, sizeof(buffer), file) != nullptr)
    {
        read_any = true;
        line += buffer;
        if (strchr(buffer, '\n') != nullptr)
            return true;
        if (strlen(buffer) < sizeof(buffer) - 1)
            return true;
    }

    return read_any;
}

bool FindJsonKey(const std::string& json, const char* key, size_t& value_pos)
{
    std::string token = "\"";
    token += key;
    token += "\"";

    const size_t key_pos = json.find(token);
    if (key_pos == std::string::npos)
        return false;

    const size_t colon_pos = json.find(':', key_pos + token.size());
    if (colon_pos == std::string::npos)
        return false;

    value_pos = colon_pos + 1;
    return true;
}

size_t FindMatchingBracket(const std::string& text, size_t open_pos, char open_char, char close_char)
{
    bool in_string = false;
    bool escape = false;
    int depth = 0;

    for (size_t index = open_pos; index < text.size(); ++index)
    {
        const char ch = text[index];
        if (in_string)
        {
            if (escape)
                escape = false;
            else if (ch == '\\')
                escape = true;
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

bool TryGetJsonDouble(const std::string& json, const char* key, double& value)
{
    size_t value_pos{};
    if (!FindJsonKey(json, key, value_pos))
        return false;

    while (value_pos < json.size() && isspace(static_cast<unsigned char>(json[value_pos])))
        ++value_pos;

    if (value_pos >= json.size())
        return false;

    char* end_ptr{};
    value = strtod(json.c_str() + value_pos, &end_ptr);
    return end_ptr != json.c_str() + value_pos;
}

bool TryGetJsonInt64(const std::string& json, const char* key, long long& value)
{
    size_t value_pos{};
    if (!FindJsonKey(json, key, value_pos))
        return false;

    while (value_pos < json.size() && isspace(static_cast<unsigned char>(json[value_pos])))
        ++value_pos;

    if (value_pos >= json.size())
        return false;

    char* end_ptr{};
    value = _strtoi64(json.c_str() + value_pos, &end_ptr, 10);
    return end_ptr != json.c_str() + value_pos;
}

bool TryGetJsonObject(const std::string& json, const char* key, std::string& value)
{
    size_t value_pos{};
    if (!FindJsonKey(json, key, value_pos))
        return false;

    while (value_pos < json.size() && isspace(static_cast<unsigned char>(json[value_pos])))
        ++value_pos;

    if (value_pos >= json.size() || json[value_pos] != '{')
        return false;

    const size_t end_pos = FindMatchingBracket(json, value_pos, '{', '}');
    if (end_pos == std::string::npos)
        return false;

    value = json.substr(value_pos, end_pos - value_pos + 1);
    return true;
}

bool TryGetJsonString(const std::string& json, const char* key, std::string& value)
{
    size_t value_pos{};
    if (!FindJsonKey(json, key, value_pos))
        return false;

    while (value_pos < json.size() && isspace(static_cast<unsigned char>(json[value_pos])))
        ++value_pos;

    if (value_pos >= json.size() || json[value_pos] != '"')
        return false;

    ++value_pos;
    std::string parsed;
    bool escape = false;
    for (size_t index = value_pos; index < json.size(); ++index)
    {
        const char ch = json[index];
        if (escape)
        {
            parsed.push_back(ch);
            escape = false;
            continue;
        }

        if (ch == '\\')
        {
            escape = true;
            continue;
        }

        if (ch == '"')
        {
            value = parsed;
            return true;
        }

        parsed.push_back(ch);
    }

    return false;
}

std::string ToLowerAscii(std::string value)
{
    for (char& ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

bool ContainsText(const std::string& value, const char* needle)
{
    return value.find(needle) != std::string::npos;
}

RateLimitBucket ClassifyRateLimitBucket(const std::string& rate_limits_json, const std::string& model_name)
{
    (void)model_name;

    std::string limit_id;
    std::string limit_name;
    TryGetJsonString(rate_limits_json, "limit_id", limit_id);
    TryGetJsonString(rate_limits_json, "limit_name", limit_name);

    const std::string metadata = ToLowerAscii(limit_id + " " + limit_name);
    if (ContainsText(metadata, "luna"))
        return RateLimitBucket::LunaReserve;
    if (ContainsText(metadata, "gpt-reserve") ||
        ContainsText(metadata, "gpt_reserve") ||
        ContainsText(metadata, "gpt reserve"))
    {
        return RateLimitBucket::GptReserve;
    }

    return RateLimitBucket::Standard;
}

bool TryParseIso8601UtcSeconds(const std::string& timestamp, long long& unix_seconds)
{
    int year{};
    int month{};
    int day{};
    int hour{};
    int minute{};
    int second{};
    if (sscanf_s(timestamp.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6)
        return false;

    SYSTEMTIME utc_time{};
    utc_time.wYear = static_cast<WORD>(year);
    utc_time.wMonth = static_cast<WORD>(month);
    utc_time.wDay = static_cast<WORD>(day);
    utc_time.wHour = static_cast<WORD>(hour);
    utc_time.wMinute = static_cast<WORD>(minute);
    utc_time.wSecond = static_cast<WORD>(second);

    FILETIME file_time{};
    if (!SystemTimeToFileTime(&utc_time, &file_time))
        return false;

    ULARGE_INTEGER value{};
    value.LowPart = file_time.dwLowDateTime;
    value.HighPart = file_time.dwHighDateTime;
    if (value.QuadPart < 116444736000000000ULL)
        return false;

    unix_seconds = static_cast<long long>((value.QuadPart - 116444736000000000ULL) / 10000000ULL);
    return true;
}

bool UnixSecondsToLocalText(long long unix_seconds, std::wstring& text)
{
    if (unix_seconds < 0)
        return false;

    FILETIME file_time{};
    ULARGE_INTEGER value{};
    value.QuadPart = (static_cast<unsigned long long>(unix_seconds) + 11644473600ULL) * 10000000ULL;
    file_time.dwLowDateTime = value.LowPart;
    file_time.dwHighDateTime = value.HighPart;

    SYSTEMTIME utc_time{};
    if (!FileTimeToSystemTime(&file_time, &utc_time))
        return false;

    SYSTEMTIME local_time{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc_time, &local_time))
        return false;

    const int date_length = GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local_time, nullptr, nullptr, 0, nullptr);
    if (date_length <= 1)
        return false;

    const int time_length = GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local_time, nullptr, nullptr, 0);
    if (time_length <= 1)
        return false;

    std::wstring date_text(static_cast<size_t>(date_length - 1), L'\0');
    std::wstring time_text(static_cast<size_t>(time_length - 1), L'\0');
    if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local_time, nullptr, &date_text[0], date_length, nullptr) == 0)
        return false;
    if (GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local_time, nullptr, &time_text[0], time_length) == 0)
        return false;

    text = date_text;
    text += L" ";
    text += time_text;
    return true;
}

long long GetCurrentUnixSeconds()
{
    FILETIME now_file_time{};
    GetSystemTimeAsFileTime(&now_file_time);

    ULARGE_INTEGER now_value{};
    now_value.LowPart = now_file_time.dwLowDateTime;
    now_value.HighPart = now_file_time.dwHighDateTime;
    if (now_value.QuadPart < 116444736000000000ULL)
        return -1;

    return static_cast<long long>((now_value.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

void ClearResetTime(CCodexUsageData::Metric& metric)
{
    metric.has_reset_time = false;
    metric.reset_at_unix_seconds = 0;
    metric.reset_time_text.clear();
}

bool ApplyElapsedResetOverride(CCodexUsageData::Metric& metric, long long now_unix_seconds)
{
    if (!metric.available || !metric.has_reset_time || metric.reset_at_unix_seconds <= 0 || now_unix_seconds < 0)
        return false;

    if (metric.reset_at_unix_seconds > now_unix_seconds)
        return false;

    metric.percentage = 100.0;
    ClearResetTime(metric);
    return true;
}

bool ApplyElapsedResetOverrides(CCodexUsageData::Snapshot& snapshot)
{
    // The live endpoint is authoritative. Its reset_at is a server snapshot,
    // not a local timer that should be rewritten to 100% when the wall clock
    // crosses it.
    if (snapshot.is_live || snapshot.is_degraded)
        return false;

    const long long now_unix_seconds = GetCurrentUnixSeconds();
    if (now_unix_seconds < 0)
        return false;

    bool changed = ApplyElapsedResetOverride(snapshot.rolling_5h, now_unix_seconds);
    if (ApplyElapsedResetOverride(snapshot.rolling_7d, now_unix_seconds))
        changed = true;
    if (ApplyElapsedResetOverride(snapshot.luna_reserve, now_unix_seconds))
        changed = true;
    if (ApplyElapsedResetOverride(snapshot.gpt_reserve, now_unix_seconds))
        changed = true;

    return changed;
}

std::wstring FormatShortResetText(const CCodexUsageData::Metric& metric, CodexUsageWindow window)
{
    if (!metric.available || !metric.has_reset_time || metric.reset_at_unix_seconds <= 0)
        return L"--";

    FILETIME file_time{};
    ULARGE_INTEGER value{};
    value.QuadPart = (static_cast<unsigned long long>(metric.reset_at_unix_seconds) + 11644473600ULL) * 10000000ULL;
    file_time.dwLowDateTime = value.LowPart;
    file_time.dwHighDateTime = value.HighPart;

    SYSTEMTIME utc_time{};
    if (!FileTimeToSystemTime(&file_time, &utc_time))
        return L"--";

    SYSTEMTIME local_time{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc_time, &local_time))
        return L"--";

    SYSTEMTIME today{};
    GetLocalTime(&today);
    const bool weekly_reset_today = window == CodexUsageWindow::Rolling7Days &&
        local_time.wYear == today.wYear && local_time.wMonth == today.wMonth && local_time.wDay == today.wDay;
    if (window == CodexUsageWindow::Rolling5Hours || weekly_reset_today)
    {
        wchar_t buffer[16]{};
        swprintf_s(buffer, L"%02u:%02u", static_cast<unsigned int>(local_time.wHour), static_cast<unsigned int>(local_time.wMinute));
        return buffer;
    }

    if (window == CodexUsageWindow::LunaReserve)
    {
        wchar_t buffer[32]{};
        swprintf_s(
            buffer,
            L"%u\u6708%u\u65e5 %u:%02u",
            static_cast<unsigned int>(local_time.wMonth),
            static_cast<unsigned int>(local_time.wDay),
            static_cast<unsigned int>(local_time.wHour),
            static_cast<unsigned int>(local_time.wMinute));
        return buffer;
    }

    return std::to_wstring(local_time.wMonth) + L"\u6708" + std::to_wstring(local_time.wDay) + L"\u65e5";
}

std::wstring FormatDurationFromSeconds(unsigned long long total_seconds)
{
    if (total_seconds < 60ULL)
        return L"<1m";

    const unsigned long long total_minutes = total_seconds / 60ULL;
    const unsigned long long days = total_minutes / (24ULL * 60ULL);
    const unsigned long long hours = (total_minutes / 60ULL) % 24ULL;
    const unsigned long long minutes = total_minutes % 60ULL;

    std::wstring text;
    if (days > 0)
    {
        text = std::to_wstring(days) + L"d";
        if (hours > 0)
            text += L" " + std::to_wstring(hours) + L"h";
        return text;
    }

    if (hours > 0)
    {
        text = std::to_wstring(hours) + L"h";
        if (minutes > 0)
            text += L" " + std::to_wstring(minutes) + L"m";
        return text;
    }

    return std::to_wstring(minutes) + L"m";
}

std::wstring FormatResetRemaining(long long reset_at_unix_seconds)
{
    FILETIME now_file_time{};
    GetSystemTimeAsFileTime(&now_file_time);

    ULARGE_INTEGER now_value{};
    now_value.LowPart = now_file_time.dwLowDateTime;
    now_value.HighPart = now_file_time.dwHighDateTime;
    if (now_value.QuadPart < 116444736000000000ULL)
        return std::wstring();

    const long long now_unix_seconds = static_cast<long long>((now_value.QuadPart - 116444736000000000ULL) / 10000000ULL);
    if (reset_at_unix_seconds <= now_unix_seconds)
        return L"now";

    return L"in " + FormatDurationFromSeconds(static_cast<unsigned long long>(reset_at_unix_seconds - now_unix_seconds));
}

std::wstring FormatPercentage(double value)
{
    const double clamped = (value < 0.0 ? 0.0 : (value > 100.0 ? 100.0 : value));
    const double rounded_whole = std::round(clamped);
    wchar_t buffer[32];
    if (std::fabs(clamped - rounded_whole) < 0.05)
        swprintf_s(buffer, L"%.0f%%", rounded_whole);
    else
        swprintf_s(buffer, L"%.1f%%", clamped);
    return buffer;
}

std::wstring BuildMetricTooltip(const wchar_t* label, const CCodexUsageData::Metric& metric)
{
    std::wstring text(label);
    text += L" remaining: ";
    if (!metric.available)
    {
        text += L"unavailable";
        return text;
    }

    text += FormatPercentage(metric.percentage);
    if (metric.is_cached)
    {
        text += L" [cached";
        std::wstring observed;
        if (metric.observed_at_unix_seconds > 0 && UnixSecondsToLocalText(metric.observed_at_unix_seconds, observed))
            text += L"; updated " + observed;
        text += L"]";
    }
    const std::wstring reset_remaining = (metric.has_reset_time ? FormatResetRemaining(metric.reset_at_unix_seconds) : std::wstring());
    if (!reset_remaining.empty() && !metric.reset_time_text.empty())
    {
        text += L" (resets ";
        text += reset_remaining;
        text += L" at ";
        text += metric.reset_time_text;
        text += L")";
    }
    else if (!reset_remaining.empty())
    {
        text += L" (resets ";
        text += reset_remaining;
        text += L")";
    }
    else if (!metric.reset_time_text.empty())
    {
        text += L" (resets at ";
        text += metric.reset_time_text;
        text += L")";
    }
    return text;
}

bool IsNearExhausted(const CCodexUsageData::Snapshot& snapshot)
{
    if (snapshot.rolling_5h.available && snapshot.rolling_5h.percentage <= 10.0)
        return true;
    return snapshot.luna_reserve.available &&
        (!snapshot.rolling_5h.available || snapshot.rolling_5h.percentage <= 0.0);
}

unsigned long long GetRefreshIntervalMs(
    bool last_refresh_succeeded,
    const CCodexUsageData::Snapshot& snapshot)
{
    if (!last_refresh_succeeded)
        return RETRY_INTERVAL_MS;
    return IsNearExhausted(snapshot) ? ACTIVE_REFRESH_INTERVAL_MS : REFRESH_INTERVAL_MS;
}

bool LoadMetricFromRateLimitsSection(const std::string& section_json, const char* key, CCodexUsageData::Metric& metric)
{
    std::string metric_json;
    if (!TryGetJsonObject(section_json, key, metric_json))
        return false;

    double used_percent{};
    double remaining_percent{};
    if (TryGetJsonDouble(metric_json, "remaining_percent", remaining_percent))
        metric.percentage = remaining_percent;
    else if (TryGetJsonDouble(metric_json, "used_percent", used_percent))
        metric.percentage = 100.0 - used_percent;
    else
        return false;

    metric.available = true;

    long long window_minutes{};
    if (TryGetJsonInt64(metric_json, "window_minutes", window_minutes) && window_minutes > 0)
    {
        metric.has_window_minutes = true;
        metric.window_minutes = window_minutes;
    }

    long long reset_at{};
    const bool has_reset_time =
        TryGetJsonInt64(metric_json, "reset_at", reset_at) ||
        TryGetJsonInt64(metric_json, "resets_at", reset_at);
    if (has_reset_time && reset_at > 0)
    {
        metric.has_reset_time = true;
        metric.reset_at_unix_seconds = reset_at;
        std::wstring reset_text;
        if (UnixSecondsToLocalText(reset_at, reset_text))
            metric.reset_time_text = reset_text;
        else
            metric.reset_time_text = std::to_wstring(reset_at);
    }

    return true;
}

bool LoadFromRateLimitsJson(
    const std::string& json,
    const std::string& model_name,
    CCodexUsageData::Snapshot& snapshot)
{
    std::string rate_limits_json;
    if (!TryGetJsonObject(json, "rate_limits", rate_limits_json))
        return false;

    CCodexUsageData::Metric primary;
    CCodexUsageData::Metric secondary;
    const bool has_primary = LoadMetricFromRateLimitsSection(rate_limits_json, "primary", primary);
    const bool has_secondary = LoadMetricFromRateLimitsSection(rate_limits_json, "secondary", secondary);
    if (!has_primary && !has_secondary)
        return false;

    const RateLimitBucket bucket = ClassifyRateLimitBucket(rate_limits_json, model_name);
    if (bucket == RateLimitBucket::LunaReserve)
    {
        snapshot.luna_reserve = (has_primary ? primary : secondary);
        return true;
    }
    if (bucket == RateLimitBucket::GptReserve)
    {
        snapshot.gpt_reserve = (has_primary ? primary : secondary);
        return true;
    }

    const bool has_declared_window =
        (has_primary && primary.has_window_minutes) ||
        (has_secondary && secondary.has_window_minutes);

    snapshot.has_declared_window = has_declared_window;

    if (!has_declared_window)
    {
        // Legacy Codex payloads used positional primary/secondary windows.
        if (has_primary)
            snapshot.rolling_5h = primary;
        if (has_secondary)
            snapshot.rolling_7d = secondary;
        return true;
    }

    // Current payloads identify the real window explicitly. Do not infer a
    // missing window from its position because primary may now be weekly-only.
    const auto assign_declared_metric = [](const CCodexUsageData::Metric& metric, CCodexUsageData::Snapshot& target)
    {
        if (!metric.available || !metric.has_window_minutes)
            return;

        if (metric.window_minutes == FIVE_HOUR_WINDOW_MINUTES)
            target.rolling_5h = metric;
        else if (metric.window_minutes == SEVEN_DAY_WINDOW_MINUTES)
            target.rolling_7d = metric;
    };

    assign_declared_metric(primary, snapshot);
    assign_declared_metric(secondary, snapshot);

    return true;
}

std::wstring GetCodexSessionsDir()
{
    const std::wstring config_dir = GetCodexConfigDir();
    if (config_dir.empty())
        return std::wstring();
    return JoinPath(config_dir, CODEX_SESSION_DIR_NAME);
}

void CollectJsonlFilesRecursive(const std::wstring& root_dir, std::vector<SessionFileCandidate>& candidates)
{
    if (!DirectoryExists(root_dir))
        return;

    const std::wstring search_path = JoinPath(root_dir, L"*");
    WIN32_FIND_DATAW find_data{};
    HANDLE handle = FindFirstFileW(search_path.c_str(), &find_data);
    if (handle == INVALID_HANDLE_VALUE)
        return;

    do
    {
        const wchar_t* name = find_data.cFileName;
        if (wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0)
            continue;

        const std::wstring child_path = JoinPath(root_dir, name);
        if ((find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            CollectJsonlFilesRecursive(child_path, candidates);
            continue;
        }

        if (!EndsWithIgnoreCase(child_path, L".jsonl"))
            continue;

        const unsigned long long file_size =
            (static_cast<unsigned long long>(find_data.nFileSizeHigh) << 32) |
            static_cast<unsigned long long>(find_data.nFileSizeLow);
        candidates.push_back(SessionFileCandidate{ child_path, find_data.ftLastWriteTime, file_size });
    }
    while (FindNextFileW(handle, &find_data));

    FindClose(handle);
}

unsigned long long FileTimeToUInt64(const FILETIME& value)
{
    ULARGE_INTEGER result{};
    result.LowPart = value.dwLowDateTime;
    result.HighPart = value.dwHighDateTime;
    return result.QuadPart;
}

bool IsCodexRateLimitEventLine(const std::string& line)
{
    std::string event_type;
    if (!TryGetJsonString(line, "type", event_type) || event_type != "event_msg")
        return false;

    std::string payload_json;
    if (!TryGetJsonObject(line, "payload", payload_json))
        return false;

    std::string payload_type;
    if (!TryGetJsonString(payload_json, "type", payload_type) || payload_type != "token_count")
        return false;

    std::string rate_limits_json;
    return TryGetJsonObject(payload_json, "rate_limits", rate_limits_json);
}

bool TryGetTurnContextModel(const std::string& line, std::string& model_name)
{
    std::string event_type;
    if (!TryGetJsonString(line, "type", event_type) || event_type != "turn_context")
        return false;

    std::string payload_json;
    if (!TryGetJsonObject(line, "payload", payload_json))
        return false;

    return TryGetJsonString(payload_json, "model", model_name) && !model_name.empty();
}

bool IsTimestampNewer(const std::string& left, const std::string& right)
{
    if (left.empty())
        return false;
    if (right.empty())
        return true;
    return left > right;
}

double GetSelectionPercentage(const CCodexUsageData::Metric& metric)
{
    if (!metric.available)
        return metric.percentage;

    const long long now_unix_seconds = GetCurrentUnixSeconds();
    if (metric.has_reset_time && metric.reset_at_unix_seconds > 0 &&
        now_unix_seconds >= 0 && metric.reset_at_unix_seconds <= now_unix_seconds)
    {
        // A snapshot from a completed reset window is already replenished.
        // It must not beat a newer active window merely because its raw value
        // was 0% before the reset.
        return 100.0;
    }

    return metric.percentage;
}

bool IsMetricBetterForSelection(const CCodexUsageData::Metric& metric, const std::string& event_timestamp, const MetricSelection& current)
{
    if (!metric.available)
        return false;

    if (!current.found)
        return true;

    // Multiple local sessions can report different snapshots of the same
    // account at nearly the same time. Keep the most restrictive active
    // remaining percentage, but treat an elapsed reset window as replenished
    // before comparing it. Otherwise a stale 0% snapshot can beat the current
    // active window and later be rendered as 100% with no reset time.
    const double selection_percentage = GetSelectionPercentage(metric);
    const double current_selection_percentage = GetSelectionPercentage(current.metric);
    if (selection_percentage != current_selection_percentage)
        return selection_percentage < current_selection_percentage;

    if (metric.has_reset_time && current.metric.has_reset_time)
    {
        if (metric.reset_at_unix_seconds != current.metric.reset_at_unix_seconds)
            return metric.reset_at_unix_seconds > current.metric.reset_at_unix_seconds;
    }
    else if (metric.has_reset_time != current.metric.has_reset_time)
    {
        return metric.has_reset_time;
    }

    return IsTimestampNewer(event_timestamp, current.event_timestamp);
}

void ConsiderMetricForSelection(const CCodexUsageData::Metric& metric, const std::string& event_timestamp, MetricSelection& selection)
{
    if (!IsMetricBetterForSelection(metric, event_timestamp, selection))
        return;

    selection.found = true;
    selection.metric = metric;
    selection.event_timestamp = event_timestamp;
}

bool HasDeclaredWindowCandidate(
    const std::vector<SessionSnapshotCandidate>& candidates,
    bool recent_only,
    long long newest_event_unix_seconds)
{
    for (const SessionSnapshotCandidate& candidate : candidates)
    {
        if (recent_only)
        {
            if (!candidate.has_event_unix_seconds)
                continue;
            if (newest_event_unix_seconds - candidate.event_unix_seconds > RECENT_EVENT_WINDOW_SECONDS)
                continue;
        }

        if (candidate.snapshot.has_declared_window)
            return true;
    }

    return false;
}

void SelectMetricsFromCandidates(
    const std::vector<SessionSnapshotCandidate>& candidates,
    bool recent_only,
    long long newest_event_unix_seconds,
    bool declared_window_only,
    MetricSelection& five_hour,
    MetricSelection& seven_day)
{
    for (const SessionSnapshotCandidate& candidate : candidates)
    {
        if (recent_only)
        {
            if (!candidate.has_event_unix_seconds)
                continue;
            if (newest_event_unix_seconds - candidate.event_unix_seconds > RECENT_EVENT_WINDOW_SECONDS)
                continue;
        }

        if (declared_window_only && !candidate.snapshot.has_declared_window)
            continue;

        ConsiderMetricForSelection(candidate.snapshot.rolling_5h, candidate.event_timestamp, five_hour);
        ConsiderMetricForSelection(candidate.snapshot.rolling_7d, candidate.event_timestamp, seven_day);
    }
}

void SelectMissingMetricsFromCandidates(
    const std::vector<SessionSnapshotCandidate>& candidates,
    MetricSelection& five_hour,
    MetricSelection& seven_day)
{
    MetricSelection fallback_five_hour;
    MetricSelection fallback_seven_day;
    for (const SessionSnapshotCandidate& candidate : candidates)
    {
        ConsiderMetricForSelection(candidate.snapshot.rolling_5h, candidate.event_timestamp, fallback_five_hour);
        ConsiderMetricForSelection(candidate.snapshot.rolling_7d, candidate.event_timestamp, fallback_seven_day);
    }

    if (!five_hour.found && fallback_five_hour.found)
        five_hour = fallback_five_hour;
    if (!seven_day.found && fallback_seven_day.found)
        seven_day = fallback_seven_day;
}

void SelectReserveMetricsFromCandidates(
    const std::vector<SessionSnapshotCandidate>& candidates,
    bool recent_only,
    long long newest_event_unix_seconds,
    MetricSelection& luna_reserve,
    MetricSelection& gpt_reserve)
{
    for (const SessionSnapshotCandidate& candidate : candidates)
    {
        if (recent_only)
        {
            if (!candidate.has_event_unix_seconds)
                continue;
            if (newest_event_unix_seconds - candidate.event_unix_seconds > RECENT_EVENT_WINDOW_SECONDS)
                continue;
        }

        ConsiderMetricForSelection(candidate.snapshot.luna_reserve, candidate.event_timestamp, luna_reserve);
        ConsiderMetricForSelection(candidate.snapshot.gpt_reserve, candidate.event_timestamp, gpt_reserve);
    }
}

bool ParseRateLimitEventLine(
    const std::string& line,
    const std::string& current_model,
    CCodexUsageData::Snapshot& snapshot,
    std::string& event_timestamp,
    bool& has_event_unix_seconds,
    long long& event_unix_seconds)
{
    std::string event_model = current_model;
    std::string inline_model;
    if (TryGetJsonString(line, "model", inline_model) && !inline_model.empty())
        event_model = inline_model;

    if (!IsCodexRateLimitEventLine(line) || !LoadFromRateLimitsJson(line, event_model, snapshot))
        return false;

    std::string candidate_timestamp;
    const bool has_timestamp = TryGetJsonString(line, "timestamp", candidate_timestamp);
    long long candidate_event_unix_seconds{};
    const bool parsed_event_time =
        has_timestamp && TryParseIso8601UtcSeconds(candidate_timestamp, candidate_event_unix_seconds);

    event_timestamp = has_timestamp ? candidate_timestamp : std::string();
    has_event_unix_seconds = parsed_event_time;
    event_unix_seconds = candidate_event_unix_seconds;
    return true;
}

bool ConsiderRateLimitEventLine(
    const std::string& line,
    const std::string& current_model,
    CCodexUsageData::Snapshot& current,
    bool& found,
    std::string& standard_event_timestamp,
    std::string& luna_event_timestamp,
    std::string& gpt_event_timestamp,
    std::string& latest_event_timestamp,
    bool& latest_has_event_unix_seconds,
    long long& latest_event_unix_seconds)
{
    CCodexUsageData::Snapshot candidate;
    std::string candidate_timestamp;
    bool candidate_has_event_unix_seconds{};
    long long candidate_event_unix_seconds{};
    if (!ParseRateLimitEventLine(
            line,
            current_model,
            candidate,
            candidate_timestamp,
            candidate_has_event_unix_seconds,
            candidate_event_unix_seconds))
        return false;

    const bool has_standard_metric = candidate.rolling_5h.available || candidate.rolling_7d.available;
    const bool take_standard =
        has_standard_metric &&
        ((!current.rolling_5h.available && !current.rolling_7d.available) ||
         IsTimestampNewer(candidate_timestamp, standard_event_timestamp) ||
         (candidate_timestamp.empty() && standard_event_timestamp.empty()));
    if (take_standard)
    {
        current.rolling_5h = candidate.rolling_5h;
        current.rolling_7d = candidate.rolling_7d;
        current.has_declared_window = candidate.has_declared_window;
        standard_event_timestamp = candidate_timestamp;
    }

    const bool take_luna =
        candidate.luna_reserve.available &&
        (!current.luna_reserve.available ||
         IsTimestampNewer(candidate_timestamp, luna_event_timestamp) ||
         (candidate_timestamp.empty() && luna_event_timestamp.empty()));
    if (take_luna)
    {
        current.luna_reserve = candidate.luna_reserve;
        luna_event_timestamp = candidate_timestamp;
    }

    const bool take_gpt =
        candidate.gpt_reserve.available &&
        (!current.gpt_reserve.available ||
         IsTimestampNewer(candidate_timestamp, gpt_event_timestamp) ||
         (candidate_timestamp.empty() && gpt_event_timestamp.empty()));
    if (take_gpt)
    {
        current.gpt_reserve = candidate.gpt_reserve;
        gpt_event_timestamp = candidate_timestamp;
    }

    const bool take_latest_event =
        !found ||
        (!candidate_timestamp.empty() && IsTimestampNewer(candidate_timestamp, latest_event_timestamp)) ||
        (candidate_timestamp.empty() && latest_event_timestamp.empty());
    if (take_latest_event)
    {
        latest_event_timestamp = candidate_timestamp;
        latest_has_event_unix_seconds = candidate_has_event_unix_seconds;
        latest_event_unix_seconds = candidate_event_unix_seconds;
    }
    found = true;

    return true;
}

bool ReadSessionFileRange(
    const std::wstring& file_path,
    unsigned long long start_offset,
    bool discard_first_partial_line,
    std::string& pending_line,
    std::string& current_model,
    CCodexUsageData::Snapshot& current,
    bool& found,
    std::string& standard_event_timestamp,
    std::string& luna_event_timestamp,
    std::string& gpt_event_timestamp,
    std::string& latest_event_timestamp,
    bool& latest_has_event_unix_seconds,
    long long& latest_event_unix_seconds,
    unsigned long long& end_offset)
{
    FILE* file = _wfsopen(file_path.c_str(), L"rb", _SH_DENYNO);
    if (file == nullptr)
        return false;

    if (_fseeki64(file, static_cast<__int64>(start_offset), SEEK_SET) != 0)
    {
        fclose(file);
        return false;
    }

    bool first_line = true;
    std::string line;
    while (ReadUtf8Line(file, line))
    {
        const bool complete_line = !line.empty() && line.back() == '\n';
        if (first_line && discard_first_partial_line && !complete_line)
        {
            first_line = false;
            continue;
        }
        first_line = false;

        if (!pending_line.empty())
        {
            line.insert(0, pending_line);
            pending_line.clear();
        }

        if (!complete_line)
        {
            pending_line = std::move(line);
            break;
        }

        std::string model_name;
        if (TryGetTurnContextModel(line, model_name))
            current_model = model_name;

        ConsiderRateLimitEventLine(
            line,
            current_model,
            current,
            found,
            standard_event_timestamp,
            luna_event_timestamp,
            gpt_event_timestamp,
            latest_event_timestamp,
            latest_has_event_unix_seconds,
            latest_event_unix_seconds);
    }

    const __int64 current_offset = _ftelli64(file);
    end_offset = current_offset >= 0 ? static_cast<unsigned long long>(current_offset) : start_offset;
    fclose(file);
    return true;
}

bool ReadUtf8File(const std::wstring& path, std::string& contents)
{
    contents.clear();
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || file == nullptr)
        return false;

    bool succeeded = false;
    do
    {
        if (_fseeki64(file, 0, SEEK_END) != 0)
            break;
        const __int64 file_size = _ftelli64(file);
        if (file_size < 0 || static_cast<unsigned long long>(file_size) > MAX_LIVE_RESPONSE_BYTES)
            break;
        if (_fseeki64(file, 0, SEEK_SET) != 0)
            break;

        contents.resize(static_cast<size_t>(file_size));
        if (!contents.empty() && fread(&contents[0], 1, contents.size(), file) != contents.size())
        {
            contents.clear();
            break;
        }
        succeeded = true;
    }
    while (false);

    fclose(file);
    return succeeded;
}

// The scope includes both the ChatGPT user and workspace, never a refresh or
// access token. Token rotation must not invalidate the last usable quota.
std::string JwtSubject(const std::string& token)
{
    const size_t start = token.find('.');
    const size_t end = start == std::string::npos ? start : token.find('.', start + 1);
    if (start == std::string::npos || end == std::string::npos || end - start > 65536)
        return {};
    std::string payload;
    unsigned int bits = 0;
    int bit_count = 0;
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (size_t index = start + 1; index < end; ++index)
    {
        if (token[index] == '=') break;
        const size_t digit = alphabet.find(token[index]);
        if (digit == std::string::npos) return {};
        bits = (bits << 6) | static_cast<unsigned int>(digit);
        bit_count += 6;
        if (bit_count >= 8)
        {
            bit_count -= 8;
            payload.push_back(static_cast<char>((bits >> bit_count) & 255));
        }
    }
    std::string subject;
    TryGetJsonString(payload, "sub", subject);
    return subject;
}

std::string ReadAccountScope(const std::wstring& codex_home)
{
    std::string auth, tokens, account, token;
    if (!ReadUtf8File(JoinPath(codex_home, L"auth.json"), auth) ||
        !TryGetJsonObject(auth, "tokens", tokens) ||
        !TryGetJsonString(tokens, "account_id", account) || account.empty())
        return {};
    const auto root = auth.find_first_not_of(" \t\r\n");
    const auto close = root == std::string::npos ? root : FindMatchingBracket(auth, root, '{', '}');
    if (root == std::string::npos || auth[root] != '{' || close == std::string::npos ||
        auth.find_first_not_of(" \t\r\n", close + 1) != std::string::npos) return {};
    TryGetJsonString(tokens, "id_token", token);
    std::string subject = JwtSubject(token);
    if (subject.empty())
    {
        TryGetJsonString(tokens, "access_token", token);
        subject = JwtSubject(token);
    }
    if (subject.empty()) return {}; // An unverified identity cannot restore a disk cache.
    std::wstring normalized_home = codex_home;
    wchar_t absolute_home[32768]{};
    const DWORD length = GetFullPathNameW(codex_home.c_str(), _countof(absolute_home), absolute_home, nullptr);
    if (length > 0 && length < _countof(absolute_home)) normalized_home = absolute_home;
    std::transform(normalized_home.begin(), normalized_home.end(), normalized_home.begin(),
        [](wchar_t ch) { return ch == L'/' ? L'\\' : static_cast<wchar_t>(towlower(ch)); });
    while (!normalized_home.empty() && normalized_home.back() == L'\\') normalized_home.pop_back();
    std::string input(reinterpret_cast<const char*>(normalized_home.data()), normalized_home.size() * sizeof(wchar_t));
    input += '\0'; input += account; input += '\0'; input += subject;
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
    unsigned char digest[32]{};
    const NTSTATUS result = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<PUCHAR>(&input[0]), static_cast<ULONG>(input.size()), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (result < 0) return {};
    std::string scope;
    const char hex[] = "0123456789abcdef";
    for (unsigned char byte : digest) { scope += hex[byte >> 4]; scope += hex[byte & 15]; }
    return scope;
}

std::wstring QuotaCacheDirectory()
{
#ifdef CODEX_USAGE_TESTING
    return GetEnvVar(L"CODEX_USAGE_TEST_CACHE_DIR");
#else
    const auto local = GetEnvVar(L"LOCALAPPDATA");
    return local.empty() ? std::wstring() : JoinPath(local, L"trafficmonitor-codex-usage-plugin");
#endif
}

void LogQuotaEvent(const std::string& event)
{
    const auto directory = QuotaCacheDirectory();
    if (directory.empty()) return;
    CreateDirectoryW(directory.c_str(), nullptr);
    const auto path = JoinPath(directory, L"quota-cache.log");
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes) &&
        (attributes.nFileSizeHigh || attributes.nFileSizeLow > 65536))
        MoveFileExW(path.c_str(), (path + L".previous").c_str(), MOVEFILE_REPLACE_EXISTING);
    FILE* file = _wfsopen(path.c_str(), L"ab", _SH_DENYNO);
    if (!file) return;
    SYSTEMTIME time{}; GetLocalTime(&time);
    fprintf(file, "%04u-%02u-%02u %02u:%02u:%02u %s\n", time.wYear, time.wMonth, time.wDay,
        time.wHour, time.wMinute, time.wSecond, event.c_str());
    fclose(file);
}

bool LoadQuotaCache(const std::string& scope, CCodexUsageData::Snapshot& snapshot)
{
    if (scope.empty() || QuotaCacheDirectory().empty()) return false;
    std::string contents;
    if (!ReadUtf8File(JoinPath(QuotaCacheDirectory(), std::wstring(scope.begin(), scope.end()) + L".cache"), contents))
        return false;
    std::istringstream input(contents); input.imbue(std::locale::classic());
    std::string version, saved_scope;
    CCodexUsageData::Snapshot saved;
    if (!(input >> version >> saved_scope >> saved.observed_at_unix_seconds) ||
        version != "TM_CODEX_QUOTA_CACHE_V1" || scope != saved_scope || saved.observed_at_unix_seconds <= 0 ||
        saved.observed_at_unix_seconds > 253402300799LL)
        return false;
    bool any = false;
    for (auto* metric : { &saved.rolling_5h, &saved.rolling_7d, &saved.luna_reserve, &saved.gpt_reserve })
    {
        int available, window, reset;
        if (!(input >> available >> metric->percentage >> window >> metric->window_minutes >>
            reset >> metric->reset_at_unix_seconds >> metric->observed_at_unix_seconds) ||
            available < 0 || available > 1 || window < 0 || window > 1 || reset < 0 || reset > 1 ||
            !std::isfinite(metric->percentage) || metric->percentage < 0 || metric->percentage > 100 ||
            metric->observed_at_unix_seconds < 0 ||
            (window && (metric->window_minutes <= 0 || metric->window_minutes > 5256000)) ||
            (reset && (metric->reset_at_unix_seconds <= 0 || metric->reset_at_unix_seconds > 253402300799LL)) ||
            (available && (metric->observed_at_unix_seconds <= 0 ||
                metric->observed_at_unix_seconds > saved.observed_at_unix_seconds))) return false;
        metric->available = available != 0;
        metric->has_window_minutes = window != 0;
        metric->has_reset_time = reset != 0;
        metric->is_cached = metric->available;
        any |= metric->available;
    }
    input >> std::ws;
    if (!any || !input.eof()) return false;
    saved.is_degraded = true;
    saved.source_text = L"saved Codex quota";
    snapshot = std::move(saved);
    return true;
}

bool LoadQuotaCal(const std::string& scope, CodexQuotaPersistedState& state)
{
    state = CodexQuotaPersistedState{};
    if (scope.empty() || QuotaCacheDirectory().empty()) return false;
    std::string contents;
    if (!ReadUtf8File(JoinPath(QuotaCacheDirectory(), std::wstring(scope.begin(), scope.end()) + L".cal"), contents))
        return false;
    std::istringstream input(contents); input.imbue(std::locale::classic());
    std::string version, saved_scope;
    CodexQuotaPersistedState saved;
    int has_prev = 0, prev_avail = 0;
    std::size_t sample_count = 0;
    if (!(input >> version >> saved_scope
            >> saved.week_reset >> saved.five_minutes >> saved.week_minutes
            >> has_prev >> prev_avail
            >> saved.previous.five_hour >> saved.previous.seven_day
            >> saved.previous.five_hour_reset >> saved.previous.seven_day_reset
            >> saved.previous.five_hour_minutes >> saved.previous.seven_day_minutes
            >> sample_count) ||
        version != "TM_CODEX_QUOTA_CAL_V1" || scope != saved_scope ||
        saved.week_reset <= 0 || saved.week_reset > 253402300799LL ||
        has_prev < 0 || has_prev > 1 || prev_avail < 0 || prev_avail > 1)
    {
        return false;
    }
    saved.valid = true;
    saved.has_previous = (has_prev != 0);
    saved.previous.available = (prev_avail != 0);
    sample_count = (std::min)(sample_count, CodexQuotaEstimator::kMaxSamples);
    saved.samples.reserve(sample_count);
    for (std::size_t i = 0; i < sample_count; ++i)
    {
        CodexQuotaSample sample;
        if (!(input >> sample.delta_5h >> sample.delta_7d) ||
            !std::isfinite(sample.delta_5h) || !std::isfinite(sample.delta_7d) ||
            sample.delta_5h <= 0.0 || sample.delta_7d <= 0.0)
            return false;
        saved.samples.push_back(sample);
    }
    state = std::move(saved);
    return true;
}

bool SaveQuotaCal(const std::string& scope, const CodexQuotaPersistedState& state)
{
    const auto directory = QuotaCacheDirectory();
    if (scope.empty() || directory.empty()) return true;
    const auto path = JoinPath(directory, std::wstring(scope.begin(), scope.end()) + L".cal");
    if (!state.valid || state.week_reset <= 0)
    {
        DeleteFileW(path.c_str());
        return true;
    }
    CreateDirectoryW(directory.c_str(), nullptr);
    std::ostringstream output; output.imbue(std::locale::classic()); output << std::setprecision(17);
    output << "TM_CODEX_QUOTA_CAL_V1\n" << scope << '\n'
        << state.week_reset << ' ' << state.five_minutes << ' ' << state.week_minutes << ' '
        << (state.has_previous ? 1 : 0) << ' ' << (state.previous.available ? 1 : 0) << ' '
        << state.previous.five_hour << ' ' << state.previous.seven_day << ' '
        << state.previous.five_hour_reset << ' ' << state.previous.seven_day_reset << ' '
        << state.previous.five_hour_minutes << ' ' << state.previous.seven_day_minutes << ' '
        << state.samples.size() << '\n';
    for (const auto& sample : state.samples)
        output << sample.delta_5h << ' ' << sample.delta_7d << '\n';
    const auto contents = output.str();
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(directory.c_str(), L"tmc", 0, temporary)) return false;
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool success = file != INVALID_HANDLE_VALUE &&
        WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr) &&
        written == contents.size() && FlushFileBuffers(file);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (success) success = MoveFileExW(temporary, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!success) DeleteFileW(temporary);
    return success;
}

bool SaveQuotaCache(const std::string& scope, const CCodexUsageData::Snapshot& snapshot)
{
    const auto directory = QuotaCacheDirectory();
    if (scope.empty() || directory.empty()) return true; // No verified identity: memory only.
    CreateDirectoryW(directory.c_str(), nullptr);
    std::ostringstream output; output.imbue(std::locale::classic()); output << std::setprecision(17);
    output << "TM_CODEX_QUOTA_CACHE_V1\n" << scope << '\n' << snapshot.observed_at_unix_seconds << '\n';
    for (const auto* metric : { &snapshot.rolling_5h, &snapshot.rolling_7d, &snapshot.luna_reserve, &snapshot.gpt_reserve })
        output << metric->available << ' ' << metric->percentage << ' ' << metric->has_window_minutes << ' ' <<
            metric->window_minutes << ' ' << metric->has_reset_time << ' ' << metric->reset_at_unix_seconds << ' ' <<
            metric->observed_at_unix_seconds << '\n';
    const auto contents = output.str();
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(directory.c_str(), L"tmq", 0, temporary)) return false;
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool success = file != INVALID_HANDLE_VALUE &&
        WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr) &&
        written == contents.size() && FlushFileBuffers(file);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    const auto path = JoinPath(directory, std::wstring(scope.begin(), scope.end()) + L".cache");
    if (success) success = MoveFileExW(temporary, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!success) DeleteFileW(temporary);
    return success;
}

bool MergeQuotaMetrics(CCodexUsageData::Snapshot& incoming, const CCodexUsageData::Snapshot& retained, bool live)
{
    bool updated = false;
    const auto incoming_time = incoming.observed_at_unix_seconds;
    const auto merge = [&](CCodexUsageData::Metric& next, const CCodexUsageData::Metric& previous)
    {
        if (next.available && next.observed_at_unix_seconds <= 0)
            next.observed_at_unix_seconds = incoming_time;
        if (next.available && (live || !previous.available ||
            next.observed_at_unix_seconds > previous.observed_at_unix_seconds))
        {
            next.is_cached = !live;
            updated = true;
        }
        else if (previous.available)
        {
            next = previous;
            if (next.observed_at_unix_seconds <= 0) next.observed_at_unix_seconds = retained.observed_at_unix_seconds;
            next.is_cached = true;
            incoming.is_degraded = true;
        }
        if (next.available)
            incoming.observed_at_unix_seconds = (std::max)(incoming.observed_at_unix_seconds, next.observed_at_unix_seconds);
    };
    merge(incoming.rolling_5h, retained.rolling_5h);
    merge(incoming.rolling_7d, retained.rolling_7d);
    merge(incoming.luna_reserve, retained.luna_reserve);
    merge(incoming.gpt_reserve, retained.gpt_reserve);
    return updated;
}

} // namespace

CCodexUsageData& CCodexUsageData::Instance()
{
    static CCodexUsageData instance;
    return instance;
}

CCodexUsageData::CCodexUsageData()
    : m_app_server_client(new CCodexAppServerClient())
{
    m_codex_home = GetCodexConfigDir();
    m_account_scope = ReadAccountScope(m_codex_home);
    if (LoadQuotaCache(m_account_scope, m_snapshot))
    {
        CodexQuotaPersistedState cal_state;
        const auto obs = QuotaObservation(m_snapshot);
        const long long now = GetCurrentUnixSeconds();
        if (obs.seven_day_reset > 0 && LoadQuotaCal(m_account_scope, cal_state) &&
            m_quota_estimator.ImportState(cal_state, obs.seven_day_reset, obs.five_hour_minutes, obs.seven_day_minutes, now))
        {
            m_snapshot.quota_estimate = m_quota_estimator.Estimate(obs, now);
            LogQuotaEvent("restored account-scoped quota calibration at startup");
        }
        FinalizeSnapshot(m_snapshot);
        LogQuotaEvent("restored account-scoped quota at startup");
    }
}

bool CCodexUsageData::SynchronizeAccount()
{
    const auto home = GetCodexConfigDir();
    const auto scope = ReadAccountScope(home);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        // A temporarily unreadable auth file or a generic account notification
        // is not proof of a different account. Never erase quota on that basis.
        if ((!scope.empty() && scope != m_account_scope) || home != m_codex_home)
        {
            m_codex_home = home;
            m_account_scope = scope;
            m_snapshot = Snapshot{};
            m_quota_estimator.Reset();
            ++m_account_generation;
            if (LoadQuotaCache(scope, m_snapshot))
            {
                CodexQuotaPersistedState cal_state;
                const auto obs = QuotaObservation(m_snapshot);
                const long long now = GetCurrentUnixSeconds();
                if (obs.seven_day_reset > 0 && LoadQuotaCal(scope, cal_state) &&
                    m_quota_estimator.ImportState(cal_state, obs.seven_day_reset, obs.five_hour_minutes, obs.seven_day_minutes, now))
                {
                    m_snapshot.quota_estimate = m_quota_estimator.Estimate(obs, now);
                    LogQuotaEvent("restored quota calibration for confirmed account scope");
                }
                LogQuotaEvent("restored quota for confirmed account scope");
            }
            FinalizeSnapshot(m_snapshot);
            changed = true;
        }
    }
    if (changed)
    {
        m_app_server_client->Shutdown();
        m_session_file_cache.clear();
        LogQuotaEvent("account scope changed; discarded previous in-memory quota and reader");
    }
    return changed;
}

void CCodexUsageData::SaveQuotaCacheLocked()
{
    if (HasAvailableMetric(m_snapshot) && !SaveQuotaCache(m_account_scope, m_snapshot))
        LogQuotaEvent("quota cache write failed; keeping the in-memory snapshot");
}

void CCodexUsageData::SaveQuotaCalLocked()
{
    if (!SaveQuotaCal(m_account_scope, m_quota_estimator.ExportState()))
        LogQuotaEvent("quota calibration write failed; keeping the in-memory estimator");
}

CCodexUsageData::~CCodexUsageData()
{
    std::thread refresh_thread;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        refresh_thread = std::move(m_refresh_thread);
    }
    if (refresh_thread.joinable())
        refresh_thread.join();
    if (m_app_server_client != nullptr)
        m_app_server_client->Shutdown();
}

void CCodexUsageData::RefreshIfNeeded()
{
    const unsigned long long now = GetTickCount64();
    const bool account_changed =
        m_app_server_client != nullptr && m_app_server_client->ConsumeAccountChanged();
    const bool logged_out =
        m_app_server_client != nullptr && m_app_server_client->ConsumeLoggedOut();
    const bool has_pending_update =
        m_app_server_client != nullptr && m_app_server_client->HasPendingRateLimitsUpdate();
    std::thread completed_thread;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        // account/updated contains auth mode/plan information, not an account
        // ID. It only wakes the worker; SynchronizeAccount verifies identity.
        if (logged_out)
        {
            m_snapshot = Snapshot{};
            m_quota_estimator.Reset();
            ++m_account_generation;
            LogQuotaEvent("explicit logout notification; cleared current in-memory quota");
        }
        if (ApplyElapsedResetOverrides(m_snapshot))
            FinalizeSnapshot(m_snapshot);

        if (m_refresh_in_progress)
            return;

        const unsigned long long refresh_interval_ms = GetRefreshIntervalMs(m_last_refresh_succeeded, m_snapshot);
        if (!account_changed && !has_pending_update &&
            m_last_refresh_tick != 0 && now - m_last_refresh_tick < refresh_interval_ms)
            return;

        m_refresh_in_progress = true;
        if (m_refresh_thread.joinable())
            completed_thread = std::move(m_refresh_thread);
    }

    if (completed_thread.joinable())
        completed_thread.join();

    try
    {
        std::thread refresh_thread(&CCodexUsageData::RefreshWorker, this);
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_refresh_thread = std::move(refresh_thread);
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_snapshot.is_degraded = HasAvailableMetric(m_snapshot);
        m_quota_estimator.Pause();
        m_snapshot.error_text = L"Codex usage refresh could not start";
        FinalizeSnapshot(m_snapshot);
        m_last_refresh_tick = now;
        m_last_refresh_succeeded = false;
        m_refresh_in_progress = false;
    }
}

CCodexUsageData::Snapshot CCodexUsageData::GetDisplaySnapshot() const
{
    std::lock_guard<std::mutex> lock(m_state_mutex);
    Snapshot snapshot = m_snapshot;
    ApplyElapsedResetOverrides(snapshot);
    snapshot.quota_estimate = m_quota_estimator.Estimate(QuotaObservation(snapshot), GetCurrentUnixSeconds());
    FinalizeSnapshot(snapshot);
    return snapshot;
}

const std::wstring& CCodexUsageData::GetValueText(CodexUsageWindow window) const
{
    thread_local std::wstring value_text;

    std::lock_guard<std::mutex> lock(m_state_mutex);
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours:
        value_text = m_snapshot.value_5h_text;
        break;
    case CodexUsageWindow::Rolling7Days:
        value_text = m_snapshot.value_7d_text;
        break;
    case CodexUsageWindow::LunaReserve:
        value_text = m_snapshot.value_luna_reserve_text;
        break;
    case CodexUsageWindow::GptReserve:
        value_text = m_snapshot.value_gpt_reserve_text;
        break;
    }
    return value_text;
}

const std::wstring& CCodexUsageData::GetResetText(CodexUsageWindow window) const
{
    thread_local std::wstring reset_text;

    std::lock_guard<std::mutex> lock(m_state_mutex);
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours:
        reset_text = m_snapshot.reset_5h_text;
        break;
    case CodexUsageWindow::Rolling7Days:
        reset_text = FormatShortResetText(m_snapshot.rolling_7d, window);
        break;
    case CodexUsageWindow::LunaReserve:
        reset_text = m_snapshot.reset_luna_reserve_text;
        break;
    case CodexUsageWindow::GptReserve:
        reset_text = m_snapshot.reset_gpt_reserve_text;
        break;
    }
    return reset_text;
}

const CCodexUsageData::Metric& CCodexUsageData::GetMetric(CodexUsageWindow window) const
{
    thread_local Metric metric;

    std::lock_guard<std::mutex> lock(m_state_mutex);
    switch (window)
    {
    case CodexUsageWindow::Rolling5Hours:
        metric = m_snapshot.rolling_5h;
        break;
    case CodexUsageWindow::Rolling7Days:
        metric = m_snapshot.rolling_7d;
        break;
    case CodexUsageWindow::LunaReserve:
        metric = m_snapshot.luna_reserve;
        break;
    case CodexUsageWindow::GptReserve:
        metric = m_snapshot.gpt_reserve;
        break;
    }
    return metric;
}

const std::wstring& CCodexUsageData::GetTooltipText() const
{
    thread_local std::wstring tooltip_text;
    tooltip_text = GetDisplaySnapshot().tooltip_text;
    return tooltip_text;
}

void CCodexUsageData::RefreshWorker()
{
    bool succeeded = false;
    try
    {
        succeeded = Refresh();
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_quota_estimator.Pause();
        Snapshot snapshot = m_snapshot;
        const bool can_retain = HasAvailableMetric(snapshot);
        if (can_retain)
        {
            snapshot.is_degraded = true;
            snapshot.error_text = L"Codex usage refresh failed; showing the last usable snapshot";
        }
        else
        {
            snapshot = Snapshot{};
            snapshot.error_text = L"Codex usage refresh failed";
        }
        FinalizeSnapshot(snapshot);
        m_snapshot = std::move(snapshot);
    }

    std::lock_guard<std::mutex> lock(m_state_mutex);
    m_last_refresh_tick = GetTickCount64();
    m_last_refresh_succeeded = succeeded;
    m_refresh_in_progress = false;
}

bool CCodexUsageData::Refresh()
{
    SynchronizeAccount();
    unsigned long long account_generation;
    bool identity_unavailable;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        account_generation = m_account_generation;
        identity_unavailable = !m_account_scope.empty() && ReadAccountScope(m_codex_home).empty();
    }
    Snapshot snapshot;
    bool succeeded = !identity_unavailable && LoadFromStore(snapshot);
    if (identity_unavailable) snapshot.error_text = L"Codex account identity temporarily unavailable";
    // An account can change while an HTTP request is in flight. Discard that
    // response and restart the reader before associating it with any cache.
    if (SynchronizeAccount()) return false;
    if (!identity_unavailable && !m_account_scope.empty() && ReadAccountScope(m_codex_home).empty())
    {
        // Auth may be mid-rewrite after the request. Keep the old quota until
        // its identity can be checked, rather than caching an unscoped result.
        snapshot = Snapshot{};
        snapshot.error_text = L"Codex account identity temporarily unavailable";
        succeeded = false;
    }

    std::lock_guard<std::mutex> lock(m_state_mutex);
    if (account_generation != m_account_generation) return false;
    const auto old_error = m_snapshot.error_text;
    const long long now = GetCurrentUnixSeconds();
    if (succeeded)
    {
        snapshot.observed_tick = GetTickCount64();
        snapshot.observed_at_unix_seconds = now;
        snapshot.is_degraded = false;
    }
    else
        snapshot.is_degraded = true;

    const bool updated = MergeQuotaMetrics(snapshot, m_snapshot, succeeded);
    if (!updated && !succeeded && HasAvailableMetric(m_snapshot))
    {
        const auto error = snapshot.error_text;
        snapshot = m_snapshot;
        snapshot.error_text = error;
        snapshot.is_degraded = true;
        for (auto* metric : { &snapshot.rolling_5h, &snapshot.rolling_7d, &snapshot.luna_reserve, &snapshot.gpt_reserve })
            metric->is_cached = metric->available;
    }
    const bool paired_live = succeeded && snapshot.rolling_5h.available && snapshot.rolling_7d.available &&
        !snapshot.rolling_5h.is_cached && !snapshot.rolling_7d.is_cached;
    if (paired_live) m_quota_estimator.Observe(QuotaObservation(snapshot), now);
    else m_quota_estimator.Pause();
    snapshot.quota_estimate = m_quota_estimator.Estimate(QuotaObservation(snapshot), now);
    FinalizeSnapshot(snapshot);
    m_snapshot = std::move(snapshot);
    if (updated) SaveQuotaCacheLocked();
    if (paired_live) SaveQuotaCalLocked();
    if (!succeeded && old_error != m_snapshot.error_text)
        LogQuotaEvent("live refresh failed; last quota retained=" + std::string(HasAvailableMetric(m_snapshot) ? "yes" : "no"));
    else if (succeeded && !old_error.empty())
        LogQuotaEvent("live quota refresh recovered");
    return succeeded;
}

bool CCodexUsageData::LoadFromLiveUsage(Snapshot& snapshot)
{
    snapshot = Snapshot{};

#ifdef CODEX_USAGE_TESTING
    const std::wstring app_server_test_response_path = GetEnvVar(L"CODEX_USAGE_TEST_APP_SERVER_RESPONSE_FILE");
    if (!app_server_test_response_path.empty())
    {
        std::string response_body;
        if (!ReadUtf8File(app_server_test_response_path, response_body) ||
            !CodexUsageLiveParser::ParseAppServerRateLimitsJson(response_body, snapshot))
        {
            snapshot = Snapshot{};
            snapshot.error_text = L"Test App Server rate-limit response invalid";
            return false;
        }
        snapshot.is_live = true;
        snapshot.source_text = L"test Codex App Server";
        return true;
    }

    const std::wstring test_response_path = GetEnvVar(L"CODEX_USAGE_TEST_RESPONSE_FILE");
    if (!test_response_path.empty())
    {
        std::string response_body;
        if (!ReadUtf8File(test_response_path, response_body) ||
            !CodexUsageLiveParser::ParseLiveUsageJson(response_body, snapshot))
        {
            snapshot = Snapshot{};
            snapshot.error_text = L"Test live Codex usage response invalid";
            return false;
        }
        snapshot.is_live = true;
        snapshot.source_text = L"test /wham/usage";
        return true;
    }
#endif

    if (m_app_server_client == nullptr)
    {
        snapshot.error_text = L"Codex App Server client unavailable";
        return false;
    }

    std::string response_body;
    std::wstring app_server_error;
    if (!m_app_server_client->ReadRateLimits(response_body, app_server_error))
    {
        snapshot.error_text = app_server_error.empty()
            ? L"Codex App Server rate-limit request failed"
            : app_server_error;
        return false;
    }

    if (!CodexUsageLiveParser::ParseAppServerRateLimitsJson(response_body, snapshot))
    {
        snapshot = Snapshot{};
        snapshot.error_text = L"Codex App Server rate-limit response invalid";
        return false;
    }

    snapshot.is_live = true;
    snapshot.source_text = L"Codex App Server";
    return true;
}

bool CCodexUsageData::LoadFromStore(Snapshot& snapshot)
{
    Snapshot live_snapshot;
    if (LoadFromLiveUsage(live_snapshot))
    {
        snapshot = std::move(live_snapshot);
        return true;
    }

    const std::wstring live_error = live_snapshot.error_text;
    // Session JSONL has no verified user/workspace identity. With a known
    // account, only its own retained/persisted quota can be a fallback.
    if (!m_account_scope.empty())
    {
        snapshot.error_text = live_error;
        return false;
    }
    const std::wstring sessions_dir = GetCodexSessionsDir();
    const bool has_sessions_dir = DirectoryExists(sessions_dir);

    if (has_sessions_dir)
    {
        Snapshot candidate;
        if (LoadFromSessionJsonlStore(sessions_dir, candidate) &&
            candidate.has_fresh_session_event &&
            (candidate.rolling_5h.available || candidate.rolling_7d.available))
        {
            // JSONL remains a compatibility source for current standard
            // windows only. It cannot create Luna Reserve or revive a stale
            // reserve snapshot after the live request failed.
            candidate.luna_reserve = Metric{};
            candidate.gpt_reserve = Metric{};
            candidate.is_degraded = true;
            candidate.source_text = L"sessions JSONL fallback";
            candidate.error_text = live_error;
            // Keep this as a failed live refresh. Compatibility data can
            // update the cached quota, but is never an authoritative live
            // App Server update.
            snapshot = std::move(candidate);
            return false;
        }
        snapshot.error_text = candidate.error_text;
    }
    else
    {
        snapshot.error_text = L"Codex sessions JSONL not found";
    }

    if (!live_error.empty())
        snapshot.error_text = live_error;
    if (snapshot.error_text.empty())
        snapshot.error_text = L"Codex usage data unavailable";

    return false;
}

bool CCodexUsageData::UpdateSessionFileCache(
    const std::wstring& path,
    unsigned long long file_size,
    unsigned long long last_write_time,
    CachedSessionFile& state)
{
    const bool reset_state =
        !state.initialized ||
        file_size < state.file_size ||
        (file_size == state.file_size && last_write_time != state.last_write_time);

    if (reset_state)
    {
        state = CachedSessionFile{};
        state.initialized = true;

        if (file_size > LARGE_FILE_TAIL_CHUNK_BYTES)
        {
            unsigned long long range_end = file_size;
            while (true)
            {
                const unsigned long long range_start =
                    range_end > LARGE_FILE_TAIL_CHUNK_BYTES ? range_end - LARGE_FILE_TAIL_CHUNK_BYTES : 0;
                Snapshot tail_snapshot;
                bool tail_found = false;
                std::string tail_timestamp;
                bool tail_has_event_unix_seconds = false;
                long long tail_event_unix_seconds = 0;
                std::string tail_pending_line;
                std::string tail_current_model;
                std::string tail_standard_timestamp;
                std::string tail_luna_timestamp;
                std::string tail_gpt_timestamp;
                unsigned long long end_offset = range_start;
                if (!ReadSessionFileRange(
                        path,
                        range_start,
                        range_start != 0,
                        tail_pending_line,
                        tail_current_model,
                        tail_snapshot,
                        tail_found,
                        tail_standard_timestamp,
                        tail_luna_timestamp,
                        tail_gpt_timestamp,
                        tail_timestamp,
                        tail_has_event_unix_seconds,
                        tail_event_unix_seconds,
                        end_offset))
                {
                    state.initialized = false;
                    return false;
                }

                if (tail_found)
                {
                    state.found = true;
                    state.snapshot = tail_snapshot;
                    state.snapshot.source_text = L"sessions JSONL";
                    state.current_model = tail_current_model;
                    state.standard_event_timestamp = tail_standard_timestamp;
                    state.luna_event_timestamp = tail_luna_timestamp;
                    state.gpt_event_timestamp = tail_gpt_timestamp;
                    state.event_timestamp = tail_timestamp;
                    state.has_event_unix_seconds = tail_has_event_unix_seconds;
                    state.event_unix_seconds = tail_event_unix_seconds;
                    state.pending_line = tail_pending_line;
                    state.file_size = file_size;
                    state.last_write_time = last_write_time;
                    return true;
                }

                if (range_start == 0)
                {
                    state.pending_line = tail_pending_line;
                    break;
                }
                range_end = range_start;
            }

            state.file_size = file_size;
            state.last_write_time = last_write_time;
            return state.found;
        }

        unsigned long long end_offset = 0;
        if (!ReadSessionFileRange(
                path,
                0,
                false,
                state.pending_line,
                state.current_model,
                state.snapshot,
                state.found,
                state.standard_event_timestamp,
                state.luna_event_timestamp,
                state.gpt_event_timestamp,
                state.event_timestamp,
                state.has_event_unix_seconds,
                state.event_unix_seconds,
                end_offset))
        {
            state.initialized = false;
            return false;
        }

        state.file_size = file_size;
        state.last_write_time = last_write_time;
        if (state.found)
            state.snapshot.source_text = L"sessions JSONL";
        return state.found;
    }

    if (file_size > state.file_size)
    {
        unsigned long long end_offset = state.file_size;
        if (!ReadSessionFileRange(
                path,
                state.file_size,
                false,
                state.pending_line,
                state.current_model,
                state.snapshot,
                state.found,
                state.standard_event_timestamp,
                state.luna_event_timestamp,
                state.gpt_event_timestamp,
                state.event_timestamp,
                state.has_event_unix_seconds,
                state.event_unix_seconds,
                end_offset))
        {
            return state.found;
        }

        state.file_size = file_size;
        state.last_write_time = last_write_time;
        if (state.found)
            state.snapshot.source_text = L"sessions JSONL";
    }

    return state.found;
}

bool CCodexUsageData::LoadFromSessionJsonlStore(const std::wstring& store_dir, Snapshot& snapshot)
{
    if (m_cached_sessions_dir != store_dir)
    {
        m_cached_sessions_dir = store_dir;
        m_session_file_cache.clear();
    }

    std::vector<SessionFileCandidate> candidates;
    CollectJsonlFilesRecursive(store_dir, candidates);
    if (candidates.empty())
    {
        m_session_file_cache.clear();
        snapshot.error_text = L"Codex sessions JSONL not found";
        return false;
    }

    std::set<std::wstring> seen_paths;
    std::vector<SessionSnapshotCandidate> parsed_candidates;
    bool has_newest_event_unix_seconds = false;
    long long newest_event_unix_seconds = LLONG_MIN;
    for (const SessionFileCandidate& candidate : candidates)
    {
        seen_paths.insert(candidate.path);
        CachedSessionFile& cached_file = m_session_file_cache[candidate.path];
        if (!UpdateSessionFileCache(
                candidate.path,
                candidate.file_size,
                FileTimeToUInt64(candidate.last_write_time),
                cached_file) ||
            !cached_file.found)
        {
            continue;
        }

        SessionSnapshotCandidate parsed;
        parsed.snapshot = cached_file.snapshot;
        parsed.event_timestamp = cached_file.event_timestamp;
        parsed.has_event_unix_seconds = cached_file.has_event_unix_seconds;
        parsed.event_unix_seconds = cached_file.event_unix_seconds;
        parsed.file_last_write_time = candidate.last_write_time;
        parsed.file_path = candidate.path;

        if (parsed.has_event_unix_seconds)
        {
            if (!has_newest_event_unix_seconds || parsed.event_unix_seconds > newest_event_unix_seconds)
            {
                newest_event_unix_seconds = parsed.event_unix_seconds;
                has_newest_event_unix_seconds = true;
            }
        }

        parsed_candidates.push_back(parsed);
    }

    for (auto iterator = m_session_file_cache.begin(); iterator != m_session_file_cache.end();)
    {
        if (seen_paths.find(iterator->first) == seen_paths.end())
            iterator = m_session_file_cache.erase(iterator);
        else
            ++iterator;
    }

    if (!parsed_candidates.empty())
    {
        const long long now_unix_seconds = GetCurrentUnixSeconds();
        snapshot.has_fresh_session_event =
            has_newest_event_unix_seconds &&
            now_unix_seconds >= 0 &&
            newest_event_unix_seconds >= now_unix_seconds - RECENT_EVENT_WINDOW_SECONDS &&
            newest_event_unix_seconds <= now_unix_seconds + 60LL;

        MetricSelection five_hour;
        MetricSelection seven_day;
        MetricSelection luna_reserve;
        MetricSelection gpt_reserve;

        // Multiple active sessions can write conflicting rate-limit windows.
        // Within recent events, prefer the newest reset window and use the event
        // timestamp only as a tie-breaker so stale windows do not flicker back.
        const bool current_schema_declares_windows =
            has_newest_event_unix_seconds &&
            HasDeclaredWindowCandidate(parsed_candidates, true, newest_event_unix_seconds);

        if (has_newest_event_unix_seconds)
        {
            SelectMetricsFromCandidates(
                parsed_candidates,
                true,
                newest_event_unix_seconds,
                current_schema_declares_windows,
                five_hour,
                seven_day);
            SelectReserveMetricsFromCandidates(
                parsed_candidates,
                true,
                newest_event_unix_seconds,
                luna_reserve,
                gpt_reserve);
        }

        // An explicit current schema can intentionally omit the 5-hour window.
        // Do not resurrect it from an older legacy session in that case.
        if (!current_schema_declares_windows && (!five_hour.found || !seven_day.found))
            SelectMissingMetricsFromCandidates(parsed_candidates, five_hour, seven_day);

        if (!luna_reserve.found || !gpt_reserve.found)
        {
            MetricSelection fallback_luna_reserve;
            MetricSelection fallback_gpt_reserve;
            SelectReserveMetricsFromCandidates(
                parsed_candidates,
                false,
                0,
                fallback_luna_reserve,
                fallback_gpt_reserve);
            if (!luna_reserve.found && fallback_luna_reserve.found)
                luna_reserve = fallback_luna_reserve;
            if (!gpt_reserve.found && fallback_gpt_reserve.found)
                gpt_reserve = fallback_gpt_reserve;
        }

        if (five_hour.found)
            snapshot.rolling_5h = five_hour.metric;
        if (seven_day.found)
            snapshot.rolling_7d = seven_day.metric;
        snapshot.has_declared_window = current_schema_declares_windows;
        // A model/session event is not proof of a Luna Reserve quota. The
        // official reserve is obtained only from the live gpt-reserve bucket.
        if (gpt_reserve.found)
            snapshot.gpt_reserve = gpt_reserve.metric;

        if (has_newest_event_unix_seconds)
            snapshot.observed_at_unix_seconds = newest_event_unix_seconds;
        snapshot.source_text = L"sessions JSONL";
        return true;
    }

    snapshot.error_text = L"Codex sessions JSONL returned no rate limits";
    return false;
}

void CCodexUsageData::FinalizeSnapshot(Snapshot& snapshot)
{
    ApplyElapsedResetOverrides(snapshot);
    snapshot.blocked_5h_text = snapshot.quota_estimate.available && snapshot.quota_estimate.blocked_percent >= 0.5
        ? FormatPercentage(snapshot.quota_estimate.blocked_percent) : L"";
    const auto populate_reset_text = [](Metric& metric)
    {
        if (!metric.available || !metric.has_reset_time || metric.reset_at_unix_seconds <= 0 || !metric.reset_time_text.empty())
            return;

        std::wstring reset_text;
        if (UnixSecondsToLocalText(metric.reset_at_unix_seconds, reset_text))
            metric.reset_time_text = reset_text;
    };
    populate_reset_text(snapshot.rolling_5h);
    populate_reset_text(snapshot.rolling_7d);
    populate_reset_text(snapshot.luna_reserve);
    populate_reset_text(snapshot.gpt_reserve);

    snapshot.value_5h_text = (snapshot.rolling_5h.available ? FormatPercentage(snapshot.rolling_5h.percentage) : L"--");
    snapshot.value_7d_text = (snapshot.rolling_7d.available ? FormatPercentage(snapshot.rolling_7d.percentage) : L"--");
    snapshot.value_luna_reserve_text = (snapshot.luna_reserve.available ? FormatPercentage(snapshot.luna_reserve.percentage) : L"--");
    snapshot.value_gpt_reserve_text = (snapshot.gpt_reserve.available ? FormatPercentage(snapshot.gpt_reserve.percentage) : L"--");
    snapshot.reset_5h_text = FormatShortResetText(snapshot.rolling_5h, CodexUsageWindow::Rolling5Hours);
    snapshot.reset_7d_text = FormatShortResetText(snapshot.rolling_7d, CodexUsageWindow::Rolling7Days);
    snapshot.reset_luna_reserve_text = FormatShortResetText(snapshot.luna_reserve, CodexUsageWindow::LunaReserve);
    snapshot.reset_gpt_reserve_text = FormatShortResetText(snapshot.gpt_reserve, CodexUsageWindow::GptReserve);

    if (!HasAvailableMetric(snapshot))
    {
        snapshot.tooltip_text = L"Codex usage limits unavailable";
        if (!snapshot.error_text.empty())
        {
            snapshot.tooltip_text += L"\n";
            snapshot.tooltip_text += snapshot.error_text;
        }
        return;
    }

    snapshot.tooltip_text = L"Codex usage limits";
    if (!snapshot.source_text.empty())
    {
        snapshot.tooltip_text += L"\nSource: ";
        snapshot.tooltip_text += snapshot.source_text;
    }
    if (snapshot.observed_at_unix_seconds > 0)
    {
        std::wstring observed_text;
        if (UnixSecondsToLocalText(snapshot.observed_at_unix_seconds, observed_text))
        {
            snapshot.tooltip_text += L"\nUpdated: ";
            snapshot.tooltip_text += observed_text;
        }
    }
    if (snapshot.is_degraded)
        snapshot.tooltip_text += L"\nStatus: cached; showing the last usable snapshot; retrying live updates";
    snapshot.tooltip_text += L"\n";
    snapshot.tooltip_text += BuildMetricTooltip(L"5h", snapshot.rolling_5h);
    snapshot.tooltip_text += L"\n";
    snapshot.tooltip_text += BuildMetricTooltip(L"7d", snapshot.rolling_7d);
    if (snapshot.quota_estimate.available)
    {
        const auto& estimate = snapshot.quota_estimate;
        wchar_t detail[256]{};
        if (estimate.estimated)
        {
            if (estimate.blocked_high_percent - estimate.blocked_low_percent >= 0.5)
                swprintf_s(detail, L"\n5h estimate before 7d reset: usable %.1f%%; limited by 7d %.1f%% (red, range %.1f%%~%.1f%%); multiplier %.2f; samples %zu",
                    estimate.usable_percent, estimate.blocked_percent,
                    estimate.blocked_low_percent, estimate.blocked_high_percent,
                    estimate.multiplier, estimate.sample_count);
            else
                swprintf_s(detail, L"\n5h estimate before 7d reset: usable %.1f%%; limited by 7d %.1f%% (red); multiplier %.2f; samples %zu",
                    estimate.usable_percent, estimate.blocked_percent, estimate.multiplier, estimate.sample_count);
        }
        else
            swprintf_s(detail, L"\n5h before 7d reset: usable 0%%; limited by exhausted 7d %.1f%% (red)", estimate.blocked_percent);
        snapshot.tooltip_text += detail;
    }
    if (snapshot.luna_reserve.available)
    {
        snapshot.tooltip_text += L"\n";
        snapshot.tooltip_text += BuildMetricTooltip(L"Luna Reserve", snapshot.luna_reserve);
    }
    if (snapshot.gpt_reserve.available)
    {
        snapshot.tooltip_text += L"\n";
        snapshot.tooltip_text += BuildMetricTooltip(L"GPT Reserve", snapshot.gpt_reserve);
    }
    if (!snapshot.error_text.empty())
    {
        snapshot.tooltip_text += L"\n";
        snapshot.tooltip_text += snapshot.error_text;
    }
}

bool CCodexUsageData::HasAvailableMetric(const Snapshot& snapshot)
{
    return
        snapshot.rolling_5h.available ||
        snapshot.rolling_7d.available ||
        snapshot.luna_reserve.available ||
        snapshot.gpt_reserve.available;
}
