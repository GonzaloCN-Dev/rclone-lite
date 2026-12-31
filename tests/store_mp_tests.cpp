#include "store.h"
#include "test_assert.h"

#include <windows.h>

#include <barrier>
#include <fstream>
#include <filesystem>
#include <thread>

namespace {

struct AppDataGuard {
    std::wstring prev;
    bool had = false;
    explicit AppDataGuard(const std::wstring &next)
    {
        wchar_t buf[MAX_PATH * 4];
        DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH * 4);
        if (n > 0 && n < MAX_PATH * 4) {
            had = true;
            prev.assign(buf, n);
        }
        _wputenv_s(L"APPDATA", next.c_str());
    }
    ~AppDataGuard()
    {
        if (had)
            _wputenv_s(L"APPDATA", prev.c_str());
        else
            _wputenv_s(L"APPDATA", L"");
    }
};

} // namespace

void run_store_mp_tests()
{
    using namespace rl;
    namespace fs = std::filesystem;

    const fs::path base = fs::temp_directory_path() / (L"RcloneLiteStoreMp_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);
    AppDataGuard guard(base.wstring());

    {
        Store s;
        s.settings.max_parallel_jobs = 5;
        s.settings.use_rc_daemon = false;
        s.settings.use_managed_rclone = true;
        s.settings.rclone_managed_version = "v1.76.0";
        s.settings.rclone_config_path = "D:\\configs\\alt.conf";
        s.settings.rclone_config_pass_enc = "DPAPI_BLOB_TEST";
        test_require(s.save(), "initial Store save succeeds: " + s.save_error);

        Store loaded;
        loaded.load();
        test_require(loaded.settings.max_parallel_jobs == 5 && !loaded.settings.use_rc_daemon &&
                         loaded.settings.use_managed_rclone && loaded.settings.rclone_config_path == "D:\\configs\\alt.conf" &&
                         loaded.settings.rclone_config_pass_enc == "DPAPI_BLOB_TEST",
                     "new Settings fields round-trip through settings.json");

        // Simulate a 1.6 settings.json lacking the new keys -> defaults apply.
        {
            std::ofstream f(fs::path(Store::data_dir()) / L"settings.json", std::ios::binary | std::ios::trunc);
            f << R"({"rclone_path":"C:\\rclone.exe","max_parallel_jobs":99})";
        }
        Store legacy;
        legacy.load();
        test_require(legacy.settings.max_parallel_jobs == 8, "out-of-range max_parallel_jobs (99) clamps to 8");
        test_require(legacy.settings.use_rc_daemon && legacy.settings.rclone_managed_version == "v1.76.0",
                     "legacy settings.json without new keys uses defaults");
    }

    {
        // Seed jobs J1 and J2 on disk.
        Store seed;
        Job j1, j2;
        j1.id = "J1"; j1.name = "Uno"; j1.source = "A"; j1.destinations = { "B" };
        j2.id = "J2"; j2.name = "Dos"; j2.source = "C"; j2.destinations = { "D" };
        seed.jobs = { j1, j2 };
        test_require(seed.save(), "seed jobs save succeeds");

        std::barrier sync_point(2);
        std::thread a([&] {
            for (int it = 0; it < 20; ++it) {
                Store sa;
                sa.load();
                if (Job *j = sa.find_job("J1")) {
                    j->last_status = "error";
                    j->last_run = 1000 + it;
                }
                HistoryEntry h;
                h.time = 100000 + it; h.job = "J1"; h.destination = "B"; h.status = "error";
                sa.add_history(h);
                sync_point.arrive_and_wait();
                test_require(sa.save_for_jobs({ "J1" }), "thread A save_for_jobs succeeds: " + sa.save_error);
            }
        });
        std::thread b([&] {
            for (int it = 0; it < 20; ++it) {
                Store sb;
                sb.load();
                if (Job *j = sb.find_job("J2")) {
                    j->last_status = "ok";
                    j->last_run = 5000 + it;
                }
                HistoryEntry h;
                h.time = 200000 + it; h.job = "J2"; h.destination = "D"; h.status = "ok";
                sb.add_history(h);
                sync_point.arrive_and_wait();
                test_require(sb.save_for_jobs({ "J2" }), "thread B save_for_jobs succeeds: " + sb.save_error);
            }
        });
        a.join();
        b.join();

        Store fresh;
        fresh.load();
        const Job *f1 = nullptr, *f2 = nullptr;
        for (const auto &j : fresh.jobs) {
            if (j.id == "J1") f1 = &j;
            if (j.id == "J2") f2 = &j;
        }
        test_require(f1 && f2 && f1->last_status == "error" && f2->last_status == "ok",
                     "concurrent save_for_jobs preserves status updates for both J1 and J2");
        test_require(f1->last_run == 1019 && f2->last_run == 5019, "latest last_run from each writer survives");
        int h1 = 0, h2 = 0;
        for (const auto &h : fresh.history) {
            if (h.job == "J1") ++h1;
            if (h.job == "J2") ++h2;
        }
        test_require(h1 == 20 && h2 == 20, "no history entries lost under 20 concurrent cross-writer saves");
    }

    {
        // Non-resurrection: another process deletes J2 while our Store still holds it.
        Store stale;
        stale.load();
        stale.find_job("J2")->last_status = "error";
        Store deleter;
        deleter.load();
        deleter.jobs.erase(std::remove_if(deleter.jobs.begin(), deleter.jobs.end(),
                                          [](const Job &j) { return j.id == "J2"; }), deleter.jobs.end());
        test_require(deleter.save(), "delete save succeeds");
        stale.save_for_jobs({ "J2" });

        Store fresh;
        fresh.load();
        test_require(fresh.find_job("J2") == nullptr, "save_for_jobs never resurrects a job deleted by another process");
    }

    fs::remove_all(base, ec);
}
