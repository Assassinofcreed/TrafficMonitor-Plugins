#include "pch.h"
#include "CodexAppServerClient.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <vector>

namespace
{
constexpr unsigned long APP_SERVER_INITIALIZE_TIMEOUT_MS = 5000UL;
constexpr unsigned long APP_SERVER_REQUEST_TIMEOUT_MS = 30000UL;
constexpr size_t MAX_APP_SERVER_LINE_BYTES = 2ULL * 1024ULL * 1024ULL;

std::wstring GetEnvironmentValue(const wchar_t* name)
{
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0)
        return std::wstring();

    std::wstring value(static_cast<size_t>(required), L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, &value[0], required);
    if (copied == 0 || copied >= required)
        return std::wstring();
    value.resize(copied);
    return value;
}

bool IsFile(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring FormatErrorCode(DWORD error_code)
{
    return L" (Win32 error " + std::to_wstring(static_cast<unsigned long long>(error_code)) + L")";
}

size_t SkipJsonWhitespace(const std::string& json, size_t position)
{
    while (position < json.size())
    {
        const unsigned char ch = static_cast<unsigned char>(json[position]);
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            break;
        ++position;
    }
    return position;
}

bool DecodeJsonString(const std::string& json, size_t position, std::string& value, size_t& end_position)
{
    if (position >= json.size() || json[position] != '"')
        return false;

    value.clear();
    bool escaped = false;
    for (++position; position < json.size(); ++position)
    {
        const char ch = json[position];
        if (escaped)
        {
            // Property names and method names in the App Server protocol are
            // ASCII. Keep the same escaped byte for non-ASCII escape forms;
            // it is only used for member matching below.
            value.push_back(ch);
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
            end_position = position + 1;
            return true;
        }
        if (static_cast<unsigned char>(ch) < 0x20)
            return false;
        value.push_back(ch);
    }
    return false;
}

size_t SkipJsonValue(const std::string& json, size_t position)
{
    position = SkipJsonWhitespace(json, position);
    if (position >= json.size())
        return std::string::npos;

    if (json[position] == '"')
    {
        std::string ignored;
        size_t end_position{};
        return DecodeJsonString(json, position, ignored, end_position) ? end_position : std::string::npos;
    }

    const char open_char = json[position];
    const char close_char = open_char == '{' ? '}' : (open_char == '[' ? ']' : '\0');
    if (close_char != '\0')
    {
        int depth = 0;
        bool in_string = false;
        bool escaped = false;
        for (size_t index = position; index < json.size(); ++index)
        {
            const char ch = json[index];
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
            else if (ch == close_char && --depth == 0)
                return index + 1;
        }
        return std::string::npos;
    }

    size_t end_position = position;
    while (end_position < json.size() && json[end_position] != ',' && json[end_position] != '}' && json[end_position] != ']')
        ++end_position;
    return end_position;
}

bool FindTopLevelJsonProperty(const std::string& json, const char* key, size_t& value_position)
{
    size_t position = SkipJsonWhitespace(json, 0);
    if (position >= json.size() || json[position] != '{')
        return false;

    ++position;
    while (position < json.size())
    {
        position = SkipJsonWhitespace(json, position);
        if (position >= json.size() || json[position] == '}')
            return false;
        if (json[position] == ',')
        {
            ++position;
            position = SkipJsonWhitespace(json, position);
        }

        std::string member_name;
        size_t after_name{};
        if (!DecodeJsonString(json, position, member_name, after_name))
            return false;
        position = SkipJsonWhitespace(json, after_name);
        if (position >= json.size() || json[position] != ':')
            return false;
        position = SkipJsonWhitespace(json, position + 1);
        if (position >= json.size())
            return false;

        if (member_name == key)
        {
            value_position = position;
            return true;
        }

        position = SkipJsonValue(json, position);
        if (position == std::string::npos)
            return false;

        position = SkipJsonWhitespace(json, position);
        if (position < json.size() && json[position] == ',')
        {
            ++position;
            continue;
        }
        if (position >= json.size() || json[position] != '}')
            return false;
        return false;
    }
    return false;
}
}

CCodexAppServerClient::CCodexAppServerClient() = default;

CCodexAppServerClient::~CCodexAppServerClient()
{
    Shutdown();
}

bool CCodexAppServerClient::HasPendingRateLimitsUpdate() const
{
    return m_rate_limits_update.load();
}

