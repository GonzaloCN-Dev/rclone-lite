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

    {
        // clear_history persists empty list and blocks stale in-memory histories from resurrecting old entries.
        Store seed;
        Job j; j.id = "JC"; j.name = "ClearJob"; j.source = "A"; j.destinations = { "B" };
        seed.jobs = { j };
        HistoryEntry old_h;
        old_h.time = now_unix() - 3600; old_h.job = "ClearJob"; old_h.destination = "B"; old_h.status = "ok";
        seed.add_history(old_h);
        HistoryEntry secret_h = old_h;
        secret_h.time -= 10; secret_h.error = "https://user:SecretoPass@host/ruta";
        seed.add_history(secret_h);
        test_require(seed.save(), "history clear seed save");
        {
            std::string raw_hist;
            std::ifstream hf(fs::path(Store::data_dir()) / L"history.json", std::ios::binary);
            std::stringstream ss; ss << hf.rdbuf(); raw_hist = ss.str();
            test_require(raw_hist.find("SecretoPass") == std::string::npos,
                         "history.json on disk never stores unredacted URL credentials");
        }

        Store stale_holder;
        stale_holder.load(); // holds old history in memory like a long-lived background process

        Store clearer;
        clearer.load();
        test_require(clearer.clear_history(), "clear_history writes empty history to disk");
        {
            Store after;
            after.load();
            test_require(after.history.empty(), "history is empty on disk after clear_history");
        }
        // Stale holder finishes another task later and saves (with empty job_ids it still merges its history).
        HistoryEntry fresh_h;
        fresh_h.time = now_unix() + 2; fresh_h.job = "ClearJob"; fresh_h.destination = "B"; fresh_h.status = "ok";
        stale_holder.add_history(fresh_h);
        test_require(stale_holder.save_for_jobs({}), "stale process partial save succeeds");
        Store after2;
        after2.load();
        int old_present = 0, new_present = 0;
        for (const auto &h : after2.history) {
            if (h.time <= now_unix() - 100) ++old_present;
            if (h.time >= now_unix()) ++new_present;
        }
        test_require(old_present == 0 && new_present == 1,
                     "stale process does not resurrect cleared history entries but keeps its new result");
    }

    {
        // Equal last_run: disk status written later via save_for_jobs must survive an unrelated GUI save().
        Store s1;
        Store gui_early; gui_early.load();
        s1.load();
        Job *j = s1.jobs.empty() ? nullptr : &s1.jobs.front();
        test_require(j != nullptr, "job exists for equal last_run merge test");
        const std::string jid = j->id;
        j->last_run = 7777; j->schedule.last_run = 7777; j->last_status = ""; j->status_ms = 7777000;
        test_require(s1.save_for_jobs({ jid }), "headless claim save succeeds");

        Store gui_stale;
        gui_stale.load(); // reads claimed state (last_status = "")
        s1.load();
        s1.find_job(jid)->last_status = "error";
        test_require(s1.save_for_jobs({ jid }), "headless completion status save succeeds");

        gui_stale.save(); // unrelated GUI save must not clobber headless error status
        Store fresh;
        fresh.load();
        test_require(fresh.find_job(jid)->last_status == "error",
                     "GUI save() preserves newer disk last_status when last_run is equal");

        // Non-empty -> non-empty status transition (error -> ok) with same last_run via status_ms.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        s1.find_job(jid)->last_status = "ok";
        test_require(s1.save_for_jobs({ jid }), "second status save succeeds");
        gui_stale.save();
        Store fresh2;
        fresh2.load();
        test_require(fresh2.find_job(jid)->last_status == "ok",
                     "newer status_ms wins non-empty vs non-empty transition at equal last_run");

        // refresh_job_run_marks updates schedule marks from disk except excluded running ids.
        test_require(gui_stale.find_job(jid)->schedule.last_run != 8888, "precondition old schedule mark");
        s1.find_job(jid)->schedule.last_run = 8888; s1.find_job(jid)->last_run = 8888;
        s1.save_for_jobs({ jid });
        gui_stale.refresh_job_run_marks({ jid });
        test_require(gui_stale.find_job(jid)->schedule.last_run != 8888,
                     "refresh_job_run_marks leaves locally running excluded job untouched");
        gui_stale.refresh_job_run_marks({});
        test_require(gui_stale.find_job(jid)->schedule.last_run == 8888,
                     "refresh_job_run_marks syncs non-excluded schedule marks from disk");
    }

    {
        // Refuse to overwrite an existing jobs.json with [] when fresh read fails.
        Store mem;
        mem.load();
        const fs::path jobs_file = fs::path(Store::data_dir()) / L"jobs.json";
        {
            std::ofstream bad(jobs_file, std::ios::binary | std::ios::trunc);
            bad << "{not json at all";
        }
        const bool ok = mem.save_for_jobs({ "whatever" });
        std::string content;
        std::ifstream rf(jobs_file, std::ios::binary);
        std::stringstream ss; ss << rf.rdbuf(); content = ss.str();
        test_require(!ok && content == "{not json at all",
                     "save_for_jobs aborts instead of overwriting unreadable jobs.json with []");
    }

    fs::remove_all(base, ec);
}
