#include "vfs.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <map>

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

namespace {

std::string norm_dir_key(std::string s)
{
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 1 && s.back() == '/' && s[s.size() - 2] != ':')
        s.pop_back();
    return s;
}

} // namespace

WalkResult bfs_walk_files(const std::string &root_spec, const ListDirFn &list_fn,
                          const std::function<bool(const std::string &name)> &keep_name,
                          size_t max_files, const std::atomic<bool> *cancel,
                          const std::function<void(const WalkProgress &)> &on_progress)
{
    WalkResult res;
    struct Node {
        std::string spec, rel, first_dir;
    };
    std::deque<Node> q;
    const std::string root_key = norm_dir_key(root_spec);
    q.push_back({ root_spec, "", "" });
    std::set<std::string> visited { root_key };
    int64_t files_seen = 0;

    while (!q.empty() && !res.truncated) {
        if (cancel && cancel->load()) {
            res.cancelled = true;
            break;
        }
        Node node = std::move(q.front());
        q.pop_front();
        std::string err;
        auto entries = list_fn ? list_fn(node.spec, err) : std::nullopt;
        if (!entries) {
            // Unreadable subfolder: continue with remaining branches.
            continue;
        }
        res.dirs_visited++;
        for (const auto &e : *entries) {
            if (cancel && cancel->load()) {
                res.cancelled = true;
                break;
            }
            const std::string child_rel = node.rel.empty() ? e.name : node.rel + "/" + e.name;
            if (e.is_dir) {
                std::string child_spec = join_path(node.spec, e.name);
                const std::string ckey = norm_dir_key(child_spec);
                if (!ckey.empty() && visited.insert(ckey).second)
                    q.push_back({ std::move(child_spec), child_rel, node.first_dir.empty() ? e.name : node.first_dir });
            } else {
                if (files_seen >= static_cast<int64_t>(max_files)) {
                    res.truncated = true;
                    break;
                }
                const int64_t sz = std::max<int64_t>(0, e.size);
                files_seen++;
                res.total_bytes += sz;
                if (!node.first_dir.empty())
                    res.top_dir_bytes[node.first_dir] += sz;
                if (!keep_name || keep_name(e.name)) {
                    Entry f = e;
                    f.name = child_rel;
                    res.files.push_back(std::move(f));
                }
            }
        }
        if (on_progress)
            on_progress({ res.dirs_visited, files_seen, res.total_bytes });
    }
    return res;
}

std::string parent_rel_path(const std::string &rel)
{
    std::string s = rel;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (!s.empty() && s.back() == '/')
        s.pop_back();
    const size_t slash = s.find_last_of('/');
    return slash == std::string::npos ? std::string() : s.substr(0, slash);
}

std::vector<TreeItem> tree_children_for_prefix(const std::vector<Entry> &walk_files,
                                               const std::string &focus_rel)
{
    std::string focus = focus_rel;
    std::replace(focus.begin(), focus.end(), '\\', '/');
    while (!focus.empty() && focus.back() == '/')
        focus.pop_back();
    const std::string prefix = focus.empty() ? "" : focus + "/";

    std::vector<TreeItem> out;
    std::map<std::string, size_t> dir_index;
    for (const auto &f : walk_files) {
        std::string name = f.name;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (!prefix.empty() && name.rfind(prefix, 0) != 0)
            continue;
        const std::string rest = name.substr(prefix.size());
        if (rest.empty())
            continue;
        const int64_t sz = std::max<int64_t>(0, f.size);
        const size_t slash = rest.find('/');
        if (slash == std::string::npos) {
            out.push_back({ rest, name, sz, false });
        } else {
            const std::string dname = rest.substr(0, slash);
            auto it = dir_index.find(dname);
            if (it == dir_index.end()) {
                dir_index[dname] = out.size();
                out.push_back({ dname, prefix + dname, sz, true });
            } else {
                out[it->second].size += sz;
            }
        }
    }
    return out;
}

namespace {

struct LayoutEntry {
    TreeItem item;
    double area = 0;
    int shade = 0;
};

double row_worst(const std::vector<const LayoutEntry *> &row, double side)
{
    if (row.empty() || side <= 0)
        return 1e30;
    double sum = 0, mn = 1e30, mx = 0;
    for (const auto *e : row) {
        sum += e->area;
        mn = std::min(mn, e->area);
        mx = std::max(mx, e->area);
    }
    if (mn <= 0)
        mn = 1e-9;
    const double s2 = side * side;
    return std::max((s2 * mx) / (sum * sum), (sum * sum) / (s2 * mn));
}

} // namespace

