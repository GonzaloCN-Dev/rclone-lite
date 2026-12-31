#include "store.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include <nlohmann/json.hpp>
#include "jsonutil.h"
#include "secrets.h"
#include "slots.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace rl {

namespace {

constexpr size_t kMaxHistory = 500;

json options_to_json_impl(const TransferOptions &o)
{
    return { { "mode", o.mode },
             { "transfers", o.transfers },
             { "checkers", o.checkers },
             { "dry_run", o.dry_run },
             { "checksum", o.checksum },
             { "size_only", o.size_only },
             { "ignore_existing", o.ignore_existing },
             { "update_existing", o.update_existing },
             { "bwlimit", o.bwlimit },
             { "filters", o.filters },
             { "extra_flags", o.extra_flags } };
}

TransferOptions options_from_json_impl(const json &j)
{
    TransferOptions o;
    if (!j.is_object())
        return o;
    o.mode = jv(j, "mode", o.mode);
    o.transfers = jv(j, "transfers", o.transfers);
    o.checkers = jv(j, "checkers", o.checkers);
    o.dry_run = jv(j, "dry_run", o.dry_run);
    o.checksum = jv(j, "checksum", o.checksum);
    o.size_only = jv(j, "size_only", o.size_only);
    o.ignore_existing = jv(j, "ignore_existing", o.ignore_existing);
    o.update_existing = jv(j, "update_existing", o.update_existing);
    o.bwlimit = jv(j, "bwlimit", o.bwlimit);
    o.filters = jv(j, "filters", o.filters);
    o.extra_flags = jv(j, "extra_flags", o.extra_flags);
    return o;
}

json job_to_json(const Job &j)
{
    return { { "id", j.id },
             { "name", j.name },
             { "source", j.source },
             { "destinations", j.destinations },
             { "options", options_to_json_impl(j.options) },
             { "schedule",
               { { "enabled", j.schedule.enabled },
                 { "kind", j.schedule.kind },
                 { "interval_minutes", j.schedule.interval_minutes },
                 { "daily_time", j.schedule.daily_time },
                 { "last_run", j.schedule.last_run } } },
             { "created", j.created },
             { "last_run", j.last_run },
             { "last_status", j.last_status },
             { "status_ms", j.status_ms } };
}

Job job_from_json(const json &j)
{
    Job job;
    job.id = jv(j, "id", "");
    if (job.id.empty())
        job.id = new_id();
    job.name = jv(j, "name", "Trabajo");
    job.source = jv(j, "source", "");
    if (j.contains("destinations") && j["destinations"].is_array())
        for (const auto &d : j["destinations"])
            if (d.is_string())
                job.destinations.push_back(d.get<std::string>());
    job.options = options_from_json_impl(jv(j, "options", json::object()));
    if (j.contains("schedule") && j["schedule"].is_object()) {
        const auto &s = j["schedule"];
        job.schedule.enabled = jv(s, "enabled", false);
        job.schedule.kind = jv(s, "kind", "interval") == "daily" ? "daily" : "interval";
        // 0 or a negative interval would make the scheduler fire the job on every check.
        job.schedule.interval_minutes = std::clamp(jv(s, "interval_minutes", 60), 1, 100000);
        job.schedule.daily_time = jv(s, "daily_time", "02:00");
        job.schedule.last_run = jv(s, "last_run", static_cast<int64_t>(0));
    }
    job.created = jv(j, "created", static_cast<int64_t>(0));
    job.last_run = jv(j, "last_run", static_cast<int64_t>(0));
    job.last_status = jv(j, "last_status", "");
    job.status_ms = jv(j, "status_ms", static_cast<int64_t>(0));
    return job;
}

bool read_file(const fs::path &p, std::string &out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// Replaces `p` in one step and keeps the previous valid version as "<p>.bak".
bool write_file_atomic(const fs::path &p, const std::string &data)
{
    static std::atomic<unsigned long long> seq { 1 };
    std::error_code ec;
    std::string current;
    bool had = read_file(p, current);
    if (had && current == data)
        return true;
    if (had && !current.empty() && json::accept(current)) {
        fs::path bak = p;
        bak += L".bak";
        fs::copy_file(p, bak, fs::copy_options::overwrite_existing, ec);
        if (ec)
            return false;
    }

    fs::path tmp = p;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(seq.fetch_add(1)) + L".tmp";
    bool wrote = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << data;
        f.flush();
        wrote = static_cast<bool>(f);
    }
    if (!wrote || !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

Settings settings_from_json(const json &j)
{
    Settings s;
    s.rclone_path = jv(j, "rclone_path", "");
    s.dark_theme = jv(j, "dark_theme", true);
    s.transfers = jv(j, "transfers", 4);
    s.checkers = jv(j, "checkers", 8);
    s.confirm_delete = jv(j, "confirm_delete", true);
    s.notify_done = jv(j, "notify_done", true);
    s.notify_failures = jv(j, "notify_failures", true);
    s.minimize_to_tray = jv(j, "minimize_to_tray", false);
    s.auto_update = jv(j, "auto_update", true);
    s.auto_tune = jv(j, "auto_tune", true);
    s.update_existing = jv(j, "update_existing", false);
    s.background_schedules = jv(j, "background_schedules", false);
    s.history_cleared_at = jv(j, "history_cleared_at", static_cast<int64_t>(0));
    s.max_parallel_jobs = std::clamp(jv(j, "max_parallel_jobs", 2), 1, 8);
    s.use_rc_daemon = jv(j, "use_rc_daemon", true);
    s.use_managed_rclone = jv(j, "use_managed_rclone", false);
    s.rclone_managed_version = jv(j, "rclone_managed_version", std::string("v1.76.0"));
    s.rclone_config_path = jv(j, "rclone_config_path", "");
    s.rclone_config_pass_enc = jv(j, "rclone_config_pass_enc", "");
    s.bwlimit = jv(j, "bwlimit", "");
    s.extra_flags = jv(j, "extra_flags", "");
    return s;
}

json settings_to_json(const Settings &s)
{
    return { { "rclone_path", s.rclone_path },
             { "dark_theme", s.dark_theme },
             { "transfers", s.transfers },
             { "checkers", s.checkers },
             { "confirm_delete", s.confirm_delete },
             { "notify_done", s.notify_done },
             { "notify_failures", s.notify_failures },
             { "minimize_to_tray", s.minimize_to_tray },
             { "auto_update", s.auto_update },
             { "auto_tune", s.auto_tune },
             { "update_existing", s.update_existing },
             { "background_schedules", s.background_schedules },
             { "history_cleared_at", s.history_cleared_at },
             { "max_parallel_jobs", s.max_parallel_jobs },
             { "use_rc_daemon", s.use_rc_daemon },
             { "use_managed_rclone", s.use_managed_rclone },
             { "rclone_managed_version", s.rclone_managed_version },
             { "rclone_config_path", s.rclone_config_path },
             { "rclone_config_pass_enc", s.rclone_config_pass_enc },
             { "bwlimit", s.bwlimit },
             { "extra_flags", s.extra_flags } };
}

json jobs_to_json(const std::vector<Job> &jobs)
{
    json arr = json::array();
    for (const auto &j : jobs)
        arr.push_back(job_to_json(j));
    return arr;
}

json history_to_json(const std::vector<HistoryEntry> &history)
{
    json arr = json::array();
    for (const auto &h : history)
        arr.push_back({ { "time", h.time }, { "job", h.job }, { "mode", h.mode }, { "source", h.source },
                        { "destination", h.destination }, { "status", h.status }, { "trigger", h.trigger },
                        { "bytes", h.bytes }, { "files", h.files }, { "seconds", h.seconds }, { "error", redact_secrets(h.error) } });
    return arr;
}

std::string history_key(const HistoryEntry &h)
{
    return std::to_string(h.time) + "\n" + h.job + "\n" + h.destination + "\n" + h.status + "\n" + h.trigger;
}

std::vector<HistoryEntry> parse_history_json(const json &j)
{
    std::vector<HistoryEntry> out;
    if (!j.is_array())
        return out;
    for (const auto &e : j) {
        if (!e.is_object())
            continue;
        HistoryEntry h;
        h.time = jv(e, "time", static_cast<int64_t>(0));
        h.job = jv(e, "job", "");
        h.mode = jv(e, "mode", "");
        h.source = jv(e, "source", "");
        h.destination = jv(e, "destination", "");
        h.status = jv(e, "status", "");
        h.trigger = jv(e, "trigger", "manual");
        h.bytes = jv(e, "bytes", static_cast<int64_t>(0));
        h.files = jv(e, "files", static_cast<int64_t>(0));
        h.seconds = jv(e, "seconds", 0.0);
        h.error = jv(e, "error", "");
        out.push_back(std::move(h));
    }
    return out;
}

// Reads a JSON file without producing .corrupt side effects (used inside the merge critical section).
bool read_json_quiet(const fs::path &p, json &out)
{
    std::string text;
    if (!read_file(p, text))
        return false;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded())
        return false;
    out = std::move(j);
    return true;
}

std::vector<HistoryEntry> merge_histories(const std::vector<HistoryEntry> &local,
                                          const std::vector<HistoryEntry> &disk)
{
    std::vector<HistoryEntry> out;
    std::vector<char> used(disk.size(), 0);
    std::vector<std::string> local_keys;
    local_keys.reserve(local.size());
    for (const auto &h : local)
        local_keys.push_back(history_key(h));
    for (size_t i = 0; i < disk.size(); ++i)
        if (std::find(local_keys.begin(), local_keys.end(), history_key(disk[i])) != local_keys.end())
            used[i] = 1;
    // Local (most recent) entries first, then any disk entries not already represented locally.
    out = local;
    for (size_t i = 0; i < disk.size(); ++i)
        if (!used[i])
            out.push_back(disk[i]);
    std::sort(out.begin(), out.end(), [](const HistoryEntry &a, const HistoryEntry &b) { return a.time > b.time; });
    if (out.size() > kMaxHistory)
        out.resize(kMaxHistory);
    return out;
}

// Reads <dir>/<name> as a JSON array or object. An unreadable file is never silently replaced by
// an empty list: the backup is tried first, and the damaged file is kept as "<name>.corrupt".
bool load_json(const fs::path &dir, const wchar_t *name, bool want_array, json &out,
               std::vector<std::string> &warnings)
{
    fs::path p = dir / name;
    auto usable = [&](const fs::path &f, json &dst) {
        std::string text;
        if (!read_file(f, text))
            return false;
        json j = json::parse(text, nullptr, false);
        if (want_array ? !j.is_array() : !j.is_object())
            return false;
        dst = std::move(j);
        return true;
    };
    std::error_code ec;
    if (!fs::exists(p, ec))
        return false;
    if (usable(p, out))
        return true;

    std::string label = wide_to_utf8(name);
    fs::path bad = p;
    bad += L".corrupt";
    fs::copy_file(p, bad, fs::copy_options::overwrite_existing, ec);
    fs::path bak = p;
    bak += L".bak";
    if (usable(bak, out)) {
        warnings.push_back("No se pudo leer " + label + ". Se recuperó la copia de seguridad anterior; el archivo dañado quedó como " +
                           label + ".corrupt.");
        return true;
    }
    warnings.push_back("No se pudo leer " + label + " y se ha empezado con datos vacíos. El archivo dañado quedó guardado como " +
                       label + ".corrupt en " + wide_to_utf8(dir.wstring()) + ".");
    return false;
}

} // namespace

std::string new_id()
{
    static std::mt19937_64 rng { std::random_device {}() };
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(rng()));
    return buf;
}