bool CCodexAppServerClient::ConsumeAccountChanged()
{
    return m_account_changed.exchange(false);
}

bool CCodexAppServerClient::ConsumeLoggedOut()
{
    return m_logged_out.exchange(false);
}

long long CCodexAppServerClient::NextRequestId()
{
    std::lock_guard<std::mutex> lock(m_state_mutex);
    return m_next_request_id++;
}

std::wstring CCodexAppServerClient::QuoteCommandLineArgument(const std::wstring& value)
{
    std::wstring quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back(L'"');

    size_t backslashes = 0;
    for (const wchar_t ch : value)
    {
        if (ch == L'\\')
        {
            ++backslashes;
            continue;
        }

        if (ch == L'"')
        {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }

        if (backslashes != 0)
        {
            quoted.append(backslashes, L'\\');
            backslashes = 0;
        }
        quoted.push_back(ch);
    }

    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

std::wstring CCodexAppServerClient::FindCodexExecutable()
{
    const std::wstring configured = GetEnvironmentValue(L"CODEX_CLI_PATH");
    if (!configured.empty() && IsFile(configured))
        return configured;

    DWORD required = SearchPathW(nullptr, L"codex.exe", nullptr, 0, nullptr, nullptr);
    if (required != 0)
    {
        std::vector<wchar_t> buffer(static_cast<size_t>(required) + 1, L'\0');
        const DWORD copied = SearchPathW(
            nullptr,
            L"codex.exe",
            nullptr,
            static_cast<DWORD>(buffer.size()),
            buffer.data(),
            nullptr);
        if (copied != 0 && copied < buffer.size())
            return std::wstring(buffer.data(), copied);
    }

    const std::wstring local_app_data = GetEnvironmentValue(L"LOCALAPPDATA");
    std::wstring newest_desktop_executable;
    FILETIME newest_desktop_time{};
    if (!local_app_data.empty())
    {
        const std::wstring root = local_app_data + L"\\OpenAI\\Codex\\bin";
        const std::wstring pattern = root + L"\\*";
        WIN32_FIND_DATAW entry{};
        HANDLE find_handle = FindFirstFileW(pattern.c_str(), &entry);
        if (find_handle != INVALID_HANDLE_VALUE)
        {
            do
            {
                if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                    wcscmp(entry.cFileName, L".") == 0 ||
                    wcscmp(entry.cFileName, L"..") == 0)
                {
                    continue;
                }

                const std::wstring candidate = root + L"\\" + entry.cFileName + L"\\codex.exe";
                WIN32_FILE_ATTRIBUTE_DATA attributes{};
                if (!IsFile(candidate) || !GetFileAttributesExW(candidate.c_str(), GetFileExInfoStandard, &attributes))
                    continue;

                if (newest_desktop_executable.empty() ||
                    CompareFileTime(&attributes.ftLastWriteTime, &newest_desktop_time) > 0)
                {
                    newest_desktop_executable = candidate;
                    newest_desktop_time = attributes.ftLastWriteTime;
                }
            }
            while (FindNextFileW(find_handle, &entry));
            FindClose(find_handle);
        }
    }
    if (!newest_desktop_executable.empty())
        return newest_desktop_executable;

    const std::wstring app_data = GetEnvironmentValue(L"APPDATA");
    if (!app_data.empty())
    {
        const std::wstring npm_executable = app_data +
            L"\\npm\\node_modules\\@openai\\codex\\node_modules\\@openai\\codex-win32-x64\\vendor\\x86_64-pc-windows-msvc\\bin\\codex.exe";
        if (IsFile(npm_executable))
            return npm_executable;
    }

    return std::wstring();
}

