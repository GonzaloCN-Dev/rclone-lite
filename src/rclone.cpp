#include "rclone.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

#include <nlohmann/json.hpp>
#include "jsonutil.h"
#include "slots.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace rl {

namespace {

std::string trim(const std::string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string error_text(const ProcessResult &r)
{
    if (!r.started)
        return "No se pudo ejecutar rclone.";
    std::string t = trim(r.err);
    if (t.empty())
        t = trim(r.out);
    if (t.empty())
        return "rclone terminó con código " + std::to_string(r.exit_code);
    // Keep the last few lines: rclone prints the useful part at the end.
    std::vector<std::string> lines;
    std::istringstream is(t);
    for (std::string l; std::getline(is, l);)
        if (!trim(l).empty())
            lines.push_back(trim(l));
    std::string out;
    size_t start = lines.size() > 3 ? lines.size() - 3 : 0;
    for (size_t i = start; i < lines.size(); ++i)
        out += (out.empty() ? "" : "\n") + lines[i];
    if (out.size() > 500)
        out.resize(500);
    return out;
}

std::vector<std::string> split_words(const std::string &s)
{
    std::vector<std::string> v;
    std::istringstream is(s);
    for (std::string w; is >> w;)
        v.push_back(w);
    return v;
}

Stats parse_stats(const json &j)
{
    Stats s;
    auto num = [&](const char *k, double def = 0) {
        auto it = j.find(k);
        return (it != j.end() && it->is_number()) ? it->get<double>() : def;
    };
    s.bytes = static_cast<int64_t>(num("bytes"));
    s.total_bytes = static_cast<int64_t>(num("totalBytes"));
    s.speed = num("speed");
    s.eta = num("eta", -1);
    s.transfers = static_cast<int64_t>(num("transfers"));
    s.total_transfers = static_cast<int64_t>(num("totalTransfers"));
    s.checks = static_cast<int64_t>(num("checks"));
    s.errors = static_cast<int64_t>(num("errors"));
    s.elapsed = num("elapsedTime");
    if (j.contains("lastError") && j["lastError"].is_string())
        s.last_error = j["lastError"].get<std::string>();
    if (j.contains("transferring") && j["transferring"].is_array()) {
        for (const auto &t : j["transferring"]) {
            TransferFile f;
            f.name = jv(t, "name", "");
            f.size = jv(t, "size", static_cast<int64_t>(0));
            f.bytes = jv(t, "bytes", static_cast<int64_t>(0));
            f.percent = jv(t, "percentage", 0.0);
            f.speed = jv(t, "speed", 0.0);
            s.active.push_back(std::move(f));
        }
    }
    return s;
}

std::string write_filter_file(const std::string &rules)
{
    std::string trimmed = trim(rules);
    if (trimmed.empty())
        return {};
    return write_temp_lines({ trimmed });
}

} // namespace

std::string write_temp_lines(const std::vector<std::string> &lines)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    wchar_t name[MAX_PATH];
    if (!GetTempFileNameW(tmp, L"rlf", 0, name))
        return {};
    std::ofstream f(fs::path(name), std::ios::binary | std::ios::trunc);
    if (!f)
        return {};
    for (const auto &l : lines)
        f << l << "\n";
    return wide_to_utf8(name);
}

void remove_temp_file(const std::string &path)
{
    if (path.empty())
        return;
    std::error_code ec;
    fs::remove(fs::path(utf8_to_wide(path)), ec);
}