json options_to_json(const TransferOptions &o)
{
    return options_to_json_impl(o);
}

TransferOptions options_from_json(const json &j)
{
    return options_from_json_impl(j);
}

int64_t now_unix_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

int64_t now_unix()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
}

std::string format_time(int64_t t)
{
    if (t <= 0)
        return "-";
    std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm {};
    localtime_s(&tm, &tt);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string format_duration(double seconds)
{
    auto s = static_cast<int64_t>(seconds + 0.5);
    char buf[32];
    if (s >= 3600)
        std::snprintf(buf, sizeof(buf), "%lldh %02lldm %02llds", static_cast<long long>(s / 3600),
                      static_cast<long long>((s % 3600) / 60), static_cast<long long>(s % 60));
    else if (s >= 60)
        std::snprintf(buf, sizeof(buf), "%lldm %02llds", static_cast<long long>(s / 60),
                      static_cast<long long>(s % 60));
    else
        std::snprintf(buf, sizeof(buf), "%llds", static_cast<long long>(s));
    return buf;
}

std::string Store::data_dir()
{
    wchar_t buf[MAX_PATH];
    fs::path base;
    if (GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH))
        base = buf;
    else
        base = fs::temp_directory_path();
    fs::path dir = base / L"RcloneLite";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return wide_to_utf8(dir.wstring());
}

