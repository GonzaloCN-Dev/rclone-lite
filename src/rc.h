#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "rclone.h"

namespace rl {

struct HttpResponse {
    bool ok = false;      // HTTP exchange completed (check status for 2xx)
    int status = 0;       // HTTP status code (0 on transport failure)
    std::string body;
    std::string error;    // non-empty when transport failed
};

// Executes an HTTP request to an absolute URL (e.g. "http://127.0.0.1:1234/core/version") or path handled by client.
using HttpTransport = std::function<HttpResponse(const std::string &method, const std::string &url,
                                                 const std::string &body_json,
                                                 const std::string &basic_user, const std::string &basic_pass,
                                                 int timeout_ms)>;

HttpTransport make_winhttp_transport();

class RcClient {
public:
    RcClient(std::string base_url, std::string user, std::string pass, HttpTransport transport = {});

    void set_base_url(const std::string &url) { base_url_ = url; }
    const std::string &base_url() const { return base_url_; }

    HttpResponse post(const std::string &endpoint, const nlohmann::json &payload, int timeout_ms = 15000) const;
    bool call_json(const std::string &endpoint, const nlohmann::json &payload, nlohmann::json &out,
                   std::string &err, int timeout_ms = 15000) const;
    // Starts an async RC endpoint with _async=true and _group=group; returns jobid (>0) on success, 0 on failure.
    int64_t start_async_job(const std::string &endpoint, nlohmann::json payload,
                            const std::string &group, std::string &out_err) const;

    struct JobStatus {
        bool ok = false;
        bool finished = false;
        bool success = false;
        std::string error;
        nlohmann::json output = nlohmann::json::object();
        std::string execute_id;
    };
    JobStatus job_status(int64_t jobid, std::string *comm_err = nullptr) const;
    OpResult stop_job(int64_t jobid) const;
    std::optional<nlohmann::json> stats_for_group(const std::string &group, std::string *comm_err = nullptr) const;
    static Stats stats_from_rc_json(const nlohmann::json &j);
    OpResult set_bwlimit_live(const std::string &spec) const;

private:
    std::string base_url_, user_, pass_;
    HttpTransport transport_;
};

// Returns {_config:..., _filter:...} blocks when task is compatible with RC, or nullopt with reason.
std::optional<nlohmann::json> rc_options_blocks(const TransferOptions &opt, std::string &unsupported_reason);

enum class ExecBackend { rc_async, cli_child };
struct BackendChoice {
    ExecBackend backend = ExecBackend::cli_child;
    std::string reason;
};

BackendChoice choose_execution_backend(const TransferOptions &opt, bool rc_ready,
                                       bool drive_auto_tune_applies, bool single_file = false);

// Single rate for live core/bwlimit (no timetables with commas/spaces).
bool valid_single_bwlimit(const std::string &spec);

// Blocks until the RC job is confirmed finished via job/status OR the rcd process is no longer alive.
// Repeatedly calls job/stop until stop is accepted. Only after it returns is it safe to release destination/job locks.
void drain_and_stop_rc_job(const RcClient &client, int64_t jobid,
                           const std::function<bool()> &rc_process_alive,
                           const std::function<void()> &on_tick = {}, int poll_interval_ms = 300);

} // namespace rl