OpResult Rclone::delete_listed(const std::string &root,
                               const std::vector<std::string> &rel_paths) const
{
    std::string list = write_temp_lines(rel_paths);
    if (list.empty())
        return { false, "No se pudo crear la lista temporal." };
    auto r = run_cli({ "delete", root, "--files-from-raw=" + list });
    remove_temp_file(list);
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

bool valid_path_spec(const std::string &spec)
{
    if (spec.empty() || spec[0] == '-' || spec[0] == ':')
        return false;
    // "remote,option=value:path" lets a path carry backend options (sftp's `ssh=<program>` runs a
    // command); a normal "remote:path" or "C:/path" never has a comma before its first colon.
    size_t colon = spec.find(':');
    if (colon != std::string::npos && spec.find(',') < colon)
        return false;
    return true;
}

std::string strip_ansi(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() && !((text[i] >= '@' && text[i] <= '~')))
                ++i;
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

namespace {

std::string squeeze_spaces(const std::string &s)
{
    std::string out;
    bool space = false;
    for (char c : s) {
        if (c == ' ' || c == '\t') {
            space = true;
            continue;
        }
        if (space && !out.empty())
            out.push_back(' ');
        space = false;
        out.push_back(c);
    }
    return out;
}

} // namespace

bool parse_bisync_queued(const std::string &raw, BisyncQueued &out)
{
    const std::string msg = squeeze_spaces(strip_ansi(raw));
    const bool p1 = msg.rfind("- Path1 Queue ", 0) == 0;
    if (!p1 && msg.rfind("- Path2 Queue ", 0) != 0)
        return false;
    std::string rest = msg.substr(14);
    const size_t sep = rest.find(" - ");
    if (sep == std::string::npos)
        return false;
    const std::string action = rest.substr(0, sep);
    out.path = rest.substr(sep + 3);
    if (action.rfind("copy to Path", 0) == 0) {
        out.copy = true;
        out.side = action.back() == '2' ? 2 : 1;
        return true;
    }
    if (action == "delete") {
        out.copy = false;
        out.side = p1 ? 1 : 2;
        return true;
    }
    return false;
}

bool parse_bisync_conflict(const std::string &raw, std::string &path)
{
    const std::string msg = squeeze_spaces(strip_ansi(raw));
    const std::string head = "- WARNING New or changed in both paths - ";
    if (msg.rfind(head, 0) != 0)
        return false;
    path = msg.substr(head.size());
    return !path.empty();
}

bool parse_bisync_changed(const std::string &raw, std::string &path)
{
    const std::string msg = squeeze_spaces(strip_ansi(raw));
    if (msg.rfind("- Path", 0) != 0 || msg.find(" File changed:") == std::string::npos)
        return false;
    const size_t sep = msg.rfind(" - ");
    if (sep == std::string::npos || sep < 10)
        return false;
    path = msg.substr(sep + 3);
    return !path.empty();
}

bool valid_bwlimit(const std::string &spec)
{
    static const std::regex rate(R"((off|\d+(\.\d+)?[bBkKMGTP]?i?)(:(off|\d+(\.\d+)?[bBkKMGTP]?i?))?)", std::regex::icase);
    static const std::regex timed(
        R"(((mon|tue|wed|thu|fri|sat|sun)-)?([01]?\d|2[0-3]):[0-5]\d,.+)", std::regex::icase);
    std::istringstream in(spec);
    std::string tok;
    bool any = false;
    while (in >> tok) {
        any = true;
        std::string r = tok;
        if (std::regex_match(tok, timed))
            r = tok.substr(tok.find(',') + 1);
        else if (tok.find(',') != std::string::npos)
            return false;
        if (!std::regex_match(r, rate))
            return false;
    }
    return any || trim(spec).empty();
}

bool valid_files_from_raw_name(const std::string &name)
{
    return !name.empty() && name.find_first_of("\r\n") == std::string::npos;
}

namespace {

std::string lowered(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool is_blocked_flag(const std::string &word)
{
    if (word.size() < 2 || word[0] != '-')
        return false;
    size_t prefix = word.size() > 1 && word[1] == '-' ? 2 : 1;
    std::string name = word.substr(prefix);
    size_t eq = name.find('=');
    if (eq != std::string::npos)
        name.resize(eq);
    name = lowered(name);
    static const char *exact[] = { "config", "config-dir", "password-command", "metadata-mapper", "sftp-ssh", "log-file",
                                   "files-from", "files-from-raw", "files-from0", "filter-from", "exclude-from",
                                   "include-from", "use-json-log", "stats", "stats-log-level", "stats-one-line",
                                   "dump", "rc" };
    for (const char *e : exact)
        if (name == e)
            return true;
    auto ends = [&](const std::string &s) { return name.size() > s.size() && name.compare(name.size() - s.size(), s.size(), s) == 0; };
    return name.rfind("rc-", 0) == 0 || ends("-command");
}

} // namespace

std::string sanitize_extra_flags(const std::string &flags, std::vector<std::string> *removed)
{
    auto words = split_words(flags);
    std::string out;
    for (size_t i = 0; i < words.size(); ++i) {
        if (is_blocked_flag(words[i])) {
            if (removed)
                removed->push_back(words[i]);
            // "--flag value": the value would otherwise become a stray positional argument.
            if (words[i].find('=') == std::string::npos && i + 1 < words.size() && words[i + 1][0] != '-')
                ++i;
            continue;
        }
        out += (out.empty() ? "" : " ") + words[i];
    }
    return out;
}

bool is_auth_error(const std::string &text)
{
    std::string l = lowered(text);
    static const char *needles[] = { "invalid_grant", "expired or revoked", "cannot fetch token", "couldn't fetch token",
                                     "token expired", "failed to refresh token", "refresh token has expired",
                                     "aadsts700082", "expired_access_token" };
    for (const char *n : needles)
        if (l.find(n) != std::string::npos)
            return true;
    return false;
}

bool is_oauth_type(const std::string &type)
{
    return type == "drive" || type == "onedrive" || type == "dropbox" || type == "box" || type == "pcloud";
}

std::string join_path(const std::string &base, const std::string &name)
{
    if (base.empty())
        return name;
    char last = base.back();
    if (last == ':' || last == '/' || last == '\\')
        return base + name;
    return base + "/" + name;
}

std::string parent_path(const std::string &path)
{
    std::string s = path;
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\') && s[s.size() - 2] != ':')
        s.pop_back();
    size_t colon = s.find(':');
    size_t pos = s.find_last_of("/\\");
    if (pos == std::string::npos) {
        if (colon != std::string::npos)
            return colon == 1 ? s.substr(0, 2) + "/" : s.substr(0, colon + 1);
        return s;
    }
    if (colon != std::string::npos && pos <= colon + 1)
        return s.substr(0, pos + 1);
    return s.substr(0, pos);
}

Rclone::Rclone() : exe_(auto_detect()) { }

std::string Rclone::auto_detect()
{
    std::vector<fs::path> candidates;

    wchar_t self[MAX_PATH];
    if (GetModuleFileNameW(nullptr, self, MAX_PATH))
        candidates.push_back(fs::path(self).parent_path() / L"rclone.exe");

    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, L"rclone.exe", nullptr, MAX_PATH, found, nullptr))
        candidates.push_back(found);

    wchar_t local[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        fs::path pk = fs::path(local) / L"Microsoft" / L"WinGet";
        candidates.push_back(pk / L"Links" / L"rclone.exe");
        std::error_code ec;
        for (fs::directory_iterator it(pk / L"Packages", ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().filename().wstring().rfind(L"Rclone.Rclone", 0) != 0)
                continue;
            for (fs::recursive_directory_iterator r(it->path(), ec), e2; !ec && r != e2;
                 r.increment(ec)) {
                if (r->path().filename() == L"rclone.exe")
                    candidates.push_back(r->path());
            }
        }
    }
    candidates.push_back(L"C:\\Program Files\\rclone\\rclone.exe");
    candidates.push_back(L"C:\\rclone\\rclone.exe");

    for (const auto &c : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(c, ec))
            return wide_to_utf8(c.wstring());
    }
    return {};
}