void Store::load()
{
    fs::path dir = fs::path(utf8_to_wide(data_dir()));
    json j;
    warnings.clear();

    if (load_json(dir, L"settings.json", false, j, warnings))
        settings = settings_from_json(j);

    jobs.clear();
    if (load_json(dir, L"jobs.json", true, j, warnings))
        for (const auto &e : j)
            if (e.is_object())
                jobs.push_back(job_from_json(e));

    history.clear();
    if (load_json(dir, L"history.json", true, j, warnings)) {
        for (const auto &e : j) {
            HistoryEntry h;
            h.time = jv(e, "time", static_cast<int64_t>(0));
            h.job = jv(e, "job", "");
            h.mode = jv(e, "mode", "");
            h.source = jv(e, "source", "");
            h.destination = jv(e, "destination", "");
            h.status = jv(e, "status", "");
            h.trigger = jv(e, "trigger", "manual");
            h.bytes = jv(e, "bytes", static_cast<int64_t>(0));
            h.files = jv(e, "files", static_cast<int64_t>(0));
            h.seconds = jv(e, "seconds", 0.0);
            h.error = jv(e, "error", "");
            history.push_back(std::move(h));
        }
    }

    mounts.clear();
    if (load_json(dir, L"mounts.json", true, j, warnings)) {
        for (const auto &e : j) {
            MountDef m;
            m.id = jv(e, "id", new_id());
            m.name = jv(e, "name", "");
            m.spec = jv(e, "spec", "");
            m.mountpoint = jv(e, "mountpoint", "");
            m.cache_mode = jv(e, "cache_mode", "full");
            m.read_only = jv(e, "read_only", false);
            m.auto_mount = jv(e, "auto_mount", false);
            mounts.push_back(std::move(m));
        }
    }
}

