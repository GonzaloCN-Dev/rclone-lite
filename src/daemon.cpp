#include "daemon.h"

#include <windows.h>
#include <winsock2.h>

#include <algorithm>
#include <cmath>

#include "passwords.h"

#pragma comment(lib, "ws2_32.lib")

namespace rl {

std::vector<std::string> build_rcd_args(const DaemonLaunchSpec &spec)
{
    std::vector<std::string> a = {
        "rcd",
        "--rc-addr=127.0.0.1:" + std::to_string(spec.port),
        "--rc-user=" + spec.user,
        "--rc-pass=" + spec.pass,
        "--rc-job-expire-duration=1h",
    };
    if (!spec.config_path.empty())
        a.push_back("--config=" + spec.config_path);
    return a;
}

int find_free_loopback_port()
{
    WSADATA wsa {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return 0;
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001); // 127.0.0.1
    addr.sin_port = 0;
    int port = 0;
    if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
            port = ntohs(addr.sin_port);
    }
    closesocket(s);
    if (port <= 0)
        port = 45000 + (static_cast<int>(GetTickCount()) % 10000);
    return port;
}

RcdDaemon::~RcdDaemon()
{
    stop();
}

void RcdDaemon::start(const std::string &rclone_exe, const std::string &config_path,
                      const std::string &config_pass)
{
    std::lock_guard life(lifecycle_mu_);
    stop_locked();
    stop_.store(false);
    {
        std::lock_guard lk(mu_);
        state_ = DaemonState::starting;
        port_ = 0;
    }
    sup_thread_ = std::thread(&RcdDaemon::supervise, this, rclone_exe, config_path, config_pass);
}

void RcdDaemon::stop()
{
    std::lock_guard life(lifecycle_mu_);
    stop_locked();
}

void RcdDaemon::stop_locked()
{
    stop_.store(true);
    cv_.notify_all();
    std::shared_ptr<ProcessHandle> h;
    {
        std::lock_guard lk(mu_);
        h = active_handle_;
    }
    if (h)
        h->kill();
    if (sup_thread_.joinable())
        sup_thread_.join();
    {
        std::lock_guard lk(mu_);
        state_ = DaemonState::stopped;
        active_handle_.reset();
    }
}

DaemonState RcdDaemon::state() const
{
    std::lock_guard lk(mu_);
    return state_;
}

bool RcdDaemon::get_client(RcClient &client) const
{
    std::lock_guard lk(mu_);
    if (state_ != DaemonState::ready)
        return false;
    client = client_;
    return true;
}

std::string RcdDaemon::status_text() const
{
    std::lock_guard lk(mu_);
    switch (state_) {
    case DaemonState::ready:
        return "Motor en segundo plano activo (RC en 127.0.0.1:" + std::to_string(port_) + ")";
    case DaemonState::starting:
        return "Iniciando motor en segundo plano…";
    case DaemonState::unavailable:
        return "Motor en segundo plano no disponible; usando modo directo (CLI).";
    default:
        return "Motor en segundo plano detenido (modo directo).";
    }
}

bool RcdDaemon::child_alive() const
{
    std::lock_guard lk(mu_);
    return child_alive_flag_ && child_alive_flag_->load();
}

void RcdDaemon::set_process_runner_for_tests(LongProcessRunner fn, HttpTransport probe_transport, double backoff_scale,
                                             int readiness_timeout_ms)
{
    runner_ = std::move(fn);
    probe_transport_ = std::move(probe_transport);
    backoff_scale_ = backoff_scale;
    readiness_timeout_ms_ = readiness_timeout_ms;
}

