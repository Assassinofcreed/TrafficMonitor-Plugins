#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <windows.h>

class CCodexAppServerClient final
{
#ifdef CODEX_USAGE_TESTING
    friend struct CodexAppServerClientTestAccess;
#endif
public:
    CCodexAppServerClient();
    ~CCodexAppServerClient();

    bool ReadRateLimits(std::string& response, std::wstring& error_text);
    bool HasPendingRateLimitsUpdate() const;
    bool ConsumeAccountChanged();
    bool ConsumeLoggedOut();
    void Shutdown();

private:
    struct PendingResponse
    {
        bool completed{};
        bool succeeded{};
        std::string response;
        std::wstring error_text;
        std::condition_variable condition;
    };

    bool EnsureStarted(std::wstring& error_text);
    bool StartProcess(std::wstring& error_text);
    bool SendRequest(
        const std::string& message,
        long long request_id,
        std::string& response,
        std::wstring& error_text,
        unsigned long timeout_ms);
    bool SendNotification(const std::string& message);
    bool WriteLine(const std::string& message);
    long long NextRequestId();
    void ReaderLoop();
    void HandleLine(const std::string& line);
    void StopProcess();
    void FailPendingRequestsLocked(const std::wstring& error_text);

    static std::wstring FindCodexExecutable();
    static std::wstring QuoteCommandLineArgument(const std::wstring& value);
    static bool ExtractJsonId(const std::string& json, long long& id);
    static bool ExtractJsonString(const std::string& json, const char* key, std::string& value);
    static std::wstring ErrorForResponse(const std::string& json);

private:
    mutable std::mutex m_state_mutex;
    std::mutex m_write_mutex;
    std::map<long long, std::shared_ptr<PendingResponse>> m_pending_requests;
    HANDLE m_process_handle{};
    HANDLE m_stdin_write{};
    HANDLE m_stdout_read{};
    HANDLE m_job_handle{};
    bool m_started{};
    bool m_initialized{};
    bool m_stopping{};
    long long m_next_request_id{ 1 };
    std::thread m_reader_thread;
    std::atomic<bool> m_rate_limits_update{};
    std::atomic<bool> m_account_changed{};
    std::atomic<bool> m_logged_out{};
    unsigned int m_consecutive_timeouts{};
};