bool Store::save() const
{
    auto lock = acquire_named_mutex(store_lock_mutex_name(), 5000);
    if (!lock) {
        save_error = "bloqueo de almacén ocupado";
        return false;
    }
    fs::path dir = fs::path(utf8_to_wide(data_dir()));
    std::string failed;
    auto put = [&](const wchar_t *name, const std::string &data) {
        if (!write_file_atomic(dir / name, data))
            failed += (failed.empty() ? "" : ", ") + wide_to_utf8(name);
    };

    // Merge with any concurrent updates made by a background process under StoreLock.
    std::vector<Job> out_jobs = jobs;
    std::vector<HistoryEntry> out_history = history;
    int64_t cleared_at = settings.history_cleared_at;
    json sj;
    if (read_json_quiet(dir / L"settings.json", sj) && sj.is_object())
        cleared_at = std::max(cleared_at, settings_from_json(sj).history_cleared_at);

    json dj;
    if (read_json_quiet(dir / L"jobs.json", dj) && dj.is_array()) {
        for (const auto &e : dj) {
            Job dj_job = job_from_json(e);
            for (auto &local : out_jobs)
                if (local.id == dj_job.id) {
                    const int64_t lt = local.status_ms > 0 ? local.status_ms : local.last_run * 1000;
                    const int64_t dt = dj_job.status_ms > 0 ? dj_job.status_ms : dj_job.last_run * 1000;
                    if (dt > lt || (dt == lt && local.last_status.empty() && !dj_job.last_status.empty())) {
                        local.last_run = dj_job.last_run;
                        local.last_status = dj_job.last_status;
                        local.status_ms = dj_job.status_ms;
                        local.schedule.last_run = dj_job.schedule.last_run;
                    }
                }
        }
    }
    if (read_json_quiet(dir / L"history.json", dj)) {
        std::vector<HistoryEntry> disk_hist;
        for (const auto &h : parse_history_json(dj))
            if (h.time >= cleared_at)
                disk_hist.push_back(h);
        std::vector<HistoryEntry> local_hist;
        for (const auto &h : history)
            if (h.time >= cleared_at)
                local_hist.push_back(h);
        out_history = merge_histories(local_hist, disk_hist);
    }

    Settings s_out = settings;
    s_out.history_cleared_at = cleared_at;
    put(L"settings.json", settings_to_json(s_out).dump(2, ' ', false, json::error_handler_t::replace));
    put(L"jobs.json", jobs_to_json(out_jobs).dump(2, ' ', false, json::error_handler_t::replace));
    put(L"history.json", history_to_json(out_history).dump(1, ' ', false, json::error_handler_t::replace));

    json mj = json::array();
    for (const auto &m : mounts)
        mj.push_back({ { "id", m.id },
                       { "name", m.name },
                       { "spec", m.spec },
                       { "mountpoint", m.mountpoint },
                       { "cache_mode", m.cache_mode },
                       { "read_only", m.read_only },
                       { "auto_mount", m.auto_mount } });
    put(L"mounts.json", mj.dump(2, ' ', false, json::error_handler_t::replace));
    save_error = failed;
    return failed.empty();
}

