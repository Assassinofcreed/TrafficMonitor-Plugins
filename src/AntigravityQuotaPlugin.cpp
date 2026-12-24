#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma warning(push)
#pragma warning(disable : 4100)
#include "PluginInterfaceV8.h"
#pragma warning(pop)
#include "GeminiQuotaEstimate.h"
#include "RoundedUsageBar.h"

namespace
{
enum class GeminiWindow
{
    Rolling5Hours,
    Weekly,
};

struct QuotaMetric
{
    bool available{false};
    double percentage{0.0};
    bool has_reset_time{false};
    long long reset_unix_seconds{0};
};

struct QuotaSnapshot
{
    GeminiQuotaEstimate quota_estimate;
    QuotaMetric rolling_5h;
    QuotaMetric weekly;
    long long observed_unix_seconds{0};
    std::wstring value_5h_text{L"--"};
    std::wstring value_7d_text{L"--"};
    std::wstring reset_5h_text{L"--"};
    std::wstring reset_7d_text{L"--"};
    std::wstring blocked_5h_text;
    std::wstring tooltip_text{L"Antigravity Gemini 额度加载中..."};
    std::wstring error_text;
};

GeminiQuotaObservation ToQuotaObservation(const QuotaSnapshot& snap)
{
    return {
        snap.rolling_5h.available && snap.weekly.available,
        snap.rolling_5h.percentage,
        snap.weekly.percentage,
        snap.rolling_5h.has_reset_time ? snap.rolling_5h.reset_unix_seconds : 0,
        snap.weekly.has_reset_time ? snap.weekly.reset_unix_seconds : 0,
    };
}

struct DrawColors
{
    COLORREF accent{};
    COLORREF track{};
    COLORREF border{};
    COLORREF text{};
};

std::atomic<unsigned long> g_label_text_color{RGB(255, 255, 255)};
std::atomic<unsigned long> g_value_text_color{RGB(255, 255, 255)};

DrawColors GetDrawColors(bool dark_mode)
{
    return dark_mode
        ? DrawColors{RGB(238, 238, 238), RGB(74, 74, 74), RGB(94, 94, 94), RGB(238, 238, 238)}
        : DrawColors{RGB(64, 64, 64), RGB(212, 212, 212), RGB(176, 176, 176), RGB(50, 50, 50)};
}

long long GetNowUnixSeconds()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    if (uli.QuadPart < 116444736000000000ULL)
        return 0;
    return static_cast<long long>((uli.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

bool ParseIso8601UtcToUnixSeconds(const std::string& iso, long long& out_unix)
{
    unsigned int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (sscanf_s(iso.c_str(), "%u-%u-%uT%u:%u:%u", &year, &month, &day, &hour, &minute, &second) != 6)
        return false;
    if (year < 1971)
        return false;

    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(year);
    st.wMonth = static_cast<WORD>(month);
    st.wDay = static_cast<WORD>(day);
    st.wHour = static_cast<WORD>(hour);
    st.wMinute = static_cast<WORD>(minute);
    st.wSecond = static_cast<WORD>(second);

    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft))
        return false;

    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    if (uli.QuadPart < 116444736000000000ULL)
        return false;

    out_unix = static_cast<long long>((uli.QuadPart - 116444736000000000ULL) / 10000000ULL);
    return out_unix > 0;
}

bool UnixSecondsToLocalSystemTime(long long unix_seconds, SYSTEMTIME& local_time)
{
    if (unix_seconds <= 0)
        return false;
    ULARGE_INTEGER value{};
    value.QuadPart = (static_cast<unsigned long long>(unix_seconds) + 11644473600ULL) * 10000000ULL;
    FILETIME ft{};
    ft.dwLowDateTime = value.LowPart;
    ft.dwHighDateTime = value.HighPart;

    SYSTEMTIME utc_time{};
    if (!FileTimeToSystemTime(&ft, &utc_time))
        return false;
    return SystemTimeToTzSpecificLocalTime(nullptr, &utc_time, &local_time) != FALSE;
}

std::wstring FormatLocalFullTime(long long unix_seconds)
{
    SYSTEMTIME lt{};
    if (!UnixSecondsToLocalSystemTime(unix_seconds, lt))
        return L"--";
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute);
    return buf;
}

std::wstring FormatPercentage(double value)
{
    const double clamped = std::clamp(value, 0.0, 100.0);
    const int rounded = static_cast<int>(std::round(clamped));
    wchar_t buf[16]{};
    swprintf_s(buf, L"%d%%", rounded);
    return buf;
}