std::string Rclone::version() const
{
    if (exe_.empty())
        return {};
    auto r = run_cli({ "version" });
    std::istringstream is(r.out);
    std::string line;
    std::getline(is, line);
    return trim(line);
}

void Rclone::set_remote_types(const std::vector<RemoteInfo> &list)
{
    std::lock_guard<std::mutex> lock(types_mu_);
    remote_types_.clear();
    for (auto &r : list)
        remote_types_[r.name] = r.type;
}

bool Rclone::is_drive_spec(const std::string &spec) const
{
    size_t colon = spec.find(':');
    if (colon == std::string::npos || colon < 2)
        return false;
    std::lock_guard<std::mutex> lock(types_mu_);
    auto it = remote_types_.find(spec.substr(0, colon));
    return it != remote_types_.end() && it->second == "drive";
}

std::vector<RemoteInfo> Rclone::list_remotes() const
{
    std::vector<RemoteInfo> out;
    if (exe_.empty())
        return out;
    auto r = run_cli({ "config", "dump" });
    if (r.exit_code != 0)
        return out;
    auto j = json::parse(r.out, nullptr, false);
    if (!j.is_object())
        return out;
    for (auto it = j.begin(); it != j.end(); ++it) {
        RemoteInfo ri;
        ri.name = it.key();
        if (it->is_object()) {
            ri.type = jv(*it, "type", "");
            ri.own_client = !jv(*it, "client_id", "").empty();
        }
        out.push_back(std::move(ri));
    }
    return out;
}

std::map<std::string, std::string> Rclone::remote_options(const std::string &name) const
{
    std::map<std::string, std::string> out;
    auto r = run_cli({ "config", "dump" });
    auto j = json::parse(r.out, nullptr, false);
    if (!j.is_object() || !j.contains(name) || !j[name].is_object())
        return out;
    for (auto it = j[name].begin(); it != j[name].end(); ++it)
        out[it.key()] = it->is_string() ? it->get<std::string>() : it->dump();
    return out;
}

