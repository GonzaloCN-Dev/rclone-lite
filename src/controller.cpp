#include "app.h"
#include "close_policy.h"
#include "daemon.h"
#include "diagnostics.h"
#include "config_crypto.h"
#include "explorer_store.h"
#include "vfs.h"
#include "close_policy.h"
#include "queue.h"
#include "rc.h"
#include "rclone_manager.h"
#include "secrets.h"
#include "slots.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "jsonutil.h"
#include "platform.h"
#include "proc.h"
#include "providers.h"
#include "rclone.h"
#include "scheduler.h"
#include "store.h"
#include "updater.h"

using namespace rl;

namespace {

std::atomic<bool> g_alive { true };

template<class F>
void post(F f)
{
    slint::invoke_from_event_loop([f = std::move(f)]() mutable {
        if (!g_alive)
            return;
        try {
            f();
        } catch (const std::exception &e) {
            rl::plat::log_error(std::string("Excepción en la interfaz: ") + e.what());
        } catch (...) {
            rl::plat::log_error("Excepción desconocida en la interfaz");
        }
    });
}

// Worker threads must never let an exception escape: that terminates the whole process.
template<class F>
void spawn(F f)
{
    std::thread([f = std::move(f)]() mutable {
        try {
            f();
        } catch (const std::exception &e) {
            rl::plat::log_error(std::string("Excepción en un hilo de trabajo: ") + e.what());
        } catch (...) {
            rl::plat::log_error("Excepción desconocida en un hilo de trabajo");
        }
    }).detach();
}

void stop_walk(const std::shared_ptr<std::atomic<bool>> &flag, const std::shared_ptr<ProcessHandle> &proc)
{
    if (flag)
        flag->store(true);
    if (proc)
        proc->kill();
}

slint::SharedString S(const std::string &s)
{
    return slint::SharedString(std::string_view(s));
}

std::string T(const slint::SharedString &s)
{
    return std::string(std::string_view(s));
}

std::string trim(const std::string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> split_lines(const std::string &s)
{
    std::vector<std::string> v;
    std::istringstream is(s);
    for (std::string l; std::getline(is, l);) {
        l = trim(l);
        if (!l.empty())
            v.push_back(l);
    }
    return v;
}

int parse_int(const std::string &s, int def, int lo, int hi)
{
    try {
        int v = std::stoi(trim(s));
        return std::clamp(v, lo, hi);
    } catch (...) {
        return def;
    }
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string now_clock()
{
    std::time_t t = std::time(nullptr);
    std::tm tm {};
    localtime_s(&tm, &t);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}

struct Step {
    std::string src, dst;
    bool file = false;
    std::string mode = "copy";
    TransferOptions opt;
    std::string temp_file;
    std::vector<std::string> list_names; // written to a temporary --files-from list when the step starts
};

struct Task {
    std::string id;
    std::string title;
    std::string route;
    std::string job_id;
    std::string job_name;
    std::string trigger = "manual";
    std::string mode;
    bool dry = false;
    ProcessHandle handle;
    float progress = 0;
    std::string speed;
    std::string detail = "Iniciando…";
    double speed_val = 0;
    bool throttled = false;
    bool auth_noted = false;
    int64_t bytes = 0, total = 0, files = 0;
    bool queued = false;
    std::vector<std::string> conflict_keys;
    std::vector<Step> saved_steps; // without temp files; used to restore the queue after a restart
    std::function<void()> retry;
    std::shared_ptr<PlanCollector> plan;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

struct PendingTask {
    std::shared_ptr<Task> task;
    std::vector<Step> steps;
    std::function<void(bool, bool, const std::string &)> on_done;
};

struct PaneState {
    std::string id = new_id();
    std::string remote; // empty => local disk
    std::string path;
    std::vector<Entry> entries;
    std::set<std::string> selected;
    int anchor = -1;
    std::string sort_key = "name";
    bool sort_asc = true;
    NavHistory hist;
    int gen = 0;
    bool loaded_once = false;
    bool loading = false;
    std::string error;
    std::map<std::string, int64_t> dir_sizes;
    std::string filter_text;
    std::vector<Entry> all_entries;
    bool searching = false;
    std::string search_query;
    std::string search_banner;
    std::string last_search_query;
    std::shared_ptr<std::atomic<bool>> search_cancel;
    std::shared_ptr<ProcessHandle> search_proc;
    int search_gen = 0;
    bool search_busy = false;
    bool sizes_busy = false;
    int size_gen = 0;
    std::shared_ptr<std::atomic<bool>> sizes_cancel;
    std::shared_ptr<ProcessHandle> size_proc;
    std::shared_ptr<slint::VectorModel<FileRow>> model = std::make_shared<slint::VectorModel<FileRow>>();

    bool drives_view() const { return remote.empty() && path.empty(); }
    std::string spec() const { return remote.empty() ? path : remote + ":" + path; }
};

struct MountRt {
    std::string state = "unmounted";
    std::shared_ptr<ProcessHandle> handle;
    std::string detail;
};

bool is_throttle_message(const std::string &msg)
{
    std::string l = lower(msg);
    return l.find("quota exceeded") != std::string::npos || l.find("ratelimitexceeded") != std::string::npos
           || l.find("rate limit exceeded") != std::string::npos || l.find("too many requests") != std::string::npos;
}

bool is_drive_letter(const std::string &s)
{
    return s.size() == 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':';
}

std::string normalize_path(bool local, std::string p)
{
    p = trim(p);
    std::replace(p.begin(), p.end(), '\\', '/');
    if (local) {
        if (p.empty())
            return p;
        if (p.size() == 2 && p[1] == ':')
            return p + "/";
        while (p.size() > 3 && p.back() == '/')
            p.pop_back();
        return p;
    }
    while (!p.empty() && p.front() == '/')
        p.erase(0, 1);
    while (!p.empty() && p.back() == '/')
        p.pop_back();
    return p;
}

std::string up_path(bool local, const std::string &p)
{
    if (local) {
        if (p.size() <= 3)
            return {};
        size_t pos = p.find_last_of('/');
        if (pos == std::string::npos)
            return {};
        std::string r = p.substr(0, pos);
        if (r.size() == 2)
            r += "/";
        return r;
    }
    size_t pos = p.find_last_of('/');
    return pos == std::string::npos ? std::string() : p.substr(0, pos);
}

std::string entry_join(const PaneState &p, const std::string &name)
{
    return join_path(p.spec(), name);
}

class Controller {
public:
    explicit Controller(slint::ComponentHandle<AppWindow> ui) : ui_(std::move(ui)) { }
    void start();
    void shutdown();
    bool minimize_to_tray() const { return store_.settings.minimize_to_tray; }
    bool confirm_exit() const;

private:
    const Backend &B() const { return ui_->global<Backend>(); }

    // ---- infrastructure
    void toast(const std::string &msg, bool error = false);
    void confirm(const std::string &title, const std::string &text, const std::string &ok, bool danger,
                 std::function<void()> action);
    void ask(const std::string &title, const std::string &text, const std::string &hint,
             const std::string &initial, const std::string &ok,
             std::function<void(const std::string &)> action);
    void add_log(const std::string &level, const std::string &msg);
    // Saves the store and tells the user (once) when the disk write fails.
    bool persist();
    void record_op(const std::string &mode, const std::string &title, const std::string &src, const std::string &dst,
                   bool ok, const std::string &err, int64_t files, int64_t bytes);
    void bind_callbacks();
    void load_remotes_async();
    void apply_remotes(std::vector<RemoteInfo> list);
    void refresh_rclone_state();
    std::string effective_exe_path() const;
    void refresh_config_crypto_status();
    void refresh_managed_rclone_status();
    void run_config_crypto_flow(bool encrypt);

    // ---- explorer
    int remote_index_of(const std::string &remote) const;
    void sync_pane_header(int side);
    void navigate(int side, const std::string &remote, const std::string &path, bool push_history = true);
    void load(int side, bool force = false);
    void sort_entries(PaneState &p);
    void rebuild_model(int side);
    void apply_selection(int side);
    void update_summary(int side);
    void refresh_pane(int side) { dir_cache_.invalidate_prefix(cur(side).spec()); load(side, true); }
    PaneState &cur(int side);
    const PaneState &cur(int side) const;
    std::shared_ptr<PaneState> find_tab(int side, const std::string &tab_id) const;
    void init_tabs_from_store();
    void apply_location(int side, const std::string &remote, const std::string &path);
    void rebuild_tab_model(int side, PaneState &p);
    void sync_tab_active_ui(int side);
    void refresh_tab_bar(int side);
    void switch_to_active_tab(int side);
    void refresh_favorites_ui();
    void save_explorer_tabs() const;
    void apply_pane_filter(int side);
    void refresh_specific_tab(int side, const std::string &tab_id, const std::string &invalidate_spec = "");
    void toggle_favorite(int side);
    void start_folder_sizes(int side);
    void start_recursive_search(int side, const std::string &query);
    void show_palette();
    void refresh_palette_model();
    void run_palette_command(const std::string &id);
    void open_treemap(int side);
    void start_treemap_scan();
    void rebuild_treemap_view();
    void pane_click(int side, int row, bool ctrl, bool shift);
    void pane_open(int side, int row);
    void pane_remote(int side, int index);
    void pane_sort(int side, const std::string &key);
    std::vector<Entry> selected_entries(int side) const;
    void transfer_selected(bool to_right, bool move);
    void delete_selected();
    void new_folder();
    void rename_selected();
    void copy_link();

    // ---- tasks
    void start_task(std::shared_ptr<Task> t, std::vector<Step> steps,
                    std::function<void(bool, bool, const std::string &)> on_done = {});
    void launch_task(PendingTask p);
    void save_queue() const;
    void restore_queue();
    size_t update_blockers() const;
    void pump_queue();
    void apply_rc_config_settings();
    void cancel_task(const std::shared_ptr<Task> &t);
    void cancel_all_tasks();
    void show_plan(const PlanCollector &plan, bool dry_sync_confirm, const std::string &job_name,
                   std::function<void()> on_accept);
    void refresh_background_status();
    void refresh_active();
    void finish_task(const std::shared_ptr<Task> &t, bool ok, bool cancelled, const std::string &err);
    TransferOptions base_options() const;
    TransferOptions with_defaults(TransferOptions o) const;

    // ---- compare
    void start_compare();
    void run_compare();
    void rebuild_compare_rows();
    void compare_copy(bool to_right);
    void compare_delete(bool left);
    void close_compare();

    // ---- remotes
    void refresh_remote_rows();
    void select_remote(int i);
    void remote_new();
    void remote_edit();
    void save_remote_edit();
    void apply_provider(int i);
    void create_remote();
    void cancel_create_remote();
    void delete_remote();
    void reconnect_remote();
    void remote_reauth();
    void note_throttle(const std::shared_ptr<Task> &t, const std::string &src, const std::string &dst);
    void note_auth_error(const std::shared_ptr<Task> &t, const std::string &src, const std::string &dst);
    void offer_reauth(const std::string &remote);
    void reauth_remote_named(const std::string &name);

    // ---- jobs
    void refresh_jobs();
    void open_job_form(const Job *job, bool from_panes);
    bool save_job_from_form(std::string &id_out);
    void run_job(const std::string &id, bool dry, const std::string &trigger,
                 std::function<void(bool)> after = {});
    void preview_sync_then_confirm(const std::string &id);
    void check_schedules();
    void handle_retry_requests();
    void check_job();
    void show_check_result(const std::string &name, const std::vector<PlanItem> &items, int64_t same, int dests, bool move);
    void add_filter_template(const std::string &which);
    void preview_filters();
    void offer_background_failures();
    void sync_background_scheduler();
    std::string schedule_text(const Schedule &s) const;
    void export_jobs();
    void import_jobs();

    // ---- mounts
    void refresh_mounts();
    void open_mount_form(const std::string &spec, const std::string &name);
    void save_mount();
    void start_mount(const std::string &id);
    void stop_mount(const std::string &id);
    void toggle_mount();
    void poll_mounts();

    // ---- history / settings
    void refresh_history();
    void load_settings_into_ui();
    void apply_settings();

    slint::ComponentHandle<AppWindow> ui_;
    Rclone rc_;
    Store store_;

    std::vector<RemoteInfo> remotes_;
    std::vector<std::string> remote_names_; // index 0 = local disk
    TabCollection tab_cols_;
    std::map<std::string, std::shared_ptr<PaneState>> tab_map_;
    std::vector<FavoriteItem> favorites_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> left_tabs_model_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
    std::shared_ptr<slint::VectorModel<slint::SharedString>> right_tabs_model_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
    std::shared_ptr<slint::VectorModel<slint::SharedString>> fav_model_ = std::make_shared<slint::VectorModel<slint::SharedString>>();

    std::vector<std::shared_ptr<Task>> tasks_;
    std::shared_ptr<slint::VectorModel<TransferRow>> active_model_ = std::make_shared<slint::VectorModel<TransferRow>>();
    std::shared_ptr<slint::VectorModel<TransferRow>> done_model_ = std::make_shared<slint::VectorModel<TransferRow>>();
    std::shared_ptr<slint::VectorModel<LogRow>> log_model_ = std::make_shared<slint::VectorModel<LogRow>>();
    std::vector<PendingTask> pending_;
    QueueScheduler queue_sched_;
    int running_tasks_ = 0;
    bool queue_paused_ = false;
    RcdDaemon daemon_;
    DirCache dir_cache_;
    std::string session_config_pass_;
    bool managed_dl_busy_ = false;
    std::string daemon_signature_;
    bool daemon_signature_valid_ = false;
    bool pending_daemon_apply_ = false;
    std::string props_spec_;
    int props_gen_ = 0;
    std::string palette_query_;
    std::shared_ptr<slint::VectorModel<CommandRow>> palette_model_ = std::make_shared<slint::VectorModel<CommandRow>>();
    std::shared_ptr<slint::VectorModel<TreeCellRow>> tm_cells_model_ = std::make_shared<slint::VectorModel<TreeCellRow>>();
    std::shared_ptr<slint::VectorModel<TreeItemRow>> tm_top_model_ = std::make_shared<slint::VectorModel<TreeItemRow>>();
    std::string tm_root_spec_, tm_focus_rel_;
    int tm_side_ = 0;
    std::atomic<uint64_t> tm_gen_ { 0 };
    std::shared_ptr<std::atomic<bool>> tm_cancel_;
    std::shared_ptr<ProcessHandle> tm_proc_;
    std::vector<Entry> tm_files_;
    int64_t tm_total_bytes_ = 0, tm_dirs_visited_ = 0;
    bool tm_partial_ = false;
    std::map<std::string, std::function<void()>> retry_actions_;
    std::shared_ptr<PlanCollector> last_plan_;
    std::shared_ptr<slint::VectorModel<PlanRow>> plan_rows_ = std::make_shared<slint::VectorModel<PlanRow>>();
    std::function<void()> plan_action_;
    std::set<std::string> running_jobs_;
    std::set<std::string> reauth_busy_;
    bool save_warned_ = false;
    bool background_scheduler_active_ = false;

    std::shared_ptr<slint::VectorModel<slint::SharedString>> remote_names_model_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
    std::shared_ptr<slint::VectorModel<RemoteRow>> remote_rows_ = std::make_shared<slint::VectorModel<RemoteRow>>();
    std::shared_ptr<slint::VectorModel<slint::SharedString>> provider_labels_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
    std::shared_ptr<slint::VectorModel<FieldRow>> field_rows_ = std::make_shared<slint::VectorModel<FieldRow>>();
    std::vector<std::string> field_values_;
    std::shared_ptr<ProcessHandle> remote_handle_;
    std::string last_suggestion_;
    std::string edit_name_;
    std::string edit_type_;
    std::vector<std::string> edit_keys_;
    std::vector<std::string> edit_initial_;
    std::vector<bool> edit_secret_;
    int about_gen_ = 0;
    std::shared_ptr<slint::VectorModel<JobRow>> job_rows_ = std::make_shared<slint::VectorModel<JobRow>>();
    std::string editing_job_id_;

    std::shared_ptr<slint::VectorModel<MountRow>> mount_rows_ = std::make_shared<slint::VectorModel<MountRow>>();
    std::map<std::string, MountRt> mount_rt_;

    std::shared_ptr<slint::VectorModel<HistoryRow>> history_rows_ = std::make_shared<slint::VectorModel<HistoryRow>>();

    // compare
    std::vector<CompareItem> cmp_items_;
    std::vector<char> cmp_sel_;
    std::vector<int> cmp_visible_;
    std::string cmp_left_, cmp_right_;
    std::shared_ptr<ProcessHandle> cmp_handle_;
    int cmp_gen_ = 0;
    std::shared_ptr<slint::VectorModel<CompareRow>> cmp_model_ = std::make_shared<slint::VectorModel<CompareRow>>();

    std::function<void()> confirm_action_;
    std::function<void(const std::string &)> input_action_;
    slint::Timer toast_timer_;
    slint::Timer poll_timer_;
    int tick_ = 0;
    static constexpr int kSpeedSamples = 60;
    std::deque<double> speed_hist_;
    std::shared_ptr<slint::VectorModel<float>> speed_model_ = std::make_shared<slint::VectorModel<float>>();
    void sample_speed();
    void check_updates(bool manual);
    void on_update_result(const updater::Release &r, bool manual);
    void start_update(const updater::Release &r);
    bool update_busy_ = false;
};

// ------------------------------------------------------------------ infrastructure

void Controller::toast(const std::string &msg, bool error)
{
    B().set_toast(S(msg));
    B().set_toast_error(error);
    B().set_toast_visible(true);
    toast_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(error ? 8000 : 4000),
                       [this] { B().set_toast_visible(false); });
}

void Controller::confirm(const std::string &title, const std::string &text, const std::string &ok,
                         bool danger, std::function<void()> action)
{
    confirm_action_ = std::move(action);
    input_action_ = nullptr;
    B().set_dialog_title(S(title));
    B().set_dialog_text(S(text));
    B().set_dialog_ok(S(ok));
    B().set_dialog_danger(danger);
    B().set_dialog(S("confirm"));
}

void Controller::ask(const std::string &title, const std::string &text, const std::string &hint,
                     const std::string &initial, const std::string &ok,
                     std::function<void(const std::string &)> action)
{
    input_action_ = std::move(action);
    confirm_action_ = nullptr;
    B().set_dialog_title(S(title));
    B().set_dialog_text(S(text));
    B().set_dialog_hint(S(hint));
    B().set_dialog_input(S(initial));
    B().set_dialog_ok(S(ok));
    B().set_dialog_danger(false);
    B().set_dialog(S("input"));
}

void Controller::add_log(const std::string &level, const std::string &msg_raw)
{
    const std::string msg = redact_secrets(msg_raw);
    std::string lv = level == "error" ? "ERROR" : level == "warning" ? "WARN" : level == "debug" ? "DEBUG" : "INFO";
    if (lv == "DEBUG")
        return;
    LogRow r;
    r.time = S(now_clock());
    r.level = S(lv);
    r.text = S(msg);
    log_model_->insert(0, r);
    while (log_model_->row_count() > 600)
        log_model_->erase(log_model_->row_count() - 1);
}

bool Controller::persist()
{
    if (store_.save()) {
        save_warned_ = false;
        return true;
    }
    plat::log_error("No se pudo guardar: " + store_.save_error);
    if (!save_warned_) {
        save_warned_ = true;
        toast("No se pudieron guardar los datos (" + store_.save_error + "). Comprueba el espacio en disco y los permisos de %APPDATA%\\RcloneLite.", true);
    }
    return false;
}

void Controller::record_op(const std::string &mode, const std::string &title, const std::string &src,
                           const std::string &dst, bool ok, const std::string &err, int64_t files, int64_t bytes)
{
    HistoryEntry h;
    h.time = now_unix();
    h.job = title;
    h.mode = mode;
    h.source = src;
    h.destination = dst;
    h.status = ok ? "ok" : "error";
    h.trigger = "manual";
    h.bytes = bytes;
    h.files = files;
    h.error = err.size() > 400 ? err.substr(0, 400) : err;
    store_.add_history(std::move(h));
    persist();
    refresh_history();
}

void Controller::note_auth_error(const std::shared_ptr<Task> &t, const std::string &src, const std::string &dst)
{
    if (t->auth_noted)
        return;
    t->auth_noted = true;
    for (const auto &spec : { src, dst }) {
        size_t colon = spec.find(':');
        if (colon == std::string::npos)
            continue;
        std::string name = spec.substr(0, colon);
        auto it = std::find_if(remotes_.begin(), remotes_.end(),
                               [&](const RemoteInfo &r) { return r.name == name && is_oauth_type(r.type); });
        if (it != remotes_.end()) {
            add_log("warning", "El acceso de «" + name + "» puede haber caducado. Vuelve a autenticarlo.");
            offer_reauth(name);
            return;
        }
    }
}

void Controller::offer_reauth(const std::string &remote)
{
    if (!T(B().get_dialog()).empty() || reauth_busy_.count(remote))
        return;
    confirm("Acceso caducado", "La sesión de «" + remote + "» parece haber caducado. ¿Quieres volver a iniciar sesión en el navegador?",
            "Reautenticar", false, [this, remote] { reauth_remote_named(remote); });
}

void Controller::reauth_remote_named(const std::string &name)
{
    if (!reauth_busy_.insert(name).second)
        return;
    toast("Se abrirá el navegador para renovar el acceso a «" + name + "»…");
    spawn([this, name] {
        OpResult r = rc_.reconnect_remote(name);
        post([this, name, r] {
            reauth_busy_.erase(name);
            if (r.ok) {
                toast("«" + name + "» reconectado.");
                add_log("info", "Remoto reautenticado: " + name);
            } else {
                toast(r.message, true);
            }
        });
    });
}

std::string Controller::effective_exe_path() const
{
    return rclone_path_for_settings(store_.settings);
}

void Controller::refresh_managed_rclone_status()
{
    const std::string managed = managed_rclone_exe_for(store_.settings.rclone_managed_version);
    std::error_code ec;
    const bool installed = std::filesystem::exists(std::filesystem::path(utf8_to_wide(managed)), ec);
    std::string text = installed
        ? "rclone gestionado instalado y verificado en: " + managed
        : "Copia gestionada aún no descargada (versión fija de pruebas: " + store_.settings.rclone_managed_version + ").";
    text += "\nMotor activo ahora: " + (rc_.executable().empty() ? std::string("ninguno") : rc_.executable());
    B().set_managed_rclone_status(S(text));
}

void Controller::refresh_config_crypto_status()
{
    std::string base = store_.settings.rclone_config_path.empty()
        ? "Archivo activo: configuración estándar de rclone."
        : "Archivo activo: " + store_.settings.rclone_config_path;
    B().set_config_crypto_status(S(base + "\nComprobando estado de cifrado…"));
    const std::string exe = rc_.executable();
    const std::string cfg = store_.settings.rclone_config_path;
    const bool unlocked = !session_config_pass_.empty();
    if (exe.empty()) {
        B().set_config_crypto_status(S(base + "\nEstado: rclone no disponible."));
        return;
    }
    spawn([this, exe, cfg, base, unlocked] {
        std::vector<std::string> args = { "config", "encryption", "check" };
        if (!cfg.empty())
            args.push_back("--config=" + cfg);
        RunProcessOptions opts;
        opts.timeout_ms = 15000;
        opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", L"" });
        auto r = run_process(exe, args, {}, {}, nullptr, opts);
        std::string state = r.exit_code == 2 ? "sin cifrar" : "cifrado";
        if (r.exit_code != 2)
            state += unlocked ? " (desbloqueado en esta sesión)" : " (bloqueado: pulsa «Desbloquear en sesión» si tus tareas no lo abren)";
        post([this, base, state] { B().set_config_crypto_status(S(base + "\nEstado: " + state + ".")); });
    });
}

void Controller::run_config_crypto_flow(bool encrypt)
{
    if (update_blockers() > 0) {
        toast("Espera a que terminen las transferencias activas antes de cifrar o descifrar la configuración.", true);
        return;
    }
    const std::string exe = rc_.executable();
    const std::string cfg = store_.settings.rclone_config_path;
    const std::string shown_target = cfg.empty() ? "configuración por defecto de rclone" : cfg;

    auto exec_op = [this, shown_target](const std::string &mode, const std::string &old_pass, const std::string &new_pass) {
        toast("Aplicando cambios de cifrado en la configuración…");
        const bool remember = B().get_set_remember_config_pass();
        spawn([this, mode, old_pass, new_pass, remember] {
            const std::string exe = rc_.executable();
            const std::string cfg = rc_.config_path();
            OpResult r = run_config_encryption(exe, cfg, mode, old_pass, new_pass, current_executable_path());
            post([this, r, mode, new_pass, remember] {
                if (!r.ok) {
                    toast(r.message, true);
                    return;
                }
                session_config_pass_ = (mode == "set") ? new_pass : std::string();
                store_.settings.rclone_config_pass_enc =
                    (remember && !session_config_pass_.empty()) ? dpapi_protect(session_config_pass_) : std::string();
                persist();
                apply_rc_config_settings();
                load_remotes_async();
                refresh_config_crypto_status();
                toast(mode == "set" ? "Configuración cifrada y verificada con la nueva contraseña."
                                    : "Cifrado eliminado de la configuración.");
            });
        });
    };

    spawn([this, encrypt, exe, cfg, shown_target, exec_op] {
        std::vector<std::string> args = { "config", "encryption", "check" };
        if (!cfg.empty())
            args.push_back("--config=" + cfg);
        RunProcessOptions opts;
        opts.timeout_ms = 15000;
        opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", L"" });
        auto r = run_process(exe, args, {}, {}, nullptr, opts);
        const bool already = r.exit_code != 2;

        post([this, encrypt, already, shown_target, exec_op] {
            if (!encrypt && !already) {
                toast("El archivo de configuración activo no está cifrado.");
                return;
            }
            auto ask_new_and_run = [this, already, exec_op](const std::string &old_pass) {
                if (!already) {
                    ask("Cifrar archivo de configuración",
                        "Se cifrará la configuración indicada. Sin la contraseña no podrás abrirla ni usarla en trabajos. Guárdala en un lugar seguro.",
                        "Contraseña nueva", "", "Cifrar",
                        [old_pass, exec_op](const std::string &np) {
                            if (np.empty())
                                return;
                            exec_op("set", old_pass, np);
                        });
                } else {
                    ask("Cambiar contraseña del archivo de configuración",
                        "Introduce la NUEVA contraseña con la que quedará cifrada la configuración.",
                        "Nueva contraseña", "", "Cambiar contraseña",
                        [old_pass, exec_op](const std::string &np) {
                            if (!np.empty())
                                exec_op("set", old_pass, np);
                        });
                }
            };

            if (!encrypt) {
                const std::string known_pass = session_config_pass_;
                if (!known_pass.empty()) {
                    confirm("Quitar cifrado", "Se quitará la contraseña del archivo de configuración activo (" +
                            shown_target + "). ¿Continuar?", "Quitar cifrado", true,
                            [known_pass, exec_op] { exec_op("remove", known_pass, ""); });
                } else {
                    ask("Quitar cifrado", "Introduce la contraseña actual del archivo de configuración.",
                        "Contraseña actual", "", "Quitar cifrado",
                        [exec_op](const std::string &op) { if (!op.empty()) exec_op("remove", op, ""); });
                }
                return;
            }

            if (already && session_config_pass_.empty()) {
                ask("Contraseña actual del .conf", "La configuración está cifrada. Introduce su contraseña actual antes de cambiarla.",
                    "Contraseña actual", "", "Continuar",
                    [ask_new_and_run](const std::string &op) { if (!op.empty()) ask_new_and_run(op); });
            } else {
                ask_new_and_run(session_config_pass_);
            }
        });
    });
}

void Controller::apply_rc_config_settings()
{
    rc_.set_config_path(store_.settings.rclone_config_path);
    std::string pass = session_config_pass_;
    if (pass.empty() && !store_.settings.rclone_config_pass_enc.empty()) {
        if (auto p = dpapi_unprotect(store_.settings.rclone_config_pass_enc))
            pass = *p;
    }
    rc_.set_config_pass(pass);

    const bool want_daemon = store_.settings.use_rc_daemon && rc_.available();
    const std::string sig = (want_daemon ? "1\n" : "0\n") + rc_.executable() + "\n" +
                            store_.settings.rclone_config_path + "\n" + pass;

    // Never restart the daemon merely because unrelated settings (theme, parallelism...) were saved.
    if (daemon_signature_valid_ && daemon_signature_ == sig && daemon_.state() != DaemonState::stopped)
        return; // already running with identical config (or intentionally failed -> keep CLI fallback)

    // Never kill a daemon that is still serving active tasks: defer until the queue drains.
    if (!tasks_.empty() && (daemon_.state() != DaemonState::stopped || want_daemon)) {
        pending_daemon_apply_ = true;
        return;
    }

    pending_daemon_apply_ = false;
    daemon_signature_ = sig;
    daemon_signature_valid_ = true;
    if (want_daemon)
        daemon_.start(rc_.executable(), store_.settings.rclone_config_path, pass);
    else
        daemon_.stop();
}

void Controller::refresh_rclone_state()
{
    rc_.set_executable(effective_exe_path());
    apply_rc_config_settings();
    B().set_rclone_ok(rc_.available());
    B().set_winfsp_ok(plat::winfsp_installed());
    if (!rc_.available()) {
        B().set_rclone_version(S(""));
        return;
    }
    spawn([this] {
        std::string v = rc_.version();
        post([this, v] { B().set_rclone_version(S(v)); });
    });
}

void Controller::load_remotes_async()
{
    if (!rc_.available()) {
        apply_remotes({});
        return;
    }
    spawn([this] {
        auto list = rc_.list_remotes();
        post([this, list]() mutable { apply_remotes(std::move(list)); });
    });
}

void Controller::apply_remotes(std::vector<RemoteInfo> list)
{
    std::sort(list.begin(), list.end(), [](const RemoteInfo &a, const RemoteInfo &b) {
        return lower(a.name) < lower(b.name);
    });
    rc_.set_remote_types(list);
    remotes_ = std::move(list);
    remote_names_.clear();
    remote_names_.push_back("Disco local");
    for (auto &r : remotes_)
        remote_names_.push_back(r.name + ":");

    std::vector<slint::SharedString> names;
    for (auto &n : remote_names_)
        names.push_back(S(n));
    remote_names_model_->set_vector(names);

    refresh_remote_rows();

    for (int side = 0; side < 2; ++side) {
        for (const auto &tid : tab_cols_.ids(side)) {
            auto it = tab_map_.find(tid);
            if (it == tab_map_.end())
                continue;
            auto &p = *it->second;
            bool exists = p.remote.empty();
            for (auto &r : remotes_)
                if (r.name == p.remote)
                    exists = true;
            if (!exists) {
                p.remote.clear();
                p.path.clear();
                p.entries.clear();
                p.all_entries.clear();
                p.loaded_once = false;
            }
        }
        sync_tab_active_ui(side);
        refresh_tab_bar(side);
        if (cur(side).drives_view())
            load(side, false);
    }
    save_explorer_tabs();
}

// ------------------------------------------------------------------ explorer

int Controller::remote_index_of(const std::string &remote) const
{
    if (remote.empty())
        return 0;
    for (size_t i = 0; i < remotes_.size(); ++i)
        if (remotes_[i].name == remote)
            return static_cast<int>(i) + 1;
    return 0;
}

PaneState &Controller::cur(int side)
{
    side = (side == 1) ? 1 : 0;
    std::string id = tab_cols_.active_id(side);
    auto it = tab_map_.find(id);
    if (it != tab_map_.end())
        return *it->second;
    auto ps = std::make_shared<PaneState>();
    if (id.empty() || tab_cols_.index_of_id(side, id) < 0) {
        if (tab_cols_.count(side) == 0) {
            std::vector<std::string> ids { ps->id };
            tab_cols_.set_tabs(side, ids, 0);
        } else {
            auto ids = tab_cols_.ids(side);
            ids[tab_cols_.active_index(side)] = ps->id;
            tab_cols_.set_tabs(side, ids, static_cast<int>(tab_cols_.active_index(side)));
        }
    }
    tab_map_[ps->id] = ps;
    return *ps;
}

const PaneState &Controller::cur(int side) const
{
    side = (side == 1) ? 1 : 0;
    auto it = tab_map_.find(tab_cols_.active_id(side));
    if (it != tab_map_.end())
        return *it->second;
    static const PaneState kFallback {};
    return kFallback;
}

std::shared_ptr<PaneState> Controller::find_tab(int side, const std::string &tab_id) const
{
    if (side != 0 && side != 1)
        return nullptr;
    if (tab_cols_.index_of_id(side, tab_id) < 0)
        return nullptr;
    auto it = tab_map_.find(tab_id);
    return it != tab_map_.end() ? it->second : nullptr;
}

void Controller::init_tabs_from_store()
{
    tab_map_.clear();
    favorites_.clear();
    ExplorerSavedState saved;
    if (load_explorer_state(saved)) {
        favorites_ = saved.favorites;
        for (int side = 0; side < 2; ++side) {
            const auto &stabs = side == 0 ? saved.left_tabs : saved.right_tabs;
            std::vector<std::string> ids;
            for (const auto &st : stabs) {
                auto ps = std::make_shared<PaneState>();
                ps->remote = st.remote;
                ps->path = st.path;
                tab_map_[ps->id] = ps;
                ids.push_back(ps->id);
            }
            tab_cols_.set_tabs(side, ids, side == 0 ? saved.left_active : saved.right_active);
        }
        return;
    }
    for (int side = 0; side < 2; ++side) {
        auto ps = std::make_shared<PaneState>();
        ps->remote.clear();
        if (side == 0) {
            ps->path = plat::user_profile();
            std::replace(ps->path.begin(), ps->path.end(), '\\', '/');
        }
        tab_map_[ps->id] = ps;
        tab_cols_.set_tabs(side, { ps->id }, 0);
    }
}

void Controller::sync_pane_header(int side)
{
    auto &p = cur(side);
    int idx = remote_index_of(p.remote);
    if (side == 0) {
        B().set_left_remote_index(idx);
        B().set_left_path(S(p.path));
    } else {
        B().set_right_remote_index(idx);
        B().set_right_path(S(p.path));
    }
}

void Controller::apply_location(int side, const std::string &remote, const std::string &path)
{
    auto &p = cur(side);
    if (p.sizes_busy) {
        stop_walk(p.sizes_cancel, p.size_proc);
        if (side == 0) B().set_left_sizes_busy(false); else B().set_right_sizes_busy(false);
    }
    stop_walk(p.sizes_cancel, p.size_proc);
    stop_walk(p.search_cancel, p.search_proc);
    ++p.size_gen;
    ++p.search_gen;
    p.sizes_busy = false;
    p.search_busy = false;
    p.searching = false;
    if (side == 0) {
        B().set_left_searching(false);
        B().set_left_search_banner(S(""));
        B().set_left_filter_text(S(""));
    } else {
        B().set_right_searching(false);
        B().set_right_search_banner(S(""));
        B().set_right_filter_text(S(""));
    }
    p.remote = remote;
    p.path = path;
    p.selected.clear();
    p.anchor = -1;
    p.dir_sizes.clear();
    p.filter_text.clear();
    sync_pane_header(side);
    refresh_tab_bar(side);
    load(side, false);
    save_explorer_tabs();
}

void Controller::navigate(int side, const std::string &remote, const std::string &path, bool push_history)
{
    auto &p = cur(side);
    if (push_history)
        p.hist.push({ p.remote, p.path });
    apply_location(side, remote, path);
}

void Controller::sort_entries(PaneState &p)
{
    const std::string key = p.sort_key;
    const bool asc = p.sort_asc;
    std::stable_sort(p.entries.begin(), p.entries.end(), [&](const Entry &a, const Entry &b) {
        if (a.is_dir != b.is_dir)
            return a.is_dir;
        int c = 0;
        if (key == "size") {
            const int64_t sa = a.is_dir && p.dir_sizes.count(a.name) ? p.dir_sizes.at(a.name) : a.size;
            const int64_t sb = b.is_dir && p.dir_sizes.count(b.name) ? p.dir_sizes.at(b.name) : b.size;
            c = sa < sb ? -1 : sa > sb ? 1 : 0;
        } else if (key == "date")
            c = a.modtime < b.modtime ? -1 : a.modtime > b.modtime ? 1 : 0;
        else if (key == "type")
            c = entry_type_label(a.name, a.is_dir) < entry_type_label(b.name, b.is_dir)
                    ? -1 : entry_type_label(a.name, a.is_dir) > entry_type_label(b.name, b.is_dir) ? 1 : 0;
        if (c == 0) {
            std::string la = lower(a.name), lb = lower(b.name);
            c = la < lb ? -1 : la > lb ? 1 : 0;
            return (key == "name" && !asc) ? c > 0 : c < 0;
        }
        return asc ? c < 0 : c > 0;
    });
}

void Controller::apply_pane_filter(int side)
{
    auto &p = cur(side);
    p.entries = filter_visible_entries(p.all_entries, p.filter_text, p.selected);
    sort_entries(p);
    rebuild_tab_model(side, p);
}

void Controller::rebuild_tab_model(int side, PaneState &p)
{
    std::vector<FileRow> rows;
    rows.reserve(p.entries.size());
    for (auto &e : p.entries) {
        FileRow r;
        r.name = S(e.name);
        r.size = S(e.is_dir ? (p.dir_sizes.count(e.name) ? format_size(p.dir_sizes[e.name]) : std::string("—"))
                            : format_size(e.size));
        r.date = S(format_date(e.modtime));
        r.is_dir = e.is_dir;
        r.selected = p.selected.count(e.name) > 0;
        r.type = S(entry_type_label(e.name, e.is_dir));
        rows.push_back(std::move(r));
    }
    p.model->set_vector(std::move(rows));
    if (&p == &cur(side))
        update_summary(side);
}

void Controller::rebuild_model(int side)
{
    rebuild_tab_model(side, cur(side));
}

void Controller::apply_selection(int side)
{
    auto &p = cur(side);
    for (size_t i = 0; i < p.entries.size(); ++i) {
        bool sel = p.selected.count(p.entries[i].name) > 0;
        auto row = p.model->row_data(i);
        if (row && row->selected != sel) {
            FileRow r = *row;
            r.selected = sel;
            p.model->set_row_data(i, r);
        }
    }
    update_summary(side);
}

void Controller::update_summary(int side)
{
    auto &p = cur(side);
    int dirs = 0, files = 0;
    int64_t total = 0, sel_size = 0;
    int sel = 0;
    for (auto &e : p.entries) {
        (e.is_dir ? dirs : files)++;
        total += e.size;
        if (p.selected.count(e.name)) {
            ++sel;
            sel_size += e.size;
        }
    }
    std::string s;
    if (p.drives_view())
        s = std::to_string(dirs) + " unidades";
    else
        s = std::to_string(dirs) + " carpetas, " + std::to_string(files) + " archivos · " + format_size(total);
    if (p.searching)
        s = "Búsqueda · " + std::to_string(files) + " resultados";
    if (sel > 0)
        s += "   |   " + std::to_string(sel) + " seleccionados" + (sel_size ? " (" + format_size(sel_size) + ")" : "");
    if (side == 0)
        B().set_left_summary(S(s));
    else
        B().set_right_summary(S(s));
}

void Controller::refresh_tab_bar(int side)
{
    std::vector<slint::SharedString> titles;
    auto model = side == 0 ? left_tabs_model_ : right_tabs_model_;
    for (const auto &tid : tab_cols_.ids(side)) {
        auto it = tab_map_.find(tid);
        if (it != tab_map_.end())
            titles.push_back(S(short_tab_title(it->second->remote, it->second->path)));
    }
    model->set_vector(titles);
    if (side == 0)
        B().set_left_active_tab(static_cast<int>(tab_cols_.active_index(0)));
    else
        B().set_right_active_tab(static_cast<int>(tab_cols_.active_index(1)));
}

void Controller::sync_tab_active_ui(int side)
{
    auto &p = cur(side);
    sync_pane_header(side);
    if (side == 0) {
        B().set_left_loading(p.loading);
        B().set_left_error(S(p.error));
        B().set_left_sort_key(S(p.sort_key));
        B().set_left_sort_asc(p.sort_asc);
        B().set_left_filter_text(S(p.filter_text));
        B().set_left_searching(p.searching);
        B().set_left_search_banner(S(p.search_banner));
        B().set_left_sizes_busy(p.sizes_busy);
        B().set_left_files(p.model);
    } else {
        B().set_right_loading(p.loading);
        B().set_right_error(S(p.error));
        B().set_right_sort_key(S(p.sort_key));
        B().set_right_sort_asc(p.sort_asc);
        B().set_right_filter_text(S(p.filter_text));
        B().set_right_searching(p.searching);
        B().set_right_search_banner(S(p.search_banner));
        B().set_right_sizes_busy(p.sizes_busy);
        B().set_right_files(p.model);
    }
    rebuild_tab_model(side, p);
}

void Controller::switch_to_active_tab(int side)
{
    B().set_active_side(side);
    auto &p = cur(side);
    sync_tab_active_ui(side);
    refresh_tab_bar(side);
    save_explorer_tabs();
    // load() serves fresh TTL cache instantly from memory (0 network) and refreshes stale/invalidated views.
    (void)p.loaded_once;
    load(side, false);
}

void Controller::refresh_favorites_ui()
{
    std::vector<slint::SharedString> labels;
    for (const auto &f : favorites_)
        labels.push_back(S(f.label));
    fav_model_->set_vector(labels);
}

void Controller::save_explorer_tabs() const
{
    ExplorerSavedState s;
    auto collect = [&](int side, std::vector<SavedTab> &out) {
        for (const auto &tid : tab_cols_.ids(side)) {
            auto it = tab_map_.find(tid);
            if (it != tab_map_.end())
                out.push_back({ it->second->remote, it->second->path });
        }
    };
    collect(0, s.left_tabs);
    collect(1, s.right_tabs);
    s.left_active = static_cast<int>(tab_cols_.active_index(0));
    s.right_active = static_cast<int>(tab_cols_.active_index(1));
    s.favorites = favorites_;
    save_explorer_state(s);
}

void Controller::start_recursive_search(int side, const std::string &query)
{
    const std::string q = trim(query);
    auto &p = cur(side);
    if (q.empty()) {
        toast("Escribe texto en el filtro para buscar en la carpeta y sus subcarpetas.", true);
        return;
    }
    if (p.drives_view() || p.spec().empty()) {
        toast("Abre una carpeta concreta para buscar en ella.", true);
        return;
    }
    stop_walk(p.search_cancel, p.search_proc);

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    auto proc_handle = std::make_shared<ProcessHandle>();
    p.search_cancel = cancel_flag;
    p.search_proc = proc_handle;
    const int sgen = ++p.search_gen;
    const std::string tab_id = p.id;
    const std::string spec = p.spec();

    auto walk_rc = std::make_shared<Rclone>();
    walk_rc->set_executable(rc_.executable());
    walk_rc->set_config_path(rc_.config_path());
    walk_rc->set_config_pass(rc_.config_pass());

    p.searching = true;
    p.search_busy = true;
    p.search_query = q;
    p.last_search_query = q;
    p.search_banner = "Buscando en subcarpetas de " + spec + "…";
    p.loading = true;
    p.error.clear();

    if (tab_id == tab_cols_.active_id(side)) {
        if (side == 0) {
            B().set_left_searching(true);
            B().set_left_search_banner(S(p.search_banner));
            B().set_left_loading(true);
        } else {
            B().set_right_searching(true);
            B().set_right_search_banner(S(p.search_banner));
            B().set_right_loading(true);
        }
    }

    spawn([this, side, tab_id, sgen, spec, q, cancel_flag, proc_handle, walk_rc] {
        WalkPermit permit(global_walk_limiter_state(), *cancel_flag, 60000);
        if (!permit.acquired()) {
            post([this, side, tab_id, sgen] {
                auto tp = find_tab(side, tab_id);
                if (!tp || tp->search_gen != sgen)
                    return;
                tp->loading = false;
                tp->search_busy = false;
                if (tab_id == tab_cols_.active_id(side)) {
                    if (side == 0) { B().set_left_loading(false); B().set_left_search_banner(S("Demasiados escaneos en curso; inténtalo en unos segundos.")); }
                    else { B().set_right_loading(false); B().set_right_search_banner(S("Demasiados escaneos en curso; inténtalo en unos segundos.")); }
                }
            });
            return;
        }
        ListDirFn list_fn = [walk_rc, proc_handle](const std::string &s, std::string &err) {
            return walk_rc->list_cancellable(s, proc_handle.get(), 30000, &err);
        };
        auto last_ms = std::make_shared<std::atomic<int64_t>>(0);
        WalkResult wr = bfs_walk_files(spec, list_fn, [q](const std::string &n) { return name_matches_text(n, q); },
                                       100000, cancel_flag.get(), [this, side, tab_id, sgen, last_ms](const WalkProgress &prog) {
            const int64_t now = now_unix_ms();
            if (now - last_ms->load() < 500)
                return;
            last_ms->store(now);
            const std::string banner = "Buscando en subcarpetas… " + std::to_string(prog.dirs_visited) +
                                       " carpetas · " + std::to_string(prog.files_seen) + " archivos revisados";
            post([this, side, tab_id, sgen, banner] {
                auto tp = find_tab(side, tab_id);
                if (!tp || tp->search_gen != sgen || !tp->search_busy || tab_id != tab_cols_.active_id(side))
                    return;
                if (side == 0) B().set_left_search_banner(S(banner)); else B().set_right_search_banner(S(banner));
            });
        });
        post([this, side, tab_id, sgen, spec, q, wr = std::move(wr)]() mutable {
            auto tp = find_tab(side, tab_id);
            if (!tp || tp->search_gen != sgen)
                return;
            tp->loading = false;
            tp->search_busy = false;
            tp->searching = true;
            tp->search_query = q;
            tp->last_search_query = q;
            tp->filter_text.clear();
            tp->selected.clear();
            tp->anchor = -1;
            tp->all_entries = std::move(wr.files);
            tp->entries = tp->all_entries;
            sort_entries(*tp);
            std::string banner = (wr.cancelled ? "Búsqueda cancelada (parcial) en " : "Resultados en ") + spec +
                                 " · " + std::to_string(tp->all_entries.size()) + " archivos encontrados";
            if (wr.truncated)
                banner += " (límite alcanzado)";
            tp->search_banner = banner;
            rebuild_tab_model(side, *tp);
            if (tab_id == tab_cols_.active_id(side)) {
                if (side == 0) {
                    B().set_left_loading(false);
                    B().set_left_error(S(""));
                    B().set_left_filter_text(S(""));
                    B().set_left_searching(true);
                    B().set_left_search_banner(S(banner));
                } else {
                    B().set_right_loading(false);
                    B().set_right_error(S(""));
                    B().set_right_filter_text(S(""));
                    B().set_right_searching(true);
                    B().set_right_search_banner(S(banner));
                }
                update_summary(side);
            }
        });
    });
}
void Controller::refresh_specific_tab(int side, const std::string &tab_id, const std::string &invalidate_spec)
{
    if (!invalidate_spec.empty())
        dir_cache_.invalidate_prefix(invalidate_spec);
    auto tp = find_tab(side, tab_id);
    if (!tp)
        return;
    dir_cache_.invalidate_prefix(tp->spec());
    if (tp->id == tab_cols_.active_id(side)) {
        tp->loaded_once = true;
        load(side, true);
    } else {
        tp->loaded_once = false;
    }
}

void Controller::toggle_favorite(int side)
{
    B().set_active_side(side);
    auto &p = cur(side);
    auto it = std::find_if(favorites_.begin(), favorites_.end(), [&](const FavoriteItem &f) {
        return f.remote == p.remote && f.path == p.path;
    });
    if (it != favorites_.end()) {
        favorites_.erase(it);
        toast("Favorito eliminado.");
    } else {
        if (favorites_.size() >= 50) {
            toast("Límite de 50 favoritos alcanzado.", true);
            return;
        }
        FavoriteItem f;
        f.remote = p.remote;
        f.path = p.path;
        f.label = short_tab_title(p.remote, p.path);
        favorites_.push_back(f);
        toast("Carpeta añadida a Favoritos.");
    }
    refresh_favorites_ui();
    save_explorer_tabs();
}

void Controller::show_palette()
{
    palette_query_.clear();
    B().set_palette_query(S(""));
    B().set_palette_open(true);
    B().set_explorer_text_input_focused(false);
    refresh_palette_model();
}

void Controller::refresh_palette_model()
{
    std::vector<CommandItem> all;
    const char *pages[] = { "Explorador", "Remotos", "Trabajos", "Montajes", "Historial", "Ajustes" };
    for (int i = 0; i < 6; ++i)
        all.push_back({ "page." + std::to_string(i), std::string("Ir a ") + pages[i], "Cambiar de sección", 80 });

    all.push_back({ "act.tab_new", "Nueva pestaña en el panel activo", "Abre otra carpeta sin perder la actual (Ctrl+T)", 95 });
    all.push_back({ "act.tab_close", "Cerrar pestaña actual del panel activo", "Atajo Ctrl+W", 60 });
    all.push_back({ "act.sizes", "Calcular tamaños de carpetas del panel activo", "Escaneo recursivo con progreso", 90 });
    all.push_back({ "act.fav", "Marcar o desmarcar carpeta actual en Favoritos", "Atajo Ctrl+D", 85 });
    all.push_back({ "act.refresh", "Actualizar carpeta ignorando la caché", "Atajo Ctrl+F5", 88 });
    all.push_back({ "act.copy", "Copiar selección al otro panel", "Atajo F5", 70 });
    all.push_back({ "act.move", "Mover selección al otro panel", "Atajo F6", 70 });
    all.push_back({ "act.new_folder", "Carpeta nueva en el panel activo", "Atajo F7", 65 });
    all.push_back({ "act.rename", "Renombrar elemento seleccionado", "Atajo F2", 65 });
    all.push_back({ "act.delete", "Eliminar selección (con confirmación)", "Atajo F8", 50 });
    all.push_back({ "act.compare", "Comparar carpetas de ambos paneles", "Abre la vista de comparación", 65 });
    all.push_back({ "act.sync", "Crear trabajo de sincronización", "Asistente de trabajos con vista previa", 65 });
    all.push_back({ "act.queue_pause", "Pausar o reanudar la cola de transferencias", "Las tareas en marcha continúan", 60 });
    all.push_back({ "act.updates", "Buscar actualizaciones de Rclone Lite", "Comprobar en GitHub si hay versión nueva", 50 });
    all.push_back({ "cmd.ls_active", "Copiar comando PowerShell para listar carpeta del panel activo", "Copia el comando al portapapeles", 45 });
    all.push_back({ "tm.left", "Abrir mapa de ocupación (Treemap) del panel izquierdo", "Visualiza qué carpetas ocupan más espacio", 66 });
    all.push_back({ "tm.right", "Abrir mapa de ocupación (Treemap) del panel derecho", "Visualiza qué carpetas ocupan más espacio", 66 });

    for (const auto &r : remotes_) {
        all.push_back({ "remL." + r.name, "Abrir remoto " + r.name + " en panel izquierdo", "Ir a la raíz del remoto", 60 });
        all.push_back({ "remR." + r.name, "Abrir remoto " + r.name + " en panel derecho", "Ir a la raíz del remoto", 60 });
    }
    for (const auto &j : store_.jobs) {
        all.push_back({ "jrun." + j.id, "Ejecutar trabajo: " + j.name, j.source + "  →  " + (j.destinations.empty() ? std::string() : j.destinations.front()), 55 });
        all.push_back({ "jsim." + j.id, "Simular trabajo (dry-run): " + j.name, "Vista previa de cambios sin modificar archivos", 48 });
    }
    for (size_t i = 0; i < favorites_.size(); ++i)
        all.push_back({ "fav." + std::to_string(i), "Ir a favorito: " + favorites_[i].label,
                       favorites_[i].remote.empty() ? favorites_[i].path : favorites_[i].remote + ":" + favorites_[i].path, 58 });

    auto ranked = rank_commands(all, palette_query_, 40);
    std::vector<CommandRow> rows;
    for (const auto &it : ranked)
        rows.push_back({ S(it.id), S(it.title), S(it.hint) });
    palette_model_->set_vector(std::move(rows));
}

void Controller::run_palette_command(const std::string &id)
{
    B().set_palette_open(false);
    palette_query_.clear();
    B().set_palette_query(S(""));
    B().set_explorer_text_input_focused(false);

    const int side = B().get_active_side();
    auto prefix = [&](const char *p) { return id.rfind(p, 0) == 0; };

    if (prefix("page.")) {
        const int pg = std::atoi(id.c_str() + 5);
        if (pg >= 0 && pg <= 5)
            B().set_page(pg);
    } else if (prefix("remL.")) {
        const std::string name = id.substr(5);
        navigate(0, name, "");
        B().set_active_side(0);
    } else if (prefix("remR.")) {
        const std::string name = id.substr(5);
        navigate(1, name, "");
        B().set_active_side(1);
    } else if (prefix("jrun.") || prefix("jsim.")) {
        const std::string jid = id.substr(5);
        Job *job = store_.find_job(jid);
        if (!job) {
            toast("El trabajo ya no existe.", true);
        } else if (id.rfind("jsim.", 0) == 0) {
            run_job(jid, true, "manual");
        } else if ((job->options.mode == "sync" || job->options.mode == "bisync") && !job->options.dry_run) {
            preview_sync_then_confirm(jid);
        } else {
            run_job(jid, false, "manual");
        }
    } else if (prefix("fav.")) {
        const int idx = std::atoi(id.c_str() + 4);
        if (idx >= 0 && idx < static_cast<int>(favorites_.size()))
            navigate(side, favorites_[static_cast<size_t>(idx)].remote, favorites_[static_cast<size_t>(idx)].path);
    } else if (id == "act.tab_new") {
        const std::string old_remote = cur(side).remote, old_path = cur(side).path;
        auto ps = std::make_shared<PaneState>();
        ps->remote = old_remote; ps->path = old_path;
        if (tab_cols_.add_tab(side, ps->id) != static_cast<size_t>(-1)) {
            tab_map_[ps->id] = ps;
            switch_to_active_tab(side);
        } else {
            toast("Cada panel admite como máximo 8 pestañas.", true);
        }
    } else if (id == "act.tab_close") {
        if (tab_cols_.count(side) <= 1) {
            toast("Cada panel conserva al menos una pestaña abierta.");
        } else {
            const std::string tid = tab_cols_.active_id(side);
            tab_cols_.remove_tab(side, tid);
            tab_map_.erase(tid);
            switch_to_active_tab(side);
        }
    } else if (id == "act.sizes") {
        start_folder_sizes(side);
    } else if (id == "act.fav") {
        toggle_favorite(side);
    } else if (id == "act.refresh") {
        dir_cache_.invalidate_prefix(cur(side).spec());
        load(side, true);
    } else if (id == "act.copy") {
        transfer_selected(side == 0, false);
    } else if (id == "act.move") {
        transfer_selected(side == 0, true);
    } else if (id == "act.new_folder") {
        new_folder();
    } else if (id == "act.rename") {
        rename_selected();
    } else if (id == "act.delete") {
        delete_selected();
    } else if (id == "act.compare") {
        start_compare();
    } else if (id == "act.sync") {
        open_job_form(nullptr, true);
    } else if (id == "act.queue_pause") {
        queue_paused_ = !queue_paused_;
        B().set_queue_paused(queue_paused_);
        pump_queue();
    } else if (id == "tm.left") {
        open_treemap(0);
    } else if (id == "tm.right") {
        open_treemap(1);
    } else if (id == "act.updates") {
        check_updates(true);
    } else if (id == "cmd.ls_active") {
        if (!cur(side).drives_view() && !rc_.executable().empty()) {
            plat::set_clipboard(build_ps_rclone_command(rc_.executable(), store_.settings.rclone_config_path,
                                                        "lsjson", cur(side).spec(), "", false));
            toast("Comando de listado copiado al portapapeles.");
        }
    }
}

void Controller::open_treemap(int side)
{
    auto &p = cur(side);
    if (p.drives_view() || p.spec().empty()) {
        toast("Abre una carpeta o remoto para ver su mapa de ocupación.", true);
        return;
    }
    stop_walk(tm_cancel_, tm_proc_);
    tm_side_ = side;
    tm_root_spec_ = p.spec();
    tm_focus_rel_.clear();
    tm_files_.clear();
    tm_total_bytes_ = 0;
    tm_dirs_visited_ = 0;
    B().set_treemap_title(S("Mapa de ocupación — " + tm_root_spec_));
    B().set_treemap_open(true);
    B().set_treemap_crumbs(S(tm_root_spec_));
    rebuild_treemap_view();
    start_treemap_scan();
}

void Controller::start_treemap_scan()
{
    if (tm_cancel_)
        tm_cancel_->store(true);
    if (tm_proc_)
        tm_proc_->kill();
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    auto proc_handle = std::make_shared<ProcessHandle>();
    tm_cancel_ = cancel_flag;
    tm_proc_ = proc_handle;
    const uint64_t gen = ++tm_gen_;
    const std::string root_spec = tm_root_spec_;
    B().set_treemap_busy(true);
    B().set_treemap_status(S("Explorando carpetas por niveles…"));

    auto walk_rc = std::make_shared<Rclone>();
    walk_rc->set_executable(rc_.executable());
    walk_rc->set_config_path(rc_.config_path());
    walk_rc->set_config_pass(rc_.config_pass());

    spawn([this, root_spec, gen, cancel_flag, proc_handle, walk_rc] {
        WalkPermit permit(global_walk_limiter_state(), *cancel_flag, 60000);
        if (!permit.acquired()) {
            post([this, gen] {
                if (tm_gen_.load() != gen || !B().get_treemap_open())
                    return;
                B().set_treemap_busy(false);
                B().set_treemap_status(S("Demasiados escaneos simultáneos; inténtalo de nuevo en unos segundos."));
            });
            return;
        }
        ListDirFn list_fn = [walk_rc, proc_handle](const std::string &s, std::string &err) {
            return walk_rc->list_cancellable(s, proc_handle.get(), 30000, &err);
        };
        auto last_ms = std::make_shared<std::atomic<int64_t>>(0);
        WalkResult wr = bfs_walk_files(root_spec, list_fn, [](const std::string &) { return true; },
                                       200000, cancel_flag.get(), [this, gen, last_ms](const WalkProgress &prog) {
            const int64_t now = now_unix_ms();
            if (now - last_ms->load() < 500 || tm_gen_.load() != gen)
                return;
            last_ms->store(now);
            const std::string txt = "Explorando… " + std::to_string(prog.dirs_visited) + " carpetas · " +
                                    std::to_string(prog.files_seen) + " archivos · " + format_size(prog.bytes_seen);
            post([this, gen, txt] {
                if (tm_gen_.load() != gen || !B().get_treemap_open() || !B().get_treemap_busy())
                    return;
                B().set_treemap_status(S(txt));
            });
        });
        post([this, gen, wr = std::move(wr)]() mutable {
            if (tm_gen_.load() != gen || !B().get_treemap_open())
                return;
            tm_files_ = std::move(wr.files);
            tm_total_bytes_ = wr.total_bytes;
            tm_dirs_visited_ = wr.dirs_visited;
            tm_partial_ = wr.cancelled || wr.truncated;
            B().set_treemap_busy(false);
            std::string status = std::to_string(wr.files.size()) + " archivos (" + format_size(wr.total_bytes) +
                                 ") en " + std::to_string(wr.dirs_visited) + " carpetas";
            if (tm_partial_)
                status += " · " + std::string(wr.cancelled ? "escaneo parcial (cancelado)" : "parcial por límite");
            B().set_treemap_status(S(status));
            rebuild_treemap_view();
        });
    });
}

void Controller::rebuild_treemap_view()
{
    B().set_treemap_crumbs(S(tm_root_spec_ + (tm_focus_rel_.empty() ? std::string() : " / " + tm_focus_rel_)));
    auto items = tree_children_for_prefix(tm_files_, tm_focus_rel_);
    auto cells = squarify_layout(items, 0, 0, 1000, 560, 1100);

    std::vector<TreeCellRow> rows;
    rows.reserve(cells.size());
    for (const auto &c : cells)
        rows.push_back({ S(c.label), S(format_size(c.size)), c.x, c.y, c.w, c.h, c.shade, c.is_dir, S(c.rel_path) });
    tm_cells_model_->set_vector(std::move(rows));

    std::sort(items.begin(), items.end(), [](const TreeItem &a, const TreeItem &b) { return a.size > b.size; });
    std::vector<TreeItemRow> top;
    for (size_t i = 0; i < items.size() && i < 12; ++i)
        top.push_back({ S(items[i].label), S(format_size(items[i].size)), S(items[i].rel_path), items[i].is_dir });
    tm_top_model_->set_vector(std::move(top));
}

void Controller::start_folder_sizes(int side)
{
    auto &p = cur(side);
    if (p.drives_view() || p.spec().empty()) {
        toast("Abre una carpeta concreta para calcular tamaños de carpetas.", true);
        return;
    }
    if (p.sizes_busy) {
        stop_walk(p.sizes_cancel, p.size_proc);
        return;
    }
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    auto proc_handle = std::make_shared<ProcessHandle>();
    p.sizes_cancel = cancel_flag;
    p.size_proc = proc_handle;
    const int sgen = ++p.size_gen;
    const std::string tab_id = p.id;
    const std::string spec = p.spec();
    p.sizes_busy = true;
    if (side == 0) B().set_left_sizes_busy(true); else B().set_right_sizes_busy(true);

    auto walk_rc = std::make_shared<Rclone>();
    walk_rc->set_executable(rc_.executable());
    walk_rc->set_config_path(rc_.config_path());
    walk_rc->set_config_pass(rc_.config_pass());

    spawn([this, side, tab_id, sgen, spec, cancel_flag, proc_handle, walk_rc] {
        WalkPermit permit(global_walk_limiter_state(), *cancel_flag, 60000);
        if (!permit.acquired()) {
            post([this, side, tab_id, sgen] {
                auto tp = find_tab(side, tab_id);
                if (!tp || tp->size_gen != sgen)
                    return;
                tp->sizes_busy = false;
                if (tab_id == tab_cols_.active_id(side)) {
                    if (side == 0) B().set_left_sizes_busy(false); else B().set_right_sizes_busy(false);
                    toast("Hay demasiados escaneos en curso; inténtalo en unos segundos.", true);
                }
            });
            return;
        }
        ListDirFn list_fn = [walk_rc, proc_handle](const std::string &s, std::string &err) {
            return walk_rc->list_cancellable(s, proc_handle.get(), 30000, &err);
        };
        auto last_ms = std::make_shared<std::atomic<int64_t>>(0);
        WalkResult wr = bfs_walk_files(spec, list_fn, [](const std::string &) { return true; },
                                       200000, cancel_flag.get(), [this, side, tab_id, sgen, last_ms](const WalkProgress &prog) {
            const int64_t now = now_unix_ms();
            if (now - last_ms->load() < 600)
                return;
            last_ms->store(now);
            const std::string txt = "Calculando tamaños… " + std::to_string(prog.dirs_visited) + " carpetas, " +
                                    std::to_string(prog.files_seen) + " archivos (" + format_size(prog.bytes_seen) + ")";
            post([this, side, tab_id, sgen, txt] {
                auto tp = find_tab(side, tab_id);
                if (!tp || tp->size_gen != sgen || !tp->sizes_busy || tab_id != tab_cols_.active_id(side))
                    return;
                if (side == 0) B().set_left_summary(S(txt)); else B().set_right_summary(S(txt));
            });
        });
        post([this, side, tab_id, sgen, wr = std::move(wr)]() mutable {
            auto tp = find_tab(side, tab_id);
            if (!tp || tp->size_gen != sgen)
                return;
            tp->sizes_busy = false;
            const bool complete = !wr.cancelled && !wr.truncated;
            if (complete)
                for (auto it = wr.top_dir_bytes.begin(); it != wr.top_dir_bytes.end(); ++it)
                    tp->dir_sizes[it->first] = it->second;
            rebuild_tab_model(side, *tp);
            if (tab_id == tab_cols_.active_id(side)) {
                if (side == 0) B().set_left_sizes_busy(false); else B().set_right_sizes_busy(false);
                if (!complete)
                    toast(wr.cancelled ? "Cálculo de tamaños cancelado: no se muestran tamaños parciales."
                                       : "Límite de archivos alcanzado: tamaños parciales descartados.", true);
            }
        });
    });
}

void Controller::load(int side, bool force)
{
    auto &p = cur(side);
    const std::string tab_id = p.id;
    const int gen = ++p.gen;
    p.loaded_once = true;
    p.error.clear();

    if (p.searching && !p.last_search_query.empty()) {
        start_recursive_search(side, p.last_search_query);
        return;
    }

    auto sync_tab_flags = [this, side, tab_id](bool loading, const std::string &err) {
        if (tab_id != tab_cols_.active_id(side))
            return;
        if (side == 0) {
            B().set_left_loading(loading);
            B().set_left_error(S(err));
        } else {
            B().set_right_loading(loading);
            B().set_right_error(S(err));
        }
    };

    auto apply_entries_to_tab = [this, side](PaneState &tp, const std::vector<Entry> &list) {
        tp.all_entries = list;
        tp.entries = filter_visible_entries(tp.all_entries, tp.filter_text, tp.selected);
        sort_entries(tp);
        std::set<std::string> keep;
        for (const auto &e : tp.entries)
            if (tp.selected.count(e.name))
                keep.insert(e.name);
        tp.selected = std::move(keep);
    };

    if (p.drives_view()) {
        std::vector<Entry> entries;
        for (auto &d : plat::local_drives()) {
            Entry e;
            e.name = d;
            e.is_dir = true;
            entries.push_back(e);
        }
        p.dir_sizes.clear();
        apply_entries_to_tab(p, entries);
        p.loading = false;
        sync_tab_flags(false, "");
        rebuild_tab_model(side, p);
        return;
    }
    if (!rc_.available()) {
        p.entries.clear();
        p.all_entries.clear();
        p.loading = false;
        sync_tab_flags(false, "rclone no está disponible.");
        rebuild_tab_model(side, p);
        return;
    }

    int64_t ttl = default_dir_ttl_ms("");
    if (!p.remote.empty()) {
        for (const auto &r : remotes_)
            if (r.name == p.remote) {
                ttl = default_dir_ttl_ms(r.type);
                break;
            }
    }
    const std::string spec = p.spec();
    bool silent_refresh = false;
    if (!force) {
        auto lk = dir_cache_.lookup(spec, now_unix_ms(), ttl);
        if (lk.state == DirCache::CacheState::fresh) {
            p.dir_sizes.clear();
            apply_entries_to_tab(p, lk.entries);
            p.loading = false;
            p.error.clear();
            rebuild_tab_model(side, p);
            sync_tab_flags(false, "");
            return;
        }
        if (lk.state == DirCache::CacheState::stale) {
            apply_entries_to_tab(p, lk.entries);
            p.loading = false;
            p.error.clear();
            rebuild_tab_model(side, p);
            sync_tab_flags(false, "");
            silent_refresh = true;
        }
    }

    if (!silent_refresh) {
        p.loading = true;
        sync_tab_flags(true, "");
    }

    spawn([this, side, tab_id, gen, spec, silent_refresh] {
        std::string err;
        auto r = rc_.list(spec, &err);
        post([this, side, tab_id, gen, spec, silent_refresh, r, err]() mutable {
            auto tp = find_tab(side, tab_id);
            if (!tp || tp->gen != gen)
                return;
            if (r) {
                dir_cache_.put(spec, *r, now_unix_ms());
                tp->dir_sizes.clear();
                tp->all_entries = *r;
                tp->entries = filter_visible_entries(tp->all_entries, tp->filter_text, tp->selected);
                sort_entries(*tp);
                std::set<std::string> keep;
                for (const auto &e : tp->entries)
                    if (tp->selected.count(e.name))
                        keep.insert(e.name);
                tp->selected = std::move(keep);
                tp->loading = false;
                tp->error.clear();
            } else if (silent_refresh && !tp->all_entries.empty()) {
                // Keep previously displayed entries if a background revalidation fails.
                tp->loading = false;
            } else {
                tp->entries.clear();
                tp->all_entries.clear();
                tp->selected.clear();
                tp->loading = false;
                tp->error = err;
            }
            rebuild_tab_model(side, *tp);
            if (tab_id == tab_cols_.active_id(side)) {
                if (side == 0) {
                    B().set_left_loading(tp->loading);
                    B().set_left_error(S(tp->error));
                } else {
                    B().set_right_loading(tp->loading);
                    B().set_right_error(S(tp->error));
                }
                update_summary(side);
            }
        });
    });
}

void Controller::pane_click(int side, int row, bool ctrl, bool shift)
{
    auto &p = cur(side);
    if (row < 0 || row >= static_cast<int>(p.entries.size()))
        return;
    const std::string &name = p.entries[row].name;
    if (shift && p.anchor >= 0 && p.anchor < static_cast<int>(p.entries.size())) {
        if (!ctrl)
            p.selected.clear();
        int a = std::min(p.anchor, row), b = std::max(p.anchor, row);
        for (int i = a; i <= b; ++i)
            p.selected.insert(p.entries[i].name);
    } else if (ctrl) {
        if (!p.selected.erase(name))
            p.selected.insert(name);
        p.anchor = row;
    } else {
        p.selected.clear();
        p.selected.insert(name);
        p.anchor = row;
    }
    apply_selection(side);
}

void Controller::pane_open(int side, int row)
{
    auto &p = cur(side);
    if (row < 0 || row >= static_cast<int>(p.entries.size()))
        return;
    const Entry &e = p.entries[row];
    if (e.is_dir) {
        if (p.drives_view())
            navigate(side, "", e.name + "/");
        else
            navigate(side, p.remote, join_path(p.path, e.name));
    } else if (p.remote.empty()) {
        plat::open_path(join_path(p.path, e.name));
    }
}

void Controller::pane_remote(int side, int index)
{
    std::string remote;
    std::string path;
    if (index > 0 && index <= static_cast<int>(remotes_.size()))
        remote = remotes_[index - 1].name;
    else
        path = side == 0 ? plat::user_profile() : "";
    std::replace(path.begin(), path.end(), '\\', '/');
    navigate(side, remote, path);
}

void Controller::pane_sort(int side, const std::string &key)
{
    auto &p = cur(side);
    if (p.sort_key == key)
        p.sort_asc = !p.sort_asc;
    else {
        p.sort_key = key;
        p.sort_asc = true;
    }
    sort_entries(p);
    if (side == 0) {
        B().set_left_sort_key(S(p.sort_key));
        B().set_left_sort_asc(p.sort_asc);
    } else {
        B().set_right_sort_key(S(p.sort_key));
        B().set_right_sort_asc(p.sort_asc);
    }
    rebuild_model(side);
}

std::vector<Entry> Controller::selected_entries(int side) const
{
    std::vector<Entry> out;
    for (auto &e : cur(side).entries)
        if (cur(side).selected.count(e.name))
            out.push_back(e);
    return out;
}

TransferOptions Controller::base_options() const
{
    TransferOptions o;
    o.transfers = store_.settings.transfers;
    o.checkers = store_.settings.checkers;
    o.update_existing = store_.settings.update_existing;
    o.bwlimit = store_.settings.bwlimit;
    o.extra_flags = store_.settings.extra_flags;
    return o;
}

TransferOptions Controller::with_defaults(TransferOptions o) const
{
    o.update_existing = o.update_existing || store_.settings.update_existing;
    if (trim(o.bwlimit).empty())
        o.bwlimit = store_.settings.bwlimit;
    if (!trim(store_.settings.extra_flags).empty())
        o.extra_flags = store_.settings.extra_flags + " " + o.extra_flags;
    return o;
}

void Controller::transfer_selected(bool to_right, bool move)
{
    int from = to_right ? 0 : 1, to = to_right ? 1 : 0;
    auto &P = cur(from);
    auto &D = cur(to);
    auto sel = selected_entries(from);
    if (sel.empty()) {
        toast(std::string("Selecciona archivos o carpetas en el panel ") + (from == 0 ? "izquierdo." : "derecho."), true);
        return;
    }
    if (P.drives_view() || D.drives_view()) {
        toast("Abre una carpeta en ambos paneles (no la lista de unidades).", true);
        return;
    }
    if (P.spec() == D.spec()) {
        toast("El origen y el destino son la misma carpeta.", true);
        return;
    }

    std::vector<Step> steps;
    std::vector<std::string> file_names;
    for (auto &e : sel) {
        if (!e.is_dir) {
            file_names.push_back(e.name);
            continue;
        }
        Step s;
        s.src = entry_join(P, e.name);
        s.dst = entry_join(D, e.name);
        s.mode = move ? "move" : "copy";
        s.opt = base_options();
        s.opt.mode = s.mode; // rclone::transfer() reads the mode from the options
        if (move)
            s.opt.extra_flags += " --delete-empty-src-dirs";
        steps.push_back(std::move(s));
    }
    // Several loose files go in a single rclone run instead of one process per file.
    if (file_names.size() == 1) {
        Step s;
        s.src = entry_join(P, file_names[0]);
        s.dst = entry_join(D, file_names[0]);
        s.file = true;
        s.mode = move ? "move" : "copy";
        s.opt = base_options();
        steps.insert(steps.begin(), std::move(s));
    } else if (file_names.size() > 1) {
        const bool raw_list_safe = std::all_of(file_names.begin(), file_names.end(), valid_files_from_raw_name);
        if (raw_list_safe) {
            Step s;
            s.src = P.spec();
            s.dst = D.spec();
            s.mode = move ? "move" : "copy";
            s.opt = base_options();
            s.opt.mode = s.mode;
            s.list_names = file_names;
            steps.insert(steps.begin(), std::move(s));
        } else {
            // A newline is an item separator in --files-from-raw. Keep unusual remote names
            // intact by transferring those files individually instead of splitting their names.
            std::vector<Step> individual_steps;
            for (const auto &name : file_names) {
                Step s;
                s.src = entry_join(P, name);
                s.dst = entry_join(D, name);
                s.file = true;
                s.mode = move ? "move" : "copy";
                s.opt = base_options();
                individual_steps.push_back(std::move(s));
            }
            steps.insert(steps.begin(), std::make_move_iterator(individual_steps.begin()),
                         std::make_move_iterator(individual_steps.end()));
        }
    }
    auto t = std::make_shared<Task>();
    t->id = new_id();
    t->mode = move ? "move" : "copy";
    t->title = std::string(move ? "Mover " : "Copiar ") + (sel.size() == 1 ? sel[0].name : std::to_string(sel.size()) + " elementos");
    t->route = P.spec() + "  →  " + D.spec();
    const std::string from_tab_id = P.id, to_tab_id = D.id;
    start_task(t, std::move(steps), [this, from, from_tab_id, to, to_tab_id, move](bool ok, bool, const std::string &) {
        (void)ok;
        dir_cache_.clear();
        refresh_specific_tab(to, to_tab_id);
        if (move)
            refresh_specific_tab(from, from_tab_id);
    });
}

void Controller::delete_selected()
{
    int side = B().get_active_side();
    auto &P = cur(side);
    auto sel = selected_entries(side);
    if (sel.empty()) {
        toast("Selecciona qué quieres eliminar.", true);
        return;
    }
    if (P.drives_view()) {
        toast("No se pueden eliminar unidades.", true);
        return;
    }
    const std::string del_tab_id = P.id;
    const std::string del_base = P.spec();
    auto run = [this, side, sel, del_tab_id, del_base]() {
        if (auto tp = find_tab(side, del_tab_id)) {
            tp->loading = true;
            if (del_tab_id == tab_cols_.active_id(side)) {
                if (side == 0) B().set_left_loading(true); else B().set_right_loading(true);
            }
        }
        const std::string base = del_base;
        spawn([this, side, sel, base, del_tab_id] {
            std::string errors;
            int ok = 0;
            int64_t files = 0, bytes = 0;
            for (auto &e : sel) {
                std::string spec = join_path(base, e.name);
                OpResult r = e.is_dir ? rc_.purge(spec) : rc_.delete_file(spec);
                if (r.ok) {
                    ++ok;
                    if (!e.is_dir) {
                        ++files;
                        bytes += e.size;
                    }
                } else {
                    if (!errors.empty())
                        errors += "\n";
                    errors += e.name + ": " + r.message;
                }
            }
            post([this, side, tab_id = del_tab_id, ok, errors, base, files, bytes] {
                record_op("delete", "Eliminar " + std::to_string(ok) + " elementos", base, "", errors.empty(),
                          errors, files, bytes);
                add_log(errors.empty() ? "info" : "error",
                        errors.empty() ? "Eliminados " + std::to_string(ok) + " elementos" : errors);
                if (errors.empty())
                    toast("Se eliminaron " + std::to_string(ok) + " elementos.");
                else
                    toast(errors.substr(0, 700), true);
                if (auto tp = find_tab(side, tab_id)) {
                    tp->selected.clear();
                    tp->loading = false;
                }
                refresh_specific_tab(side, tab_id, base);
            });
        });
    };
    if (!store_.settings.confirm_delete) {
        run();
        return;
    }
    std::string what = sel.size() == 1 ? "«" + sel[0].name + "»" : std::to_string(sel.size()) + " elementos";
    confirm("Eliminar", "Se eliminará " + what + " de " + P.spec() + ".\nEsta acción no se puede deshacer.",
            "Eliminar", true, run);
}

void Controller::new_folder()
{
    int side = B().get_active_side();
    if (cur(side).drives_view()) {
        toast("Abre una unidad o remoto para crear carpetas.", true);
        return;
    }
    const std::string tab_id = cur(side).id;
    const std::string base_spec = cur(side).spec();
    ask("Carpeta nueva", "Se creará en " + base_spec, "Nombre de la carpeta", "", "Crear",
        [this, side, tab_id, base_spec](const std::string &raw_name) {
            const std::string name = trim(raw_name);
            if (name.empty() || name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
                name.find("..") != std::string::npos || !valid_path_spec(name)) {
                toast("Nombre de carpeta no válido (usa un nombre simple sin barras ni «..»).", true);
                return;
            }
            std::string spec = join_path(base_spec, name);
            spawn([this, side, tab_id, spec, base_spec] {
                OpResult r = rc_.mkdir(spec);
                post([this, side, tab_id, spec, base_spec, r] {
                    if (!r.ok)
                        toast(r.message, true);
                    refresh_specific_tab(side, tab_id, base_spec);
                });
            });
        });
}

void Controller::rename_selected()
{
    int side = B().get_active_side();
    auto sel = selected_entries(side);
    if (sel.size() != 1) {
        toast("Selecciona un único elemento para renombrar.", true);
        return;
    }
    if (cur(side).drives_view())
        return;
    std::string old = sel[0].name;
    bool is_dir = sel[0].is_dir;
    std::string base_name = old;
    std::replace(base_name.begin(), base_name.end(), '\\', '/');
    const size_t slash_pos = base_name.find_last_of('/');
    if (slash_pos != std::string::npos)
        base_name = base_name.substr(slash_pos + 1);
    const std::string tab_id = cur(side).id;
    const std::string pane_root = cur(side).spec();
    ask("Renombrar", "Nuevo nombre para «" + base_name + "»", "Nombre (se mantiene en la misma carpeta)", base_name, "Renombrar",
        [this, side, tab_id, pane_root, old, base_name, is_dir](const std::string &raw_name) {
            const std::string name = trim(raw_name);
            if (name == base_name)
                return;
            if (name.empty() || name.find("..") != std::string::npos || name.find_first_of("\r\n") != std::string::npos) {
                toast("Nombre no válido.", true);
                return;
            }
            std::string from = join_path(pane_root, old);
            std::string to = resolve_rename_destination(pane_root, old, name);
            const std::string parent_spec = parent_path(from);
            spawn([this, side, tab_id, from, to, parent_spec, is_dir] {
                OpResult r = rc_.rename(from, to, is_dir);
                post([this, side, tab_id, parent_spec, r] {
                    if (!r.ok)
                        toast(r.message, true);
                    if (auto tp = find_tab(side, tab_id)) {
                        tp->selected.clear();
                        rebuild_tab_model(side, *tp);
                    }
                    refresh_specific_tab(side, tab_id, parent_spec);
                });
            });
        });
}

void Controller::copy_link()
{
    int side = B().get_active_side();
    auto sel = selected_entries(side);
    if (sel.size() != 1) {
        toast("Selecciona un único elemento.", true);
        return;
    }
    std::string spec = entry_join(cur(side), sel[0].name);
    if (cur(side).remote.empty()) {
        plat::set_clipboard(spec);
        toast("Ruta copiada al portapapeles.");
        return;
    }
    toast("Obteniendo enlace…");
    spawn([this, spec] {
        std::string link = rc_.link(spec);
        post([this, link] {
            if (link.empty())
                toast("Este remoto no permite crear enlaces públicos.", true);
            else {
                plat::set_clipboard(link);
                toast("Enlace copiado al portapapeles.");
            }
        });
    });
}

// ------------------------------------------------------------------ tasks

void Controller::refresh_active()
{
    std::vector<TransferRow> rows;
    double total_speed = 0;
    for (auto &t : tasks_) {
        TransferRow r;
        r.id = S(t->id);
        r.title = S(t->title);
        r.detail = S(t->detail);
        r.progress = t->progress;
        r.speed = S(t->speed);
        r.state = S(t->queued ? "queued" : "running");
        r.info = S("");
        rows.push_back(std::move(r));
        total_speed += t->speed_val;
    }
    active_model_->set_vector(std::move(rows));
    B().set_total_speed(S(total_speed > 0 ? format_speed(total_speed) : ""));
}

// ------------------------------------------------------------------ updates

void Controller::check_updates(bool manual)
{
    if (update_busy_) {
        if (manual)
            toast("Ya hay una actualización en curso.");
        return;
    }
    update_busy_ = true;
    B().set_update_busy(true);
    B().set_update_status(S("Buscando actualizaciones…"));
    spawn([this, manual] {
        updater::Release r = updater::fetch_latest();
        post([this, r, manual] { on_update_result(r, manual); });
    });
}

void Controller::on_update_result(const updater::Release &r, bool manual)
{
    update_busy_ = false;
    B().set_update_busy(false);

    if (!r.ok) {
        B().set_update_status(S(manual ? "No se pudo comprobar: " + r.error : ""));
        if (manual)
            toast("No se pudo buscar actualizaciones: " + r.error, true);
        else
            plat::log_error("Comprobación de actualizaciones: " + r.error);
        return;
    }
    if (!updater::is_newer(r.version, APP_VERSION)) {
        B().set_update_status(S("Tienes la última versión (" + std::string(APP_VERSION) + ")."));
        if (manual)
            toast("Rclone Lite está actualizado.");
        return;
    }

    B().set_update_status(S("Hay una versión nueva: " + r.version));
    if (!manual && !T(B().get_dialog()).empty())
        return; // do not interrupt another dialog; the user can check from Settings

    std::string text = "Está disponible Rclone Lite " + r.version + " (tienes la " + APP_VERSION + ").";
    if (r.size > 0)
        text += "\nDescarga: " + format_size(r.size) + ".";
    text += "\n\nSe descargará, se comprobará su integridad y se instalará. La aplicación se cerrará y volverá a abrirse sola.";
    if (should_defer_update(update_blockers()))
        text += "\n\nHay transferencias en curso. Podrás actualizar cuando terminen.";
    confirm("Actualización disponible", text, "Actualizar ahora", false, [this, r] { start_update(r); });
}

void Controller::start_update(const updater::Release &r)
{
    if (update_busy_)
        return;
    if (should_defer_update(update_blockers())) {
        B().set_update_status(S("Actualización pendiente: espera a que terminen las transferencias y vuelve a intentarlo."));
        toast("Espera a que terminen las transferencias antes de actualizar.");
        return;
    }
    update_busy_ = true;
    B().set_update_busy(true);
    B().set_update_status(S("Descargando la versión " + r.version + "…"));
    toast("Descargando la actualización…");
    add_log("info", "Descargando Rclone Lite " + r.version);

    std::string dest = plat::temp_dir() + "\\RcloneLite-update\\" + r.installer_name;
    spawn([this, r, dest] {
        auto last = std::chrono::steady_clock::now();
        std::string err = updater::download(r.installer_url, dest, [&](int64_t done, int64_t) {
            auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(400))
                return;
            last = now;
            int64_t total = r.size;
            std::string msg = "Descargando la versión " + r.version + ": " + format_size(done) +
                              (total > 0 ? " de " + format_size(total) : "");
            post([this, msg] { B().set_update_status(S(msg)); });
        });
        if (err.empty()) {
            std::string got = updater::sha256_file(dest);
            if (got != r.sha256) {
                err = "La descarga está dañada o no coincide con la suma SHA-256 publicada.";
                std::error_code ec;
                std::filesystem::remove(std::filesystem::path(utf8_to_wide(dest)), ec);
            }
        }
        post([this, err, dest, r] {
            update_busy_ = false;
            B().set_update_busy(false);
            if (!err.empty()) {
                B().set_update_status(S("Error al actualizar: " + err));
                toast("No se pudo actualizar: " + err, true);
                add_log("error", "Actualización: " + err);
                return;
            }
            if (should_defer_update(update_blockers())) {
                B().set_update_status(S("Actualización pendiente: hay transferencias en curso. Vuelve a intentarlo cuando terminen."));
                toast("No se instalará la actualización mientras haya transferencias en curso.");
                return;
            }
            B().set_update_status(S("Instalando la versión " + r.version + "…"));
            set_update_marker(true);
            if (!updater::run_installer(dest)) {
                set_update_marker(false);
                B().set_update_status(S("No se pudo iniciar el instalador."));
                toast("No se pudo iniciar el instalador (¿cancelaste el permiso de administrador?).", true);
                return;
            }
            slint::quit_event_loop();
        });
    });
}
// Called once per second: pushes the combined speed of all running tasks into the chart history.
void Controller::sample_speed()
{
    double total = 0;
    for (auto &t : tasks_)
        total += t->speed_val;
    if (tasks_.empty() && speed_hist_.empty())
        return;

    speed_hist_.push_back(total);
    while (static_cast<int>(speed_hist_.size()) > kSpeedSamples)
        speed_hist_.pop_front();

    if (tasks_.empty()) {
        bool all_zero = std::all_of(speed_hist_.begin(), speed_hist_.end(), [](double v) { return v <= 0; });
        if (all_zero) {
            speed_hist_.clear();
            speed_model_->set_vector({});
            B().set_speed_peak(S(""));
            return;
        }
    }

    double peak = *std::max_element(speed_hist_.begin(), speed_hist_.end());
    std::vector<float> norm;
    norm.reserve(kSpeedSamples);
    for (int i = static_cast<int>(speed_hist_.size()); i < kSpeedSamples; ++i)
        norm.push_back(0.f);
    for (double v : speed_hist_)
        norm.push_back(peak > 0 ? static_cast<float>(v / peak) : 0.f);
    speed_model_->set_vector(std::move(norm));
    B().set_speed_peak(S(peak > 0 ? "máx. " + format_speed(peak) : ""));
}

namespace {

bool needs_preview(const TransferOptions &o)
{
    return (o.mode == "sync" || o.mode == "bisync") && !o.dry_run;
}

} // namespace

void Controller::start_task(std::shared_ptr<Task> t, std::vector<Step> steps,
                            std::function<void(bool, bool, const std::string &)> on_done)
{
    if (!rc_.available()) {
        toast("rclone no está disponible.", true);
        return;
    }
    t->dry = !steps.empty() && steps[0].opt.dry_run;
    if (t->dry)
        t->plan = std::make_shared<PlanCollector>();

    if (!t->retry) {
        if (!t->job_id.empty()) {
            const std::string job_id = t->job_id;
            const bool dry = t->dry, preview = t->trigger == "preview";
            t->retry = [this, job_id, dry, preview] {
                Job *job = store_.find_job(job_id);
                if (!job) {
                    toast("El trabajo ya no existe.", true);
                    return;
                }
                if (preview || (!dry && needs_preview(job->options)))
                    preview_sync_then_confirm(job_id);
                else
                    run_job(job_id, dry, "manual");
            };
        } else {
            std::vector<Step> copy = steps;
            for (auto &s : copy)
                s.temp_file.clear();
            const std::string title = t->title, route = t->route, mode = t->mode;
            t->retry = [this, copy, title, route, mode, on_done] {
                auto nt = std::make_shared<Task>();
                nt->id = new_id();
                nt->title = title;
                nt->route = route;
                nt->mode = mode;
                start_task(nt, copy, on_done);
            };
        }
    }

    if (!t->dry) {
        t->saved_steps = steps;
        for (auto &s : t->saved_steps)
            s.temp_file.clear();
    }
    t->queued = true;
    t->conflict_keys.clear();
    for (const auto &s : steps) {
        t->conflict_keys.push_back(QueueScheduler::conflict_key_for(s.dst));
        if (s.mode == "move")
            t->conflict_keys.push_back(QueueScheduler::conflict_key_for(s.src));
    }
    t->detail = "En cola…";
    tasks_.push_back(t);
    pending_.push_back({ t, std::move(steps), std::move(on_done) });
    save_queue();
    refresh_active();
    B().set_bottom_tab(0);
    B().set_bottom_open(true);
    add_log("info", "Encolado: " + t->title + "  (" + t->route + ")");
    pump_queue();
}

void Controller::pump_queue()
{
    // Apply deferred daemon configuration changes before launching new tasks once the current ones finish.
    if (pending_daemon_apply_) {
        if (tasks_.empty()) {
            pending_daemon_apply_ = false;
            apply_rc_config_settings();
        } else {
            for (auto &t : tasks_)
                if (t->queued)
                    t->detail = "Esperando a aplicar ajustes del motor…";
            refresh_active();
            return;
        }
    }

    std::vector<RunningEntry> running;
    for (const auto &t : tasks_)
        if (!t->queued)
            running.push_back({ t->id, t->conflict_keys });

    queue_sched_.clear();
    queue_sched_.set_running(std::move(running));
    queue_sched_.set_paused(queue_paused_);
    for (const auto &p : pending_)
        queue_sched_.enqueue({ p.task->id, priority_for_trigger(p.task->trigger), p.task->conflict_keys });

    std::vector<std::string> to_launch = queue_sched_.select_dispatchable(store_.settings.max_parallel_jobs);
    std::vector<PendingTask> launching;
    for (const auto &id : to_launch) {
        auto it = std::find_if(pending_.begin(), pending_.end(), [&](const PendingTask &p) { return p.task->id == id; });
        if (it != pending_.end()) {
            launching.push_back(std::move(*it));
            pending_.erase(it);
        }
    }

    for (auto &p : pending_) {
        p.task->queued = true;
        p.task->detail = queue_paused_ ? "Cola en pausa: esperando reanudación"
                                       : "En cola: esperando un hueco libre";
    }
    refresh_active();
    for (auto &p : launching)
        launch_task(std::move(p));
}

void Controller::cancel_task(const std::shared_ptr<Task> &t)
{
    auto it = std::find_if(pending_.begin(), pending_.end(), [&](const PendingTask &p) { return p.task == t; });
    if (it == pending_.end()) {
        t->handle.kill();
        return;
    }
    PendingTask p = std::move(*it);
    pending_.erase(it);
    queue_sched_.remove(t->id);
    finish_task(t, false, true, "");
    if (p.on_done)
        p.on_done(false, true, "");
    pump_queue();
}

void Controller::cancel_all_tasks()
{
    std::vector<std::shared_ptr<Task>> all = tasks_;
    for (auto &t : all)
        cancel_task(t);
}

void Controller::launch_task(PendingTask pending)
{
    auto t = pending.task;
    ++running_tasks_;
    t->queued = false;
    t->detail = "Iniciando…";
    t->start = std::chrono::steady_clock::now();
    refresh_active();
    add_log("info", "Iniciada: " + t->title + "  (" + t->route + ")");

    const int max_parallel = std::max(1, std::min(8, store_.settings.max_parallel_jobs));
    const bool use_rc = store_.settings.use_rc_daemon;
    const std::string job_id = t->job_id;

    spawn([this, t, steps = std::move(pending.steps), on_done = std::move(pending.on_done),
           max_parallel, use_rc, job_id]() mutable {
        int64_t base_bytes = 0, base_total = 0, base_files = 0;
        bool ok = true;
        std::string err;

        std::optional<NamedMutexLock> held_job_lock;
        while (!job_id.empty() && !t->handle.killed()) {
            auto candidate = acquire_named_mutex(job_run_mutex_name(job_id), 0);
            if (candidate) {
                held_job_lock = std::move(candidate);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        std::optional<NamedMutexLock> slot_lease;
        while (!t->handle.killed()) {
            auto s = acquire_transfer_slot(max_parallel, 200, nullptr);
            if (s) {
                slot_lease = std::move(s);
                break;
            }
        }

        std::vector<std::string> failures;
        if (!t->handle.killed() && slot_lease.has_value() && (job_id.empty() || held_job_lock.has_value())) {
            for (size_t step_idx = 0; step_idx < steps.size(); ++step_idx) {
                auto &s = steps[step_idx];
                if (t->handle.killed()) {
                    ok = false;
                    err = "Cancelado por el usuario.";
                    break;
                }
                if (!s.list_names.empty() && s.temp_file.empty()) {
                    s.temp_file = write_temp_lines(s.list_names);
                    if (s.temp_file.empty()) {
                        failures.push_back("No se pudo crear la lista temporal de archivos.");
                        continue;
                    }
                    s.opt.files_from = s.temp_file;
                }
                PlanCollector step_plan;
                if (s.opt.dry_run && t->plan)
                    s.opt.plan = &step_plan;

                Stats last;
                auto on_stats = [&](const Stats &st) {
                    last = st;
                    int64_t b = base_bytes + st.bytes, tot = base_total + st.total_bytes, f = base_files + st.transfers;
                    std::string detail = format_size(b) + " de " + format_size(tot) + "  ·  " + std::to_string(f) + " archivos";
                    if (!st.active.empty())
                        detail += "  ·  " + st.active[0].name;
                    std::string sp = st.speed > 0 ? format_speed(st.speed) + "  ·  " + format_eta(st.eta) : "";
                    float prog = tot > 0 ? static_cast<float>(static_cast<double>(b) / static_cast<double>(tot)) : 0.f;
                    double speed = st.speed;
                    post([this, t, b, tot, f, detail, sp, prog, speed] {
                        t->bytes = b;
                        t->total = tot;
                        t->files = f;
                        t->detail = t->throttled ? detail + "  |  El proveedor limita las peticiones" : detail;
                        t->speed = sp;
                        t->speed_val = speed;
                        t->progress = prog;
                        refresh_active();
                    });
                };
                auto on_log = [this, t, src = s.src, dst = s.dst](const std::string &level, const std::string &msg) {
                    if (level == "error" || level == "warning" || level == "notice" || level == "info")
                        post([this, level, msg] { add_log(level, msg); });
                    if (is_throttle_message(msg))
                        post([this, t, src, dst] { note_throttle(t, src, dst); });
                    if (is_auth_error(msg))
                        post([this, t, src, dst] { note_auth_error(t, src, dst); });
                };

                RcClient rc_client("", "", "");
                const bool rc_ready = use_rc && daemon_.get_client(rc_client);
                const BackendChoice choice = choose_execution_backend(
                    s.opt, rc_ready, rc_.will_auto_tune(s.src, s.dst, s.opt), s.file);

                OpResult r;
                if (choice.backend == ExecBackend::rc_async) {
                    std::string why;
                    auto blocks = rc_options_blocks(s.opt, why);
                    const std::string endpoint = s.mode == "sync" ? "sync/sync" : s.mode == "move" ? "sync/move" : "sync/copy";
                    nlohmann::json payload = { { "srcFs", s.src }, { "dstFs", s.dst } };
                    if (blocks)
                        for (auto it = blocks->begin(); it != blocks->end(); ++it)
                            payload[it.key()] = it.value();

                    std::string start_err;
                    const std::string group = "rl/" + t->id + "/" + std::to_string(step_idx);
                    const int64_t rc_jobid = blocks
                        ? rc_client.start_async_job(endpoint, payload, group, start_err) : 0;

                    if (rc_jobid <= 0) {
                        r = { false, "No se pudo iniciar en el motor en segundo plano: " +
                                         (start_err.empty() ? why : start_err) };
                    } else {
                        on_log("info", "Tarea ejecutándose en el motor en segundo plano (RC, trabajo " +
                                           std::to_string(rc_jobid) + ")");
                        bool finished = false, success = false;
                        std::string rc_err, initial_exec_id;
                        int comm_failures = 0;
                        while (!finished) {
                            if (t->handle.killed())
                                break; // exit poll loop -> drain below stops & waits for physical stop
                            std::string comm;
                            auto stj = rc_client.stats_for_group(group, &comm);
                            if (stj)
                                on_stats(RcClient::stats_from_rc_json(*stj));

                            std::string jerr;
                            auto st = rc_client.job_status(rc_jobid, &jerr);
                            if (st.ok) {
                                comm_failures = 0;
                                if (initial_exec_id.empty())
                                    initial_exec_id = st.execute_id;
                                if (!initial_exec_id.empty() && !st.execute_id.empty() && st.execute_id != initial_exec_id) {
                                    rc_err = "El motor en segundo plano se reinició durante la transferencia.";
                                    break;
                                }
                                if (st.finished) {
                                    finished = true;
                                    success = st.success;
                                    if (!st.success)
                                        rc_err = st.error.empty() ? "La tarea en segundo plano terminó con error." : st.error;
                                    break;
                                }
                            } else {
                                ++comm_failures;
                                if (comm_failures >= 5) {
                                    rc_err = "Se perdió la conexión con el motor en segundo plano durante la transferencia.";
                                    break;
                                }
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        }

                        // Safety invariant (C1): NEVER release the destination/job/slot locks while this RC job
                        // could still be writing. Drain waits until job/status reports finished or rcd is dead.
                        if (!(finished && success)) {
                            post([this, t] {
                                t->detail = "Deteniendo tarea en el motor en segundo plano…";
                                refresh_active();
                            });
                            drain_and_stop_rc_job(rc_client, rc_jobid,
                                                 [this] { return daemon_.child_alive(); }, {}, 400);
                        }
                        nlohmann::json clean_out;
                        std::string clean_err;
                        rc_client.call_json("core/stats-delete", { { "group", group } }, clean_out, clean_err, 2000);

                        if (t->handle.killed())
                            r = { false, "Cancelado por el usuario." };
                        else if (finished && success)
                            r = { true, {} };
                        else
                            r = { false, rc_err.empty() ? "La transferencia en segundo plano no se completó." : rc_err };
                    }
                } else {
                    on_log("info", "Modo directo (CLI): " + choice.reason);
                    r = s.file ? rc_.transfer_file(s.src, s.dst, s.mode == "move", s.opt, on_stats, on_log, &t->handle)
                               : rc_.transfer(s.src, s.dst, s.opt, on_stats, on_log, &t->handle);
                }

                remove_temp_file(s.temp_file);
                s.temp_file.clear();
                if (s.opt.plan && r.ok)
                    t->plan->merge(std::move(step_plan), steps.size() > 1 ? s.dst : std::string());
                base_bytes += last.bytes;
                base_total += last.total_bytes;
                base_files += last.transfers;
                if (!r.ok) {
                    if (t->handle.killed()) {
                        ok = false;
                        err = "Cancelado por el usuario.";
                        break;
                    }
                    failures.push_back(steps.size() > 1 ? s.dst + ": " + r.message : r.message);
                }
            }
        } else {
            ok = false;
            err = "Cancelado por el usuario.";
        }

        if (!failures.empty()) {
            ok = false;
            err = failures.front();
            if (failures.size() > 1) {
                err = std::to_string(failures.size()) + " de " + std::to_string(steps.size()) + " pasos fallaron. ";
                for (size_t i = 0; i < failures.size() && i < 3; ++i)
                    err += (i ? " | " : "") + failures[i];
            }
            if (err.size() > 600)
                err.resize(600);
        }
        for (auto &s : steps)
            remove_temp_file(s.temp_file);
        bool cancelled = t->handle.killed();
        post([this, t, ok, cancelled, err, on_done, base_bytes, base_files]() mutable {
            --running_tasks_;
            if (base_bytes > t->bytes)
                t->bytes = base_bytes;
            if (base_files > t->files)
                t->files = base_files;
            finish_task(t, ok, cancelled, err);
            if (on_done)
                on_done(ok, cancelled, err);
            pump_queue();
        });
    });
}

size_t Controller::update_blockers() const
{
    return tasks_.size() + (transfer_lock_busy() ? 1 : 0);
}

namespace {

std::string queue_file_path()
{
    return Store::data_dir() + "\\queue.json";
}

} // namespace

void Controller::save_queue() const
{
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &t : tasks_) {
        if (t->dry)
            continue;
        nlohmann::json steps = nlohmann::json::array();
        for (const auto &s : t->saved_steps)
            steps.push_back({ { "src", s.src }, { "dst", s.dst }, { "file", s.file }, { "mode", s.mode },
                              { "opt", options_to_json(s.opt) }, { "names", s.list_names } });
        arr.push_back({ { "title", t->title }, { "route", t->route }, { "mode", t->mode }, { "job_id", t->job_id },
                        { "trigger", t->trigger }, { "steps", steps } });
    }
    const std::filesystem::path path(utf8_to_wide(queue_file_path()));
    std::error_code ec;
    if (arr.empty()) {
        std::filesystem::remove(path, ec);
        return;
    }
    std::filesystem::path tmp = path;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << arr.dump();
        if (!f)
            return;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec)
        std::filesystem::remove(tmp, ec);
}

void Controller::restore_queue()
{
    const std::filesystem::path path(utf8_to_wide(queue_file_path()));
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return;
    std::stringstream ss;
    ss << f.rdbuf();
    f.close();
    auto parsed = std::make_shared<nlohmann::json>(nlohmann::json::parse(ss.str(), nullptr, false));
    std::error_code ec;
    if (!parsed->is_array() || parsed->empty()) {
        std::filesystem::remove(path, ec);
        return;
    }
    std::string list;
    int shown = 0;
    for (const auto &item : *parsed) {
        if (shown++ >= 6)
            break;
        list += "\n• " + jv(item, "title", "Operación");
    }
    if (parsed->size() > 6)
        list += "\n• …y " + std::to_string(parsed->size() - 6) + " más";
    confirm("Operaciones pendientes",
            "Rclone Lite se cerró con operaciones sin terminar:" + list +
                    "\n\nPuedes reanudarlas ahora; rclone omite lo que ya se copió. Si las descartas, no se volverán a ofrecer.",
            "Reanudar", false, [this, parsed] {
                for (const auto &item : *parsed) {
                    auto t = std::make_shared<Task>();
                    t->id = new_id();
                    t->title = jv(item, "title", "Operación");
                    t->route = jv(item, "route", "");
                    t->mode = jv(item, "mode", "copy");
                    t->job_id = jv(item, "job_id", "");
                    t->trigger = jv(item, "trigger", "manual");
                    std::vector<Step> steps;
                    if (item.contains("steps") && item["steps"].is_array())
                        for (const auto &js : item["steps"]) {
                            Step s;
                            s.src = jv(js, "src", "");
                            s.dst = jv(js, "dst", "");
                            s.file = jv(js, "file", false);
                            s.mode = jv(js, "mode", "copy");
                            s.opt = options_from_json(jv(js, "opt", nlohmann::json::object()));
                            s.opt.dry_run = false;
                            if (js.contains("names") && js["names"].is_array())
                                for (const auto &n : js["names"])
                                    if (n.is_string())
                                        s.list_names.push_back(n.get<std::string>());
                            if (valid_path_spec(s.src) && valid_path_spec(s.dst))
                                steps.push_back(std::move(s));
                        }
                    if (steps.empty())
                        continue;
                    start_task(t, std::move(steps), [this](bool, bool, const std::string &) {
                        refresh_pane(0);
                        refresh_pane(1);
                    });
                }
            });
    // Discarding (or closing the dialog) must forget the old queue, or it would be offered forever.
    std::filesystem::remove(path, ec);
}

void Controller::show_plan(const PlanCollector &plan, bool confirm_sync, const std::string &job_name,
                           std::function<void()> on_accept)
{
    std::vector<const PlanItem *> order;
    order.reserve(plan.items.size());
    for (const auto &item : plan.items)
        order.push_back(&item);
    auto rank = [](const std::string &a) { return a == "delete" ? 0 : a == "update" ? 1 : a == "move" ? 2 : 3; };
    std::stable_sort(order.begin(), order.end(), [&](const PlanItem *a, const PlanItem *b) { return rank(a->action) < rank(b->action); });

    constexpr size_t kRows = 3000;
    std::vector<PlanRow> rows;
    for (size_t i = 0; i < order.size() && i < kRows; ++i) {
        PlanRow r;
        r.action = S(order[i]->action);
        r.path = S(order[i]->path);
        r.size = S(format_size(order[i]->size));
        r.dest = S(order[i]->dest);
        rows.push_back(std::move(r));
    }
    plan_rows_->set_vector(std::move(rows));

    std::string summary;
    auto part = [&](int64_t n, const char *one, const char *many) {
        if (n <= 0)
            return;
        summary += (summary.empty() ? "" : " · ") + std::to_string(n) + " " + (n == 1 ? one : many);
    };
    part(plan.copies, "archivo nuevo", "archivos nuevos");
    part(plan.updates, "para actualizar", "para actualizar");
    part(plan.moves, "para mover", "para mover");
    part(plan.deletes, "para borrar", "para borrar");
    if (summary.empty())
        summary = "No hay cambios que aplicar.";
    else
        summary += "\n" + format_size(plan.bytes_transferred) + " a transferir" +
                   (plan.deletes > 0 ? " · " + format_size(plan.bytes_deleted) + " a borrar del destino" : "");

    B().set_plan_title(S(confirm_sync ? "Revisar antes de sincronizar" : "Resultado de la simulación"));
    B().set_plan_summary(S(job_name.empty() ? summary : job_name + "\n" + summary));
    std::string warning;
    if (confirm_sync && plan.deletes > 0) {
        warning = plan.two_way ? "Se borrarán " + std::to_string(plan.deletes) + (plan.deletes == 1 ? " archivo" : " archivos") +
                                         " en uno de los lados porque se borraron en el otro desde la última sincronización. Revisa la lista antes de continuar."
                               : "Al aplicar la sincronización se borrarán " + std::to_string(plan.deletes) +
                                         (plan.deletes == 1 ? " archivo" : " archivos") +
                                         " del destino porque no existen en el origen. Revisa la lista antes de continuar.";
    }
    if (plan.two_way && plan.first_sync)
        warning += std::string(warning.empty() ? "" : "\n") +
                   "Es la primera sincronización de este par de carpetas: se copia lo que falte a cada lado y, si un archivo existe en los dos con contenido distinto, gana el más reciente. No se borra nada.";
    if (plan.two_way && !plan.conflicts.empty()) {
        warning += std::string(warning.empty() ? "" : "\n") + std::to_string(plan.conflicts.size()) +
                   (plan.conflicts.size() == 1 ? " archivo cambió" : " archivos cambiaron") +
                   " en los dos lados. Se conserva el más reciente y la otra versión queda guardada junto a él con la terminación .conflict1: ";
        for (size_t i = 0; i < plan.conflicts.size() && i < 4; ++i)
            warning += (i ? ", " : "") + plan.conflicts[i];
        if (plan.conflicts.size() > 4)
            warning += "…";
    }
    B().set_plan_warning(S(warning));
    std::string note = "La simulación no ha modificado nada; el contenido puede cambiar antes de aplicarla.";
    if (plan.truncated || order.size() > kRows)
        note = "Se muestran los primeros " + std::to_string(std::min(order.size(), kRows)) + " de " +
               std::to_string(plan.total()) + " cambios. " + note;
    B().set_plan_note(S(note));
    B().set_plan_confirm(S(confirm_sync ? "Aplicar sincronización" : ""));
    if (plan.two_way && plan.total() == 0 && plan.conflicts.empty())
        B().set_plan_summary(S(job_name.empty() ? "Ambos lados ya están al día." : job_name + "\nAmbos lados ya están al día."));
    B().set_plan_danger(confirm_sync && plan.deletes > 0 && !plan.two_way);
    plan_action_ = std::move(on_accept);
    B().set_plan_open(true);
}

void Controller::refresh_background_status()
{
    const bool enabled = store_.settings.background_schedules;
    const bool has_schedules = std::any_of(store_.jobs.begin(), store_.jobs.end(), [](const Job &j) { return j.schedule.enabled; });
    if (!enabled || !has_schedules) {
        BackgroundSummary s = summarize_background(enabled, has_schedules, {}, {});
        B().set_background_line(S(s.text));
        B().set_background_problem(false);
        return;
    }
    spawn([this, enabled, has_schedules] {
        BackgroundTask task = query_background_task();
        BackgroundRun run = load_background_run();
        post([this, enabled, has_schedules, task, run] {
            BackgroundSummary s = summarize_background(enabled, has_schedules, task, run);
            B().set_background_line(S(s.text));
            B().set_background_problem(s.problem);
        });
    });
}
void Controller::finish_task(const std::shared_ptr<Task> &t, bool ok, bool cancelled, const std::string &err)
{
    if (!t->dry)
        dir_cache_.clear();
    tasks_.erase(std::remove(tasks_.begin(), tasks_.end(), t), tasks_.end());
    save_queue();
    refresh_active();

    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t->start).count();
    std::string state = ok ? "ok" : cancelled ? "cancelled" : "error";

    TransferRow r;
    r.id = S(t->id);
    r.title = S((t->dry ? "Simulación · " : "") + t->title);
    r.detail = S(t->route);
    r.progress = ok ? 1.f : t->progress;
    r.speed = S("");
    r.state = S(state);
    const std::string safe_err = redact_secrets(err);
    const ErrorHint hint = ok || cancelled ? ErrorHint {} : explain_error(safe_err);
    const std::string shown_err = ok || cancelled ? safe_err : friendly_error(safe_err);
    std::string info = ok ? (t->dry ? "Simulación · " : "") + format_size(t->bytes) + " · " + std::to_string(t->files) + " arch. · " + format_duration(secs)
                          : (cancelled ? "Cancelado" : shown_err);
    r.info = S(info);
    r.technical = S(!ok && !cancelled && hint.known() ? safe_err : "");
    r.can_retry = !ok && static_cast<bool>(t->retry);
    if (r.can_retry)
        retry_actions_[t->id] = t->retry;
    done_model_->insert(0, r);
    while (done_model_->row_count() > 200) {
        retry_actions_.erase(T(done_model_->row_data(done_model_->row_count() - 1)->id));
        done_model_->erase(done_model_->row_count() - 1);
    }
    if (t->dry && ok)
        last_plan_ = t->plan;

    if (!t->dry || !ok) {
        HistoryEntry h;
        h.time = now_unix();
        h.job = t->job_name.empty() ? t->title : t->job_name;
        h.mode = t->mode;
        const std::string arrow = "  →  ";
        auto pos = t->route.find(arrow);
        h.source = pos == std::string::npos ? t->route : t->route.substr(0, pos);
        h.destination = pos == std::string::npos ? "" : t->route.substr(pos + arrow.size());
        h.status = state;
        h.trigger = t->trigger;
        h.bytes = t->bytes;
        h.files = t->files;
        h.seconds = secs;
        h.error = ok ? "" : safe_err;
        store_.add_history(std::move(h));
        persist();
        refresh_history();
    }

    add_log(ok ? "info" : "error", (ok ? "Terminado: " : cancelled ? "Cancelado: " : "Error: ") + t->title + (ok || cancelled ? "" : " — " + err));
    if (ok) {
        if (t->dry && t->plan && t->trigger != "preview") {
            toast("Simulación completada.");
            show_plan(*t->plan, false, t->job_name.empty() ? t->title : t->job_name, nullptr);
        } else if (t->dry) {
            toast("Simulación completada.");
        } else {
            toast("Completado: " + t->title + " (" + format_size(t->bytes) + ")");
        }
    } else if (cancelled) {
        toast("Operación cancelada.");
    } else {
        toast("Error: " + shown_err, true);
    }
    if (store_.settings.notify_done && !cancelled && !plat::app_is_foreground())
        plat::tray_notify(ok ? "Operación completada" : "Operación con error", ok ? t->title + " (" + format_size(t->bytes) + ")" : t->title + ": " + shown_err, !ok);
}

// ------------------------------------------------------------------ compare

void Controller::start_compare()
{
    if (cur(0).drives_view() || cur(1).drives_view()) {
        toast("Abre una carpeta en cada panel para compararlas.", true);
        return;
    }
    cmp_left_ = cur(0).spec();
    cmp_right_ = cur(1).spec();
    B().set_compare_left(S(cmp_left_));
    B().set_compare_right(S(cmp_right_));
    B().set_compare_open(true);
    run_compare();
}

void Controller::run_compare()
{
    cmp_items_.clear();
    cmp_sel_.clear();
    rebuild_compare_rows();
    B().set_compare_busy(true);
    B().set_compare_summary(S(""));
    int gen = ++cmp_gen_;
    cmp_handle_ = std::make_shared<ProcessHandle>();
    auto handle = cmp_handle_;
    std::string l = cmp_left_, r = cmp_right_;
    TransferOptions opt;
    opt.checkers = store_.settings.checkers;
    spawn([this, gen, handle, l, r, opt] {
        std::vector<CompareItem> items;
        OpResult res = rc_.compare(l, r, opt, items, handle.get());
        post([this, gen, res, items]() mutable {
            if (gen != cmp_gen_)
                return;
            B().set_compare_busy(false);
            if (!res.ok) {
                toast(res.message, true);
                return;
            }
            std::sort(items.begin(), items.end(), [](const CompareItem &a, const CompareItem &b) { return a.path < b.path; });
            cmp_items_ = std::move(items);
            cmp_sel_.assign(cmp_items_.size(), 0);
            rebuild_compare_rows();
        });
    });
}

void Controller::rebuild_compare_rows()
{
    int nl = 0, nr = 0, nd = 0, ne = 0, ner = 0;
    for (auto &i : cmp_items_) {
        switch (i.status) {
        case '-': ++nl; break;
        case '+': ++nr; break;
        case '*': ++nd; break;
        case '=': ++ne; break;
        default: ++ner; break;
        }
    }
    bool sl = B().get_cmp_show_left(), sr = B().get_cmp_show_right(), sd = B().get_cmp_show_diff(), se = B().get_cmp_show_equal();
    cmp_visible_.clear();
    std::vector<CompareRow> rows;
    for (size_t i = 0; i < cmp_items_.size(); ++i) {
        const auto &it = cmp_items_[i];
        bool show = (it.status == '-' && sl) || (it.status == '+' && sr) || (it.status == '*' && sd) ||
                (it.status == '=' && se) || (it.status == '!' && sd);
        if (!show)
            continue;
        cmp_visible_.push_back(static_cast<int>(i));
        CompareRow r;
        r.path = S(it.path);
        r.status = S(std::string(1, it.status));
        r.label = S(it.status == '-' ? "Solo izquierda" : it.status == '+' ? "Solo derecha" : it.status == '*' ? "Diferente" : it.status == '=' ? "Igual" : "Error");
        r.selected = cmp_sel_[i] != 0;
        rows.push_back(std::move(r));
    }
    cmp_model_->set_vector(std::move(rows));
    B().set_compare_rows(cmp_model_);
    if (!cmp_items_.empty() || !B().get_compare_busy()) {
        std::string s = std::to_string(nl) + " solo izq. · " + std::to_string(nr) + " solo der. · " + std::to_string(nd) +
                " diferentes · " + std::to_string(ne) + " iguales";
        if (ner)
            s += " · " + std::to_string(ner) + " errores";
        B().set_compare_summary(S(s));
    }
}

void Controller::compare_copy(bool to_right)
{
    std::vector<std::string> list;
    for (size_t i = 0; i < cmp_items_.size(); ++i) {
        if (!cmp_sel_[i])
            continue;
        char s = cmp_items_[i].status;
        if (s == '*' || (to_right ? s == '-' : s == '+'))
            list.push_back(cmp_items_[i].path);
    }
    if (list.empty()) {
        toast("Selecciona archivos que existan solo en el lado de origen o sean diferentes.", true);
        return;
    }
    Step s;
    s.src = to_right ? cmp_left_ : cmp_right_;
    s.dst = to_right ? cmp_right_ : cmp_left_;
    s.mode = "copy";
    s.opt = base_options();
    s.temp_file = write_temp_lines(list);
    s.opt.files_from = s.temp_file;
    auto t = std::make_shared<Task>();
    t->id = new_id();
    t->mode = "copy";
    t->title = "Copiar " + std::to_string(list.size()) + " archivos (comparación)";
    t->route = s.src + "  →  " + s.dst;
    start_task(t, { s }, [this](bool, bool, const std::string &) {
        if (B().get_compare_open())
            run_compare();
        refresh_pane(0);
        refresh_pane(1);
    });
}

void Controller::compare_delete(bool left)
{
    std::vector<std::string> list;
    for (size_t i = 0; i < cmp_items_.size(); ++i) {
        if (!cmp_sel_[i])
            continue;
        char s = cmp_items_[i].status;
        if (s == '=' || s == '*' || (left ? s == '-' : s == '+'))
            list.push_back(cmp_items_[i].path);
    }
    if (list.empty()) {
        toast("No hay archivos seleccionados en ese lado.", true);
        return;
    }
    std::string root = left ? cmp_left_ : cmp_right_;
    confirm("Eliminar archivos",
            "Se eliminarán " + std::to_string(list.size()) + " archivos de " + root + ".\nEsta acción no se puede deshacer.",
            "Eliminar", true, [this, list, root] {
                B().set_compare_busy(true);
                spawn([this, list, root] {
                    OpResult r = rc_.delete_listed(root, list);
                    post([this, r, root, count = list.size()] {
                        record_op("delete", "Eliminar archivos (comparación)", root, "", r.ok,
                                  r.ok ? "" : r.message, r.ok ? static_cast<int64_t>(count) : 0, 0);
                        if (!r.ok)
                            toast(r.message, true);
                        else
                            toast("Archivos eliminados.");
                        run_compare();
                        refresh_pane(0);
                        refresh_pane(1);
                    });
                });
            });
}

void Controller::close_compare()
{
    ++cmp_gen_;
    if (cmp_handle_)
        cmp_handle_->kill();
    B().set_compare_open(false);
    B().set_compare_busy(false);
}

// ------------------------------------------------------------------ remotes

void Controller::refresh_remote_rows()
{
    std::vector<RemoteRow> rows;
    for (auto &r : remotes_) {
        RemoteRow row;
        row.name = S(r.name);
        row.kind = S(r.type);
        row.detail = S("");
        rows.push_back(std::move(row));
    }
    remote_rows_->set_vector(std::move(rows));
    if (B().get_remote_selected() >= static_cast<int>(remotes_.size()))
        B().set_remote_selected(-1);
}

void Controller::select_remote(int i)
{
    B().set_remote_selected(i);
    B().set_remote_about(S(""));
    if (i < 0 || i >= static_cast<int>(remotes_.size()))
        return;
    int gen = ++about_gen_;
    std::string spec = remotes_[i].name + ":";
    B().set_remote_about(S("Consultando espacio…"));
    spawn([this, gen, spec] {
        auto a = rc_.about(spec);
        post([this, gen, a] {
            if (gen != about_gen_)
                return;
            if (!a || a->used < 0) {
                B().set_remote_about(S("Espacio no disponible para este remoto"));
                return;
            }
            std::string s = "Usado " + format_size(a->used);
            if (a->total > 0)
                s += " de " + format_size(a->total);
            if (a->free >= 0)
                s += " · libre " + format_size(a->free);
            B().set_remote_about(S(s));
        });
    });
}

void Controller::remote_new()
{
    if (provider_labels_->row_count() == 0) {
        std::vector<slint::SharedString> labels;
        for (auto &p : providers())
            labels.push_back(S(p.label));
        provider_labels_->set_vector(labels);
    }
    edit_name_.clear();
    B().set_remote_edit_name(S(""));
    B().set_remote_oauth(false);
    B().set_remote_error(S(""));
    B().set_remote_busy(false);
    B().set_remote_name_input(S(""));
    last_suggestion_.clear();
    B().set_remote_type_index(0);
    apply_provider(0);
    B().set_dialog(S("remote"));
}

void Controller::apply_provider(int i)
{
    const auto &list = providers();
    if (i < 0 || i >= static_cast<int>(list.size()))
        return;
    const auto &p = list[i];
    B().set_remote_type_index(i);
    field_values_.assign(p.fields.size(), "");
    std::vector<FieldRow> rows;
    for (auto &f : p.fields) {
        FieldRow r;
        r.label = S(f.label);
        r.hint = S(f.hint);
        r.secret = f.secret;
        rows.push_back(std::move(r));
    }
    field_rows_->set_vector(std::move(rows));
    B().set_remote_help(S(p.help));
    B().set_remote_error(S(""));

    std::string current = T(B().get_remote_name_input());
    if (current.empty() || current == last_suggestion_) {
        std::string base = p.type.empty() ? "remoto" : p.type;
        std::string cand = base;
        int n = 2;
        auto taken = [&](const std::string &c) {
            for (auto &r : remotes_)
                if (r.name == c)
                    return true;
            return false;
        };
        while (taken(cand))
            cand = base + std::to_string(n++);
        last_suggestion_ = cand;
        B().set_remote_name_input(S(cand));
    }
}

void Controller::create_remote()
{
    if (!edit_name_.empty()) {
        save_remote_edit();
        return;
    }
    const auto &list = providers();
    int idx = B().get_remote_type_index();
    if (idx < 0 || idx >= static_cast<int>(list.size()))
        return;
    const auto &p = list[idx];
    std::string name = trim(T(B().get_remote_name_input()));
    if (name.empty() || name.find_first_of(":/\\") != std::string::npos) {
        B().set_remote_error(S("Indica un nombre válido (sin «:» ni barras)."));
        return;
    }
    for (auto &r : remotes_)
        if (r.name == name) {
            B().set_remote_error(S("Ya existe un remoto con ese nombre."));
            return;
        }

    std::string type = p.type;
    std::vector<std::pair<std::string, std::string>> params = p.fixed;
    for (size_t i = 0; i < p.fields.size(); ++i) {
        const std::string val = trim(field_values_[i]);
        const std::string &key = p.fields[i].key;
        if (key == "__type") {
            type = val;
        } else if (key == "__params") {
            std::istringstream is(val);
            for (std::string kv; is >> kv;) {
                auto eq = kv.find('=');
                if (eq != std::string::npos)
                    params.push_back({ kv.substr(0, eq), kv.substr(eq + 1) });
            }
        } else if (!val.empty()) {
            params.push_back({ key, val });
        }
    }
    if (type.empty()) {
        B().set_remote_error(S("Indica el tipo de almacenamiento."));
        return;
    }

    B().set_remote_error(S(""));
    B().set_remote_busy(true);
    remote_handle_ = std::make_shared<ProcessHandle>();
    auto handle = remote_handle_;
    spawn([this, name, type, params, handle] {
        OpResult r = rc_.create_remote(name, type, params, handle.get());
        if (!r.ok)
            rc_.delete_remote(name);
        post([this, name, r, handle] {
            if (handle != remote_handle_)
                return;
            B().set_remote_busy(false);
            if (!r.ok) {
                B().set_remote_error(S(handle->killed() ? "Cancelado." : r.message));
                return;
            }
            B().set_dialog(S(""));
            toast("Remoto «" + name + "» creado.");
            add_log("info", "Remoto creado: " + name);
            load_remotes_async();
        });
    });
}

void Controller::remote_edit()
{
    int i = B().get_remote_selected();
    if (i < 0 || i >= static_cast<int>(remotes_.size()))
        return;
    std::string name = remotes_[i].name;
    std::string type = remotes_[i].type;
    spawn([this, name, type] {
        auto opts = rc_.remote_options(name);
        post([this, name, type, opts] {
            if (opts.empty()) {
                toast("No se pudo leer la configuración de «" + name + "».", true);
                return;
            }
            std::vector<ProviderField> fields;
            for (auto &p : providers())
                if (!p.type.empty() && p.type == type)
                    for (auto &f : p.fields)
                        fields.push_back(f);
            auto known = [&](const std::string &k) {
                for (auto &f : fields)
                    if (f.key == k)
                        return true;
                return false;
            };
            auto secret_key = [](const std::string &k) {
                std::string l = lower(k);
                auto ends = [&](const std::string &s) { return l.size() >= s.size() && l.compare(l.size() - s.size(), s.size(), s) == 0; };
                return l.find("pass") != std::string::npos || l.find("secret") != std::string::npos || l == "key" || ends("_key");
            };
            if (type == "drive") {
                fields.push_back({ "Client ID de Google", "client_id", "xxxx.apps.googleusercontent.com", false });
                fields.push_back({ "Client secret", "client_secret", "", true });
            }
            for (auto &[k, v] : opts)
                if (k != "type" && k != "token" && !known(k))
                    fields.push_back({ k, k, "", secret_key(k) });
            fields.push_back({ "Parámetros nuevos (opcional)", "__params", "clave=valor clave2=valor2", false });

            edit_name_ = name;
            edit_type_ = type;
            edit_keys_.clear();
            edit_initial_.clear();
            edit_secret_.clear();
            field_values_.clear();
            std::vector<FieldRow> rows;
            for (auto &f : fields) {
                auto it = opts.find(f.key);
                bool has = it != opts.end() && !it->second.empty();
                std::string initial = (!f.secret && it != opts.end()) ? it->second : "";
                edit_keys_.push_back(f.key);
                edit_initial_.push_back(initial);
                edit_secret_.push_back(f.secret);
                field_values_.push_back(initial);
                FieldRow r;
                r.label = S(f.label);
                r.hint = S(f.secret && has ? "Dejar vacío para no cambiarlo" : f.hint);
                r.secret = f.secret;
                r.value = S(initial);
                rows.push_back(std::move(r));
            }
            field_rows_->set_vector(std::move(rows));
            bool oauth = type == "drive" || type == "onedrive" || type == "dropbox" || type == "box" || type == "pcloud";
            std::string help = "Edita «" + name + "» (tipo " + type + "). Los campos de contraseña aparecen vacíos y solo cambian si escribes algo. Para quitar un valor, vacía su campo.";
            if (type == "drive")
                help += " Client ID y Client secret son tus propias credenciales de Google y se cambian a la vez. Sin ellas, Google puede bloquear el acceso con la clave compartida de rclone.";
            if (oauth)
                help += " Con «Reautenticar en el navegador» inicias sesión de nuevo sin cambiar nada más.";
            B().set_remote_oauth(oauth);
            B().set_remote_edit_name(S(name));
            B().set_remote_name_input(S(name));
            B().set_remote_help(S(help));
            B().set_remote_error(S(""));
            B().set_remote_busy(false);
            B().set_dialog(S("remote"));
        });
    });
}

void Controller::save_remote_edit()
{
    std::string name = edit_name_;
    std::vector<std::pair<std::string, std::string>> params;
    bool id_changed = false, secret_changed = false;
    std::string new_id;
    for (size_t i = 0; i < edit_keys_.size() && i < field_values_.size(); ++i) {
        const std::string &key = edit_keys_[i];
        const std::string val = trim(field_values_[i]);
        if (key == "__params") {
            std::istringstream is(val);
            for (std::string kv; is >> kv;) {
                auto eq = kv.find('=');
                if (eq != std::string::npos && eq > 0)
                    params.push_back({ kv.substr(0, eq), kv.substr(eq + 1) });
            }
            continue;
        }
        if (edit_secret_[i] ? val.empty() : val == edit_initial_[i])
            continue;
        params.push_back({ key, val });
        if (key == "client_id") {
            id_changed = true;
            new_id = val;
        } else if (key == "client_secret") {
            secret_changed = true;
        }
    }
    bool reauth = false;
    if (edit_type_ == "drive") {
        if (id_changed && new_id.empty() && !secret_changed) {
            params.push_back({ "client_secret", "" });
            secret_changed = true;
        }
        if (id_changed != secret_changed) {
            B().set_remote_error(S("Cambia el client ID y el client secret a la vez."));
            return;
        }
        reauth = id_changed;
    }
    if (params.empty()) {
        B().set_dialog(S(""));
        toast("Sin cambios.");
        return;
    }
    if (reauth && !tasks_.empty()) {
        B().set_remote_error(S("Hay transferencias en curso. Cambiar las credenciales obliga a reconectar y las cortaría."));
        return;
    }

    B().set_remote_error(S(""));
    B().set_remote_busy(true);
    remote_handle_ = std::make_shared<ProcessHandle>();
    auto handle = remote_handle_;
    spawn([this, name, params, reauth, handle] {
        OpResult r = rc_.update_remote(name, params);
        bool saved = r.ok;
        if (r.ok && reauth)
            r = rc_.reconnect_remote(name, handle.get());
        post([this, name, r, saved, handle] {
            if (handle != remote_handle_)
                return;
            B().set_remote_busy(false);
            if (saved)
                load_remotes_async();
            if (!r.ok) {
                std::string msg = handle->killed() ? "Cancelado." : r.message;
                if (saved)
                    msg += " Los cambios se guardaron, pero hay que reconectar «" + name + "».";
                B().set_remote_error(S(msg));
                return;
            }
            B().set_dialog(S(""));
            toast("Remoto «" + name + "» actualizado.");
            add_log("info", "Remoto editado: " + name);
        });
    });
}
void Controller::cancel_create_remote()
{
    if (B().get_remote_busy() && remote_handle_) {
        remote_handle_->kill();
        return;
    }
    B().set_dialog(S(""));
}

void Controller::delete_remote()
{
    int i = B().get_remote_selected();
    if (i < 0 || i >= static_cast<int>(remotes_.size()))
        return;
    std::string name = remotes_[i].name;
    confirm("Eliminar remoto",
            "Se eliminará la configuración de «" + name + "».\nLos archivos en la nube no se tocan.", "Eliminar", true,
            [this, name] {
                spawn([this, name] {
                    OpResult r = rc_.delete_remote(name);
                    post([this, r, name] {
                        if (!r.ok)
                            toast(r.message, true);
                        else
                            toast("Remoto «" + name + "» eliminado.");
                        B().set_remote_selected(-1);
                        B().set_remote_about(S(""));
                        load_remotes_async();
                    });
                });
            });
}

void Controller::reconnect_remote()
{
    int i = B().get_remote_selected();
    if (i < 0 || i >= static_cast<int>(remotes_.size()))
        return;
    std::string name = remotes_[i].name;
    toast("Se abrirá el navegador para renovar el acceso a «" + name + "»…");
    spawn([this, name] {
        OpResult r = rc_.reconnect_remote(name);
        post([this, r, name] {
            if (r.ok)
                toast("«" + name + "» reconectado.");
            else
                toast(r.message, true);
        });
    });
}

void Controller::remote_reauth()
{
    if (edit_name_.empty() || B().get_remote_busy())
        return;
    std::string name = edit_name_;
    B().set_remote_error(S(""));
    B().set_remote_busy(true);
    remote_handle_ = std::make_shared<ProcessHandle>();
    auto handle = remote_handle_;
    spawn([this, name, handle] {
        OpResult r = rc_.reconnect_remote(name, handle.get());
        post([this, name, r, handle] {
            if (handle != remote_handle_)
                return;
            B().set_remote_busy(false);
            if (!r.ok) {
                B().set_remote_error(S(handle->killed() ? "Cancelado." : r.message));
                return;
            }
            B().set_dialog(S(""));
            toast("«" + name + "» reautenticado.");
            add_log("info", "Remoto reautenticado: " + name);
        });
    });
}

void Controller::note_throttle(const std::shared_ptr<Task> &t, const std::string &src, const std::string &dst)
{
    if (t->throttled)
        return;
    t->throttled = true;
    bool shared_key = false;
    for (auto &r : remotes_) {
        if (r.type != "drive" || r.own_client)
            continue;
        std::string pre = r.name + ":";
        if (src.rfind(pre, 0) == 0 || dst.rfind(pre, 0) == 0)
            shared_key = true;
    }
    std::string msg = "Google está limitando las peticiones (cuota agotada) y la transferencia irá muy lenta.";
    if (shared_key)
        msg += " Revisa las credenciales del remoto en Remotos.";
    add_log("warning", msg);
    toast(shared_key ? "Google limita las peticiones. Revisa las credenciales del remoto en Remotos."
                     : "Google limita las peticiones (cuota agotada).",
          true);
}
// ------------------------------------------------------------------ jobs

std::string Controller::schedule_text(const Schedule &s) const
{
    if (!s.enabled)
        return "Manual";
    const std::string cadence = s.kind == "daily" ? "Diario a las " + s.daily_time
                                                   : "Cada " + std::to_string(s.interval_minutes) + " min";
    const int64_t now = now_unix();
    const int64_t next = schedule_next_due(s, now);
    if (next <= 0)
        return cadence;
    return cadence + (next <= now ? " · Vencido desde: " : " · Próxima: ") + format_time(next);
}

void Controller::refresh_jobs()
{
    std::vector<JobRow> rows;
    for (auto &j : store_.jobs) {
        JobRow r;
        r.id = S(j.id);
        r.name = S(j.name);
        r.source = S(j.source);
        std::string d;
        for (auto &x : j.destinations)
            d += (d.empty() ? "" : ", ") + x;
        r.dest = S(d);
        r.mode = S(j.options.mode == "sync" ? "Sincronizar" : j.options.mode == "bisync" ? "Bidireccional" : j.options.mode == "move" ? "Mover" : "Copiar");
        r.schedule = S(schedule_text(j.schedule));
        r.last_run = S(format_time(j.last_run));
        r.status = S(j.last_status);
        r.running = running_jobs_.count(j.id) > 0;
        rows.push_back(std::move(r));
    }
    job_rows_->set_vector(std::move(rows));
    if (B().get_job_selected() >= static_cast<int>(store_.jobs.size()))
        B().set_job_selected(-1);
}

void Controller::open_job_form(const Job *job, bool from_panes)
{
    JobForm f;
    TransferOptions o = base_options();
    Schedule sch;
    std::string name, source, dests;
    int mode_index = 0;
    if (job) {
        editing_job_id_ = job->id;
        o = job->options;
        sch = job->schedule;
        name = job->name;
        source = job->source;
        for (auto &d : job->destinations)
            dests += (dests.empty() ? "" : "\n") + d;
    } else {
        editing_job_id_.clear();
        if (from_panes) {
            if (!cur(0).drives_view())
                source = cur(0).spec();
            if (!cur(1).drives_view())
                dests = cur(1).spec();
            mode_index = 1;
            name = "Sincronizar " + source;
        }
    }
    if (job)
        mode_index = o.mode == "sync" ? 1 : o.mode == "move" ? 2 : o.mode == "bisync" ? 3 : 0;
    f.name = S(name);
    f.source = S(source);
    f.dests = S(dests);
    f.mode_index = mode_index;
    f.transfers = S(std::to_string(o.transfers));
    f.checkers = S(std::to_string(o.checkers));
    f.dry_run = o.dry_run;
    f.checksum = o.checksum;
    f.size_only = o.size_only;
    f.ignore_existing = o.ignore_existing;
    f.update_existing = o.update_existing;
    f.bwlimit = S(job ? o.bwlimit : "");
    f.filters = S(o.filters);
    f.extra = S(job ? o.extra_flags : "");
    f.schedule_enabled = sch.enabled;
    f.schedule_kind = sch.kind == "daily" ? 1 : 0;
    f.interval = S(std::to_string(sch.interval_minutes));
    f.daily_time = S(sch.daily_time);
    B().set_job_form(f);
    B().set_job_filter_result(S(""));
    B().set_job_editing(true);
}

bool Controller::save_job_from_form(std::string &id_out)
{
    JobForm f = B().get_job_form();
    Job j;
    j.name = trim(T(f.name));
    j.source = trim(T(f.source));
    j.destinations = split_lines(T(f.dests));
    if (j.name.empty()) {
        toast("Ponle un nombre al trabajo.", true);
        return false;
    }
    if (j.source.empty() || j.destinations.empty()) {
        toast("Indica el origen y al menos un destino.", true);
        return false;
    }
    for (auto &d : j.destinations)
        if (d == j.source) {
            toast("El origen y un destino son iguales.", true);
            return false;
        }
    j.options.mode = f.mode_index == 1 ? "sync" : f.mode_index == 2 ? "move" : f.mode_index == 3 ? "bisync" : "copy";
    j.options.transfers = parse_int(T(f.transfers), 4, 1, 64);
    j.options.checkers = parse_int(T(f.checkers), 8, 1, 128);
    j.options.dry_run = f.dry_run;
    j.options.checksum = f.checksum;
    j.options.size_only = f.size_only;
    j.options.ignore_existing = f.ignore_existing;
    j.options.update_existing = f.update_existing;
    j.options.bwlimit = trim(T(f.bwlimit));
    if (!valid_bwlimit(j.options.bwlimit)) {
        toast("Límite de velocidad no válido. Ejemplos: 2M  ·  09:00,2M 18:00,off", true);
        return false;
    }
    j.options.filters = trim(T(f.filters));
    j.options.extra_flags = trim(T(f.extra));
    j.schedule.enabled = f.schedule_enabled;
    j.schedule.kind = f.schedule_kind == 1 ? "daily" : "interval";
    j.schedule.interval_minutes = parse_int(T(f.interval), 60, 1, 100000);
    std::string tm = trim(T(f.daily_time));
    int hh = 0, mm = 0;
    if (std::sscanf(tm.c_str(), "%d:%d", &hh, &mm) != 2 || hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        if (j.schedule.enabled && j.schedule.kind == "daily") {
            toast("La hora debe tener el formato HH:MM (por ejemplo 02:30).", true);
            return false;
        }
        hh = 2;
        mm = 0;
    }
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hh, mm);
    j.schedule.daily_time = buf;

    if (editing_job_id_.empty()) {
        j.id = new_id();
        j.created = now_unix();
        if (j.schedule.enabled)
            j.schedule.last_run = now_unix();
        store_.jobs.push_back(j);
        id_out = j.id;
    } else {
        Job *old = store_.find_job(editing_job_id_);
        if (!old)
            return false;
        j.id = old->id;
        j.created = old->created;
        j.last_run = old->last_run;
        j.last_status = old->last_status;
        j.schedule.last_run = old->schedule.last_run;
        if (j.schedule.enabled && (!old->schedule.enabled || old->schedule.last_run == 0))
            j.schedule.last_run = now_unix();
        *old = j;
        id_out = j.id;
    }
    if (persist())
        sync_background_scheduler();
    refresh_jobs();
    B().set_job_editing(false);
    return true;
}

void Controller::run_job(const std::string &id, bool dry, const std::string &trigger,
                         std::function<void(bool)> after)
{
    Job *j = store_.find_job(id);
    if (!j || running_jobs_.count(id))
        return;
    if (!rc_.available()) {
        toast("rclone no está disponible.", true);
        return;
    }
    auto t = std::make_shared<Task>();
    t->id = new_id();
    t->job_id = id;
    t->job_name = j->name;
    t->trigger = trigger;
    t->mode = j->options.mode;
    t->title = (dry ? "Simulación: " : "") + j->name;
    std::string dests;
    std::vector<Step> steps;
    for (auto &d : j->destinations) {
        Step s;
        s.src = j->source;
        s.dst = d;
        s.mode = j->options.mode;
        s.opt = with_defaults(j->options);
        s.opt.dry_run = dry || j->options.dry_run;
        s.opt.allow_resync = trigger == "manual" || trigger == "preview";
        steps.push_back(std::move(s));
        dests += (dests.empty() ? "" : ", ") + d;
    }
    t->route = j->source + "  →  " + dests;
    j->last_run = now_unix();
    j->schedule.last_run = now_unix();
    running_jobs_.insert(id);
    refresh_jobs();
    start_task(t, std::move(steps), [this, id, after = std::move(after)](bool ok, bool cancelled, const std::string &) {
        running_jobs_.erase(id);
        if (Job *j = store_.find_job(id)) {
            j->last_status = ok ? "ok" : cancelled ? "" : "error";
            j->status_ms = now_unix_ms();
            persist();
        }
        refresh_jobs();
        refresh_pane(0);
        refresh_pane(1);
        if (after)
            after(ok && !cancelled);
    });
    if (std::find(tasks_.begin(), tasks_.end(), t) == tasks_.end()) {
        running_jobs_.erase(id);
        refresh_jobs();
    }
}

void Controller::preview_sync_then_confirm(const std::string &id)
{
    Job *job = store_.find_job(id);
    if (!job || running_jobs_.count(id))
        return;
    toast("Preparando vista previa de la sincronización…");
    run_job(id, true, "preview", [this, id](bool ok) {
        if (!ok) {
            toast("La vista previa no terminó correctamente. No se ha modificado ningún archivo.", true);
            return;
        }
        Job *job = store_.find_job(id);
        if (!job)
            return;
        const std::string name = job->name;
        std::shared_ptr<PlanCollector> plan = last_plan_ ? last_plan_ : std::make_shared<PlanCollector>();
        show_plan(*plan, true, name, [this, id] { run_job(id, false, "manual"); });
    });
}

void Controller::show_check_result(const std::string &name, const std::vector<PlanItem> &items, int64_t same, int dests,
                                      bool move)
{
    int64_t missing = 0, differ = 0;
    constexpr size_t kRows = 3000;
    std::vector<PlanRow> rows;
    for (const auto &it : items) {
        (it.action == "missing" ? missing : differ) += 1;
        if (rows.size() < kRows) {
            PlanRow r;
            r.action = S(it.action);
            r.path = S(it.path);
            r.size = S("");
            r.dest = S(it.dest);
            rows.push_back(std::move(r));
        }
    }
    plan_rows_->set_vector(std::move(rows));
    const bool clean = items.empty();
    std::string summary = name + "\n";
    if (clean)
        summary += "Todo coincide: " + std::to_string(same) + (same == 1 ? " archivo está" : " archivos están") + " completos en el destino" +
                   (dests > 1 ? " (en los " + std::to_string(dests) + " destinos)." : ".");
    else
        summary += std::to_string(missing) + " faltan en el destino · " + std::to_string(differ) + " son distintos · " +
                   std::to_string(same) + " coinciden";
    B().set_plan_title(S("Comprobación de integridad"));
    B().set_plan_summary(S(summary));
    std::string warning;
    if (!clean && move)
        warning = "Este trabajo mueve archivos y borra el origen. No lo ejecutes hasta resolver estas diferencias.";
    B().set_plan_warning(S(warning));
    std::string note = "Se compara el origen con cada destino (tamaño y huella cuando ambos lados la admiten; en destinos cifrados solo el tamaño). Los archivos que solo existen en el destino no cuentan. No se ha modificado nada.";
    if (items.size() > kRows)
        note = "Se muestran los primeros " + std::to_string(kRows) + " de " + std::to_string(items.size()) + ". " + note;
    B().set_plan_note(S(note));
    B().set_plan_confirm(S(""));
    B().set_plan_danger(false);
    plan_action_ = nullptr;
    B().set_plan_open(true);
}

void Controller::check_job()
{
    int i = B().get_job_selected();
    if (i < 0 || i >= static_cast<int>(store_.jobs.size()))
        return;
    if (!rc_.available()) {
        toast("rclone no está disponible.", true);
        return;
    }
    const Job job = store_.jobs[i];
    toast("Comprobando «" + job.name + "»…");
    TransferOptions opt;
    opt.checkers = store_.settings.checkers;
    opt.checksum = true;
    opt.one_way = true;
    opt.filters = job.options.filters;
    const bool two_way = job.options.mode == "bisync";
    if (two_way)
        opt.one_way = false;
    spawn([this, job, opt, two_way] {
        std::vector<PlanItem> items;
        int64_t same = 0;
        std::string error;
        for (const auto &d : job.destinations) {
            std::vector<CompareItem> found;
            OpResult r = rc_.compare(job.source, d, opt, found, nullptr);
            if (!r.ok) {
                error = job.destinations.size() > 1 ? d + ": " + r.message : r.message;
                break;
            }
            for (const auto &c : found) {
                if (c.status == '=') {
                    ++same;
                    continue;
                }
                const std::string where = job.destinations.size() > 1 ? d : std::string();
                if (c.status == '-')
                    items.push_back({ "missing", c.path, 0, where });
                else if (c.status == '*' || c.status == '!')
                    items.push_back({ "differ", c.path, 0, where });
                else if (two_way)
                    items.push_back({ "missing", c.path, 0, where.empty() ? "solo en el destino" : where + " (solo allí)" });
            }
        }
        post([this, job, items = std::move(items), same, error]() mutable {
            if (!error.empty()) {
                toast("No se pudo comprobar: " + friendly_error(error), true);
                return;
            }
            std::stable_sort(items.begin(), items.end(), [](const PlanItem &a, const PlanItem &b) { return a.path < b.path; });
            show_check_result(job.name, items, same, static_cast<int>(job.destinations.size()), job.options.mode == "move");
        });
    });
}

void Controller::add_filter_template(const std::string &which)
{
    std::string rules;
    if (which == "node_modules")
        rules = "- node_modules/**";
    else if (which == "git")
        rules = "- .git/**";
    else if (which == "vendor")
        rules = "- vendor/**";
    else if (which == "office")
        rules = "- ~$*\n- .~lock.*#\n- *.tmp";
    else if (which == "thumbs")
        rules = "- Thumbs.db\n- desktop.ini\n- .DS_Store\n- ehthumbs.db";
    else
        return;
    JobForm f = B().get_job_form();
    std::string current = T(f.filters);
    std::vector<std::string> have = split_lines(current);
    std::string add;
    for (const auto &line : split_lines(rules))
        if (std::find(have.begin(), have.end(), line) == have.end())
            add += (add.empty() ? "" : "\n") + line;
    if (add.empty()) {
        toast("Esa regla ya está en la lista.");
        return;
    }
    current = trim(current);
    f.filters = S(current + (current.empty() ? "" : "\n") + add);
    B().set_job_form(f);
    B().set_job_filter_result(S(""));
}

void Controller::preview_filters()
{
    JobForm f = B().get_job_form();
    const std::string source = trim(T(f.source));
    const std::string filters = trim(T(f.filters));
    if (source.empty() || !valid_path_spec(source)) {
        toast("Indica primero el origen para ver qué queda fuera.", true);
        return;
    }
    if (filters.empty()) {
        B().set_job_filter_result(S("Sin reglas: no se excluye nada."));
        return;
    }
    if (!rc_.available()) {
        toast("rclone no está disponible.", true);
        return;
    }
    B().set_job_filter_busy(true);
    B().set_job_filter_result(S(""));
    spawn([this, source, filters] {
        FilterPreview preview;
        OpResult r = rc_.filter_preview(source, filters, preview, nullptr);
        post([this, r, preview, filters] {
            B().set_job_filter_busy(false);
            if (T(B().get_job_form().filters) != filters)
                return; // the rules changed while listing
            if (!r.ok) {
                B().set_job_filter_result(S("No se pudo listar el origen: " + friendly_error(r.message)));
                return;
            }
            std::string out = std::to_string(preview.kept) + (preview.kept == 1 ? " archivo se procesa" : " archivos se procesan") + " · " +
                              std::to_string(preview.excluded) + (preview.excluded == 1 ? " queda fuera" : " quedan fuera");
            if (preview.truncated)
                out += "\n(Origen muy grande: el recuento puede estar incompleto.)";
            const size_t shown = std::min<size_t>(preview.excluded_sample.size(), 15);
            for (size_t i = 0; i < shown; ++i)
                out += "\n  ✕ " + preview.excluded_sample[i];
            if (preview.excluded > static_cast<int64_t>(shown))
                out += "\n  …y " + std::to_string(preview.excluded - static_cast<int64_t>(shown)) + " más";
            B().set_job_filter_result(S(out));
        });
    });
}

void Controller::handle_retry_requests()
{
    for (const auto &id : take_retry_requests()) {
        Job *j = store_.find_job(id);
        if (!j) {
            toast("El trabajo que se iba a reintentar ya no existe.", true);
            continue;
        }
        clear_background_failure(id);
        if (!rc_.available()) {
            toast("rclone no está disponible.", true);
            continue;
        }
        if (running_jobs_.count(id)) {
            toast("«" + j->name + "» ya se está ejecutando.");
            continue;
        }
        add_log("info", "Reintento desde la notificación: " + j->name);
        if (needs_preview(j->options))
            preview_sync_then_confirm(id);
        else
            run_job(id, false, "manual");
    }
}

void Controller::offer_background_failures()
{
    auto failures = load_background_failures();
    std::erase_if(failures, [&](const BackgroundFailure &b) { return !store_.find_job(b.job_id); });
    if (failures.empty()) {
        clear_background_failures();
        return;
    }
    std::string text = failures.size() == 1 ? "Un trabajo programado falló en segundo plano:" : std::to_string(failures.size()) + " trabajos programados fallaron en segundo plano:";
    for (size_t i = 0; i < failures.size() && i < 4; ++i)
        text += "\n\n• " + failures[i].name + " (" + format_time(failures[i].time) + ")\n  " + friendly_error(failures[i].error);
    if (failures.size() > 4)
        text += "\n\n…y " + std::to_string(failures.size() - 4) + " más.";
    const std::string first_id = failures.front().job_id;
    confirm("Trabajos que fallaron", text, failures.size() == 1 ? "Reintentar" : "Reintentar todos", false,
            [this, failures] {
                for (const auto &b : failures)
                    queue_retry_request(b.job_id);
                handle_retry_requests();
            });
    // Whatever the answer, the user has now seen them.
    clear_background_failures();
}

void Controller::check_schedules()
{
    if (!rc_.available())
        return;
    store_.refresh_job_run_marks(std::vector<std::string>(running_jobs_.begin(), running_jobs_.end()));
    if (background_scheduler_active_)
        return;
    int64_t now = now_unix();
    std::vector<std::string> due;
    for (auto &j : store_.jobs) {
        if (!running_jobs_.count(j.id) && schedule_is_due(j.schedule, now))
            due.push_back(j.id);
    }
    for (auto &id : due) {
        if (Job *j = store_.find_job(id))
            add_log("info", "Ejecución programada: " + j->name);
        run_job(id, false, "scheduled");
    }
}

void Controller::sync_background_scheduler()
{
    const bool has_enabled_schedule = std::any_of(store_.jobs.begin(), store_.jobs.end(),
                                                   [](const Job &job) { return job.schedule.enabled; });
    const bool enable = store_.settings.background_schedules && has_enabled_schedule;
    OpResult result = configure_background_task(current_executable_path(), enable);
    background_scheduler_active_ = enable && result.ok;
    if (!result.ok) {
        add_log("error", "No se pudo actualizar la tarea programada de Windows: " + result.message);
        toast("No se pudo actualizar la tarea programada de Windows. Los trabajos seguirán ejecutándose mientras " +
                  std::string("Rclone Lite esté abierto. ") + result.message,
              true);
    }
}

void Controller::export_jobs()
{
    std::string path = plat::save_file_dialog("Exportar trabajos", "rclone_lite_trabajos.json",
                                              L"Archivos JSON (*.json)\0*.json\0\0", L"json");
    if (path.empty())
        return;
    if (plat::write_text_file(path, store_.export_jobs_json()))
        toast("Trabajos exportados.");
    else
        toast("No se pudo escribir el archivo.", true);
}

void Controller::import_jobs()
{
    std::string path = plat::open_file_dialog("Importar trabajos", L"Archivos JSON (*.json)\0*.json\0\0");
    if (path.empty())
        return;
    std::string text;
    if (!plat::read_text_file(path, text)) {
        toast("No se pudo leer el archivo.", true);
        return;
    }
    std::vector<Job> imported;
    ImportReport report;
    if (!store_.parse_jobs_import(text, imported, report)) {
        toast("El archivo no tiene un formato de trabajos válido.", true);
        return;
    }
    if (imported.empty()) {
        toast("No hay trabajos válidos que importar. Revisa las rutas de origen y destino.", true);
        return;
    }

    std::string text_summary = "Se importarán " + std::to_string(imported.size()) + " trabajos.";
    if (report.schedules_disabled)
        text_summary += "\n" + std::to_string(report.schedules_disabled) +
                        " programaciones quedarán desactivadas; podrás activarlas después de revisarlas.";
    if (report.sync_jobs)
        text_summary += "\n" + std::to_string(report.sync_jobs) +
                        " trabajos de sincronización pueden eliminar archivos del destino.";
    if (!report.removed_flags.empty()) {
        std::sort(report.removed_flags.begin(), report.removed_flags.end());
        report.removed_flags.erase(std::unique(report.removed_flags.begin(), report.removed_flags.end()),
                                   report.removed_flags.end());
        text_summary += "\nSe bloquearán flags potencialmente peligrosos: ";
        for (size_t i = 0; i < report.removed_flags.size() && i < 5; ++i)
            text_summary += (i ? ", " : "") + report.removed_flags[i];
        if (report.removed_flags.size() > 5)
            text_summary += " y otros";
        text_summary += ".";
    }
    if (report.skipped)
        text_summary += "\nSe omitirán " + std::to_string(report.skipped) + " elementos incompletos o inválidos.";

    confirm("Revisar importación", text_summary + "\n\n¿Quieres importar estos trabajos?", "Importar", true,
            [this, imported = std::move(imported)]() mutable {
                const size_t old_size = store_.jobs.size();
                store_.jobs.insert(store_.jobs.end(),
                                   std::make_move_iterator(imported.begin()),
                                   std::make_move_iterator(imported.end()));
                if (!persist()) {
                    store_.jobs.resize(old_size);
                    return;
                }
                sync_background_scheduler();
                refresh_jobs();
                toast("Se importaron " + std::to_string(imported.size()) + " trabajos.");
            });
}

// ------------------------------------------------------------------ mounts

void Controller::refresh_mounts()
{
    std::vector<MountRow> rows;
    for (auto &m : store_.mounts) {
        MountRow r;
        r.id = S(m.id);
        r.name = S(m.name);
        r.spec = S(m.spec);
        r.mountpoint = S(m.mountpoint);
        auto it = mount_rt_.find(m.id);
        r.state = S(it == mount_rt_.end() ? "unmounted" : it->second.state);
        r.detail = S(it == mount_rt_.end() ? "" : it->second.detail);
        rows.push_back(std::move(r));
    }
    mount_rows_->set_vector(std::move(rows));
    if (B().get_mount_selected() >= static_cast<int>(store_.mounts.size()))
        B().set_mount_selected(-1);
}

void Controller::open_mount_form(const std::string &spec, const std::string &name)
{
    MountForm f;
    f.name = S(name);
    f.spec = S(spec);
    auto letters = plat::free_drive_letters();
    std::string mp = letters.empty() ? "" : std::string(1, letters.front()) + ":";
    f.mountpoint = S(mp);
    f.cache_index = 3;
    f.read_only = false;
    f.auto_mount = false;
    B().set_mount_form(f);
    B().set_dialog(S("mount"));
}

void Controller::save_mount()
{
    MountForm f = B().get_mount_form();
    MountDef m;
    m.id = new_id();
    m.name = trim(T(f.name));
    m.spec = trim(T(f.spec));
    m.mountpoint = trim(T(f.mountpoint));
    std::replace(m.mountpoint.begin(), m.mountpoint.end(), '\\', '/');
    static const char *modes[] = { "off", "minimal", "writes", "full" };
    m.cache_mode = modes[std::clamp(f.cache_index, 0, 3)];
    m.read_only = f.read_only;
    m.auto_mount = f.auto_mount;
    if (m.name.empty())
        m.name = m.spec;
    if (m.spec.find(':') == std::string::npos) {
        toast("Indica el remoto con el formato remoto:carpeta.", true);
        return;
    }
    if (m.mountpoint.empty()) {
        toast("Indica una letra de unidad o una carpeta.", true);
        return;
    }
    store_.mounts.push_back(m);
    persist();
    refresh_mounts();
    B().set_dialog(S(""));
    B().set_mount_selected(static_cast<int>(store_.mounts.size()) - 1);
    toast("Montaje guardado.");
}

void Controller::start_mount(const std::string &id)
{
    MountDef *m = store_.find_mount(id);
    if (!m)
        return;
    auto &rt = mount_rt_[id];
    if (rt.state == "starting" || rt.state == "mounted")
        return;
    if (!rc_.available()) {
        toast("rclone no está disponible.", true);
        return;
    }
    if (!plat::winfsp_installed()) {
        B().set_winfsp_ok(false);
        toast("Para montar unidades necesitas instalar WinFsp.", true);
        return;
    }
    if (plat::path_exists(m->mountpoint)) {
        rt.state = "error";
        rt.detail = "El punto de montaje ya existe o está en uso.";
        refresh_mounts();
        toast(is_drive_letter(m->mountpoint) ? "La unidad " + m->mountpoint + " ya está en uso. Elige otra letra."
                                             : "La carpeta de montaje ya existe. WinFsp necesita que no exista.",
              true);
        return;
    }
    rt.state = "starting";
    rt.detail.clear();
    rt.handle = std::make_shared<ProcessHandle>();
    refresh_mounts();

    auto handle = rt.handle;
    MountDef def = *m;
    spawn([this, id, def, handle] {
        std::string last_err;
        auto on_log = [&](const std::string &line) {
            if (line.find("ERROR") != std::string::npos || line.find("CRITICAL") != std::string::npos)
                last_err = line;
        };
        ProcessResult r = rc_.mount(def.spec, def.mountpoint, def.cache_mode, def.read_only, def.name, on_log, handle.get());
        post([this, id, handle, r, last_err] {
            auto &rt = mount_rt_[id];
            if (rt.handle != handle)
                return;
            bool user = handle->killed();
            rt.state = (user || r.exit_code == 0) ? "unmounted" : "error";
            rt.detail = user ? "" : last_err;
            rt.handle.reset();
            refresh_mounts();
            if (rt.state == "error") {
                std::string msg = last_err.empty() ? "El montaje terminó con un error." : last_err;
                add_log("error", "Montaje: " + msg);
                toast("Montaje fallido: " + msg, true);
            }
        });
    });
}

void Controller::stop_mount(const std::string &id)
{
    auto it = mount_rt_.find(id);
    if (it == mount_rt_.end() || !it->second.handle)
        return;
    it->second.handle->kill();
}

void Controller::toggle_mount()
{
    int i = B().get_mount_selected();
    if (i < 0 || i >= static_cast<int>(store_.mounts.size()))
        return;
    const std::string id = store_.mounts[i].id;
    auto &rt = mount_rt_[id];
    if (rt.state == "starting" || rt.state == "mounted")
        stop_mount(id);
    else
        start_mount(id);
}

void Controller::poll_mounts()
{
    bool changed = false;
    for (auto &m : store_.mounts) {
        auto it = mount_rt_.find(m.id);
        if (it != mount_rt_.end() && it->second.state == "starting" && plat::path_exists(m.mountpoint)) {
            it->second.state = "mounted";
            changed = true;
        }
    }
    if (changed)
        refresh_mounts();
}

// ------------------------------------------------------------------ history / settings

void Controller::refresh_history()
{
    std::vector<HistoryRow> rows;
    for (auto &h : store_.history) {
        HistoryRow r;
        r.time = S(format_time(h.time));
        r.job = S(h.job);
        r.route = S(h.source + (h.destination.empty() ? "" : "  →  " + h.destination));
        r.status = S(h.status);
        r.size = S(format_size(h.bytes));
        r.files = S(std::to_string(h.files));
        r.duration = S(format_duration(h.seconds));
        r.trigger = S(h.trigger);
        r.error = S(h.error);
        rows.push_back(std::move(r));
    }
    history_rows_->set_vector(std::move(rows));
}

void Controller::load_settings_into_ui()
{
    auto &s = store_.settings;
    B().set_set_rclone_path(S(s.rclone_path));
    B().set_set_transfers(S(std::to_string(s.transfers)));
    B().set_set_checkers(S(std::to_string(s.checkers)));
    B().set_set_bwlimit(S(s.bwlimit));
    B().set_set_extra(S(s.extra_flags));
    B().set_set_confirm_delete(s.confirm_delete);
    B().set_set_notify_done(s.notify_done);
    B().set_set_notify_failures(s.notify_failures);
    B().set_set_minimize_tray(s.minimize_to_tray);
    B().set_set_auto_update(s.auto_update);
    B().set_set_auto_tune(s.auto_tune);
    B().set_set_update_existing(s.update_existing);
    B().set_set_background_schedules(s.background_schedules);
    B().set_set_max_parallel_jobs(S(std::to_string(s.max_parallel_jobs)));
    B().set_set_use_rc_daemon(s.use_rc_daemon);
    B().set_set_rclone_config_path(S(s.rclone_config_path));
    B().set_set_use_managed_rclone(s.use_managed_rclone);
    B().set_set_remember_config_pass(!s.rclone_config_pass_enc.empty());
    rc_.set_auto_tune(s.auto_tune);
    refresh_managed_rclone_status();
    refresh_config_crypto_status();
    ui_->global<Theme>().set_dark(s.dark_theme);
}

void Controller::apply_settings()
{
    auto &s = store_.settings;
    if (!valid_bwlimit(trim(T(B().get_set_bwlimit())))) {
        toast("Límite de velocidad no válido. Ejemplos: 2M  ·  09:00,2M 18:00,off", true);
        return;
    }
    s.rclone_path = trim(T(B().get_set_rclone_path()));
    s.transfers = parse_int(T(B().get_set_transfers()), 4, 1, 64);
    s.checkers = parse_int(T(B().get_set_checkers()), 8, 1, 128);
    s.bwlimit = trim(T(B().get_set_bwlimit()));
    s.extra_flags = trim(T(B().get_set_extra()));
    s.confirm_delete = B().get_set_confirm_delete();
    s.notify_done = B().get_set_notify_done();
    s.notify_failures = B().get_set_notify_failures();
    s.minimize_to_tray = B().get_set_minimize_tray();
    s.auto_update = B().get_set_auto_update();
    s.auto_tune = B().get_set_auto_tune();
    s.update_existing = B().get_set_update_existing();
    s.background_schedules = B().get_set_background_schedules();
    s.max_parallel_jobs = parse_int(T(B().get_set_max_parallel_jobs()), 2, 1, 8);
    s.use_rc_daemon = B().get_set_use_rc_daemon();
    s.use_managed_rclone = B().get_set_use_managed_rclone();

    const std::string new_cfg_path = trim(T(B().get_set_rclone_config_path()));
    bool cfg_changed = false;
    if (new_cfg_path != s.rclone_config_path) {
        bool mounts_active = false;
        for (const auto &[id, rt] : mount_rt_)
            if (rt.state != "unmounted")
                mounts_active = true;
        if (update_blockers() > 0 || mounts_active) {
            toast("No se puede cambiar el archivo .conf mientras haya transferencias o montajes activos.", true);
            load_settings_into_ui();
            return;
        } else if (!new_cfg_path.empty() && !plat::path_exists(new_cfg_path)) {
            toast("No existe el archivo .conf indicado: " + new_cfg_path, true);
            load_settings_into_ui();
            return;
        } else {
            s.rclone_config_path = new_cfg_path;
            s.rclone_config_pass_enc.clear();
            session_config_pass_.clear();
            dir_cache_.clear();
            cfg_changed = true;
        }
    }
    if (B().get_set_remember_config_pass()) {
        if (s.rclone_config_pass_enc.empty() && !session_config_pass_.empty())
            s.rclone_config_pass_enc = dpapi_protect(session_config_pass_);
    } else {
        s.rclone_config_pass_enc.clear();
    }
    rc_.set_auto_tune(s.auto_tune);
    if (persist())
        sync_background_scheduler();
    load_settings_into_ui();
    refresh_background_status();
    bool had = rc_.available();
    refresh_rclone_state();
    if (!rc_.available() && !s.rclone_path.empty())
        toast("No se encontró rclone en esa ruta.", true);
    else
        toast("Ajustes guardados.");
    if (!had && rc_.available()) {
        load_remotes_async();
        navigate(0, "", plat::user_profile(), false);
    } else if (cfg_changed && rc_.available()) {
        load_remotes_async();
        load(0);
        load(1);
    }
}

// ------------------------------------------------------------------ wiring

void Controller::bind_callbacks()
{
    const Backend &b = B();

    b.on_theme_changed([this](bool dark) {
        ui_->global<Theme>().set_dark(dark);
        store_.settings.dark_theme = dark;
        persist();
    });

    b.on_dismiss_toast([this] { B().set_toast_visible(false); });

    b.on_dialog_accept([this] {
        std::string kind = T(B().get_dialog());
        if (kind == "input") {
            std::string v = trim(T(B().get_dialog_input()));
            if (v.empty())
                return;
            auto act = std::move(input_action_);
            B().set_dialog(S(""));
            if (act)
                act(v);
        } else {
            auto act = std::move(confirm_action_);
            B().set_dialog(S(""));
            if (act)
                act();
        }
    });
    b.on_dialog_cancel([this] {
        confirm_action_ = nullptr;
        input_action_ = nullptr;
        B().set_dialog(S(""));
    });

    // explorer
    b.on_pane_remote([this](int side, int i) { pane_remote(side, i); });
    b.on_pane_path([this](int side, slint::SharedString text) {
        auto &p = cur(side);
        navigate(side, p.remote, normalize_path(p.remote.empty(), T(text)));
    });
    b.on_pane_up([this](int side) {
        auto &p = cur(side);
        if (p.drives_view())
            return;
        navigate(side, p.remote, up_path(p.remote.empty(), p.path));
    });
    b.on_pane_back([this](int side) {
        auto &p = cur(side);
        Location out;
        if (!p.hist.go_back({ p.remote, p.path }, out))
            return;
        apply_location(side, out.remote, out.path);
    });
    b.on_pane_forward([this](int side) {
        auto &p = cur(side);
        Location out;
        if (!p.hist.go_forward({ p.remote, p.path }, out))
            return;
        apply_location(side, out.remote, out.path);
    });
    b.on_pane_refresh([this](int side) {
        auto &p = cur(side);
        if (p.searching && !p.search_query.empty())
            start_recursive_search(side, p.last_search_query.empty() ? p.search_query : p.last_search_query);
        else
            load(side, true);
    });
    b.on_pane_hard_refresh([this](int side) { load(side, true); });
    b.on_tab_select([this](int side, int index) {
        if (index < 0 || !tab_cols_.select_index(side, static_cast<size_t>(index)))
            return;
        switch_to_active_tab(side);
    });
    b.on_tab_new([this](int side) {
        const std::string old_remote = cur(side).remote;
        const std::string old_path = cur(side).path;
        auto ps = std::make_shared<PaneState>();
        ps->remote = old_remote;
        ps->path = old_path;
        if (tab_cols_.add_tab(side, ps->id) == static_cast<size_t>(-1)) {
            toast("Cada panel admite como máximo 8 pestañas.", true);
            return;
        }
        tab_map_[ps->id] = ps;
        switch_to_active_tab(side);
    });
    b.on_tab_close([this](int side, int index) {
        if (index < 0 || index >= static_cast<int>(tab_cols_.count(side)))
            return;
        if (tab_cols_.count(side) <= 1) {
            toast("Cada panel conserva al menos una pestaña abierta.");
            return;
        }
        const std::string id = tab_cols_.id_at(side, index);
        if (auto ps = find_tab(side, id)) {
            ++ps->gen;
            stop_walk(ps->sizes_cancel, ps->size_proc);
            stop_walk(ps->search_cancel, ps->search_proc);
        }
        tab_cols_.remove_tab(side, id);
        tab_map_.erase(id);
        switch_to_active_tab(side);
    });
    b.on_pane_favorite_toggle([this](int side) { toggle_favorite(side); });
    b.on_fav_open([this](int index) {
        if (index < 0 || index >= static_cast<int>(favorites_.size()))
            return;
        const auto f = favorites_[static_cast<size_t>(index)];
        const int side = B().get_active_side();
        navigate(side, f.remote, f.path);
    });
    b.on_fav_remove([this](int index) {
        if (index < 0 || index >= static_cast<int>(favorites_.size()))
            return;
        favorites_.erase(favorites_.begin() + index);
        refresh_favorites_ui();
        save_explorer_tabs();
    });
    b.on_pane_click([this](int side, int row, bool ctrl, bool shift) { pane_click(side, row, ctrl, shift); });
    b.on_pane_open([this](int side, int row) { pane_open(side, row); });
    b.on_pane_select_all([this](int side) {
        for (auto &e : cur(side).entries)
            cur(side).selected.insert(e.name);
        apply_selection(side);
    });
    b.on_treemap_open_pane([this](int side) { open_treemap(side); });
    b.on_treemap_close([this] {
        stop_walk(tm_cancel_, tm_proc_);
        B().set_treemap_open(false);
        B().set_treemap_busy(false);
    });
    b.on_treemap_cancel([this] {
        stop_walk(tm_cancel_, tm_proc_);
    });
    b.on_treemap_drill([this](slint::SharedString rel_s) {
        tm_focus_rel_ = T(rel_s);
        rebuild_treemap_view();
    });
    b.on_treemap_up([this] {
        tm_focus_rel_ = parent_rel_path(tm_focus_rel_);
        rebuild_treemap_view();
    });
    b.on_treemap_open_in_pane([this] {
        const std::string spec = tm_focus_rel_.empty() ? tm_root_spec_ : join_path(tm_root_spec_, tm_focus_rel_);
        stop_walk(tm_cancel_, tm_proc_);
        B().set_treemap_open(false);
        B().set_treemap_busy(false);
        const size_t colon = spec.find(':');
        const bool is_remote = colon != std::string::npos && colon > 1;
        navigate(tm_side_, is_remote ? spec.substr(0, colon) : "", is_remote ? spec.substr(colon + 1) : spec);
    });
    b.on_palette_show([this] { show_palette(); });
    b.on_palette_close([this] { B().set_palette_open(false); palette_query_.clear(); B().set_palette_query(S("")); });
    b.on_palette_query_changed([this](slint::SharedString q) { palette_query_ = T(q); refresh_palette_model(); });
    b.on_palette_run_id([this](slint::SharedString id) { run_palette_command(T(id)); });
    b.on_pane_context_select([this](int side, int row) {
        auto &p = cur(side);
        if (row < 0 || row >= static_cast<int>(p.entries.size()))
            return;
        B().set_active_side(side);
        const std::string name = p.entries[static_cast<size_t>(row)].name;
        if (!p.selected.count(name)) {
            p.selected.clear();
            p.selected.insert(name);
            p.anchor = row;
            apply_selection(side);
        }
    });
    b.on_context_action([this](int side, slint::SharedString action_s) {
        const std::string action = T(action_s);
        B().set_active_side(side);
        auto &p = cur(side);
        auto first_sel_row = [&]() {
            for (size_t i = 0; i < p.entries.size(); ++i)
                if (p.selected.count(p.entries[i].name))
                    return static_cast<int>(i);
            return -1;
        };
        if (action == "open") {
            const int r = first_sel_row();
            if (r >= 0)
                pane_open(side, r);
        } else if (action == "copy_other") {
            transfer_selected(side == 0, false);
        } else if (action == "move_other") {
            transfer_selected(side == 0, true);
        } else if (action == "rename") {
            rename_selected();
        } else if (action == "delete") {
            delete_selected();
        } else if (action == "link") {
            copy_link();
        } else if (action == "sizes") {
            start_folder_sizes(side);
        } else if (action == "treemap") {
            open_treemap(side);
        } else if (action == "props") {
            auto sel = selected_entries(side);
            if (sel.empty())
                return;
            const Entry &e = sel.front();
            props_spec_ = entry_join(p, e.name);
            ++props_gen_;
            B().set_props_name(S(e.name));
            B().set_props_path(S(props_spec_));
            B().set_props_type(S(entry_type_label(e.name, e.is_dir)));
            std::string size_txt = e.is_dir
                ? (p.dir_sizes.count(e.name) ? format_size(p.dir_sizes.at(e.name)) : std::string("Sin calcular"))
                : format_size(e.size);
            B().set_props_size(S(size_txt));
            B().set_props_date(S(e.modtime.empty() ? "—" : format_date(e.modtime)));
            B().set_props_hash(S(""));
            B().set_props_hash_busy(false);
            B().set_props_open(true);
        } else if (action == "cmd_copy" || action == "cmd_dry" || action == "cmd_ls") {
            const std::string exe = rc_.executable();
            if (exe.empty()) {
                toast("rclone no está disponible.", true);
                return;
            }
            if (action == "cmd_ls") {
                if (p.drives_view()) {
                    toast("Abre una carpeta concreta para generar su comando de listado.", true);
                    return;
                }
                const std::string cmd = build_ps_rclone_command(exe, store_.settings.rclone_config_path,
                                                               "lsjson", p.spec(), "", false);
                plat::set_clipboard(cmd);
                toast("Comando de listado copiado (pégalo en PowerShell).");
            } else {
                const int other = side == 0 ? 1 : 0;
                const auto &D = cur(other);
                if (D.drives_view() || D.spec().empty() || D.spec() == p.spec()) {
                    toast("Abre una carpeta de destino distinta en el otro panel para generar el comando (o usa «Copiar comando listar carpeta»).", true);
                    return;
                }
                const auto sel = selected_entries(side);
                const CommandTarget target = build_command_copy_target(sel, p.spec(), D.spec());
                if (!target.ok || D.drives_view()) {
                    toast("Abre una carpeta de destino válida en el otro panel para generar ese comando.", true);
                    return;
                }
                const std::string cmd = build_ps_rclone_command(exe, store_.settings.rclone_config_path,
                                                               target.verb, target.src, target.dst,
                                                               action == "cmd_dry");
                plat::set_clipboard(cmd);
                if (sel.size() == 1)
                    toast("Comando rclone copiado (misma ruta de destino que «Copiar»; pégalo en PowerShell).");
                else if (sel.empty())
                    toast("Sin selección: comando para copiar toda la carpeta actual copiado.");
                else
                    toast("Varios elementos: comando de copia de la carpeta actual copiado.");
            }
        }
    });
    b.on_props_close([this] {
        B().set_props_open(false);
        ++props_gen_;
    });
    b.on_props_request_hash([this](slint::SharedString algo_s) {
        const std::string spec = props_spec_;
        const std::string algo = T(algo_s);
        const int gen = ++props_gen_;
        B().set_props_hash_busy(true);
        spawn([this, spec, algo, gen] {
            std::string err;
            const std::string h = rc_.file_hash(spec, algo, err);
            post([this, h, err, gen] {
                if (gen != props_gen_ || !B().get_props_open())
                    return;
                B().set_props_hash_busy(false);
                B().set_props_hash(S(h.empty() ? "No se pudo obtener el hash: " + err : h));
            });
        });
    });
    b.on_props_copy_hash([this] {
        const std::string h = T(B().get_props_hash());
        if (!h.empty() && h.rfind("No se pudo", 0) != 0) {
            plat::set_clipboard(h);
            toast("Hash copiado al portapapeles.");
        }
    });
    b.on_pane_sort([this](int side, slint::SharedString key) { pane_sort(side, T(key)); });
    b.on_pane_filter_changed([this](int side, slint::SharedString text) {
        auto &p = cur(side);
        p.filter_text = T(text);
        if (side == 0) B().set_left_filter_text(text); else B().set_right_filter_text(text);
        apply_pane_filter(side);
    });
    b.on_pane_calc_sizes([this](int side) { start_folder_sizes(side); });
    b.on_pane_recursive_search([this](int side, slint::SharedString query) {
        start_recursive_search(side, T(query));
    });
    b.on_pane_exit_search([this](int side) {
        auto &p = cur(side);
        stop_walk(p.search_cancel, p.search_proc);
        ++p.search_gen;
        p.searching = false;
        p.search_busy = false;
        p.search_query.clear();
        p.search_banner.clear();
        p.last_search_query.clear();
        sync_tab_active_ui(side);
        load(side, false);
    });
    b.on_pane_cancel_search([this](int side) {
        auto &p = cur(side);
        stop_walk(p.search_cancel, p.search_proc);
    });
    b.on_pane_cancel_sizes([this](int side) {
        auto &p = cur(side);
        stop_walk(p.sizes_cancel, p.size_proc);
    });
    b.on_pane_browse([this](int side) {
        auto &p = cur(side);
        if (!p.remote.empty()) {
            toast("Esta opción solo está disponible para el disco local.");
            return;
        }
        std::string dir = plat::pick_folder("Elegir carpeta");
        if (!dir.empty())
            navigate(side, "", normalize_path(true, dir));
    });
    b.on_copy_selected([this](bool to_right) { transfer_selected(to_right, false); });
    b.on_move_selected([this](bool to_right) { transfer_selected(to_right, true); });
    b.on_new_folder([this] { new_folder(); });
    b.on_rename_selected([this] { rename_selected(); });
    b.on_delete_selected([this] { delete_selected(); });
    b.on_copy_link([this] { copy_link(); });
    b.on_open_sync([this] { open_job_form(nullptr, true); });
    b.on_start_compare([this] { start_compare(); });

    // compare
    b.on_compare_filter_changed([this] { rebuild_compare_rows(); });
    b.on_compare_toggle([this](int i) {
        if (i < 0 || i >= static_cast<int>(cmp_visible_.size()))
            return;
        int k = cmp_visible_[i];
        cmp_sel_[k] = !cmp_sel_[k];
        auto row = cmp_model_->row_data(i);
        if (row) {
            CompareRow r = *row;
            r.selected = cmp_sel_[k] != 0;
            cmp_model_->set_row_data(i, r);
        }
    });
    b.on_compare_select_all([this](bool sel) {
        for (int k : cmp_visible_)
            cmp_sel_[k] = sel;
        rebuild_compare_rows();
    });
    b.on_compare_copy([this](bool to_right) { compare_copy(to_right); });
    b.on_compare_delete([this](bool left) { compare_delete(left); });
    b.on_compare_close([this] { close_compare(); });
    b.on_compare_cancel([this] { close_compare(); });

    // remotes
    b.on_remote_select([this](int i) { select_remote(i); });
    b.on_remote_new([this] { remote_new(); });
    b.on_remote_delete([this] { delete_remote(); });
    b.on_remote_reconnect([this] { reconnect_remote(); });
    b.on_remote_browse([this](int i) {
        if (i < 0 || i >= static_cast<int>(remotes_.size()))
            return;
        navigate(B().get_active_side(), remotes_[i].name, "");
        B().set_page(0);
    });
    b.on_remote_mount([this] {
        int i = B().get_remote_selected();
        if (i < 0 || i >= static_cast<int>(remotes_.size()))
            return;
        B().set_page(3);
        B().set_winfsp_ok(plat::winfsp_installed());
        open_mount_form(remotes_[i].name + ":", remotes_[i].name);
    });
    b.on_remotes_refresh([this] { load_remotes_async(); });
    b.on_remote_type_changed([this](int i) { apply_provider(i); });
    b.on_remote_field_edited([this](int i, slint::SharedString t) {
        if (i >= 0 && i < static_cast<int>(field_values_.size()))
            field_values_[i] = T(t);
    });
    b.on_remote_create([this] { create_remote(); });
    b.on_remote_edit([this] { remote_edit(); });
    b.on_remote_reauth([this] { remote_reauth(); });
    b.on_remote_cancel_create([this] { cancel_create_remote(); });

    // jobs
    b.on_job_select([this](int i) { B().set_job_selected(i); });
    b.on_job_new([this] { open_job_form(nullptr, false); });
    b.on_job_edit([this] {
        int i = B().get_job_selected();
        if (i >= 0 && i < static_cast<int>(store_.jobs.size()))
            open_job_form(&store_.jobs[i], false);
    });
    b.on_job_duplicate([this] {
        int i = B().get_job_selected();
        if (i < 0 || i >= static_cast<int>(store_.jobs.size()))
            return;
        Job j = store_.jobs[i];
        j.id = new_id();
        j.name += " (copia)";
        j.created = now_unix();
        j.last_run = 0;
        j.last_status.clear();
        j.schedule.last_run = now_unix();
        store_.jobs.push_back(j);
        if (persist())
            sync_background_scheduler();
        refresh_jobs();
    });
    b.on_job_delete([this] {
        int i = B().get_job_selected();
        if (i < 0 || i >= static_cast<int>(store_.jobs.size()))
            return;
        std::string id = store_.jobs[i].id;
        confirm("Eliminar trabajo", "Se eliminará el trabajo «" + store_.jobs[i].name + "».", "Eliminar", true, [this, id] {
            auto &v = store_.jobs;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Job &j) { return j.id == id; }), v.end());
            if (persist())
                sync_background_scheduler();
            B().set_job_selected(-1);
            refresh_jobs();
        });
    });
    b.on_job_run([this](bool dry) {
        int i = B().get_job_selected();
        if (i < 0 || i >= static_cast<int>(store_.jobs.size()))
            return;
        const Job &j = store_.jobs[i];
        std::string id = j.id;
        if (running_jobs_.count(id)) {
            toast("Este trabajo ya se está ejecutando.", true);
            return;
        }
        if (!dry && needs_preview(j.options)) {
            preview_sync_then_confirm(id);
            return;
        }
        run_job(id, dry, "manual");
    });
    b.on_job_save([this] {
        std::string id;
        save_job_from_form(id);
    });
    b.on_job_save_run([this] {
        std::string id;
        if (!save_job_from_form(id))
            return;
        const Job *j = store_.find_job(id);
        if (j && needs_preview(j->options)) {
            preview_sync_then_confirm(id);
            return;
        }
        run_job(id, false, "manual");
    });
    b.on_job_check([this] { check_job(); });
    b.on_job_filter_template([this](slint::SharedString which) { add_filter_template(T(which)); });
    b.on_job_filter_preview([this] { preview_filters(); });
    b.on_job_export([this] { export_jobs(); });
    b.on_job_import([this] { import_jobs(); });
    b.on_job_use_pane([this](int side, bool is_source) {
        if (cur(side).drives_view()) {
            toast("Abre una carpeta en ese panel primero.", true);
            return;
        }
        JobForm f = B().get_job_form();
        if (is_source)
            f.source = S(cur(side).spec());
        else
            f.dests = S(cur(side).spec());
        B().set_job_form(f);
    });

    // mounts
    b.on_mount_select([this](int i) { B().set_mount_selected(i); });
    b.on_mount_new([this] {
        B().set_winfsp_ok(plat::winfsp_installed());
        open_mount_form("", "");
    });
    b.on_mount_save([this] { save_mount(); });
    b.on_mount_toggle([this] { toggle_mount(); });
    b.on_mount_delete([this] {
        int i = B().get_mount_selected();
        if (i < 0 || i >= static_cast<int>(store_.mounts.size()))
            return;
        std::string id = store_.mounts[i].id;
        stop_mount(id);
        auto &v = store_.mounts;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const MountDef &m) { return m.id == id; }), v.end());
        mount_rt_.erase(id);
        persist();
        B().set_mount_selected(-1);
        refresh_mounts();
    });
    b.on_mount_open([this] {
        int i = B().get_mount_selected();
        if (i < 0 || i >= static_cast<int>(store_.mounts.size()))
            return;
        std::string mp = store_.mounts[i].mountpoint;
        if (is_drive_letter(mp))
            mp += "\\";
        plat::open_path(mp);
    });
    b.on_winfsp_download([] { plat::open_url("https://winfsp.dev/rel/"); });
    b.on_mount_pick_folder([this] {
        std::string dir = plat::pick_folder("Carpeta donde crear el punto de montaje");
        if (dir.empty())
            return;
        MountForm f = B().get_mount_form();
        std::string name = T(f.name);
        std::string clean;
        for (char c : name)
            clean += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
        if (clean.empty())
            clean = "Nube";
        std::replace(dir.begin(), dir.end(), '\\', '/');
        if (!dir.empty() && dir.back() == '/')
            dir.pop_back();
        f.mountpoint = S(dir + "/" + clean);
        B().set_mount_form(f);
    });

    b.on_history_clear([this] {
        confirm("Borrar historial", "Se borrará todo el historial de operaciones.", "Borrar", true, [this] {
            if (!store_.clear_history())
                toast("No se pudo borrar el historial en disco.", true);
            refresh_history();
        });
    });

    // transfers panel
    b.on_cancel_transfer([this](slint::SharedString id) {
        auto copy = tasks_;
        for (auto &t : copy)
            if (t->id == T(id))
                cancel_task(t);
    });
    b.on_cancel_all([this] { cancel_all_tasks(); });
    b.on_toggle_queue_pause([this] {
        queue_paused_ = !queue_paused_;
        B().set_queue_paused(queue_paused_);
        pump_queue();
    });
    b.on_apply_rc_bwlimit([this] {
        const std::string spec = trim(T(B().get_rc_bwlimit_input()));
        if (!valid_single_bwlimit(spec)) {
            toast("Para el límite en vivo usa un valor simple como 2M o 512k (o vacío para quitar). Los horarios van en Ajustes.", true);
            return;
        }
        RcClient client("", "", "");
        if (!daemon_.get_client(client)) {
            toast("El motor en segundo plano no está activo. El límite en vivo solo se aplica a tareas que corren en él.", true);
            return;
        }
        toast("Aplicando límite en vivo…");
        spawn([this, client, spec] {
            OpResult r = client.set_bwlimit_live(spec);
            post([this, r] {
                if (r.ok)
                    toast("Límite de velocidad del motor en segundo plano actualizado.");
                else
                    toast("No se pudo aplicar el límite: " + r.message, true);
            });
        });
    });
    b.on_retry_transfer([this](slint::SharedString id) {
        auto it = retry_actions_.find(T(id));
        if (it == retry_actions_.end())
            return;
        auto action = it->second;
        retry_actions_.erase(it);
        for (int i = 0; i < done_model_->row_count(); ++i) {
            auto row = *done_model_->row_data(i);
            if (T(row.id) == T(id)) {
                row.can_retry = false;
                done_model_->set_row_data(i, row);
                break;
            }
        }
        action();
    });
    b.on_copy_technical([this](slint::SharedString text) {
        plat::set_clipboard(T(text));
        toast("Detalle copiado.");
    });
    b.on_plan_accept([this] {
        auto act = std::move(plan_action_);
        B().set_plan_open(false);
        if (act)
            act();
    });
    b.on_plan_close([this] {
        plan_action_ = nullptr;
        B().set_plan_open(false);
    });
    b.on_background_refresh([this] { refresh_background_status(); });
    b.on_clear_done([this] {
        done_model_->set_vector({});
        retry_actions_.clear();
    });
    b.on_clear_logs([this] { log_model_->set_vector({}); });

    // settings
    b.on_settings_apply([this] { apply_settings(); });
    b.on_settings_detect([this] {
        std::string p = Rclone::auto_detect();
        if (p.empty())
            toast("No se encontró rclone en este equipo.", true);
        else {
            B().set_set_rclone_path(S(p));
            toast("rclone encontrado: " + p);
        }
    });
    b.on_settings_browse([this] {
        std::string p = plat::open_file_dialog("Seleccionar rclone.exe", L"rclone.exe\0rclone.exe\0Ejecutables (*.exe)\0*.exe\0\0");
        if (!p.empty())
            B().set_set_rclone_path(S(p));
    });
    b.on_settings_browse_config([this] {
        std::string p = plat::open_file_dialog("Seleccionar archivo rclone.conf",
                                               L"Archivos de configuración (*.conf)\0*.conf\0Todos los archivos (*.*)\0*.*\0\0");
        if (!p.empty())
            B().set_set_rclone_config_path(S(p));
    });
    b.on_install_managed_rclone([this] {
        if (managed_dl_busy_)
            return;
        managed_dl_busy_ = true;
        B().set_managed_rclone_busy(true);
        B().set_managed_rclone_status(S("Descargando rclone " + store_.settings.rclone_managed_version + " desde downloads.rclone.org…"));
        spawn([this] {
            const std::string ver = store_.settings.rclone_managed_version;
            std::string out_path;
            OpResult r = install_managed_rclone(ver, [this](int64_t done, int64_t total) {
                const std::string msg = total > 0
                    ? "Descargando rclone: " + format_size(done) + " de " + format_size(total)
                    : "Descargando rclone: " + format_size(done);
                post([this, msg] { B().set_managed_rclone_status(S(msg)); });
            }, out_path);
            post([this, r, out_path] {
                managed_dl_busy_ = false;
                B().set_managed_rclone_busy(false);
                if (r.ok) {
                    store_.settings.use_managed_rclone = true;
                    B().set_set_use_managed_rclone(true);
                    persist();
                    refresh_rclone_state();
                    refresh_managed_rclone_status();
                    load_remotes_async();
                    toast("rclone gestionado descargado y verificado (SHA-256).");
                } else {
                    refresh_managed_rclone_status();
                    toast("No se pudo descargar rclone: " + r.message, true);
                }
            });
        });
    });
    b.on_encrypt_rclone_config([this] { run_config_crypto_flow(true); });
    b.on_decrypt_rclone_config([this] { run_config_crypto_flow(false); });
    b.on_unlock_rclone_config([this] {
        ask("Desbloquear configuración",
            "Introduce la contraseña del archivo rclone.conf para desbloquearlo en esta sesión.",
            "Contraseña del archivo de configuración", "", "Desbloquear",
            [this](const std::string &pass) {
                if (pass.empty())
                    return;
                toast("Comprobando contraseña…");
                const std::string exe = rc_.executable();
                const std::string cfg = store_.settings.rclone_config_path;
                spawn([this, exe, cfg, pass] {
                    std::vector<std::string> args = { "config", "encryption", "check" };
                    if (!cfg.empty())
                        args.push_back("--config=" + cfg);
                    RunProcessOptions opts;
                    opts.timeout_ms = 20000;
                    opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", utf8_to_wide(pass) });
                    auto r = run_process(exe, args, {}, {}, nullptr, opts);
                    const bool ok = r.exit_code == 0;
                    post([this, ok, pass] {
                        if (!ok) {
                            toast("La contraseña introducida no abre la configuración.", true);
                            return;
                        }
                        session_config_pass_ = pass;
                        if (B().get_set_remember_config_pass()) {
                            store_.settings.rclone_config_pass_enc = dpapi_protect(pass);
                            persist();
                        }
                        apply_rc_config_settings();
                        load_remotes_async();
                        refresh_config_crypto_status();
                        toast("Configuración desbloqueada correctamente.");
                    });
                });
            });
    });
    b.on_open_data_folder([] { plat::open_path(Store::data_dir()); });
    b.on_check_updates([this] { check_updates(true); });
    b.on_open_rclone_site([] { plat::open_url("https://rclone.org"); });
}