std::vector<TreeCell> squarify_layout(const std::vector<TreeItem> &items, float x, float y, float w,
                                      float h, size_t max_cells)
{
    std::vector<TreeItem> pos;
    for (const auto &it : items)
        if (it.size > 0)
            pos.push_back(it);
    if (pos.empty() || w <= 0 || h <= 0)
        return {};
    std::stable_sort(pos.begin(), pos.end(), [](const TreeItem &a, const TreeItem &b) { return a.size > b.size; });

    if (max_cells == 0)
        max_cells = 1;
    if (pos.size() > max_cells) {
        std::vector<TreeItem> grouped;
        for (size_t i = 0; i < max_cells - 1; ++i)
            grouped.push_back(pos[i]);
        int64_t rest_sum = 0;
        size_t rest_count = 0;
        for (size_t i = max_cells - 1; i < pos.size(); ++i) {
            rest_sum += pos[i].size;
            ++rest_count;
        }
        grouped.push_back({ "Otros (" + std::to_string(rest_count) + ")", "__otros__", rest_sum, false });
        pos = std::move(grouped);
    }

    double total = 0;
    for (const auto &p : pos)
        total += static_cast<double>(p.size);
    if (total <= 0)
        return {};
    const double scale = (static_cast<double>(w) * static_cast<double>(h)) / total;

    std::vector<LayoutEntry> entries;
    entries.reserve(pos.size());
    for (size_t i = 0; i < pos.size(); ++i)
        entries.push_back({ pos[i], std::max(1e-9, static_cast<double>(pos[i].size) * scale), static_cast<int>(i % 8) });

    std::map<const LayoutEntry *, TreeCell> cells_by_ptr;
    std::vector<const LayoutEntry *> remaining;
    for (auto &e : entries)
        remaining.push_back(&e);

    double rx = x, ry = y, rw = w, rh = h;
    size_t head = 0;
    while (head < remaining.size() && rw > 1e-4 && rh > 1e-4) {
        const double side = std::min(rw, rh);
        std::vector<const LayoutEntry *> row { remaining[head++] };
        while (head < remaining.size()) {
            std::vector<const LayoutEntry *> trial = row;
            trial.push_back(remaining[head]);
            if (row_worst(trial, side) <= row_worst(row, side)) {
                row = std::move(trial);
                ++head;
            } else {
                break;
            }
        }

        double sum_area = 0;
        for (const auto *e : row)
            sum_area += e->area;

        if (rw < rh) {
            const double row_h = sum_area / rw;
            double cx = rx;
            const double right_edge = rx + rw;
            for (size_t i = 0; i < row.size(); ++i) {
                double cw = i + 1 == row.size() ? std::max(0.0, right_edge - cx)
                                               : (rw > 0 ? row[i]->area / row_h : 0.0);
                TreeCell tc;
                tc.label = row[i]->item.label;
                tc.rel_path = row[i]->item.rel_path;
                tc.size = row[i]->item.size;
                tc.is_dir = row[i]->item.is_dir;
                tc.shade = row[i]->shade;
                tc.x = static_cast<float>(cx);
                tc.y = static_cast<float>(ry);
                tc.w = static_cast<float>(std::max(0.0, cw));
                tc.h = static_cast<float>(std::max(0.0, row_h));




                cells_by_ptr.emplace(row[i], std::move(tc));
                cx += cw;
            }
            ry += row_h;
            rh -= row_h;
        } else {
            const double row_w = sum_area / rh;
            double cy = ry;
            const double bottom_edge = ry + rh;
            for (size_t i = 0; i < row.size(); ++i) {
                double ch = i + 1 == row.size() ? std::max(0.0, bottom_edge - cy)
                                               : (rh > 0 ? row[i]->area / row_w : 0.0);
                TreeCell tc;
                tc.label = row[i]->item.label;
                tc.rel_path = row[i]->item.rel_path;
                tc.size = row[i]->item.size;
                tc.is_dir = row[i]->item.is_dir;
                tc.shade = row[i]->shade;
                tc.x = static_cast<float>(rx);
                tc.y = static_cast<float>(cy);
                tc.w = static_cast<float>(std::max(0.0, row_w));
                tc.h = static_cast<float>(std::max(0.0, ch));
                cells_by_ptr.emplace(row[i], std::move(tc));
                cy += ch;
            }
            rx += row_w;
            rw -= row_w;
        }
    }

    std::vector<TreeCell> out;
    out.reserve(entries.size());
    for (auto &e : entries) {
        auto it = cells_by_ptr.find(&e);
        if (it != cells_by_ptr.end())
            out.push_back(it->second);
    }
    return out;
}