bool CCodexAppServerClient::StartProcess(std::wstring& error_text)
{
    error_text.clear();
    const std::wstring executable = FindCodexExecutable();
    if (executable.empty())
    {
        error_text = L"Codex CLI executable not found";
        return false;
    }

    SECURITY_ATTRIBUTES security_attributes{};
    security_attributes.nLength = sizeof(security_attributes);
    security_attributes.bInheritHandle = TRUE;

    HANDLE child_stdin_read = nullptr;
    HANDLE parent_stdin_write = nullptr;
    HANDLE parent_stdout_read = nullptr;
    HANDLE child_stdout_write = nullptr;
    HANDLE child_stderr_write = nullptr;

    auto close_handle = [](HANDLE& handle)
    {
        if (handle != nullptr)
        {
            CloseHandle(handle);
            handle = nullptr;
        }
    };

    if (!CreatePipe(&child_stdin_read, &parent_stdin_write, &security_attributes, 0) ||
        !SetHandleInformation(parent_stdin_write, HANDLE_FLAG_INHERIT, 0) ||
        !CreatePipe(&parent_stdout_read, &child_stdout_write, &security_attributes, 0) ||
        !SetHandleInformation(parent_stdout_read, HANDLE_FLAG_INHERIT, 0))
    {
        error_text = L"Codex App Server pipe creation failed" + FormatErrorCode(GetLastError());
        close_handle(child_stdin_read);
        close_handle(parent_stdin_write);
        close_handle(parent_stdout_read);
        close_handle(child_stdout_write);
        return false;
    }

    child_stderr_write = CreateFileW(
        L"NUL",
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security_attributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (child_stderr_write == INVALID_HANDLE_VALUE)
        child_stderr_write = nullptr;

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    startup_info.dwFlags = STARTF_USESTDHANDLES;
    startup_info.hStdInput = child_stdin_read;
    startup_info.hStdOutput = child_stdout_write;
    startup_info.hStdError = child_stderr_write != nullptr ? child_stderr_write : child_stdout_write;

    PROCESS_INFORMATION process_info{};
    std::wstring command_line = QuoteCommandLineArgument(executable) + L" app-server --listen stdio://";
    const BOOL created = CreateProcessW(
        executable.c_str(),
        &command_line[0],
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup_info,
        &process_info);

    close_handle(child_stdin_read);
    close_handle(child_stdout_write);
    close_handle(child_stderr_write);

    if (!created)
    {
        error_text = L"Codex App Server start failed" + FormatErrorCode(GetLastError());
        close_handle(parent_stdin_write);
        close_handle(parent_stdout_read);
        return false;
    }

    HANDLE job_handle = CreateJobObjectW(nullptr, nullptr);
    if (job_handle != nullptr)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(
                job_handle,
                JobObjectExtendedLimitInformation,
                &limits,
                sizeof(limits)) ||
            !AssignProcessToJobObject(job_handle, process_info.hProcess))
        {
            CloseHandle(job_handle);
            job_handle = nullptr;
        }
    }

    CloseHandle(process_info.hThread);
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_process_handle = process_info.hProcess;
        m_stdin_write = parent_stdin_write;
        m_stdout_read = parent_stdout_read;
        m_job_handle = job_handle;
        m_started = true;
        m_initialized = false;
        m_stopping = false;
        m_consecutive_timeouts = 0;
    }

    try
    {
        m_reader_thread = std::thread(&CCodexAppServerClient::ReaderLoop, this);
    }
    catch (...)
    {
        error_text = L"Codex App Server reader thread could not start";
        StopProcess();
        return false;
    }

    return true;
}

bool CCodexAppServerClient::EnsureStarted(std::wstring& error_text)
{
    error_text.clear();
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        if (m_started && m_initialized)
            return true;
    }

    StopProcess();
    if (!StartProcess(error_text))
        return false;

    const long long initialize_id = NextRequestId();
    std::string initialize_response;
    if (!SendRequest(
            "{\"method\":\"initialize\",\"id\":" + std::to_string(initialize_id) +
                ",\"params\":{\"clientInfo\":{\"name\":\"trafficmonitor_codex_usage_plugin\",\"title\":\"TrafficMonitor Codex Usage\",\"version\":\"0.4.0\"}}}",
            initialize_id,
            initialize_response,
            error_text,
            APP_SERVER_INITIALIZE_TIMEOUT_MS))
    {
        StopProcess();
        return false;
    }

    if (!SendNotification("{\"method\":\"initialized\",\"params\":{}}"))
    {
        error_text = L"Codex App Server initialization acknowledgement failed";
        StopProcess();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_initialized = true;
    }
    return true;
}

bool CCodexAppServerClient::WriteLine(const std::string& message)
{
    std::lock_guard<std::mutex> write_lock(m_write_mutex);

    HANDLE stdin_write = nullptr;
    {
        std::lock_guard<std::mutex> state_lock(m_state_mutex);
        if (!m_started || m_stopping || m_stdin_write == nullptr)
            return false;
        stdin_write = m_stdin_write;
    }

    const std::string wire = message + "\n";
    size_t offset = 0;
    while (offset < wire.size())
    {
        DWORD written = 0;
        if (!WriteFile(
                stdin_write,
                wire.data() + offset,
                static_cast<DWORD>(std::min<size_t>(wire.size() - offset, 64 * 1024)),
                &written,
                nullptr) ||
            written == 0)
        {
            return false;
        }
        offset += written;
    }
    return true;
}

