#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "rclone.h"

namespace rl {

int64_t default_dir_ttl_ms(const std::string &remote_type);

class DirCache {
public:
    enum class CacheState { miss, fresh, stale };
    struct Lookup {
        CacheState state = CacheState::miss;
        std::vector<Entry> entries;
    };

    void put(const std::string &key, std::vector<Entry> entries, int64_t now_ms);
    Lookup lookup(const std::string &key, int64_t now_ms, int64_t ttl_ms) const;
    void invalidate(const std::string &key);
    void invalidate_prefix(const std::string &prefix);
    void clear();

private:
    struct Item {
        int64_t time_ms = 0;
        std::vector<Entry> entries;
    };
    mutable std::mutex mu_;
    std::map<std::string, Item> items_;
};

struct Location {
    std::string remote, path;
    bool operator==(const Location &o) const { return remote == o.remote && path == o.path; }
};

struct NavHistory {
    std::vector<Location> back, forward;
    void push(const Location &cur);
    bool go_back(const Location &cur, Location &out);
    bool go_forward(const Location &cur, Location &out);
};

bool name_matches_text(const std::string &name, const std::string &query);
std::vector<Entry> filter_visible_entries(const std::vector<Entry> &all, const std::string &query,
                                          std::set<std::string> &selected_names);
std::string entry_type_label(const std::string &name, bool is_dir);
std::string short_tab_title(const std::string &remote, const std::string &path);

using ListDirFn = std::function<std::optional<std::vector<Entry>>(const std::string &spec, std::string &err)>;

struct WalkProgress {
    int64_t dirs_visited = 0, files_seen = 0, bytes_seen = 0;
};

struct WalkResult {
    std::vector<Entry> files;
    std::map<std::string, int64_t> top_dir_bytes;
    int64_t dirs_visited = 0;
    bool cancelled = false, truncated = false;
    int64_t total_bytes = 0;
};

WalkResult bfs_walk_files(const std::string &root_spec, const ListDirFn &list_fn,
                          const std::function<bool(const std::string &name)> &keep_name,
                          size_t max_files, const std::atomic<bool> *cancel,
                          const std::function<void(const WalkProgress &)> &on_progress = {});

std::string parent_rel_path(const std::string &rel);

struct TreeItem {
    std::string label, rel_path;
    int64_t size = 0;
    bool is_dir = false;
};

struct TreeCell {
    std::string label, rel_path;
    float x = 0, y = 0, w = 0, h = 0;
    int64_t size = 0;
    bool is_dir = false;
    int shade = 0;
};

std::vector<TreeItem> tree_children_for_prefix(const std::vector<Entry> &walk_files,
                                               const std::string &focus_rel);
std::vector<TreeCell> squarify_layout(const std::vector<TreeItem> &items, float x, float y, float w,
                                      float h, size_t max_cells = 1100);

struct CommandItem {
    std::string id, title, hint;
    int priority = 0;
};

int fuzzy_score(const std::string &query, const std::string &title);
std::vector<CommandItem> rank_commands(const std::vector<CommandItem> &all, const std::string &query,
                                       size_t max_results = 40);

std::string quote_ps_arg(const std::string &s);
std::string build_ps_rclone_command(const std::string &exe, const std::string &config_path,
                                    const std::string &verb, const std::string &src,
                                    const std::string &dst, bool dry_run = false,
                                    const std::string &extra_args_ps = "");

struct CommandTarget {
    bool ok = false;
    std::string verb, src, dst;
};

CommandTarget build_command_copy_target(const std::vector<Entry> &selected,
                                        const std::string &src_dir, const std::string &dst_dir);

std::string resolve_rename_destination(const std::string &pane_root_spec,
                                       const std::string &entry_rel_name,
                                       const std::string &input_name);

// Process-wide cap on concurrent BFS walkers. Permit holds shared state so lifetime is always safe.
class WalkLimiter {
public:
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        int max = 3;
        int in_use = 0;
    };
    explicit WalkLimiter(int max_concurrent);
    std::shared_ptr<State> state() const { return state_; }
private:
    std::shared_ptr<State> state_;
};

class WalkPermit {
public:
    // Waits up to timeout_ms for a slot, checking cancel flag (or external abort). acquired()==true iff slot held.
    WalkPermit(const std::shared_ptr<WalkLimiter::State> &state, const std::atomic<bool> &cancel,
               int timeout_ms, const std::function<bool()> &abort_fn = {});
    ~WalkPermit();
    bool acquired() const { return acquired_; }
    WalkPermit(const WalkPermit &) = delete;
    WalkPermit &operator=(const WalkPermit &) = delete;
private:
    std::shared_ptr<WalkLimiter::State> state_;
    bool acquired_ = false;
};

std::shared_ptr<WalkLimiter::State> global_walk_limiter_state();

class TabCollection {
public:
    TabCollection();
    size_t add_tab(int side, const std::string &id);
    bool remove_tab(int side, const std::string &id);
    bool select_index(int side, size_t idx);
    bool select_id(int side, const std::string &id);
    size_t count(int side) const;
    size_t active_index(int side) const;
    std::string active_id(int side) const;
    std::string id_at(int side, size_t i) const;
    std::vector<std::string> ids(int side) const;
    int index_of_id(int side, const std::string &id) const;
    void set_tabs(int side, std::vector<std::string> ids, int active_idx);

private:
    std::vector<std::vector<std::string>> sides_ { {}, {} };
    size_t active_[2] = { 0, 0 };
};

} // namespace rl
