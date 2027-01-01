#include "rclone.h"
#include "test_assert.h"
#include "vfs.h"

void run_tabs_tests()
{
    using namespace rl;

    {
        TabCollection tc;
        tc.set_tabs(0, { "t0" }, 0);
        test_require(tc.count(0) == 1 && tc.active_id(0) == "t0", "initial single tab active");
        for (int i = 1; i < 8; ++i) {
            const size_t idx = tc.add_tab(0, "t" + std::to_string(i));
            test_require(idx == static_cast<size_t>(i) && tc.active_index(0) == static_cast<size_t>(i),
                         "add_tab appends and activates new tab up to 8");
        }
        test_require(tc.add_tab(0, "t8") == static_cast<size_t>(-1) && tc.count(0) == 8,
                     "9th tab rejected at max 8 per pane");

        // Select middle tab t3 then close background tab t1: active tab id stays t3 though index shifts.
        tc.select_id(0, "t3");
        test_require(tc.remove_tab(0, "t1") && tc.active_id(0) == "t3" && tc.active_index(0) == 2,
                     "closing a background tab keeps active tab id selected");
        // Closing active tab selects adjacent index.
        tc.select_index(0, 1);
        const std::string next_after = tc.id_at(0, 2);
        test_require(tc.remove_tab(0, tc.active_id(0)) && tc.active_id(0) == next_after,
                     "closing active tab activates adjacent tab at same index");

        TabCollection one;
        one.set_tabs(0, { "only" }, 0);
        test_require(!one.remove_tab(0, "only") && one.count(0) == 1,
                     "last remaining tab cannot be closed");
        one.set_tabs(1, {}, 99);
        test_require(one.count(1) >= 1 && one.active_index(1) < one.count(1),
                     "set_tabs with empty ids seeds one valid non-empty tab");
        std::vector<std::string> ten;
        for (int i = 0; i < 10; ++i) ten.push_back("x" + std::to_string(i));
        one.set_tabs(1, ten, 99);
        test_require(one.count(1) == 8 && one.active_index(1) == 7 && one.index_of_id(1, "not-there") == -1,
                     "set_tabs truncates to 8 and clamps active index");
        test_require(!tc.select_index(9, 0) && !tc.select_index(0, 99), "out-of-range side/index rejected");
    }

    {
        Rclone r;
        r.set_executable("rclone-test.exe");
        r.set_config_path("C:\\cfg\\alt.conf");
        std::vector<std::string> seen_args;
        r.set_process_runner_for_tests([&](const std::string &, const std::vector<std::string> &args,
                                            const LineCallback &, const LineCallback &,
                                            ProcessHandle *, const RunProcessOptions &) {
            seen_args = args;
            ProcessResult res;
            res.started = true;
            res.exit_code = 0;
            res.out = "d41d8cd98f00b204e9800998ecf8427e  fichero.txt\n";
            return res;
        });
        std::string err;
        const std::string h = r.file_hash("drive:carpeta/fichero.txt", "MD5", err);
        test_require(h == "d41d8cd98f00b204e9800998ecf8427e", "file_hash parses 32-char hex from hashsum output");
        bool has_hashsum = false, has_md5 = false, has_cfg = false;
        for (const auto &a : seen_args) {
            if (a == "hashsum") has_hashsum = true;
            if (a == "MD5" || a == "md5") has_md5 = true;
            if (a == "--config=C:\\cfg\\alt.conf") has_cfg = true;
        }
        test_require(has_hashsum && has_md5 && has_cfg, "file_hash uses hashsum MD5 with --config profile");

        r.set_process_runner_for_tests([](const std::string &, const std::vector<std::string> &,
                                           const LineCallback &, const LineCallback &, ProcessHandle *,
                                           const RunProcessOptions &) {
            ProcessResult res; res.started = true; res.exit_code = 1; res.err = "hash not supported by backend";
            return res;
        });
        const std::string bad = r.file_hash("drive:x", "MD5", err);
        test_require(bad.empty() && !err.empty(), "file_hash returns error message when hashsum fails");
        test_require(!r.file_hash("--config=evil", "MD5", err).size() && !err.empty(),
                     "file_hash rejects flag-like path specs");
    }
}