bool CCodexAppServerClient::SendNotification(const std::string& message)
{
    return WriteLine(message);
}

bool CCodexAppServerClient::SendRequest(
    const std::string& message,
    long long request_id,
    std::string& response,
    std::wstring& error_text,
    unsigned long timeout_ms)
{
    response.clear();
    error_text.clear();
    const std::shared_ptr<PendingResponse> pending = std::make_shared<PendingResponse>();
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        if (!m_started || m_stopping)
        {
            error_text = L"Codex App Server is not running";
            return false;
        }
        m_pending_requests[request_id] = pending;
    }

    if (!WriteLine(message))
    {
        {
            std::lock_guard<std::mutex> lock(m_state_mutex);
            m_pending_requests.erase(request_id);
            error_text = L"Codex App Server request write failed";
        }
        // A broken stdin pipe means the child is no longer a usable session.
        // Tear it down so the next refresh gets a clean initialize handshake
        // instead of repeatedly writing to a stale handle.
        StopProcess();
        return false;
    }

    std::unique_lock<std::mutex> lock(m_state_mutex);
    const bool completed = pending->condition.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [&pending]() { return pending->completed; });
    if (!completed)
    {
        m_pending_requests.erase(request_id);
        error_text = L"Codex App Server request timed out";
        // A slow HTTP response does not make a healthy pipe unusable. The
        // reader drains late replies; leave the initialized process alive.
        return false;
    }

    response = pending->response;
    error_text = pending->error_text;
    const bool succeeded = pending->succeeded;
    m_pending_requests.erase(request_id);
    return succeeded;
}

bool CCodexAppServerClient::ReadRateLimits(std::string& response, std::wstring& error_text)
{
    response.clear();
    error_text.clear();

    if (!EnsureStarted(error_text))
        return false;

    m_rate_limits_update.exchange(false);
    const long long request_id = NextRequestId();
    const bool succeeded = SendRequest(
        "{\"method\":\"account/rateLimits/read\",\"id\":" + std::to_string(request_id) + ",\"params\":{}}",
        request_id,
        response,
        error_text,
        APP_SERVER_REQUEST_TIMEOUT_MS);
    if (succeeded)
        m_consecutive_timeouts = 0;
    else if (error_text == L"Codex App Server request timed out" && ++m_consecutive_timeouts >= 3)
    {
        m_consecutive_timeouts = 0;
        StopProcess(); // Bounded recovery for a reader that really is stuck.
    }
    else if (error_text != L"Codex App Server request timed out")
        m_consecutive_timeouts = 0;
    return succeeded;
}

bool CCodexAppServerClient::ExtractJsonId(const std::string& json, long long& id)
{
    size_t value_position{};
    if (!FindTopLevelJsonProperty(json, "id", value_position))
        return false;

    char* end_pointer = nullptr;
    const long long parsed = std::strtoll(json.c_str() + value_position, &end_pointer, 10);
    if (end_pointer == json.c_str() + value_position)
        return false;
    const size_t after_number = SkipJsonWhitespace(json, static_cast<size_t>(end_pointer - json.c_str()));
    if (after_number >= json.size() || (json[after_number] != ',' && json[after_number] != '}'))
        return false;
    id = parsed;
    return true;
}

bool CCodexAppServerClient::ExtractJsonString(const std::string& json, const char* key, std::string& value)
{
    size_t value_position{};
    if (!FindTopLevelJsonProperty(json, key, value_position))
        return false;
    size_t end_position{};
    return DecodeJsonString(json, value_position, value, end_position);
}

std::wstring CCodexAppServerClient::ErrorForResponse(const std::string& json)
{
    if (json.find("\"error\"") == std::string::npos)
        return std::wstring();
    return L"Codex App Server returned an error";
}

