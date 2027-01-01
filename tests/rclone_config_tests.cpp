#include "rclone.h"
#include "test_assert.h"

namespace {

int count_arg(const std::vector<std::string> &args, const std::string &expected)
{
    int n = 0;
    for (const auto &a : args)
        if (a == expected)
            ++n;
    return n;
}

bool plain_calls_no_config(const std::vector<std::string> &args)
{
    for (const auto &a : args)
        if (a.rfind("--config", 0) == 0)
            return false;
    return true;
}

} // namespace

void run_rclone_config_tests()
{
    using namespace rl;

    struct Call {
        std::vector<std::string> args;
        RunProcessOptions opts;
    };
    std::vector<Call> calls;

    Rclone r;
    r.set_executable("rclone-test.exe");
    r.set_process_runner_for_tests([&](const std::string &, const std::vector<std::string> &args,
                                        const LineCallback &, const LineCallback &,
                                        ProcessHandle *, const RunProcessOptions &opts) {
        calls.push_back({ args, opts });
        ProcessResult res;
        res.started = true;
        res.exit_code = 0;
        res.out = (args[0] == "lsjson") ? "[]" : "{}";
        return res;
    });

    r.set_remote_types({ { "gdrive", "drive", false } });
    r.set_config_path("C:\\mi config\\rclone.conf");
    r.set_config_pass("ClavePassConfig");
    test_require(r.config_path() == "C:\\mi config\\rclone.conf", "config_path getter returns set value");

    r.list_remotes();
    r.list("drive:folder");
    TransferOptions opt;
    r.transfer("C:/a", "drive:b", opt, {}, {}, nullptr);
    r.mkdir("drive:c");
    r.about("drive:");

    test_require(calls.size() == 5, "runner mock captured all five Rclone operations");
    for (const auto &c : calls) {
        test_require(count_arg(c.args, "--config=C:\\mi config\\rclone.conf") == 1,
                     "every Rclone CLI call carries --config exactly once, including config commands");
        bool has_pass = false;
        for (const auto &[k, v] : c.opts.env_overrides)
            if (k == L"RCLONE_CONFIG_PASS" && v == L"ClavePassConfig")
                has_pass = true;
        test_require(has_pass, "every Rclone CLI call receives RCLONE_CONFIG_PASS in private env_overrides");
    }

    // Empty config path & pass -> no extra flag and no secret env.
    calls.clear();
    Rclone plain;
    plain.set_executable("rclone-test.exe");
    plain.set_process_runner_for_tests([&](const std::string &, const std::vector<std::string> &args,
                                           const LineCallback &, const LineCallback &,
                                           ProcessHandle *, const RunProcessOptions &opts) {
        calls.push_back({ args, opts });
        ProcessResult res; res.started = true; res.exit_code = 0; res.out = "[]";
        return res;
    });
    plain.list("drive:x");
    test_require(calls.size() == 1 && plain_calls_no_config(calls[0].args) && calls[0].opts.env_overrides.empty(),
                 "without profile overrides no --config or RCLONE_CONFIG_PASS is added");

    TransferOptions tune_opt;
    test_require(r.will_auto_tune("gdrive:src", "local:dst", tune_opt), "auto_tune applies on Drive src");
    test_require(!r.will_auto_tune("s3:src", "local:dst", tune_opt), "auto_tune does not apply on S3");
    TransferOptions custom_pacer = tune_opt;
    custom_pacer.extra_flags = "--drive-pacer-min-sleep=50ms";
    test_require(!r.will_auto_tune("gdrive:src", "local:dst", custom_pacer),
                 "auto_tune is bypassed when user already sets --drive-pacer");
    {
        bool got_handle = false;
        int got_timeout = 0;
        Rclone lc;
        lc.set_executable("rclone-test.exe");
        lc.set_process_runner_for_tests([&](const std::string &, const std::vector<std::string> &args,
                                             const LineCallback &, const LineCallback &,
                                             ProcessHandle *h, const RunProcessOptions &opts) {
            got_handle = (h != nullptr);
            got_timeout = opts.timeout_ms;
            ProcessResult res; res.started = true; res.exit_code = 0;
            res.out = R"([{"Name":"f.txt","Size":123,"IsDir":false}])";
            return res;
        });
        std::string err;
        ProcessHandle ph;
        auto entries = lc.list_cancellable("drive:dir", &ph, 30000, &err);
        test_require(entries && entries->size() == 1 && (*entries)[0].size == 123 && got_handle && got_timeout == 30000,
                     "list_cancellable forwards ProcessHandle and timeout_ms to run_process");
    }

    r.set_auto_tune(false);
    test_require(!r.will_auto_tune("gdrive:src", "local:dst", tune_opt), "will_auto_tune respects disabled auto_tune");
}
