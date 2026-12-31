#include "rc.h"
#include "test_assert.h"

#include <nlohmann/json.hpp>

using json = nlohmann::json;

void run_rc_tests()
{
    using namespace rl;

    struct Captured {
        std::string method, url, body, user, pass;
        int timeout = 0;
    };
    std::vector<Captured> reqs;
    json next_body = json::object();
    int next_status = 200;

    HttpTransport mock = [&](const std::string &m, const std::string &u, const std::string &b,
                             const std::string &usr, const std::string &pwd, int t) {
        reqs.push_back({ m, u, b, usr, pwd, t });
        HttpResponse r;
        r.ok = true;
        r.status = next_status;
        r.body = next_body.dump();
        return r;
    };

    RcClient client("http://127.0.0.1:45678", "u1", "p1", mock);

    next_body = { { "jobid", 42 }, { "executeId", "E1" } };
    std::string err;
    int64_t jobid = client.start_async_job("sync/copy", { { "srcFs", "a:" }, { "dstFs", "b:" } }, "rl/grp1", err);
    test_require(jobid == 42 && reqs.size() == 1, "start_async_job returns jobid from JSON response");
    {
        auto sent = json::parse(reqs.back().body);
        test_require(sent.value("_async", false) && sent.value("_group", "") == "rl/grp1",
                     "start_async_job sets _async and _group in payload");
        test_require(reqs.back().user == "u1" && reqs.back().pass == "p1" &&
                         reqs.back().url == "http://127.0.0.1:45678/sync/copy",
                     "RcClient passes Basic credentials and full URL to transport");
    }

    next_body = { { "jobid", 99 }, { "executeId", "E2" } };
    auto r2 = client.start_async_job("/operations/purge", { { "fs", "a:" } }, "rl/g2", err);
    test_require(r2 == 99 && reqs.back().url == "http://127.0.0.1:45678/operations/purge",
                 "leading slash in endpoint is normalized without double slashes");

    next_status = 500;
    next_body = { { "error", "boom failed" } };
    int64_t bad_job = client.start_async_job("sync/copy", {}, "g", err);
    test_require(bad_job == 0 && err.find("boom failed") != std::string::npos,
                 "HTTP 500 error body from rclone surfaces its error message");
    next_status = 200;

    next_body = { { "finished", true }, { "error", "" }, { "output", { { "ok", true } } },
                  { "executeId", "E1" }, { "duration", 1.5 } };
    auto st = client.job_status(42);
    test_require(st.ok && st.finished && st.success && st.execute_id == "E1" && st.output.value("ok", false),
                 "job_status parses finished successful job");

    next_body = { { "finished", true }, { "error", "permission denied" } };
    auto st_err = client.job_status(42);
    test_require(st_err.ok && st_err.finished && !st_err.success && st_err.error == "permission denied",
                 "job_status reports non-empty error as failure");

    next_status = 404;
    next_body = { { "error", "no such job" } };
    std::string comm_err;
    auto st_404 = client.job_status(42, &comm_err);
    test_require(!st_404.ok && comm_err.find("no such job") != std::string::npos,
                 "job_status HTTP error sets comm_err");
    next_status = 200;

    next_body = { { "bytes", 1024 }, { "totalBytes", 2048 }, { "speed", 512.0 }, { "eta", nullptr },
                  { "transfers", 1 }, { "totalTransfers", 2 }, { "checks", 3 }, { "errors", 0 },
                  { "elapsedTime", 2.5 },
                  { "transferring", json::array({ { { "name", "dir/foto.png" }, { "size", 1024 },
                                                 { "bytes", 512 }, { "percentage", 50 }, { "speed", 256 } } }) } };
    auto stats_j = client.stats_for_group("rl/grp1", &comm_err);
    test_require(stats_j.has_value() && json::parse(reqs.back().body).value("group", "") == "rl/grp1",
                 "stats_for_group queries core/stats filtered by group");
    Stats s = RcClient::stats_from_rc_json(*stats_j);
    test_require(s.bytes == 1024 && s.total_bytes == 2048 && s.speed == 512.0 && s.eta == -1.0 &&
                     s.transfers == 1 && s.total_transfers == 2 && s.checks == 3 && s.active.size() == 1 &&
                     s.active[0].size == 1024 && s.active[0].bytes == 512 && s.active[0].percent == 50,
                 "stats_from_rc_json maps all fields including null eta -> -1 and active files");

    reqs.clear();
    auto bad_bw = client.set_bwlimit_live("fast");
    test_require(!bad_bw.ok && reqs.empty(), "set_bwlimit_live validates locally and rejects invalid spec without HTTP");
    next_body = { { "rate", "2M" } };
    auto ok_bw = client.set_bwlimit_live("2M");
    test_require(ok_bw.ok && !reqs.empty() && json::parse(reqs.back().body).value("rate", "") == "2M",
                 "set_bwlimit_live sends rate to core/bwlimit");

    // Execution policy matrix.
    TransferOptions plain;
    plain.mode = "copy";
    test_require(choose_execution_backend(plain, false, false).backend == ExecBackend::cli_child,
                 "RC unavailable -> CLI");
    test_require(choose_execution_backend(plain, true, false).backend == ExecBackend::rc_async,
                 "simple copy with RC ready -> rc_async");
    TransferOptions dry = plain; dry.dry_run = true;
    test_require(choose_execution_backend(dry, true, false).backend == ExecBackend::cli_child,
                 "dry_run -> CLI");
    TransferOptions pl = plain; pl.plan = reinterpret_cast<PlanCollector *>(0x1);
    test_require(choose_execution_backend(pl, true, false).backend == ExecBackend::cli_child,
                 "non-null plan pointer -> CLI");
    TransferOptions bi = plain; bi.mode = "bisync";
    test_require(choose_execution_backend(bi, true, false).backend == ExecBackend::cli_child,
                 "bisync -> CLI");
    test_require(choose_execution_backend(plain, true, true).backend == ExecBackend::cli_child,
                 "Drive auto-tune active -> CLI");
    TransferOptions ex = plain; ex.extra_flags = "--ignore-checksum";
    test_require(choose_execution_backend(ex, true, false).backend == ExecBackend::cli_child,
                 "extra_flags non-empty -> CLI");
    TransferOptions ff = plain; ff.files_from = "a.txt";
    test_require(choose_execution_backend(ff, true, false).backend == ExecBackend::cli_child,
                 "files_from non-empty -> CLI in H1");
    test_require(choose_execution_backend(plain, true, false, true).backend == ExecBackend::cli_child,
                 "single_file transfer -> CLI in H1");

    std::string why;
    auto blocks = rc_options_blocks(plain, why);
    test_require(blocks.has_value() && blocks->value("transfers", 0) >= 1 && !blocks->contains("_config"),
                 "rc_options_blocks builds flat top-level options for plain copy");

    TransferOptions filt = plain;
    filt.filters = "- *.tmp\n- *.log\n";
    filt.checksum = true;
    filt.update_existing = true;
    filt.bwlimit = "2M";
    auto fb = rc_options_blocks(filt, why);
    test_require(fb.has_value() && (*fb)["filter"].is_array() && (*fb)["filter"].size() == 2 &&
                     (*fb).value("checksum", false) && (*fb).value("update", false) &&
                     !fb->contains("bwlimit"),
                 "rc_options_blocks maps filter/options and never claims per-task bwlimit applies in RC");

    TransferOptions bw_opt = plain; bw_opt.bwlimit = "2M";
    test_require(choose_execution_backend(bw_opt, true, false).backend == ExecBackend::cli_child,
                 "per-task bwlimit non-empty -> CLI so rclone actually throttles that task");

    test_require(valid_single_bwlimit("2M") && valid_single_bwlimit("512k") && valid_single_bwlimit("") &&
                     valid_single_bwlimit("off") && !valid_single_bwlimit("09:00,2M 18:00,off") &&
                     !valid_single_bwlimit("09:00,2M") && !valid_single_bwlimit("fast"),
                 "valid_single_bwlimit accepts simple rates only and rejects timetable strings");

    // C1: drain_and_stop_rc_job must keep calling stop_job until accepted and wait for finished (or process death).
    {
        int stop_calls = 0, status_calls = 0;
        bool stop_rejects_once = true;
        HttpTransport mock_stop = [&](const std::string &, const std::string &url, const std::string &,
                                     const std::string &, const std::string &, int) -> HttpResponse {
            HttpResponse r; r.ok = true; r.status = 200;
            if (url.find("job/stop") != std::string::npos) {
                ++stop_calls;
                if (stop_rejects_once) {
                    stop_rejects_once = false;
                    r.status = 500; r.body = R"({"error":"busy"})";
                    return r;
                }
                r.body = "{}";
                return r;
            }
            ++status_calls;
            r.body = status_calls >= 5 ? R"({"finished":true,"error":""})" : R"({"finished":false,"error":""})";
            return r;
        };
        RcClient drain_client("http://127.0.0.1:1", "u", "p", mock_stop);
        drain_and_stop_rc_job(drain_client, 77, [] { return true; }, {}, 1);
        test_require(status_calls >= 5, "drain waits until job/status reports finished, not merely after stop_job ACK");
        test_require(stop_calls >= 2, "drain retries job/stop after a failed stop attempt");
    }
    {
        // When rcd process dies while job status cannot be queried, drain returns once process is confirmed dead.
        HttpTransport failing_transport = [](const std::string &, const std::string &, const std::string &,
                                            const std::string &, const std::string &, int) -> HttpResponse {
            HttpResponse r; r.error = "connection refused"; return r;
        };
        RcClient dead_client("http://127.0.0.1:1", "u", "p", failing_transport);
        int alive_checks = 0;
        drain_and_stop_rc_job(dead_client, 78, [&] { return ++alive_checks < 5; }, {}, 1);
        test_require(alive_checks >= 5, "drain holds until rcd process liveness ends or job reports finished");
    }
}