OpResult Rclone::create_remote(const std::string &name, const std::string &type,
                               const std::vector<std::pair<std::string, std::string>> &params,
                               ProcessHandle *handle) const
{
    std::vector<std::string> args { "config", "create", name, type };
    for (const auto &[k, v] : params)
        if (!v.empty())
            args.push_back(k + "=" + v);
    auto r = run_cli(args, {}, {}, handle);
    if (r.exit_code == 0)
        return { true, {} };
    return { false, error_text(r) };
}

OpResult Rclone::update_remote(const std::string &name,
                               const std::vector<std::pair<std::string, std::string>> &params) const
{
    std::vector<std::string> args { "config", "update", name, "--non-interactive" };
    for (const auto &[k, v] : params)
        args.push_back(k + "=" + v);
    auto r = run_cli(args);
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

OpResult Rclone::delete_remote(const std::string &name) const
{
    auto r = run_cli({ "config", "delete", name });
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

OpResult Rclone::reconnect_remote(const std::string &name, ProcessHandle *handle) const
{
    auto r = run_cli({ "config", "reconnect", name + ":", "--auto-confirm" }, {}, {},
                         handle);
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

std::optional<std::vector<Entry>> Rclone::list(const std::string &spec, std::string *error) const
{
    return list_cancellable(spec, nullptr, 0, error);
}

std::optional<std::vector<Entry>> Rclone::list_cancellable(const std::string &spec, ProcessHandle *handle,
                                                           int timeout_ms, std::string *error) const
{
    RunProcessOptions base;
    base.timeout_ms = timeout_ms;
    auto r = run_cli({ "lsjson", "--no-mimetype", spec }, {}, {}, handle, base);
    auto j = json::parse(r.out, nullptr, false);
    // rclone may exit non-zero on a few unreadable entries yet still list the rest.
    if (!j.is_array() || (r.exit_code != 0 && j.empty())) {
        if (error)
            *error = r.exit_code != 0 ? error_text(r) : "Respuesta de rclone no válida.";
        return std::nullopt;
    }
    std::vector<Entry> out;
    out.reserve(j.size());
    for (const auto &e : j) {
        Entry en;
        en.name = jv(e, "Name", "");
        en.is_dir = jv(e, "IsDir", false);
        en.size = en.is_dir ? 0 : jv(e, "Size", static_cast<int64_t>(0));
        if (en.size < 0)
            en.size = 0;
        en.modtime = jv(e, "ModTime", "");
        out.push_back(std::move(en));
    }
    return out;
}

OpResult Rclone::mkdir(const std::string &spec) const
{
    auto r = run_cli({ "mkdir", spec });
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

OpResult Rclone::delete_file(const std::string &spec) const
{
    auto r = run_cli({ "deletefile", spec });
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

OpResult Rclone::purge(const std::string &spec) const
{
    auto r = run_cli({ "purge", spec });
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

OpResult Rclone::rename(const std::string &from, const std::string &to, bool is_dir) const
{
    (void)is_dir;
    auto r = run_cli({ "moveto", from, to });
    return { r.exit_code == 0, r.exit_code == 0 ? "" : error_text(r) };
}

std::string Rclone::file_hash(const std::string &spec, const std::string &algo, std::string &err) const
{
    err.clear();
    if (!valid_path_spec(spec)) {
        err = "La ruta del archivo no es válida.";
        return {};
    }
    std::string a = algo;
    for (auto &c : a)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    const bool is_sha1 = (a == "SHA1" || a == "SHA-1");
    const std::string kind = is_sha1 ? "SHA1" : "MD5";
    const size_t want_len = is_sha1 ? 40 : 32;

    auto r = run_cli({ "hashsum", kind, spec }, {}, {}, nullptr);
    if (!r.started) {
        err = "No se pudo ejecutar rclone para calcular el hash.";
        return {};
    }
    if (r.exit_code == 0) {
        std::istringstream in(r.out);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            size_t s = 0;
            while (s < line.size() && (line[s] == ' ' || line[s] == '\t'))
                ++s;
            size_t e = s;
            while (e < line.size() && line[e] != ' ' && line[e] != '\t')
                ++e;
            if (e - s != want_len)
                continue;
            std::string hex = line.substr(s, want_len);
            bool ok = true;
            for (auto &c : hex) {
                if (!std::isxdigit(static_cast<unsigned char>(c))) {
                    ok = false;
                    break;
                }
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            }
            if (ok)
                return hex;
        }
    }
    std::string msg = r.err;
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r'))
        msg.pop_back();
    err = msg.empty() ? "El proveedor no devolvió hash para este archivo (puede no soportarlo)." : msg.substr(0, 300);
    return {};
}

std::string Rclone::link(const std::string &spec) const
{
    auto r = run_cli({ "link", spec });
    return r.exit_code == 0 ? trim(r.out) : std::string();
}

std::optional<Rclone::About> Rclone::about(const std::string &spec) const
{
    auto r = run_cli({ "about", spec, "--json" });
    if (r.exit_code != 0)
        return std::nullopt;
    auto j = json::parse(r.out, nullptr, false);
    if (!j.is_object())
        return std::nullopt;
    About a;
    a.total = jv(j, "total", static_cast<int64_t>(-1));
    a.used = jv(j, "used", static_cast<int64_t>(-1));
    a.free = jv(j, "free", static_cast<int64_t>(-1));
    return a;
}

std::vector<std::string> Rclone::common_flags(const TransferOptions &opt,
                                              std::string *filter_file) const
{
    std::vector<std::string> a;
    a.push_back("--transfers=" + std::to_string(std::max(1, opt.transfers)));
    a.push_back("--checkers=" + std::to_string(std::max(1, opt.checkers)));
    if (opt.dry_run)
        a.push_back("--dry-run");
    if (opt.checksum)
        a.push_back("--checksum");
    if (opt.size_only)
        a.push_back("--size-only");
    if (opt.ignore_existing)
        a.push_back("--ignore-existing");
    else if (opt.update_existing)
        a.push_back("--update");
    if (!opt.files_from.empty())
        a.push_back("--files-from-raw=" + opt.files_from);
    if (!trim(opt.bwlimit).empty())
        a.push_back("--bwlimit=" + trim(opt.bwlimit));
    if (filter_file) {
        *filter_file = write_filter_file(opt.filters);
        if (!filter_file->empty())
            a.push_back("--filter-from=" + *filter_file);
    }
    for (auto &w : split_words(opt.extra_flags))
        a.push_back(w);
    return a;
}

const char *transfer_busy_message()
{
    return "Ya hay una transferencia de Rclone Lite en curso. Espera a que termine antes de iniciar otra.";
}

bool transfer_lock_busy()
{
    return any_transfer_slot_busy();
}

void PlanCollector::add(PlanItem item)
{
    if (item.action == "copy")
        ++copies, bytes_transferred += item.size;
    else if (item.action == "move")
        ++moves, bytes_transferred += item.size;
    else if (item.action == "delete")
        ++deletes, bytes_deleted += item.size;
    else
        return;
    if (items.size() < kMaxItems)
        items.push_back(std::move(item));
    else
        truncated = true;
}

void PlanCollector::mark_updates(const std::vector<std::string> &paths)
{
    std::set<std::string> changed(paths.begin(), paths.end());
    for (auto &item : items) {
        if (item.action == "copy" && changed.count(item.path)) {
            item.action = "update";
            --copies;
            ++updates;
        }
    }
}

void PlanCollector::merge(PlanCollector &&other, const std::string &dest)
{
    for (auto &item : other.items) {
        if (!dest.empty())
            item.dest = item.dest.empty() ? dest : item.dest + " · " + dest;
        items.push_back(std::move(item));
    }
    conflicts.insert(conflicts.end(), other.conflicts.begin(), other.conflicts.end());
    first_sync = first_sync || other.first_sync;
    two_way = two_way || other.two_way;
    copies += other.copies;
    updates += other.updates;
    moves += other.moves;
    deletes += other.deletes;
    bytes_transferred += other.bytes_transferred;
    bytes_deleted += other.bytes_deleted;
    truncated = truncated || other.truncated;
}

namespace {

OpResult run_transfer(const Rclone &rc, std::vector<std::string> args, const TransferOptions &opt,
                      const std::function<void(const Stats &)> &on_stats,
                      const std::function<void(const std::string &, const std::string &)> &on_log,
                      ProcessHandle *handle)
{
    if (args.size() >= 3 && (!valid_path_spec(args[1]) || !valid_path_spec(args[2])))
        return { false, "El origen o el destino no es una ruta válida." };
    // Cross-task serialization is owned by the caller via NamedMutexLock slots (Local\RcloneLiteSlot1..16),
    // allowing concurrent CLI processes from the same app. No process-global mutex is held here.
    std::string filter_file;
    for (auto &f : rc.common_flags(opt, &filter_file))
        args.push_back(std::move(f));
    if (args.size() >= 3 && rc.will_auto_tune(args[1], args[2], opt)) {
        // Drive's default pacer (100ms) caps small-file uploads at well under 1 file/s, and
        // 4 transfers can't hide the per-file latency. Measured: ~0.6 -> ~3 files/s.
        args.push_back("--drive-pacer-min-sleep=2ms");
        args.push_back("--drive-pacer-burst=500");
        auto raise = [&args](const std::string &flag, int have) {
            if (have >= 16)
                return;
            auto it = std::find(args.begin() + 3, args.end(), flag + "=" + std::to_string(std::max(1, have)));
            if (it != args.end())
                *it = flag + "=16";
        };
        raise("--transfers", opt.transfers);
        raise("--checkers", opt.checkers);
    }
    args.insert(args.end(), { "--use-json-log", "-v", "--stats=500ms", "--stats-log-level=NOTICE" });
    std::string combined_file;
    if (opt.dry_run && opt.plan && !args.empty() && (args[0] == "sync" || args[0] == "copy" || args[0] == "move")) {
        combined_file = write_temp_lines({});
        if (!combined_file.empty())
            args.push_back("--combined=" + combined_file);
    }

    std::string last_error;
    const bool is_bisync = !args.empty() && args[0] == "bisync";
    if (is_bisync && opt.plan)
        opt.plan->two_way = true;
    std::vector<BisyncQueued> queued;
    std::vector<std::string> bis_changed;
    auto on_line = [&](const std::string &line) {
        if (line.empty())
            return;
        auto j = json::parse(line, nullptr, false);
        if (!j.is_object()) {
            if (on_log)
                on_log("info", line);
            return;
        }
        if (j.contains("stats") && j["stats"].is_object()) {
            if (on_stats)
                on_stats(parse_stats(j["stats"]));
            return;
        }
        std::string level = jv(j, "level", "info");
        std::string msg = strip_ansi(jv(j, "msg", ""));
        std::string object = jv(j, "object", "");
        if (is_bisync && opt.plan) {
            BisyncQueued q;
            std::string p;
            if (parse_bisync_queued(msg, q))
                queued.push_back(q);
            else if (parse_bisync_conflict(msg, p))
                opt.plan->conflicts.push_back(p);
            else if (parse_bisync_changed(msg, p))
                bis_changed.push_back(p);
        }
        if (opt.dry_run && opt.plan && j.contains("skipped") && j["skipped"].is_string()) {
            const std::string what = j["skipped"].get<std::string>();
            if (what == "copy" || what == "move" || what == "delete") {
                std::string side;
                if (is_bisync) {
                    std::string obj = object;
                    std::replace(obj.begin(), obj.end(), '\\', '/');
                    for (const auto &q : queued) {
                        std::string qp = q.path;
                        std::replace(qp.begin(), qp.end(), '\\', '/');
                        const bool match = qp == obj || (qp.size() > obj.size() && qp.compare(qp.size() - obj.size(), obj.size(), obj) == 0
                                                         && (qp[qp.size() - obj.size() - 1] == '/' || qp[qp.size() - obj.size() - 1] == ':'));
                        if (match && q.copy == (what == "copy")) {
                            side = q.side == 2 ? "al destino" : "al origen";
                            if (!q.copy)
                                side = q.side == 2 ? "en el destino" : "en el origen";
                            break;
                        }
                    }
                }
                opt.plan->add({ what, object, jv(j, "size", static_cast<int64_t>(0)), side });
            }
        }
        if (!object.empty() && msg.find(object) == std::string::npos)
            msg = object + ": " + msg;
        if (level == "error")
            last_error = msg;
        if (on_log)
            on_log(level, msg);
    };

    auto r = rc.run_cli(args, {}, on_line, handle);
    if (!filter_file.empty()) {
        std::error_code ec;
        fs::remove(fs::path(utf8_to_wide(filter_file)), ec);
    }
    if (!combined_file.empty() && opt.plan) {
        std::ifstream in(fs::path(utf8_to_wide(combined_file)), std::ios::binary);
        std::string line;
        std::vector<std::string> changed;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.size() > 2 && line[0] == '*' && line[1] == ' ')
                changed.push_back(line.substr(2));
        }
        in.close();
        remove_temp_file(combined_file);
        opt.plan->mark_updates(changed);
    }
    if (is_bisync && opt.plan)
        opt.plan->mark_updates(bis_changed);
    if (!r.started)
        return { false, "No se pudo ejecutar rclone." };
    if (handle && handle->killed())
        return { false, "Cancelado por el usuario." };
    if (r.exit_code == 0)
        return { true, {} };
    return { false, last_error.empty() ? "rclone terminó con código " + std::to_string(r.exit_code)
                                       : last_error };
}

} // namespace

bool Rclone::will_auto_tune(const std::string &src, const std::string &dst, const TransferOptions &opt) const
{
    return auto_tune_.load() && (is_drive_spec(src) || is_drive_spec(dst)) &&
           opt.extra_flags.find("--drive-pacer") == std::string::npos;
}

ProcessResult Rclone::run_cli(std::vector<std::string> args, const LineCallback &on_stdout,
                              const LineCallback &on_stderr, ProcessHandle *handle,
                              const RunProcessOptions &base_opts) const
{
    RunProcessOptions opts = base_opts;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        if (!config_path_.empty())
            args.push_back("--config=" + config_path_);
        if (!config_pass_.empty()) {
            for (auto it = opts.env_overrides.begin(); it != opts.env_overrides.end();) {
                if (_wcsicmp(it->first.c_str(), L"RCLONE_CONFIG_PASS") == 0)
                    it = opts.env_overrides.erase(it);
                else
                    ++it;
            }
            opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", utf8_to_wide(config_pass_) });
        }
    }
    if (test_runner_)
        return test_runner_(exe_, args, on_stdout, on_stderr, handle, opts);
    return run_process(exe_, args, on_stdout, on_stderr, handle, opts);
}

OpResult Rclone::transfer(const std::string &src, const std::string &dst,
                          const TransferOptions &opt,
                          const std::function<void(const Stats &)> &on_stats,
                          const std::function<void(const std::string &, const std::string &)> &on_log,
                          ProcessHandle *handle) const
{
    if (opt.mode == "bisync")
        return bisync(src, dst, opt, on_stats, on_log, handle);
    std::string mode = opt.mode == "sync" || opt.mode == "move" ? opt.mode : "copy";
    return run_transfer(*this, { mode, src, dst }, opt, on_stats, on_log, handle);
}

OpResult Rclone::bisync(const std::string &src, const std::string &dst, const TransferOptions &opt,
                        const std::function<void(const Stats &)> &on_stats,
                        const std::function<void(const std::string &, const std::string &)> &on_log,
                        ProcessHandle *handle) const
{
    TransferOptions o = opt;
    o.files_from.clear();
    o.ignore_existing = false;
    o.update_existing = false;
    const std::vector<std::string> base { "bisync", src, dst, "--resilient", "--recover", "--max-lock=2m",
                                          "--conflict-resolve=newer", "--conflict-loser=num" };
    OpResult r = run_transfer(*this, base, o, on_stats, on_log, handle);
    if (r.ok || (handle && handle->killed()))
        return r;
    std::string lower = r.message;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("resync") == std::string::npos)
        return r;
    // No usable baseline yet (first run, or the filters changed): rclone asks for --resync.
    if (!o.dry_run && !o.allow_resync)
        return { false, "Falta la primera sincronización. Ejecuta el trabajo desde la aplicación para revisarla y confirmarla." };
    if (o.plan)
        o.plan->first_sync = true;
    auto again = base;
    again.push_back("--resync");
    again.push_back("--resync-mode=newer");
    return run_transfer(*this, again, o, on_stats, on_log, handle);
}

OpResult Rclone::transfer_file(const std::string &src, const std::string &dst, bool move,
                               const TransferOptions &opt,
                               const std::function<void(const Stats &)> &on_stats,
                               const std::function<void(const std::string &, const std::string &)> &on_log,
                               ProcessHandle *handle) const
{
    return run_transfer(*this, { move ? "moveto" : "copyto", src, dst }, opt, on_stats, on_log,
                        handle);
}

OpResult Rclone::compare(const std::string &left, const std::string &right,
                         const TransferOptions &opt, std::vector<CompareItem> &out,
                         ProcessHandle *handle) const
{
    TransferOptions o;
    o.checkers = opt.checkers;
    o.filters = opt.filters;
    o.size_only = !opt.checksum;
    std::string filter_file;
    std::vector<std::string> args { "check", left, right, "--combined", "-" };
    args.push_back("--checkers=" + std::to_string(std::max(1, o.checkers)));
    if (o.size_only)
        args.push_back("--size-only");
    if (opt.one_way)
        args.push_back("--one-way");
    filter_file = write_filter_file(o.filters);
    if (!filter_file.empty())
        args.push_back("--filter-from=" + filter_file);

    auto on_line = [&](const std::string &line) {
        if (line.size() < 3 || line[1] != ' ')
            return;
        char c = line[0];
        if (c != '=' && c != '+' && c != '-' && c != '*' && c != '!')
            return;
        // rclone: '+' = only in source, '-' = only in destination. We use the
        // opposite convention (see CompareItem), so swap them here.
        if (c == '+')
            c = '-';
        else if (c == '-')
            c = '+';
        out.push_back({ c, line.substr(2) });
    };
    auto r = run_cli(args, on_line, {}, handle);
    if (!filter_file.empty()) {
        std::error_code ec;
        fs::remove(fs::path(utf8_to_wide(filter_file)), ec);
    }
    if (!r.started)
        return { false, "No se pudo ejecutar rclone." };
    if (handle && handle->killed())
        return { false, "Cancelado por el usuario." };
    // `check` exits non-zero when differences exist; that is not a failure here.
    if (r.exit_code != 0 && out.empty()) {
        std::string t = error_text(r);
        // Exit code 1 with no output and no error text means "nothing to compare".
        if (!trim(r.err).empty())
            return { false, t };
    }
    return { true, {} };
}

OpResult Rclone::filter_preview(const std::string &root, const std::string &filters, FilterPreview &out,
                                ProcessHandle *handle) const
{
    if (!valid_path_spec(root))
        return { false, "La ruta no es válida." };
    constexpr size_t kMax = 200000;
    auto list = [&](const std::string &filter_file, std::set<std::string> &into, std::string &err) {
        std::vector<std::string> args { "lsf", root, "-R", "--files-only" };
        if (!filter_file.empty())
            args.push_back("--filter-from=" + filter_file);
        bool over = false;
        auto r = run_cli(args, [&](const std::string &line) {
            if (line.empty())
                return;
            if (into.size() >= kMax) {
                over = true;
                return;
            }
            into.insert(line);
        }, {}, handle);
        if (!r.started)
            err = "No se pudo ejecutar rclone.";
        else if (r.exit_code != 0)
            err = error_text(r);
        return over;
    };
    std::string filter_file = write_filter_file(filters);
    std::set<std::string> all, kept;
    std::string err;
    bool over = list("", all, err);
    if (err.empty())
        over = list(filter_file, kept, err) || over;
    remove_temp_file(filter_file);
    if (handle && handle->killed())
        return { false, "Cancelado por el usuario." };
    if (!err.empty())
        return { false, err };
    out.kept = static_cast<int64_t>(kept.size());
    out.excluded = 0;
    for (const auto &name : all) {
        if (kept.count(name))
            continue;
        ++out.excluded;
        if (out.excluded_sample.size() < 500)
            out.excluded_sample.push_back(name);
    }
    out.truncated = over;
    return { true, {} };
}

ProcessResult Rclone::mount(const std::string &spec, const std::string &mountpoint,
                            const std::string &cache_mode, bool read_only,
                            const std::string &volname,
                            const std::function<void(const std::string &)> &on_log,
                            ProcessHandle *handle) const
{
    std::vector<std::string> args { "mount", spec, mountpoint, "--vfs-cache-mode=" + cache_mode,
                                    "-v" };
    if (read_only)
        args.push_back("--read-only");
    if (!volname.empty())
        args.push_back("--volname=" + volname);
    return run_cli(args, {}, on_log, handle);
}

std::string format_size(int64_t bytes)
{
    if (bytes < 0)
        return "-";
    static const char *units[] = { "B", "KB", "MB", "GB", "TB", "PB" };
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    char buf[32];
    if (u == 0)
        std::snprintf(buf, sizeof(buf), "%lld %s", static_cast<long long>(bytes), units[u]);
    else
        std::snprintf(buf, sizeof(buf), v >= 100 ? "%.0f %s" : "%.1f %s", v, units[u]);
    return buf;
}

std::string format_speed(double bps)
{
    return format_size(static_cast<int64_t>(bps)) + "/s";
}

std::string format_eta(double seconds)
{
    if (seconds < 0 || !std::isfinite(seconds))
        return "-";
    auto s = static_cast<int64_t>(seconds);
    char buf[32];
    if (s >= 3600)
        std::snprintf(buf, sizeof(buf), "%lldh %02lldm", static_cast<long long>(s / 3600),
                      static_cast<long long>((s % 3600) / 60));
    else if (s >= 60)
        std::snprintf(buf, sizeof(buf), "%lldm %02llds", static_cast<long long>(s / 60),
                      static_cast<long long>(s % 60));
    else
        std::snprintf(buf, sizeof(buf), "%llds", static_cast<long long>(s));
    return buf;
}

std::string format_date(const std::string &iso)
{
    if (iso.size() < 16)
        return iso;
    std::string s = iso.substr(0, 16);
    if (s[10] == 'T')
        s[10] = ' ';
    return s;
}

} // namespace rl