void Controller::start()
{
    store_.load();
    init_tabs_from_store();
    const Backend &b = B();
    b.set_app_version(S(APP_VERSION));

    b.set_remote_names(remote_names_model_);
    b.set_left_tabs(left_tabs_model_);
    b.set_right_tabs(right_tabs_model_);
    b.set_favorites(fav_model_);
    b.set_palette_items(palette_model_);
    b.set_treemap_cells(tm_cells_model_);
    b.set_treemap_top_items(tm_top_model_);
    b.set_left_files(cur(0).model);
    b.set_right_files(cur(1).model);
    b.set_remotes(remote_rows_);
    b.set_remote_types(provider_labels_);
    b.set_remote_fields(field_rows_);
    b.set_jobs(job_rows_);
    b.set_mounts(mount_rows_);
    b.set_history(history_rows_);
    b.set_active_transfers(active_model_);
    b.set_speed_history(speed_model_);
    b.set_done_transfers(done_model_);
    b.set_logs(log_model_);
    b.set_compare_rows(cmp_model_);
    b.set_plan_rows(plan_rows_);

    load_settings_into_ui();
    refresh_rclone_state();
    refresh_jobs();
    refresh_mounts();
    refresh_history();
    for (const auto &warning : store_.warnings)
        plat::log_error("Almacén local: " + warning);
    if (!store_.warnings.empty())
        toast(store_.warnings.front(), true);
    bind_callbacks();
    sync_background_scheduler();
    refresh_background_status();

    remote_names_.push_back("Disco local");
    remote_names_model_->push_back(S("Disco local"));

    sync_tab_active_ui(0);
    sync_tab_active_ui(1);
    refresh_tab_bar(0);
    refresh_tab_bar(1);
    refresh_favorites_ui();
    cur(0).loaded_once = true;
    cur(1).loaded_once = true;
    load(0, false);
    load(1, false);
    load_remotes_async();
    if (rc_.available())
        restore_queue();
    if (store_.settings.background_schedules && T(B().get_dialog()).empty())
        offer_background_failures();

    poll_timer_.start(slint::TimerMode::Repeated, std::chrono::seconds(1), [this] {
        ++tick_;
        if (tick_ % 2 == 0) {
            B().set_motor_status(S(store_.settings.use_rc_daemon
                ? daemon_.status_text()
                : "Motor directo (CLI): sin demonio en segundo plano"));
            B().set_queue_paused(queue_paused_);
        }
        handle_retry_requests();
        sample_speed();
        if (tick_ == 6 && store_.settings.auto_update)
            check_updates(false);
        poll_mounts();
        if (tick_ % 30 == 5)
            check_schedules();
        if (tick_ % 60 == 20 && B().get_page() == 5)
            refresh_background_status();
    });

    for (auto &m : store_.mounts)
        if (m.auto_mount)
            start_mount(m.id);
}