void RcdDaemon::supervise(std::string exe, std::string config_path, std::string config_pass)
{
    LongProcessRunner runner = runner_;
    if (!runner) {
        runner = [](const std::string &ex, const std::vector<std::string> &args, ProcessHandle *h,
                    const RunProcessOptions &opts) {
            LineCallback discard = [](const std::string &) {};
            return run_process(ex, args, discard, discard, h, opts);
        };
    }
    HttpTransport transport = probe_transport_ ? probe_transport_ : make_winhttp_transport();

    RunProcessOptions ropts;
    if (!config_pass.empty())
        ropts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", utf8_to_wide(config_pass) });

    int failures = 0;
    while (!stop_.load()) {
        DaemonLaunchSpec spec;
        spec.exe = exe;
        spec.port = find_free_loopback_port();
        spec.user = "u" + random_hex(6);
        spec.pass = random_hex(24);
        spec.config_path = config_path;

        auto args = build_rcd_args(spec);
        auto handle = std::make_shared<ProcessHandle>();
        auto child_done = std::make_shared<std::atomic<bool>>(false);
        auto running_flag = std::make_shared<std::atomic<bool>>(true);
        RcClient candidate("http://127.0.0.1:" + std::to_string(spec.port), spec.user, spec.pass, transport);

        {
            std::lock_guard lk(mu_);
            state_ = DaemonState::starting;
            port_ = spec.port;
            active_handle_ = handle;
            child_alive_flag_ = running_flag;
        }

        // Lambda captures ONLY value/shared_ptr copies -> safe even if detached after safety timeout.
        std::thread child([runner, exe, args, handle, ropts, child_done, running_flag]() mutable {
            runner(exe, args, handle.get(), ropts);
            running_flag->store(false);
            child_done->store(true);
        });

        bool reached_ready = false;
        const auto ready_start = std::chrono::steady_clock::now();
        const auto ready_deadline = ready_start + std::chrono::milliseconds(readiness_timeout_ms_);
        while (!child_done->load() && !stop_.load() && std::chrono::steady_clock::now() < ready_deadline) {
            nlohmann::json out;
            std::string err;
            if (candidate.call_json("core/version", nlohmann::json::object(), out, err, 1000)) {
                reached_ready = true;
                {
                    std::lock_guard lk(mu_);
                    client_ = candidate;
                    state_ = DaemonState::ready;
                }
                break;
            }
            std::unique_lock lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return stop_.load(); });
        }

        // Never reached readiness (or process exited during it): ensure no hung/orphan process stays behind.
        if (!reached_ready)
            handle->kill();

        while (!child_done->load() && !stop_.load()) {
            std::unique_lock lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(100));
        }
        if (stop_.load())
            handle->kill();

        // Poll child_done on short intervals (not a single 5s cv wait) so stop() returns quickly.
        const auto join_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!child_done->load() && std::chrono::steady_clock::now() < join_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (child_done->load())
            child.join();
        else
            child.detach();
        running_flag->store(false);

        const bool lived_healthy = reached_ready &&
            (std::chrono::steady_clock::now() - ready_start) >= std::chrono::milliseconds(30000);
        bool stopped_now = false;
        {
            std::lock_guard lk(mu_);
            active_handle_.reset();
            if (child_alive_flag_ == running_flag)
                child_alive_flag_.reset();
            if (stop_.load()) {
                state_ = DaemonState::stopped;
                stopped_now = true;
            } else {
                state_ = DaemonState::starting; // never report ready for a dead port during backoff
            }
        }
        if (stopped_now)
            break;

        if (reached_ready && lived_healthy) {
            failures = 0;
            std::unique_lock lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(std::max(10, static_cast<int>(1000 * backoff_scale_))),
                         [&] { return stop_.load(); });
            continue;
        }

        ++failures;
        if (failures >= 5) {
            std::lock_guard lk(mu_);
            state_ = DaemonState::unavailable;
            break;
        }
        const double secs = std::min(30.0, std::pow(2.0, failures - 1)) * backoff_scale_;
        std::unique_lock lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(std::max(1, static_cast<int>(secs * 1000))),
                     [&] { return stop_.load(); });
    }

    if (stop_.load()) {
        std::lock_guard lk(mu_);
        state_ = DaemonState::stopped;
    }
}
} // namespace rl
