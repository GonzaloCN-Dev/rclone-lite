#include "daemon.h"
#include "test_assert.h"

#include <chrono>

namespace {

bool wait_state(rl::RcdDaemon &d, rl::DaemonState expected, int timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (d.state() == expected)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return d.state() == expected;
}

} // namespace

void run_daemon_tests()
{
    using namespace rl;

    {
        DaemonLaunchSpec spec;
        spec.exe = "rclone.exe";
        spec.port = 51234;
        spec.user = "u_test";
        spec.pass = "p_secret";
        spec.config_path = "C:\\cfg\\alt.conf";
        auto args = build_rcd_args(spec);
        std::string joined;
        for (const auto &a : args)
            joined += a + "\n";
        test_require(!args.empty() && args[0] == "rcd", "rcd command starts with rcd");
        test_require(joined.find("--rc-addr=127.0.0.1:51234") != std::string::npos,
                     "rcd binds only to 127.0.0.1 with chosen port");
        test_require(joined.find("--rc-user=u_test") != std::string::npos &&
                         joined.find("--rc-pass=p_secret") != std::string::npos,
                     "rcd args carry auth credentials");
        test_require(joined.find("--rc-job-expire-duration=1h") != std::string::npos &&
                         joined.find("--rc-no-auth") == std::string::npos,
                     "rcd args set long job expiry and never --rc-no-auth");
        test_require(joined.find("--config=C:\\cfg\\alt.conf") != std::string::npos, "rcd gets --config");
        spec.config_path.clear();
        auto no_cfg = build_rcd_args(spec);
        bool has_cfg = false;
        for (const auto &a : no_cfg)
            if (a.rfind("--config", 0) == 0) has_cfg = true;
        test_require(!has_cfg, "no --config flag when config_path empty");
    }

    // Mocked failing process -> transitions to unavailable within fast backoff and stops promptly.
    {
        RcdDaemon d;
        d.set_process_runner_for_tests(
            [](const std::string &, const std::vector<std::string> &, ProcessHandle *,
               const RunProcessOptions &) {
                ProcessResult r; r.started = true; r.exit_code = 1; return r;
            },
            [](const std::string &, const std::string &, const std::string &, const std::string &,
               const std::string &, int) {
                HttpResponse r; r.error = "connection refused"; return r;
            },
            0.01);
        d.start("rclone.exe", "");
        test_require(wait_state(d, DaemonState::unavailable, 5000), "daemon reaches unavailable after 5 failed launches");
        RcClient c("", "", "");
        test_require(!d.get_client(c), "get_client false when daemon unavailable");
        const auto t0 = std::chrono::steady_clock::now();
        d.stop();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        test_require(ms < 2000 && d.state() == DaemonState::stopped, "stop() returns quickly on unavailable daemon");
    }

    // Healthy long-running mock process -> ready, get_client works, stop kills child.
    {
        RcdDaemon d;
        std::atomic<bool> child_killed{ false };
        d.set_process_runner_for_tests(
            [&](const std::string &, const std::vector<std::string> &, ProcessHandle *h,
                const RunProcessOptions &) {
                while (h && !h->killed())
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                child_killed = true;
                ProcessResult r; r.started = true; r.exit_code = 0; return r;
            },
            [](const std::string &, const std::string &, const std::string &, const std::string &,
               const std::string &, int) {
                HttpResponse r; r.ok = true; r.status = 200; r.body = R"({"version":"v1.76.0"})"; return r;
            },
            0.01);
        d.start("rclone.exe", "");
        test_require(wait_state(d, DaemonState::ready, 5000), "healthy mock daemon becomes ready");
        RcClient client("", "", "");
        test_require(d.get_client(client) && client.base_url().rfind("http://127.0.0.1:", 0) == 0,
                     "get_client returns configured loopback client when ready");
        test_require(!d.status_text().empty(), "status_text non-empty when ready");
        test_require(d.child_alive(), "child_alive() true while supervised healthy child runs");
        d.stop();
        test_require(d.state() == DaemonState::stopped && child_killed.load() && !d.child_alive(),
                     "stop() kills supervised child and sets stopped state, child_alive false");
    }

    // Child that never answers readiness but stays alive must be killed after readiness timeout (no zombie loop).
    {
        RcdDaemon d;
        std::atomic<int> children_killed{ 0 };
        d.set_process_runner_for_tests(
            [&](const std::string &, const std::vector<std::string> &, ProcessHandle *h,
                const RunProcessOptions &) {
                while (h && !h->killed())
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (h && h->killed())
                    ++children_killed;
                ProcessResult r; r.started = true; r.exit_code = 1; return r;
            },
            [](const std::string &, const std::string &, const std::string &, const std::string &,
               const std::string &, int) {
                HttpResponse r; r.error = "not ready"; return r;
            },
            0.001, 300);
        d.start("rclone.exe", "");
        test_require(wait_state(d, DaemonState::unavailable, 8000),
                     "hung-but-alive daemon is killed after readiness timeout and reaches unavailable");
        d.stop();
        test_require(children_killed.load() >= 1, "hung rcd process was physically killed on readiness timeout");
    }

    // Process that answers core/version once and immediately crashes repeatedly must not relaunch forever.
    {
        RcdDaemon d;
        std::atomic<int> launches{ 0 };
        d.set_process_runner_for_tests(
            [&](const std::string &, const std::vector<std::string> &, ProcessHandle *,
                const RunProcessOptions &) {
                ++launches;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                ProcessResult r; r.started = true; r.exit_code = 0; return r; // exits right after becoming ready
            },
            [](const std::string &, const std::string &, const std::string &, const std::string &,
               const std::string &, int) {
                HttpResponse r; r.ok = true; r.status = 200; r.body = R"({"version":"v1.76.0"})"; return r;
            },
            0.01);
        d.start("rclone.exe", "");
        test_require(wait_state(d, DaemonState::unavailable, 8000),
                     "crash-looping daemon (ready then immediate exit) eventually enters unavailable");
        RcClient c("", "", "");
        test_require(!d.get_client(c), "get_client false when crash-looping daemon unavailable");
        const int after = launches.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        test_require(launches.load() == after, "no further relaunches happen after entering unavailable");
        d.stop();
    }
}
