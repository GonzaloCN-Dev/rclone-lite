#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rl {

struct ProcessResult {
    int exit_code = -1;
    std::string out;
    std::string err;
    bool started = false;
};

using LineCallback = std::function<void(const std::string &)>;

struct RunProcessOptions;

// Handle to a running child process. Safe to kill() from any thread.
class ProcessHandle {
public:
    ProcessHandle();
    ~ProcessHandle();
    ProcessHandle(const ProcessHandle &) = delete;
    ProcessHandle &operator=(const ProcessHandle &) = delete;

    void kill();
    bool killed() const { return killed_.load(); }

private:
    friend ProcessResult run_process(const std::string &, const std::vector<std::string> &,
                                     const LineCallback &, const LineCallback &,
                                     ProcessHandle *, const RunProcessOptions &);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> killed_{false};
};

struct RunProcessOptions {
    int timeout_ms = 0; // 0 = wait indefinitely (legacy behaviour); >0 kills child and sets exit_code to -2 on timeout
    std::vector<std::pair<std::wstring, std::wstring>> env_overrides; // private environment for this child only
};

// Builds a sorted Windows Unicode environment block (KEY=VALUE\0...\0\0) merging current env with overrides.
std::wstring build_environment_block(const std::vector<std::pair<std::wstring, std::wstring>> &overrides);

// Runs `exe args...` hidden (no console window), blocks until it exits (or timeout_ms / kill()).
// Optional callbacks receive complete lines as they arrive. Output is also
// collected in the result unless a callback for that stream is supplied.
ProcessResult run_process(const std::string &exe, const std::vector<std::string> &args,
                          const LineCallback &on_stdout = {}, const LineCallback &on_stderr = {},
                          ProcessHandle *handle = nullptr, const RunProcessOptions &options = {});

std::wstring utf8_to_wide(const std::string &s);
std::string wide_to_utf8(const std::wstring &s);

} // namespace rl