std::wstring FormatShortResetText(const QuotaMetric& metric, GeminiWindow window)
{
    if (!metric.available || !metric.has_reset_time || metric.reset_unix_seconds <= 0)
        return L"--";

    SYSTEMTIME lt{};
    if (!UnixSecondsToLocalSystemTime(metric.reset_unix_seconds, lt))
        return L"--";

    wchar_t buf[32]{};
    if (window == GeminiWindow::Rolling5Hours)
    {
        swprintf_s(buf, L"%02u:%02u", static_cast<unsigned int>(lt.wHour), static_cast<unsigned int>(lt.wMinute));
    }
    else
    {
        swprintf_s(buf, L"%u\u6708%u\u65e5", static_cast<unsigned int>(lt.wMonth), static_cast<unsigned int>(lt.wDay));
    }
    return buf;
}

float GetUsageRatio(const QuotaMetric& metric)
{
    if (!metric.available)
        return 0.0f;
    return static_cast<float>(std::clamp(metric.percentage, 0.0, 100.0) / 100.0);
}

void FinalizeSnapshotTexts(QuotaSnapshot& snap)
{
    snap.value_5h_text = snap.rolling_5h.available ? FormatPercentage(snap.rolling_5h.percentage) : L"--";
    snap.value_7d_text = snap.weekly.available ? FormatPercentage(snap.weekly.percentage) : L"--";
    snap.reset_5h_text = FormatShortResetText(snap.rolling_5h, GeminiWindow::Rolling5Hours);
    snap.reset_7d_text = FormatShortResetText(snap.weekly, GeminiWindow::Weekly);
    snap.blocked_5h_text = (snap.quota_estimate.available && snap.quota_estimate.blocked_percent >= 0.5)
        ? FormatPercentage(snap.quota_estimate.blocked_percent)
        : std::wstring{};

    if (!snap.rolling_5h.available && !snap.weekly.available)
    {
        snap.tooltip_text = L"Antigravity Gemini 额度暂不可用";
        if (!snap.error_text.empty())
        {
            snap.tooltip_text += L"\n";
            snap.tooltip_text += snap.error_text;
        }
        return;
    }

    std::wstring tip = L"Antigravity Gemini 额度";
    if (snap.rolling_5h.available)
    {
        tip += L"\n5小时剩余: " + snap.value_5h_text;
        if (snap.rolling_5h.has_reset_time)
            tip += L" (重置: " + FormatLocalFullTime(snap.rolling_5h.reset_unix_seconds) + L")";
    }
    if (snap.weekly.available)
    {
        tip += L"\n每周剩余: " + snap.value_7d_text;
        if (snap.weekly.has_reset_time)
            tip += L" (重置: " + FormatLocalFullTime(snap.weekly.reset_unix_seconds) + L")";
    }
    if (snap.quota_estimate.available)
    {
        const auto& estimate = snap.quota_estimate;
        wchar_t detail[256]{};
        if (estimate.estimated)
        {
            if (estimate.blocked_high_percent - estimate.blocked_low_percent >= 0.5)
            {
                swprintf_s(
                    detail,
                    L"\n5小时受周限额估算: 可用 %.1f%%; 受限 %.1f%% (红, 区间 %.1f%%~%.1f%%); 倍率 %.2f; 样本 %zu",
                    estimate.usable_percent,
                    estimate.blocked_percent,
                    estimate.blocked_low_percent,
                    estimate.blocked_high_percent,
                    estimate.multiplier,
                    estimate.sample_count);
            }
            else
            {
                swprintf_s(
                    detail,
                    L"\n5小时受周限额估算: 可用 %.1f%%; 受限 %.1f%% (红); 倍率 %.2f; 样本 %zu",
                    estimate.usable_percent,
                    estimate.blocked_percent,
                    estimate.multiplier,
                    estimate.sample_count);
            }
        }
        else
        {
            swprintf_s(
                detail,
                L"\n5小时受周限额影响: 可用 0%%; 全部受限 %.1f%% (红)",
                estimate.blocked_percent);
        }
        tip += detail;
    }
    if (snap.observed_unix_seconds > 0)
    {
        tip += L"\n更新于: " + FormatLocalFullTime(snap.observed_unix_seconds);
    }
    snap.tooltip_text = std::move(tip);
}

