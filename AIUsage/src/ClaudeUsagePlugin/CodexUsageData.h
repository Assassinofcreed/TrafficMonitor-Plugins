#pragma once

#include "CodexQuotaEstimate.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

enum class CodexUsageWindow
{
    Rolling5Hours,
    Rolling7Days,
    LunaReserve,
    GptReserve,
};

class CCodexAppServerClient;

class CCodexUsageData
{
#ifdef CODEX_USAGE_TESTING
    friend struct CodexUsageRetentionTestAccess;
#endif
public:
    struct Metric
    {
        bool available{};
        double percentage{};
        bool has_window_minutes{};
        long long window_minutes{};
        bool has_reset_time{};
        long long reset_at_unix_seconds{};
        std::wstring reset_time_text;
        long long observed_at_unix_seconds{};
        bool is_cached{};
    };

public:
    static CCodexUsageData& Instance();

    ~CCodexUsageData();

    void RefreshIfNeeded();
    const std::wstring& GetValueText(CodexUsageWindow window) const;
    const std::wstring& GetResetText(CodexUsageWindow window) const;
    const Metric& GetMetric(CodexUsageWindow window) const;
    const std::wstring& GetTooltipText() const;

public:
    struct Snapshot
    {
        CodexQuotaEstimate quota_estimate;
        std::wstring blocked_5h_text;
        Metric rolling_5h;
        Metric rolling_7d;
        Metric luna_reserve;
        Metric gpt_reserve;
        bool has_declared_window{};
        std::wstring value_5h_text{ L"--" };
        std::wstring value_7d_text{ L"--" };
        std::wstring value_luna_reserve_text{ L"--" };
        std::wstring value_gpt_reserve_text{ L"--" };
        std::wstring reset_5h_text{ L"--" };
        std::wstring reset_7d_text{ L"--" };
        std::wstring reset_luna_reserve_text{ L"--" };
        std::wstring reset_gpt_reserve_text{ L"--" };
        std::wstring tooltip_text{ L"Codex usage limits unavailable" };
        std::wstring error_text;
        std::wstring source_text;
        bool is_live{};
        bool has_fresh_session_event{};
        bool is_degraded{};
        unsigned long long observed_tick{};
        long long observed_at_unix_seconds{};
    };

    Snapshot GetDisplaySnapshot() const;

private:
    struct CachedSessionFile
    {
        bool initialized{};
        unsigned long long file_size{};
        unsigned long long last_write_time{};
        bool found{};
        std::string pending_line;
        std::string current_model;
        std::string standard_event_timestamp;
        std::string luna_event_timestamp;
        std::string gpt_event_timestamp;
        std::string event_timestamp;
        bool has_event_unix_seconds{};
        long long event_unix_seconds{};
        Snapshot snapshot;
    };

    CCodexUsageData();

    bool Refresh();
    bool SynchronizeAccount();
    void SaveQuotaCacheLocked();
    void SaveQuotaCalLocked();
    void RefreshWorker();
    bool LoadFromStore(Snapshot& snapshot);
    bool LoadFromLiveUsage(Snapshot& snapshot);
    bool LoadFromSessionJsonlStore(const std::wstring& store_dir, Snapshot& snapshot);
    bool UpdateSessionFileCache(
        const std::wstring& path,
        unsigned long long file_size,
        unsigned long long last_write_time,
        CachedSessionFile& state);
    static void FinalizeSnapshot(Snapshot& snapshot);
    static bool HasAvailableMetric(const Snapshot& snapshot);

private:
    mutable std::mutex m_state_mutex;
    Snapshot m_snapshot;
    CodexQuotaEstimator m_quota_estimator;
    unsigned long long m_account_generation{};
    unsigned long long m_last_refresh_tick{};
    bool m_last_refresh_succeeded{};
    bool m_refresh_in_progress{};
    std::thread m_refresh_thread;
    std::unique_ptr<CCodexAppServerClient> m_app_server_client;
    std::wstring m_codex_home;
    std::string m_account_scope;
    std::wstring m_cached_sessions_dir;
    std::map<std::wstring, CachedSessionFile> m_session_file_cache;
};

#define g_codex_usage_data CCodexUsageData::Instance()