namespace {

int word_fuzzy_score(const std::string &word, const std::string &title_l)
{
    const size_t pos = title_l.find(word);
    if (pos != std::string::npos)
        return pos == 0 ? 1000 : static_cast<int>(std::max<int64_t>(200, 600 - static_cast<int64_t>(pos)));

    // Subsequence fallback with compactness penalty.
    size_t tpos = 0, first_match = 0, last_match = 0, matched = 0;
    for (char ch : word) {
        tpos = title_l.find(ch, tpos);
        if (tpos == std::string::npos)
            return -1;
        if (matched == 0)
            first_match = tpos;
        last_match = tpos;
        ++matched;
        ++tpos;
    }
    const int span = static_cast<int>(last_match - first_match);
    return std::max(20, 180 - span * 2);
}

} // namespace

int fuzzy_score(const std::string &query, const std::string &title)
{
    const auto words = words_of(query);
    if (words.empty())
        return 0;
    const std::string tl = lower_ascii(title);
    int total = 0;
    for (const auto &w : words) {
        const int ws = word_fuzzy_score(w, tl);
        if (ws < 0)
            return -1;
        total += ws;
    }
    if (tl.rfind(lower_ascii(query), 0) == 0)
        total += 500;
    return total;
}

std::vector<CommandItem> rank_commands(const std::vector<CommandItem> &all, const std::string &query,
                                       size_t max_results)
{
    struct Scored {
        CommandItem item;
        int score = 0;
    };
    std::vector<Scored> scored;
    for (const auto &c : all) {
        const int sc = fuzzy_score(query, c.title + " " + c.hint);
        if (sc >= 0)
            scored.push_back({ c, fuzzy_score(query, c.title) >= 0 ? fuzzy_score(query, c.title) : sc });
    }
    std::stable_sort(scored.begin(), scored.end(), [](const Scored &a, const Scored &b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.item.priority != b.item.priority)
            return a.item.priority > b.item.priority;
        return a.item.title < b.item.title;
    });
    std::vector<CommandItem> out;
    for (size_t i = 0; i < scored.size() && i < max_results; ++i)
        out.push_back(scored[i].item);
    return out;
}

std::string quote_ps_arg(const std::string &s)
{
    std::string out = "'";
    for (char c : s) {
        if (c == '\'')
            out += "''";
        else
            out += c;
    }
    out.push_back('\'');
    return out;
}

std::string build_ps_rclone_command(const std::string &exe, const std::string &config_path,
                                    const std::string &verb, const std::string &src,
                                    const std::string &dst, bool dry_run,
                                    const std::string &extra_args_ps)
{
    std::string out = "& " + quote_ps_arg(exe) + " " + quote_ps_arg(verb) + " " + quote_ps_arg(src);
    if (!dst.empty())
        out += " " + quote_ps_arg(dst);
    if (!config_path.empty())
        out += " '--config' " + quote_ps_arg(config_path);
    if (dry_run)
        out += " --dry-run";
    if (!extra_args_ps.empty())
        out += " " + extra_args_ps;
    return out;
}

CommandTarget build_command_copy_target(const std::vector<Entry> &selected,
                                        const std::string &src_dir, const std::string &dst_dir)
{
    CommandTarget t;
    auto clean = [](std::string s) {
        std::replace(s.begin(), s.end(), '\\', '/');
        while (!s.empty() && s.back() == '/')
            s.pop_back();
        return s;
    };
    if (clean(src_dir).empty() || clean(dst_dir).empty() || clean(src_dir) == clean(dst_dir))
        return t;
    t.ok = true;
    if (selected.size() == 1) {
        t.verb = selected[0].is_dir ? "copy" : "copyto";
        t.src = join_path(src_dir, selected[0].name);
        t.dst = join_path(dst_dir, selected[0].name);
    } else {
        t.verb = "copy";
        t.src = src_dir;
        t.dst = dst_dir;
    }
    return t;
}

std::string resolve_rename_destination(const std::string &pane_root_spec,
                                       const std::string &entry_rel_name,
                                       const std::string &input_name)
{
    std::string in = input_name;
    std::replace(in.begin(), in.end(), '\\', '/');
    if (in.find('/') != std::string::npos)
        return join_path(pane_root_spec, in);
    const std::string rel_norm = [&]() {
        std::string r = entry_rel_name;
        std::replace(r.begin(), r.end(), '\\', '/');
        return r;
    }();
    const size_t slash = rel_norm.find_last_of('/');
    if (slash == std::string::npos)
        return join_path(pane_root_spec, in);
    const std::string parent = rel_norm.substr(0, slash);
    return join_path(pane_root_spec, parent + "/" + in);
}