bool ExtractBucketFromJson(const std::string& json, const char* bucket_id, QuotaMetric& out_metric)
{
    const std::string id_pattern = std::string("\"id\":\"") + bucket_id + "\"";
    const std::size_t id_pos = json.find(id_pattern);
    if (id_pos == std::string::npos)
        return false;

    const std::size_t obj_end = json.find('}', id_pos);
    if (obj_end == std::string::npos)
        return false;

    const std::string slice = json.substr(id_pos, obj_end - id_pos + 1);

    const std::string frac_key = "\"remaining_fraction\":";
    const std::size_t frac_pos = slice.find(frac_key);
    if (frac_pos == std::string::npos)
        return false;

    const char* num_start = slice.c_str() + frac_pos + frac_key.size();
    char* num_end = nullptr;
    const double fraction = std::strtod(num_start, &num_end);
    if (num_end == num_start || !std::isfinite(fraction))
        return false;

    out_metric.available = true;
    out_metric.percentage = std::clamp(fraction * 100.0, 0.0, 100.0);
    out_metric.has_reset_time = false;
    out_metric.reset_unix_seconds = 0;

    const std::string reset_key = "\"reset_time\":\"";
    const std::size_t reset_pos = slice.find(reset_key);
    if (reset_pos != std::string::npos)
    {
        const std::size_t val_start = reset_pos + reset_key.size();
        const std::size_t val_end = slice.find('"', val_start);
        if (val_end != std::string::npos && val_end > val_start)
        {
            long long unix_sec = 0;
            if (ParseIso8601UtcToUnixSeconds(slice.substr(val_start, val_end - val_start), unix_sec))
            {
                out_metric.has_reset_time = true;
                out_metric.reset_unix_seconds = unix_sec;
            }
        }
    }
    return true;
}

std::wstring GetEnvVarW(const wchar_t* name)
{
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0)
        return {};
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0)
        return {};
    value.resize(written);
    return value;
}

std::wstring ResolveAgyExecutablePath()
{
    const std::wstring local_app_data = GetEnvVarW(L"LOCALAPPDATA");
    if (!local_app_data.empty())
    {
        const std::wstring candidate = local_app_data + L"\\agy\\bin\\agy.exe";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
    }

    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"agy.exe", nullptr, MAX_PATH, found, nullptr) > 0)
        return found;

    return {};
}

std::wstring ReadSystemProxyUrl()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings",
            0,
            KEY_READ,
            &key) != ERROR_SUCCESS)
    {
        return {};
    }

    DWORD proxy_enable = 0;
    DWORD size = sizeof(proxy_enable);
    DWORD type = 0;
    const LSTATUS enable_status = RegQueryValueExW(
        key, L"ProxyEnable", nullptr, &type, reinterpret_cast<LPBYTE>(&proxy_enable), &size);

    std::wstring proxy_server;
    if (enable_status == ERROR_SUCCESS && type == REG_DWORD && proxy_enable != 0)
    {
        DWORD str_bytes = 0;
        if (RegQueryValueExW(key, L"ProxyServer", nullptr, &type, nullptr, &str_bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && str_bytes >= sizeof(wchar_t))
        {
            std::wstring raw(str_bytes / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(key, L"ProxyServer", nullptr, &type, reinterpret_cast<LPBYTE>(raw.data()), &str_bytes) == ERROR_SUCCESS)
            {
                const std::size_t nul = raw.find(L'\0');
                if (nul != std::wstring::npos)
                    raw.resize(nul);
                proxy_server = std::move(raw);
            }
        }
    }
    RegCloseKey(key);

    if (proxy_server.empty())
        return {};

    // Handle "http=...;https=..." or bare "127.0.0.1:7897"
    const std::size_t https_pos = proxy_server.find(L"https=");
    if (https_pos != std::wstring::npos)
    {
        const std::size_t start = https_pos + 6;
        const std::size_t end = proxy_server.find(L';', start);
        proxy_server = proxy_server.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
    }
    else if (proxy_server.find(L'=') != std::wstring::npos)
    {
        const std::size_t eq = proxy_server.find(L'=');
        const std::size_t end = proxy_server.find(L';', eq);
        proxy_server = proxy_server.substr(eq + 1, end == std::wstring::npos ? std::wstring::npos : end - eq - 1);
    }

    if (proxy_server.find(L"://") == std::wstring::npos)
        proxy_server = L"http://" + proxy_server;
    return proxy_server;
}