bool Store::save_for_jobs(const std::vector<std::string> &job_ids)
{
    auto lock = acquire_named_mutex(store_lock_mutex_name(), 10000);
    if (!lock) {
        save_error = "bloqueo de almacén ocupado (save_for_jobs)";
        return false;
    }
    fs::path dir = fs::path(utf8_to_wide(data_dir()));
    std::error_code ec;

    json dj;
    if (fs::exists(dir / L"jobs.json", ec) && !read_json_quiet(dir / L"jobs.json", dj)) {
        save_error = "jobs.json no se pudo leer para fusionar (no se sobrescribe)";
        return false;
    }
    std::vector<Job> disk_jobs;
    if (dj.is_array())
        for (const auto &e : dj)
            if (e.is_object())
                disk_jobs.push_back(job_from_json(e));

    json hj;
    if (fs::exists(dir / L"history.json", ec) && !read_json_quiet(dir / L"history.json", hj)) {
        save_error = "history.json no se pudo leer para fusionar (no se sobrescribe)";
        return false;
    }
    int64_t cleared_at = 0;
    json sj;
    if (read_json_quiet(dir / L"settings.json", sj) && sj.is_object())
        cleared_at = settings_from_json(sj).history_cleared_at;

    std::vector<HistoryEntry> disk_history;
    for (const auto &h : parse_history_json(hj))
        if (h.time >= cleared_at)
            disk_history.push_back(h);

    const int64_t stamp_ms = now_unix_ms();
    for (const auto &id : job_ids) {
        const Job *local = find_job(id);
        if (!local)
            continue;
        for (auto &djb : disk_jobs)
            if (djb.id == id) {
                djb.last_run = local->last_run;
                djb.last_status = local->last_status;
                djb.schedule.last_run = local->schedule.last_run;
                djb.status_ms = stamp_ms;
            }
    }

    // Only local history entries newer than any clear and not already on disk get merged.
    std::vector<HistoryEntry> fresh_local;
    for (const auto &h : history) {
        if (h.time < cleared_at)
            continue;
        const std::string key = history_key(h);
        bool exists = false;
        for (const auto &dh : disk_history)
            if (history_key(dh) == key) {
                exists = true;
                break;
            }
        if (!exists)
            fresh_local.push_back(h);
    }
    std::vector<HistoryEntry> merged_history = merge_histories(fresh_local, disk_history);

    // Writes ONLY jobs.json and history.json (never clobbers settings.json or mounts.json).
    std::string failed;
    auto put = [&](const wchar_t *name, const std::string &data) {
        if (!write_file_atomic(dir / name, data))
            failed += (failed.empty() ? "" : ", ") + wide_to_utf8(name);
    };
    put(L"jobs.json", jobs_to_json(disk_jobs).dump(2, ' ', false, json::error_handler_t::replace));
    put(L"history.json", history_to_json(merged_history).dump(1, ' ', false, json::error_handler_t::replace));

    // Deliberately does NOT mutate this->jobs or this->history: callers (e.g. run_due_jobs_unlocked)
    // iterate over store.jobs by reference while calling save_for_jobs, so mutating containers would dangle them.
    save_error = failed;
    return failed.empty();
}