void CCodexAppServerClient::HandleLine(const std::string& line)
{
    if (line.empty())
        return;

    // Notifications have a top-level method and no response id. Process them
    // before looking at an id so an embedded result.id can never swallow an
    // account/rate-limit update.
    std::string method;
    if (ExtractJsonString(line, "method", method))
    {
        if (method == "account/rateLimits/updated")
            m_rate_limits_update.store(true);
        else if (method == "account/updated")
        {
            m_account_changed.store(true);
            m_rate_limits_update.store(true);
            size_t params_position = 0, mode_position = 0;
            if (FindTopLevelJsonProperty(line, "params", params_position))
            {
                const auto params = line.substr(params_position);
                if (FindTopLevelJsonProperty(params, "authMode", mode_position) &&
                    params.compare(mode_position, 4, "null") == 0)
                    m_logged_out.store(true);
            }
        }

        // The app-server can issue a server request (method + id) while
        // handling an authenticated request, for example an external-token
        // refresh. This host cannot mint credentials, but returning a JSON-RPC
        // error keeps the protocol synchronized instead of leaving the
        // original rate-limit request waiting until timeout.
        long long server_request_id = 0;
        if (ExtractJsonId(line, server_request_id))
        {
            (void)WriteLine(
                "{\"id\":" + std::to_string(server_request_id) +
                ",\"error\":{\"code\":-32601,\"message\":\"Unsupported server request\"}}" );
        }
        return;
    }

    long long response_id = 0;
    if (!ExtractJsonId(line, response_id))
        return;

    std::shared_ptr<PendingResponse> pending;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        const auto found = m_pending_requests.find(response_id);
        if (found == m_pending_requests.end())
            return;
        pending = found->second;
        pending->response = line;
        pending->error_text = ErrorForResponse(line);
        pending->succeeded = pending->error_text.empty();
        pending->completed = true;
    }
    pending->condition.notify_all();
}

void CCodexAppServerClient::FailPendingRequestsLocked(const std::wstring& error_text)
{
    for (const auto& entry : m_pending_requests)
    {
        const std::shared_ptr<PendingResponse>& pending = entry.second;
        pending->succeeded = false;
        pending->error_text = error_text;
        pending->completed = true;
        pending->condition.notify_all();
    }
}

void CCodexAppServerClient::ReaderLoop()
{
    HANDLE stdout_read = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        stdout_read = m_stdout_read;
    }

    std::string pending_bytes;
    std::vector<char> buffer(16 * 1024);
    while (stdout_read != nullptr)
    {
        DWORD bytes_read = 0;
        if (!ReadFile(
                stdout_read,
                buffer.data(),
                static_cast<DWORD>(buffer.size()),
                &bytes_read,
                nullptr) ||
            bytes_read == 0)
        {
            break;
        }

        pending_bytes.append(buffer.data(), bytes_read);
        if (pending_bytes.size() > MAX_APP_SERVER_LINE_BYTES)
            break;

        size_t newline_position = std::string::npos;
        while ((newline_position = pending_bytes.find('\n')) != std::string::npos)
        {
            std::string line = pending_bytes.substr(0, newline_position);
            pending_bytes.erase(0, newline_position + 1);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            HandleLine(line);
        }
    }

    std::lock_guard<std::mutex> lock(m_state_mutex);
    if (!m_stopping)
    {
        m_started = false;
        m_initialized = false;
        FailPendingRequestsLocked(L"Codex App Server exited");
    }
}

void CCodexAppServerClient::StopProcess()
{
    std::thread reader_thread;
    HANDLE process_handle = nullptr;
    HANDLE stdin_write = nullptr;
    HANDLE stdout_read = nullptr;
    HANDLE job_handle = nullptr;

    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_stopping = true;
        m_started = false;
        m_initialized = false;
        FailPendingRequestsLocked(L"Codex App Server stopped");
        process_handle = m_process_handle;
        stdin_write = m_stdin_write;
        stdout_read = m_stdout_read;
        job_handle = m_job_handle;
        m_process_handle = nullptr;
        m_stdin_write = nullptr;
        m_stdout_read = nullptr;
        m_job_handle = nullptr;
        reader_thread = std::move(m_reader_thread);
    }

    if (stdin_write != nullptr)
        CloseHandle(stdin_write);

    if (process_handle != nullptr)
    {
        if (WaitForSingleObject(process_handle, 500) == WAIT_TIMEOUT)
        {
            TerminateProcess(process_handle, 1);
            WaitForSingleObject(process_handle, 2000);
        }
    }

    if (stdout_read != nullptr)
        CloseHandle(stdout_read);
    if (reader_thread.joinable())
        reader_thread.join();
    if (job_handle != nullptr)
        CloseHandle(job_handle);
    if (process_handle != nullptr)
        CloseHandle(process_handle);

    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_stopping = false;
    }
}

void CCodexAppServerClient::Shutdown()
{
    StopProcess();
}
