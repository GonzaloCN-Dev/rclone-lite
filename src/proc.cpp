#include "proc.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace rl {

std::wstring utf8_to_wide(const std::string &s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring &w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
    return s;
}

struct ProcessHandle::Impl {
    std::mutex m;
    HANDLE process = nullptr;
};

ProcessHandle::ProcessHandle() : impl_(std::make_unique<Impl>()) { }
ProcessHandle::~ProcessHandle() = default;

void ProcessHandle::kill()
{
    killed_ = true;
    std::lock_guard lock(impl_->m);
    if (impl_->process)
        TerminateProcess(impl_->process, 1);
}

static std::wstring quote_arg(const std::wstring &a)
{
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return a;
    std::wstring r = L"\"";
    for (size_t i = 0;; ++i) {
        size_t backslashes = 0;
        while (i < a.size() && a[i] == L'\\') {
            ++i;
            ++backslashes;
        }
        if (i == a.size()) {
            r.append(backslashes * 2, L'\\');
            break;
        }
        if (a[i] == L'"') {
            r.append(backslashes * 2 + 1, L'\\');
            r.push_back(L'"');
        } else {
            r.append(backslashes, L'\\');
            r.push_back(a[i]);
        }
    }
    r.push_back(L'"');
    return r;
}

namespace {
void pump(HANDLE pipe, const LineCallback &cb, std::string &collected)
{
    std::string buf;
    char chunk[8192];
    DWORD got = 0;
    // A throwing callback would escape the reader thread and terminate the process.
    auto emit = [&](const std::string &line) {
        try {
            cb(line);
        } catch (...) {
        }
    };
    auto flush_lines = [&](bool final) {
        size_t pos;
        while ((pos = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            buf.erase(0, pos + 1);
            if (cb)
                emit(line);
        }
        if (final && !buf.empty()) {
            if (cb)
                emit(buf);
            buf.clear();
        }
    };
    while (ReadFile(pipe, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
        if (cb) {
            buf.append(chunk, got);
            flush_lines(false);
        } else {
            collected.append(chunk, got);
        }
    }
    flush_lines(true);
}
} // namespace

namespace {

struct WStrCI {
    bool operator()(const std::wstring &a, const std::wstring &b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
};

} // namespace

std::wstring build_environment_block(const std::vector<std::pair<std::wstring, std::wstring>> &overrides)
{
    std::map<std::wstring, std::wstring, WStrCI> vars;
    if (wchar_t *env = GetEnvironmentStringsW()) {
        for (const wchar_t *p = env; *p; p += std::char_traits<wchar_t>::length(p) + 1) {
            const std::wstring entry(p);
            const size_t eq = entry.find(L'=');
            // Skip pseudo variables such as "=C:=C:\dir" (they confuse overrides and rclone never needs them).
            if (eq != std::wstring::npos && eq > 0)
                vars[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto &[k, v] : overrides) {
        if (!k.empty() && k.find(L'=') == std::wstring::npos)
            vars[k] = v;
    }
    std::wstring block;
    for (const auto &[k, v] : vars) {
        block += k;
        block.push_back(L'=');
        block += v;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    if (block.size() < 2)
        block.push_back(L'\0');
    return block;
}

ProcessResult run_process(const std::string &exe, const std::vector<std::string> &args,
                          const LineCallback &on_stdout, const LineCallback &on_stderr,
                          ProcessHandle *handle, const RunProcessOptions &options)
{
    ProcessResult result;

    SECURITY_ATTRIBUTES sa { sizeof(sa), nullptr, TRUE };
    HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        if (err_r) CloseHandle(err_r);
        if (err_w) CloseHandle(err_w);
        return result;
    }
    if (!CreatePipe(&err_r, &err_w, &sa, 0)) {
        CloseHandle(out_r);
        CloseHandle(out_w);
        return result;
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                OPEN_EXISTING, 0, nullptr);

    std::wstring cmd = quote_arg(utf8_to_wide(exe));
    for (const auto &a : args)
        cmd += L" " + quote_arg(utf8_to_wide(a));

    std::wstring env_block;
    const bool custom_env = !options.env_overrides.empty();
    if (custom_env)
        env_block = build_environment_block(options.env_overrides);

    STARTUPINFOEXW siex {};
    siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    siex.StartupInfo.wShowWindow = SW_HIDE;
    siex.StartupInfo.hStdInput = nul_in ? nul_in : INVALID_HANDLE_VALUE;
    siex.StartupInfo.hStdOutput = out_w;
    siex.StartupInfo.hStdError = err_w;

    // Restrict inherited handles to ONLY stdio handles: without PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
    // bInheritHandles=TRUE leaks caller pipe handles (e.g. PowerShell pipes) into long-lived children,
    // keeping host shells blocked on EOF long after our wrapper exits.
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size ? attr_size : 64);
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    BOOL attrs_ok = InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_size);
    HANDLE inherit_list[3] = { out_w, err_w, nul_in };
    DWORD inherit_count = 0;
    for (HANDLE h : inherit_list)
        if (h && h != INVALID_HANDLE_VALUE)
            inherit_list[inherit_count++] = h;
    if (attrs_ok)
        attrs_ok = UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             inherit_list, inherit_count * sizeof(HANDLE), nullptr, nullptr);

    PROCESS_INFORMATION pi {};
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    BOOL ok = attrs_ok && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                         flags, custom_env ? env_block.data() : nullptr, nullptr,
                                         &siex.StartupInfo, &pi);
    if (siex.lpAttributeList)
        DeleteProcThreadAttributeList(siex.lpAttributeList);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (nul_in && nul_in != INVALID_HANDLE_VALUE)
        CloseHandle(nul_in);
    if (!ok) {
        CloseHandle(out_r);
        CloseHandle(err_r);
        return result;
    }
    result.started = true;

    if (handle) {
        std::lock_guard lock(handle->impl_->m);
        handle->impl_->process = pi.hProcess;
        if (handle->killed_)
            TerminateProcess(pi.hProcess, 1);
    }

    std::atomic<int> pumps_done { 0 };
    std::thread t_out([&] { pump(out_r, on_stdout, result.out); pumps_done.fetch_add(1); });
    std::thread t_err([&] { pump(err_r, on_stderr, result.err); pumps_done.fetch_add(1); });

    bool timed_out = false;
    if (options.timeout_ms > 0) {
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(options.timeout_ms);
        for (;;) {
            DWORD w = WaitForSingleObject(pi.hProcess, 50);
            if (w != WAIT_TIMEOUT)
                break;
            if (GetTickCount64() >= deadline) {
                timed_out = true;
                TerminateProcess(pi.hProcess, 1);
                CancelIoEx(out_r, nullptr);
                CancelIoEx(err_r, nullptr);
                break;
            }
        }
    } else {
        WaitForSingleObject(pi.hProcess, INFINITE);
    }

    // Even after child exit (or timeout), grandchildren may still hold pipe write ends open:
    // bound the wait for readers and cancel pending pipe reads so join() can never hang.
    const ULONGLONG drain_until = GetTickCount64() + (timed_out ? 300 : 1500);
    while (pumps_done.load() < 2 && GetTickCount64() < drain_until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (pumps_done.load() < 2) {
        for (int attempt = 0; attempt < 3 && pumps_done.load() < 2; ++attempt) {
            CancelIoEx(out_r, nullptr);
            CancelIoEx(err_r, nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    t_out.join();
    t_err.join();

    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    result.exit_code = timed_out ? -2 : static_cast<int>(code);

    if (handle) {
        std::lock_guard lock(handle->impl_->m);
        handle->impl_->process = nullptr;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(out_r);
    CloseHandle(err_r);
    return result;
}

} // namespace rl
