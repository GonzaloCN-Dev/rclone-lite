#pragma once

#include <atomic>
#include <nlohmann/json.hpp>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "proc.h"
#include "rc.h"

namespace rl {

enum class DaemonState { stopped, starting, ready, unavailable };

struct DaemonLaunchSpec {
    std::string exe;
    int port = 0;
    std::string user;
    std::string pass;
    std::string config_path;
};

std::vector<std::string> build_rcd_args(const DaemonLaunchSpec &spec);
int find_free_loopback_port();

class RcdDaemon {
public:
    using LongProcessRunner = std::function<ProcessResult(const std::string &, const std::vector<std::string> &,
                                                           ProcessHandle *, const RunProcessOptions &)>;

    RcdDaemon() = default;
    ~RcdDaemon();
    RcdDaemon(const RcdDaemon &) = delete;
    RcdDaemon &operator=(const RcdDaemon &) = delete;

    void start(const std::string &rclone_exe, const std::string &config_path,
               const std::string &config_pass = "");
    void stop();

    DaemonState state() const;
    bool get_client(RcClient &client) const;
    std::string status_text() const;

    bool child_alive() const;

    void set_process_runner_for_tests(LongProcessRunner fn, HttpTransport probe_transport,
                                      double backoff_scale = 0.05, int readiness_timeout_ms = 15000);

private:
    void stop_locked();
    void supervise(std::string exe, std::string config_path, std::string config_pass);
    std::mutex lifecycle_mu_;
    std::shared_ptr<std::atomic<bool>> child_alive_flag_;
    int readiness_timeout_ms_ = 15000;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    DaemonState state_ = DaemonState::stopped;
    int port_ = 0;
    RcClient client_ { "", "", "" };
    std::shared_ptr<ProcessHandle> active_handle_;
    std::thread sup_thread_;
    std::atomic<bool> stop_ { false };

    LongProcessRunner runner_;
    HttpTransport probe_transport_;
    double backoff_scale_ = 1.0;
};

} // namespace rl
