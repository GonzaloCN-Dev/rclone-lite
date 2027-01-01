#include "vfs.h"

#include <algorithm>
#include <cctype>

namespace rl {

namespace {

std::string lower_ascii(std::string s)
{
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::vector<std::string> words_of(const std::string &q)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < q.size()) {
        while (i < q.size() && std::isspace(static_cast<unsigned char>(q[i])))
            ++i;
        size_t start = i;
        while (i < q.size() && !std::isspace(static_cast<unsigned char>(q[i])))
            ++i;
        if (i > start)
            out.push_back(lower_ascii(q.substr(start, i - start)));
    }
    return out;
}

} // namespace

int64_t default_dir_ttl_ms(const std::string &remote_type)
{
    if (remote_type.empty() || remote_type == "local")
        return 2000;
    if (remote_type == "drive" || remote_type == "onedrive" || remote_type == "dropbox")
        return 60000;
    return 20000;
}

void DirCache::put(const std::string &key, std::vector<Entry> entries, int64_t now_ms)
{
    if (key.empty())
        return;
    std::lock_guard lk(mu_);
    items_[key] = Item { now_ms, std::move(entries) };
}

DirCache::Lookup DirCache::lookup(const std::string &key, int64_t now_ms, int64_t ttl_ms) const
{
    std::lock_guard lk(mu_);
    Lookup out;
    auto it = items_.find(key);
    if (it == items_.end())
        return out;
    out.entries = it->second.entries;
    const int64_t age = now_ms - it->second.time_ms;
    out.state = (ttl_ms > 0 && age < ttl_ms) ? CacheState::fresh : CacheState::stale;
    return out;
}

void DirCache::invalidate(const std::string &key)
{
    std::lock_guard lk(mu_);
    items_.erase(key);
}

void DirCache::invalidate_prefix(const std::string &prefix)
{
    std::lock_guard lk(mu_);
    const std::string child_prefix = prefix.back() == '/' ? prefix : prefix + "/";
    for (auto it = items_.begin(); it != items_.end();) {
        if (it->first == prefix || it->first.rfind(child_prefix, 0) == 0)
            it = items_.erase(it);
        else
            ++it;
    }
}

void DirCache::clear()
{
    std::lock_guard lk(mu_);
    items_.clear();
}

void NavHistory::push(const Location &cur)
{
    if (back.empty() || !(back.back() == cur))
        back.push_back(cur);
    if (back.size() > 100)
        back.erase(back.begin(), back.begin() + static_cast<std::ptrdiff_t>(back.size() - 100));
    forward.clear();
}

bool NavHistory::go_back(const Location &cur, Location &out)
{
    if (back.empty())
        return false;
    out = back.back();
    back.pop_back();
    forward.push_back(cur);
    return true;
}

bool NavHistory::go_forward(const Location &cur, Location &out)
{
    if (forward.empty())
        return false;
    out = forward.back();
    forward.pop_back();
    back.push_back(cur);
    return true;
}

bool name_matches_text(const std::string &name, const std::string &query)
{
    const auto words = words_of(query);
    if (words.empty())
        return true;
    const std::string lname = lower_ascii(name);
    for (const auto &w : words)
        if (lname.find(w) == std::string::npos)
            return false;
    return true;
}

std::vector<Entry> filter_visible_entries(const std::vector<Entry> &all, const std::string &query,
                                          std::set<std::string> &selected_names)
{
    std::vector<Entry> out;
    std::set<std::string> visible;
    for (const auto &e : all) {
        if (name_matches_text(e.name, query)) {
            out.push_back(e);
            visible.insert(e.name);
        }
    }
    for (auto it = selected_names.begin(); it != selected_names.end();) {
        if (visible.count(*it))
            ++it;
        else
            it = selected_names.erase(it);
    }
    return out;
}

std::string entry_type_label(const std::string &name, bool is_dir)
{
    if (is_dir)
        return "Carpeta";
    const size_t slash = name.find_last_of("/\\");
    const size_t dot = name.find_last_of('.');
    const size_t min_pos = slash == std::string::npos ? 0 : slash + 1;
    if (dot == std::string::npos || dot <= min_pos || dot + 1 >= name.size())
        return "Archivo";
    std::string ext = name.substr(dot + 1);
    if (ext.size() > 8)
        ext.resize(8);
    for (auto &c : ext)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return ext;
}

std::string short_tab_title(const std::string &remote, const std::string &path)
{
    std::string p = path;
    std::replace(p.begin(), p.end(), '\\', '/');
    if (!remote.empty()) {
        while (!p.empty() && p.back() == '/')
            p.pop_back();
        if (p.empty())
            return remote + ":";
        const size_t slash = p.find_last_of('/');
        std::string seg = slash == std::string::npos ? p : p.substr(slash + 1);
        return seg.empty() ? remote + ":" : seg;
    }
    while (p.size() > 3 && p.back() == '/')
        p.pop_back();
    if (p.empty())
        return "Unidades";
    if (p.size() == 3 && p[1] == ':')
        return p.substr(0, 2);
    const size_t slash = p.find_last_of('/');
    std::string seg = slash == std::string::npos ? p : p.substr(slash + 1);
    return seg.empty() ? p : seg;
}

WalkResult bfs_walk_files(const std::string &, const ListDirFn &, const std::function<bool(const std::string &)> &, size_t, const std::atomic<bool> *, const std::function<void(const WalkProgress &)> &) { return {}; }
std::string parent_rel_path(const std::string &) { return {}; }
std::vector<TreeItem> tree_children_for_prefix(const std::vector<Entry> &, const std::string &) { return {}; }
std::vector<TreeCell> squarify_layout(const std::vector<TreeItem> &, float, float, float, float, size_t) { return {}; }
int fuzzy_score(const std::string &, const std::string &) { return -1; }
std::vector<CommandItem> rank_commands(const std::vector<CommandItem> &, const std::string &, size_t) { return {}; }
std::string quote_ps_arg(const std::string &s) { return s; }
std::string build_ps_rclone_command(const std::string &, const std::string &, const std::string &, const std::string &, const std::string &, bool, const std::string &) { return {}; }

} // namespace rl
