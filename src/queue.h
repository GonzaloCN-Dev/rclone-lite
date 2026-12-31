#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rl {

constexpr int kPrioLow = 1;        // maintenance / background watchers
constexpr int kPrioScheduled = 2;  // scheduled jobs
constexpr int kPrioManual = 3;     // interactive user actions and previews

struct QueueEntry {
    std::string id;
    int priority = kPrioScheduled;
    std::vector<std::string> conflict_keys;
    uint64_t seq = 0;
};

struct RunningEntry {
    std::string id;
    std::vector<std::string> conflict_keys;
};

class QueueScheduler {
public:
    void enqueue(QueueEntry e);
    bool remove(const std::string &id);
    void clear();
    void set_paused(bool paused);
    bool paused() const;
    size_t size() const;
    void set_running(std::vector<RunningEntry> running);

    // Picks up to (max_running - running_count) entries ordered by priority desc, seq asc,
    // skipping paused scheduler or conflict keys colliding with running tasks or earlier picks.
    std::vector<std::string> select_dispatchable(int max_running) const;
    std::vector<std::string> pending_ids() const;

    static std::string conflict_key_for(const std::string &dst);
    static bool keys_conflict(const std::string &a, const std::string &b);

private:
    std::vector<QueueEntry> items_;
    std::vector<RunningEntry> running_;
    bool paused_ = false;
    uint64_t next_seq_ = 1;
};

int priority_for_trigger(const std::string &trigger);

} // namespace rl