std::vector<wchar_t> BuildChildEnvironmentWithProxy(const std::wstring& proxy_url)
{
    if (proxy_url.empty())
        return {};

    LPWCH raw_env = GetEnvironmentStringsW();
    if (raw_env == nullptr)
        return {};

    std::vector<std::wstring> entries;
    bool has_http = false;
    bool has_https = false;
    const wchar_t* cursor = raw_env;
    while (*cursor != L'\0')
    {
        std::wstring entry(cursor);
        cursor += entry.size() + 1;
        if (_wcsnicmp(entry.c_str(), L"HTTP_PROXY=", 11) == 0)
        {
            if (entry.size() > 11)
                has_http = true;
            else
                continue;
        }
        else if (_wcsnicmp(entry.c_str(), L"HTTPS_PROXY=", 12) == 0)
        {
            if (entry.size() > 12)
                has_https = true;
            else
                continue;
        }
        entries.push_back(std::move(entry));
    }
    FreeEnvironmentStringsW(raw_env);

    if (!has_http)
        entries.push_back(L"HTTP_PROXY=" + proxy_url);
    if (!has_https)
        entries.push_back(L"HTTPS_PROXY=" + proxy_url);

    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        const std::size_t ea = a.find(L'=');
        const std::size_t eb = b.find(L'=');
        const std::wstring ka = (ea == std::wstring::npos) ? a : a.substr(0, ea);
        const std::wstring kb = (eb == std::wstring::npos) ? b : b.substr(0, eb);
        return _wcsicmp(ka.c_str(), kb.c_str()) < 0;
    });

    std::vector<wchar_t> block;
    for (const auto& entry : entries)
    {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool RunAgyUsageCommand(std::string& out_stdout, std::wstring& out_error)
{
    const std::wstring agy_path = ResolveAgyExecutablePath();
    if (agy_path.empty())
    {
        out_error = L"未找到 agy.exe";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0))
    {
        out_error = L"创建管道失败";
        return false;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_input = CreateFileW(
        L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;
    si.hStdInput = (nul_input != INVALID_HANDLE_VALUE) ? nul_input : GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmd = L"\"" + agy_path + L"\" -p \"/usage\" --output-format json --print-timeout 20s";
    std::vector<wchar_t> env_block = BuildChildEnvironmentWithProxy(ReadSystemProxyUrl());

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
        nullptr,
        cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | (env_block.empty() ? 0U : CREATE_UNICODE_ENVIRONMENT),
        env_block.empty() ? nullptr : env_block.data(),
        nullptr,
        &si,
        &pi);

    CloseHandle(write_pipe);
    if (nul_input != INVALID_HANDLE_VALUE)
        CloseHandle(nul_input);

    if (!created)
    {
        CloseHandle(read_pipe);
        out_error = L"启动 agy.exe 失败";
        return false;
    }

    out_stdout.clear();
    char buffer[4096];
    DWORD bytes_read = 0;
    while (ReadFile(read_pipe, buffer, sizeof(buffer), &bytes_read, nullptr) && bytes_read > 0)
    {
        out_stdout.append(buffer, bytes_read);
        if (out_stdout.size() > 256 * 1024)
            break;
    }
    CloseHandle(read_pipe);

    const DWORD wait_result = WaitForSingleObject(pi.hProcess, 25000);
    DWORD exit_code = 1;
    if (wait_result == WAIT_TIMEOUT)
    {
        TerminateProcess(pi.hProcess, 1);
        out_error = L"查询超时";
    }
    else
    {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (wait_result == WAIT_TIMEOUT)
        return false;
    if (exit_code != 0)
    {
        out_error = L"agy 返回错误码 " + std::to_wstring(exit_code);
        return false;
    }
    return true;
}

std::wstring GetCacheFilePath()
{
    const std::wstring local_app_data = GetEnvVarW(L"LOCALAPPDATA");
    if (local_app_data.empty())
        return {};
    const std::wstring dir = local_app_data + L"\\trafficmonitor-antigravity-quota-plugin";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\quota.cache";
}

void SaveCache(const QuotaSnapshot& snap, const GeminiQuotaPersistedState& state)
{
    const std::wstring path = GetCacheFilePath();
    if (path.empty())
        return;
    std::ofstream out(path.c_str(), std::ios::trunc);
    if (!out)
        return;
    out << std::setprecision(15)
        << snap.observed_unix_seconds << "\n"
        << (snap.rolling_5h.available ? 1 : 0) << " " << snap.rolling_5h.percentage << " "
        << (snap.rolling_5h.has_reset_time ? 1 : 0) << " " << snap.rolling_5h.reset_unix_seconds << "\n"
        << (snap.weekly.available ? 1 : 0) << " " << snap.weekly.percentage << " "
        << (snap.weekly.has_reset_time ? 1 : 0) << " " << snap.weekly.reset_unix_seconds << "\n";
    if (state.valid && state.week_reset > 0)
    {
        out << "CAL v1 " << state.week_reset << " "
            << (state.has_previous ? 1 : 0) << " "
            << (state.previous.available ? 1 : 0) << " "
            << state.previous.five_hour << " " << state.previous.weekly << " "
            << state.previous.five_hour_reset << " " << state.previous.weekly_reset << " "
            << state.samples.size() << "\n";
        for (const GeminiQuotaSample& sample : state.samples)
            out << sample.delta_5h << " " << sample.delta_7d << "\n";
    }
}

bool LoadCache(QuotaSnapshot& snap, GeminiQuotaPersistedState& out_state)
{
    out_state = GeminiQuotaPersistedState{};
    const std::wstring path = GetCacheFilePath();
    if (path.empty())
        return false;
    std::ifstream in(path.c_str());
    if (!in)
        return false;

    int a5 = 0, r5 = 0, a7 = 0, r7 = 0;
    if (!(in >> snap.observed_unix_seconds
             >> a5 >> snap.rolling_5h.percentage >> r5 >> snap.rolling_5h.reset_unix_seconds
             >> a7 >> snap.weekly.percentage >> r7 >> snap.weekly.reset_unix_seconds))
    {
        return false;
    }
    snap.rolling_5h.available = (a5 != 0);
    snap.rolling_5h.has_reset_time = (r5 != 0);
    snap.weekly.available = (a7 != 0);
    snap.weekly.has_reset_time = (r7 != 0);

    std::string tag, version;
    if ((in >> tag >> version) && tag == "CAL" && version == "v1")
    {
        GeminiQuotaPersistedState state;
        int has_prev = 0, prev_avail = 0;
        std::size_t sample_count = 0;
        if (in >> state.week_reset
               >> has_prev >> prev_avail
               >> state.previous.five_hour >> state.previous.weekly
               >> state.previous.five_hour_reset >> state.previous.weekly_reset
               >> sample_count)
        {
            state.valid = (state.week_reset > 0);
            state.has_previous = (has_prev != 0);
            state.previous.available = (prev_avail != 0);
            sample_count = (std::min)(sample_count, GeminiQuotaEstimator::kMaxSamples);
            state.samples.reserve(sample_count);
            for (std::size_t i = 0; i < sample_count; ++i)
            {
                GeminiQuotaSample sample;
                if (!(in >> sample.delta_5h >> sample.delta_7d))
                    break;
                state.samples.push_back(sample);
            }
            if (state.valid)
                out_state = std::move(state);
        }
    }

    FinalizeSnapshotTexts(snap);
    return snap.rolling_5h.available || snap.weekly.available;
}

class GeminiQuotaService
{
public:
    GeminiQuotaService()
    {
        QuotaSnapshot cached;
        GeminiQuotaPersistedState state;
        if (LoadCache(cached, state))
        {
            const long long now = GetNowUnixSeconds();
            std::lock_guard<std::mutex> lock(mutex_);
            if (cached.weekly.available && cached.weekly.has_reset_time)
            {
                estimator_.ImportState(state, cached.weekly.reset_unix_seconds, now);
                cached.quota_estimate = estimator_.Estimate(ToQuotaObservation(cached), now);
                FinalizeSnapshotTexts(cached);
            }
            snapshot_ = std::move(cached);
        }
    }

    ~GeminiQuotaService()
    {
        Stop();
    }

    void EnsureStarted()
    {
        bool expected = false;
        if (!started_.compare_exchange_strong(expected, true))
            return;

        stop_requested_.store(false);
        worker_ = std::thread([this]() { WorkerLoop(); });
    }

    void Stop()
    {
        if (!started_.exchange(false))
            return;
        stop_requested_.store(true);
        if (worker_.joinable())
            worker_.join();
    }

    QuotaSnapshot GetSnapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return snapshot_;
    }

    QuotaSnapshot GetDisplaySnapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        QuotaSnapshot snapshot = snapshot_;
        snapshot.quota_estimate = estimator_.Estimate(ToQuotaObservation(snapshot), GetNowUnixSeconds());
        FinalizeSnapshotTexts(snapshot);
        return snapshot;
    }

private:
    void WorkerLoop()
    {
        constexpr int kSuccessIntervalSeconds = 60;
        constexpr int kRetryIntervalSeconds = 20;

        while (!stop_requested_.load())
        {
            const bool ok = RefreshOnce();
            const int sleep_seconds = ok ? kSuccessIntervalSeconds : kRetryIntervalSeconds;
            for (int i = 0; i < sleep_seconds * 4 && !stop_requested_.load(); ++i)
            {
                Sleep(250);
            }
        }
    }

    bool RefreshOnce()
    {
        for (int attempt = 0; attempt < 2 && !stop_requested_.load(); ++attempt)
        {
            std::string output;
            std::wstring error;
            if (!RunAgyUsageCommand(output, error))
            {
                if (attempt == 0 && !stop_requested_.load())
                {
                    Sleep(1000);
                    continue;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                estimator_.Pause();
                snapshot_.error_text = error;
                if (!snapshot_.rolling_5h.available && !snapshot_.weekly.available)
                    FinalizeSnapshotTexts(snapshot_);
                return false;
            }

            QuotaSnapshot next;
            const bool got_5h = ExtractBucketFromJson(output, "gemini-5h", next.rolling_5h);
            const bool got_7d = ExtractBucketFromJson(output, "gemini-weekly", next.weekly);
            if (!got_5h && !got_7d)
            {
                if (attempt == 0 && !stop_requested_.load())
                {
                    Sleep(1000);
                    continue;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                estimator_.Pause();
                snapshot_.error_text = L"未解析到 Gemini 额度字段";
                if (!snapshot_.rolling_5h.available && !snapshot_.weekly.available)
                    FinalizeSnapshotTexts(snapshot_);
                return false;
            }

            next.observed_unix_seconds = GetNowUnixSeconds();
            GeminiQuotaPersistedState persisted_state;
            QuotaSnapshot cache_copy = next;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                const GeminiQuotaObservation obs = ToQuotaObservation(next);
                estimator_.Observe(obs, next.observed_unix_seconds);
                next.quota_estimate = estimator_.Estimate(obs, next.observed_unix_seconds);
                persisted_state = estimator_.ExportState();
                FinalizeSnapshotTexts(next);
                snapshot_ = std::move(next);
            }
            SaveCache(cache_copy, persisted_state);
            return true;
        }
        return false;
    }

    mutable std::mutex mutex_;
    QuotaSnapshot snapshot_;
    GeminiQuotaEstimator estimator_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
    std::thread worker_;
};

GeminiQuotaService g_quota_service;

int MeasureGdiTextWidth(HDC dc, const wchar_t* text)
{
    if (dc == nullptr || text == nullptr || *text == L'\0')
        return 0;
    SIZE size{};
    if (!GetTextExtentPoint32W(dc, text, static_cast<int>(std::wcslen(text)), &size))
        return 0;
    return size.cx;
}

double BlockedBarRatio(const QuotaSnapshot& snap, GeminiWindow window)
{
    if (window != GeminiWindow::Rolling5Hours || !snap.quota_estimate.available || snap.quota_estimate.blocked_percent < 0.5)
        return 0.0;
    return std::clamp(snap.quota_estimate.blocked_percent / 100.0, 0.0, 1.0);
}

constexpr COLORREF GetBlockedColor(bool dark_mode)
{
    return dark_mode ? RGB(255, 90, 90) : RGB(220, 38, 38);
}

class GeminiQuotaItem final : public IPluginItem
{
public:
    explicit GeminiQuotaItem(GeminiWindow window) : window_(window) {}

    const wchar_t* GetItemName() const override
    {
        return window_ == GeminiWindow::Rolling5Hours ? L"Gemini 5h" : L"Gemini 7d";
    }

    const wchar_t* GetItemId() const override
    {
        return window_ == GeminiWindow::Rolling5Hours ? L"AntigravityGemini5Hours" : L"AntigravityGemini7Days";
    }

    const wchar_t* GetItemLableText() const override
    {
        return window_ == GeminiWindow::Rolling5Hours ? L"G5h" : L"G7d";
    }

    const wchar_t* GetItemValueText() const override
    {
        const auto snap = g_quota_service.GetSnapshot();
        value_cache_ = (window_ == GeminiWindow::Rolling5Hours ? snap.value_5h_text : snap.value_7d_text);
        return value_cache_.c_str();
    }

    const wchar_t* GetItemValueSampleText() const override
    {
        return L"99.9%";
    }

    bool IsCustomDraw() const override { return true; }

    int GetItemWidth() const override { return 210; }

    int GetItemWidthEx(void* hDC) const override
    {
        HDC dc = static_cast<HDC>(hDC);
        if (dc == nullptr)
            return GetItemWidth();

        constexpr int label_bar_gap = 6;
        constexpr int bar_value_gap = 6;
        constexpr int value_reset_gap = 8;
        constexpr int text_slot_extra = 4;
        constexpr int measurement_safety = 16;
        constexpr int bar_width = 43;

        const int label_slot_width = (std::max)(MeasureGdiTextWidth(dc, L"G5h"), MeasureGdiTextWidth(dc, L"G7d")) + text_slot_extra;
        const int value_slot_width = MeasureGdiTextWidth(dc, GetItemValueSampleText()) + text_slot_extra;
        const int reset_slot_width = (std::max)(
            MeasureGdiTextWidth(dc, L"99.9%"),
            (std::max)(MeasureGdiTextWidth(dc, L"00:00"), MeasureGdiTextWidth(dc, L"12\u670831\u65e5"))) + text_slot_extra;
        return label_slot_width + label_bar_gap + bar_width + bar_value_gap + value_slot_width + value_reset_gap + reset_slot_width + measurement_safety;
    }

    void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) override
    {
        HDC dc = static_cast<HDC>(hDC);
        if (dc == nullptr || w <= 0 || h <= 0)
            return;

        const auto snap = g_quota_service.GetDisplaySnapshot();
        const QuotaMetric& metric = (window_ == GeminiWindow::Rolling5Hours ? snap.rolling_5h : snap.weekly);
        const std::wstring& value_text = (window_ == GeminiWindow::Rolling5Hours ? snap.value_5h_text : snap.value_7d_text);
        const bool show_blocked = (window_ == GeminiWindow::Rolling5Hours && !snap.blocked_5h_text.empty());
        const std::wstring& reset_text = show_blocked
            ? snap.blocked_5h_text
            : (window_ == GeminiWindow::Rolling5Hours ? snap.reset_5h_text : snap.reset_7d_text);
        const wchar_t* label_text = GetItemLableText();
        const DrawColors colors = GetDrawColors(dark_mode);
        const COLORREF blocked_color = GetBlockedColor(dark_mode);

        constexpr int label_bar_gap = 6;
        constexpr int bar_value_gap = 6;
        constexpr int value_reset_gap = 8;
        constexpr int text_slot_extra = 4;
        constexpr int bar_target_width = 43;
        const int bar_height = (h >= 16 ? 6 : 4);

        const int label_slot_width = (std::max)(MeasureGdiTextWidth(dc, L"G5h"), MeasureGdiTextWidth(dc, L"G7d")) + text_slot_extra;
        const int value_slot_width = (std::max)(MeasureGdiTextWidth(dc, value_text.c_str()), MeasureGdiTextWidth(dc, GetItemValueSampleText())) + text_slot_extra;
        const int reset_slot_width = (std::max)(
            MeasureGdiTextWidth(dc, reset_text.c_str()),
            (std::max)(
                MeasureGdiTextWidth(dc, L"99.9%"),
                (std::max)(MeasureGdiTextWidth(dc, L"00:00"), MeasureGdiTextWidth(dc, L"12\u670831\u65e5")))) + text_slot_extra;
        const int bar_left = x + label_slot_width + label_bar_gap;
        const int available_bar_width = (std::max)(0, x + w - bar_left - bar_value_gap - value_slot_width - value_reset_gap - reset_slot_width);
        const int bar_width = (std::min)(bar_target_width, available_bar_width);
        const int value_left = bar_left + bar_width + bar_value_gap;
        const int reset_left = value_left + value_slot_width + value_reset_gap;
        const int bar_top = y + (h / 2) - (bar_height / 2);
        const double fill_ratio = GetUsageRatio(metric);
        const double blocked_ratio = BlockedBarRatio(snap, window_);

        RECT label_rect{x, y, x + label_slot_width, y + h};
        RECT value_rect{value_left, y, value_left + value_slot_width, y + h};
        RECT reset_rect{reset_left, y, reset_left + reset_slot_width, y + h};

        const int old_bk_mode = SetBkMode(dc, TRANSPARENT);
        const COLORREF old_text_color = GetTextColor(dc);

        SetTextColor(dc, g_label_text_color.load());
        DrawTextW(dc, label_text, -1, &label_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

        if (HICON bar = rounded_bar_.GetFractional(bar_width, bar_height, fill_ratio, blocked_ratio, colors.track, colors.accent, colors.border, blocked_color))
            DrawIconEx(dc, bar_left, bar_top, bar, bar_width, bar_height, 0, nullptr, DI_NORMAL);

        SetTextColor(dc, g_value_text_color.load());
        DrawTextW(dc, value_text.c_str(), -1, &value_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

        SetTextColor(dc, show_blocked ? blocked_color : g_label_text_color.load());
        DrawTextW(dc, reset_text.c_str(), -1, &reset_rect, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

        SetTextColor(dc, old_text_color);
        SetBkMode(dc, old_bk_mode);
    }

    bool DrawItemEx(IPluginDrawer* pDrawer, int x, int y, int w, int h, bool dark_mode) override
    {
        if (pDrawer == nullptr || w <= 0 || h <= 0)
            return false;

        const auto snap = g_quota_service.GetDisplaySnapshot();
        const QuotaMetric& metric = (window_ == GeminiWindow::Rolling5Hours ? snap.rolling_5h : snap.weekly);
        const std::wstring& value_text = (window_ == GeminiWindow::Rolling5Hours ? snap.value_5h_text : snap.value_7d_text);
        const bool show_blocked = (window_ == GeminiWindow::Rolling5Hours && !snap.blocked_5h_text.empty());
        const std::wstring& reset_text = show_blocked
            ? snap.blocked_5h_text
            : (window_ == GeminiWindow::Rolling5Hours ? snap.reset_5h_text : snap.reset_7d_text);
        const wchar_t* label_text = GetItemLableText();
        const DrawColors colors = GetDrawColors(dark_mode);
        const COLORREF blocked_color = GetBlockedColor(dark_mode);

        auto text_width = [pDrawer](const wchar_t* text)
        {
            int tw = 0, th = 0;
            pDrawer->GetTextExtent(text, tw, th);
            return tw;
        };

        constexpr int label_bar_gap = 6;
        constexpr int bar_value_gap = 6;
        constexpr int value_reset_gap = 8;
        constexpr int text_slot_inset = 2;
        constexpr int text_slot_extra = 4;
        constexpr int bar_target_width = 43;
        const int bar_height = (h >= 16 ? 6 : 4);

        const int label_slot_width = (std::max)(text_width(L"G5h"), text_width(L"G7d")) + text_slot_extra;
        const int value_slot_width = (std::max)(text_width(value_text.c_str()), text_width(GetItemValueSampleText())) + text_slot_extra;
        const int reset_slot_width = (std::max)(
            text_width(reset_text.c_str()),
            (std::max)(
                text_width(L"99.9%"),
                (std::max)(text_width(L"00:00"), text_width(L"12\u670831\u65e5")))) + text_slot_extra;
        const int label_left = x;
        const int bar_left = label_left + label_slot_width + label_bar_gap;
        const int available_bar_width = (std::max)(0, x + w - bar_left - bar_value_gap - value_slot_width - value_reset_gap - reset_slot_width);
        const int bar_width = (std::min)(bar_target_width, available_bar_width);
        const int value_left = bar_left + bar_width + bar_value_gap;
        const int reset_left = value_left + value_slot_width + value_reset_gap;
        const int bar_top = y + (h / 2) - (bar_height / 2);
        const double fill_ratio = GetUsageRatio(metric);
        const double blocked_ratio = BlockedBarRatio(snap, window_);

        pDrawer->DrawWindowText(label_left + text_slot_inset, y, label_slot_width - text_slot_inset, h, label_text, g_label_text_color.load(), IPluginDrawer::LEFT);
        if (HICON bar = rounded_bar_.GetFractional(bar_width, bar_height, fill_ratio, blocked_ratio, colors.track, colors.accent, colors.border, blocked_color))
            pDrawer->DrawIcon(bar, bar_left, bar_top, bar_width, bar_height);
        pDrawer->DrawWindowText(value_left, y, value_slot_width - text_slot_inset, h, value_text.c_str(), g_value_text_color.load(), IPluginDrawer::LEFT);
        pDrawer->DrawWindowText(reset_left + text_slot_inset, y, reset_slot_width - text_slot_inset, h, reset_text.c_str(), show_blocked ? blocked_color : g_label_text_color.load(), IPluginDrawer::LEFT);
        return true;
    }

private:
    GeminiWindow window_;
    mutable std::wstring value_cache_{L"--"};
    RoundedUsageBar rounded_bar_;
};

class AntigravityQuotaPlugin final : public ITMPlugin
{
public:
    IPluginItem* GetItem(int index) override
    {
        switch (index)
        {
        case 0:
            return &five_hour_item_;
        case 1:
            return &weekly_item_;
        default:
            return nullptr;
        }
    }

    void OnInitialize(ITrafficMonitor*) override
    {
        g_quota_service.EnsureStarted();
    }

    void DataRequired() override
    {
        g_quota_service.EnsureStarted();
    }

    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override
    {
        if (data == nullptr)
            return;
        const unsigned long color = wcstoul(data, nullptr, 10);
        if (index == EI_LABEL_TEXT_COLOR)
            g_label_text_color.store(color);
        else if (index == EI_VALUE_TEXT_COLOR)
            g_value_text_color.store(color);
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override
    {
        switch (index)
        {
        case TMI_NAME:
            return L"Antigravity Gemini 额度";
        case TMI_DESCRIPTION:
            return L"实时显示 Antigravity 的 Gemini 5小时与每周剩余额度。";
        case TMI_AUTHOR:
            return L"TrafficMonitor Disk Space Plugin contributors";
        case TMI_COPYRIGHT:
            return L"Copyright (c) 2026";
        case TMI_VERSION:
            return L"1.0.0";
        case TMI_URL:
            return L"";
        default:
            return L"";
        }
    }

    const wchar_t* GetTooltipInfo() override
    {
        tooltip_cache_ = g_quota_service.GetDisplaySnapshot().tooltip_text;
        return tooltip_cache_.c_str();
    }

private:
    GeminiQuotaItem five_hour_item_{GeminiWindow::Rolling5Hours};
    GeminiQuotaItem weekly_item_{GeminiWindow::Weekly};
    std::wstring tooltip_cache_;
};

AntigravityQuotaPlugin g_plugin;
} // namespace

#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:TMPluginGetInstance=_TMPluginGetInstance")
#define TM_PLUGIN_EXPORT
#else
#define TM_PLUGIN_EXPORT __declspec(dllexport)
#endif

extern "C" TM_PLUGIN_EXPORT ITMPlugin* TMPluginGetInstance()
{
    return &g_plugin;
}

#undef TM_PLUGIN_EXPORT