bool Store::clear_history()
{
    auto lock = acquire_named_mutex(store_lock_mutex_name(), 5000);
    if (!lock)
        return false;
    fs::path dir = fs::path(utf8_to_wide(data_dir()));
    const int64_t now_s = now_unix();
    Settings disk_s = settings;
    json sj;
    if (read_json_quiet(dir / L"settings.json", sj) && sj.is_object())
        disk_s = settings_from_json(sj);
    disk_s.history_cleared_at = now_s;
    settings.history_cleared_at = now_s;
    history.clear();

    const bool ok1 = write_file_atomic(dir / L"history.json", "[]");
    const bool ok2 = write_file_atomic(dir / L"settings.json",
                                       settings_to_json(disk_s).dump(2, ' ', false, json::error_handler_t::replace));
    return ok1 && ok2;
}

void Store::refresh_job_run_marks(const std::vector<std::string> &exclude_ids)
{
    std::error_code ec;
    fs::path path = fs::path(utf8_to_wide(data_dir())) / L"jobs.json";
    if (!fs::exists(path, ec))
        return;
    json dj;
    if (!read_json_quiet(path, dj) || !dj.is_array())
        return;
    std::vector<std::string> excl = exclude_ids;
    for (const auto &e : dj) {
        if (!e.is_object())
            continue;
        const std::string id = jv(e, "id", std::string());
        if (id.empty() || std::find(excl.begin(), excl.end(), id) != excl.end())
            continue;
        Job dj_job = job_from_json(e);
        for (auto &local : jobs)
            if (local.id == id) {
                local.last_run = dj_job.last_run;
                local.schedule.last_run = dj_job.schedule.last_run;
                local.last_status = dj_job.last_status;
                local.status_ms = dj_job.status_ms;
            }
    }
}

Job *Store::find_job(const std::string &id)
{
    for (auto &j : jobs)
        if (j.id == id)
            return &j;
    return nullptr;
}

MountDef *Store::find_mount(const std::string &id)
{
    for (auto &m : mounts)
        if (m.id == id)
            return &m;
    return nullptr;
}

void Store::add_history(HistoryEntry h)
{
    h.error = redact_secrets(h.error);
    history.insert(history.begin(), std::move(h));
    if (history.size() > kMaxHistory)
        history.resize(kMaxHistory);
}

std::string Store::export_jobs_json() const
{
    json arr = json::array();
    for (const auto &j : jobs)
        arr.push_back(job_to_json(j));
    return arr.dump(2, ' ', false, json::error_handler_t::replace);
}

bool Store::parse_jobs_import(const std::string &text, std::vector<Job> &out, ImportReport &rep) const
{
    auto j = json::parse(text, nullptr, false);
    if (!j.is_array())
        return false;
    for (const auto &e : j) {
        ++rep.total;
        if (!e.is_object()) {
            ++rep.skipped;
            continue;
        }
        Job job = job_from_json(e);
        std::erase_if(job.destinations, [](const std::string &d) { return !valid_path_spec(d); });
        if (!valid_path_spec(job.source) || job.destinations.empty()) {
            ++rep.skipped;
            continue;
        }
        job.id = new_id();
        job.last_run = 0;
        job.last_status.clear();
        job.schedule.last_run = 0;
        if (job.schedule.enabled) {
            // A file from someone else must not start running unattended: the user turns it on.
            job.schedule.enabled = false;
            ++rep.schedules_disabled;
        }
        job.options.extra_flags = sanitize_extra_flags(job.options.extra_flags, &rep.removed_flags);
        job.options.files_from.clear();
        if (!valid_bwlimit(job.options.bwlimit))
            job.options.bwlimit.clear();
        if (job.options.mode != "sync" && job.options.mode != "move" && job.options.mode != "bisync")
            job.options.mode = "copy";
        if (job.options.mode == "sync")
            ++rep.sync_jobs;
        out.push_back(std::move(job));
    }
    return true;
}

} // namespace rl