void Controller::shutdown()
{
    save_explorer_tabs();
    for (auto &[id, ps] : tab_map_) {
        stop_walk(ps->search_cancel, ps->search_proc);
        stop_walk(ps->sizes_cancel, ps->size_proc);
    }
    stop_walk(tm_cancel_, tm_proc_);
    for (auto &t : tasks_)
        t->handle.kill();
    daemon_.stop();
    for (auto &[id, rt] : mount_rt_)
        if (rt.handle)
            rt.handle->kill();
    if (!store_.save())
        plat::log_error("No se pudieron guardar los datos al cerrar: " + store_.save_error);
}

bool Controller::confirm_exit() const
{
    if (!should_warn_before_exit(tasks_.size()))
        return true;

    return MessageBoxW(nullptr,
                       L"Hay transferencias en curso. Si cierras Rclone Lite, se cancelarán.\n\n¿Quieres cerrar el programa?",
                       L"Rclone Lite",
                       MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) == IDYES;
}

} // namespace

int run_app(bool start_hidden)
{
    auto ui = AppWindow::create();
    Controller ctrl(ui);
    ctrl.start();

    plat::tray_create(
        "Rclone Lite",
        [ui]() mutable {
            ui->show();
            plat::focus_main_window();
        },
        [&ctrl] {
            if (ctrl.confirm_exit())
                slint::quit_event_loop();
        });

    ui->window().on_close_requested([&ctrl]() {
        if (ctrl.minimize_to_tray())
            return slint::CloseRequestResponse::HideWindow;
        if (!ctrl.confirm_exit())
            return slint::CloseRequestResponse::KeepWindowShown;
        slint::quit_event_loop();
        return slint::CloseRequestResponse::HideWindow;
    });

    if (!start_hidden)
        ui->show();
    slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    g_alive = false;
    plat::tray_destroy();
    ctrl.shutdown();
    return 0;
}