WalkLimiter::WalkLimiter(int m) : state_(std::make_shared<State>())
{
    state_->max = std::max(1, m);
}

WalkPermit::WalkPermit(const std::shared_ptr<WalkLimiter::State> &state, const std::atomic<bool> &cancel,
                       int timeout_ms, const std::function<bool()> &abort_fn)
    : state_(state)
{
    if (!state_)
        return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 86400000 : timeout_ms);
    std::unique_lock lk(state_->mu);
    while (true) {
        if (state_->in_use < state_->max) {
            ++state_->in_use;
            acquired_ = true;
            return;
        }
        if (cancel.load() || (abort_fn && abort_fn()))
            return;
        if (std::chrono::steady_clock::now() >= deadline)
            return;
        state_->cv.wait_for(lk, std::chrono::milliseconds(25));
    }
}

WalkPermit::~WalkPermit()
{
    if (acquired_ && state_) {
        {
            std::lock_guard lk(state_->mu);
            if (state_->in_use > 0)
                --state_->in_use;
        }
        state_->cv.notify_all();
    }
}

std::shared_ptr<WalkLimiter::State> global_walk_limiter_state()
{
    static std::shared_ptr<WalkLimiter> limiter = std::make_shared<WalkLimiter>(3);
    return limiter->state();
}

TabCollection::TabCollection()
{
    sides_[0] = { "default-0" };
    sides_[1] = { "default-1" };
}

size_t TabCollection::add_tab(int side, const std::string &id)
{
    if (side != 0 && side != 1)
        return static_cast<size_t>(-1);
    auto &v = sides_[side];
    if (v.size() >= 8)
        return static_cast<size_t>(-1);
    v.push_back(id.empty() ? "tab-" + std::to_string(v.size()) + "-" + std::to_string(id.size()) : id);
    active_[side] = v.size() - 1;
    return active_[side];
}

bool TabCollection::remove_tab(int side, const std::string &id)
{
    if (side != 0 && side != 1)
        return false;
    auto &v = sides_[side];
    if (v.size() <= 1)
        return false;
    size_t idx = v.size();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i] == id) { idx = i; break; }
    if (idx == v.size())
        return false;
    v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    if (idx < active_[side])
        --active_[side];
    else if (active_[side] >= v.size())
        active_[side] = v.size() - 1;
    return true;
}

bool TabCollection::select_index(int side, size_t idx)
{
    if ((side != 0 && side != 1) || idx >= sides_[side].size())
        return false;
    active_[side] = idx;
    return true;
}

bool TabCollection::select_id(int side, const std::string &id)
{
    const int idx = index_of_id(side, id);
    if (idx < 0)
        return false;
    return select_index(side, static_cast<size_t>(idx));
}

size_t TabCollection::count(int side) const { return side == 0 || side == 1 ? sides_[side].size() : 0; }
size_t TabCollection::active_index(int side) const { return (side == 0 || side == 1) ? active_[side] : 0; }

std::string TabCollection::active_id(int side) const
{
    if (side != 0 && side != 1 || sides_[side].empty())
        return {};
    return sides_[side][active_[side]];
}

std::string TabCollection::id_at(int side, size_t i) const
{
    if ((side != 0 && side != 1) || i >= sides_[side].size())
        return {};
    return sides_[side][i];
}

std::vector<std::string> TabCollection::ids(int side) const
{
    return (side == 0 || side == 1) ? sides_[side] : std::vector<std::string>();
}

int TabCollection::index_of_id(int side, const std::string &id) const
{
    if (side != 0 && side != 1)
        return -1;
    for (size_t i = 0; i < sides_[side].size(); ++i)
        if (sides_[side][i] == id)
            return static_cast<int>(i);
    return -1;
}

void TabCollection::set_tabs(int side, std::vector<std::string> ids, int active_idx)
{
    if (side != 0 && side != 1)
        return;
    std::vector<std::string> clean;
    for (const auto &id : ids) {
        if (id.empty())
            continue;
        bool dup = false;
        for (const auto &c : clean)
            if (c == id) { dup = true; break; }
        if (!dup)
            clean.push_back(id);
        if (clean.size() >= 8)
            break;
    }
    if (clean.empty())
        clean.push_back("default-" + std::to_string(side));
    sides_[side] = std::move(clean);
    active_[side] = static_cast<size_t>(std::clamp(active_idx, 0, static_cast<int>(sides_[side].size()) - 1));
}} // namespace rl
