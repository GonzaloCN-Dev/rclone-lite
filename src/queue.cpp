#include "queue.h"

#include <algorithm>

namespace rl {

namespace {

std::vector<const QueueEntry *> sorted_items(const std::vector<QueueEntry> &items)
{
    std::vector<const QueueEntry *> out;
    out.reserve(items.size());
    for (const auto &i : items)
        out.push_back(&i);
    std::sort(out.begin(), out.end(), [](const QueueEntry *a, const QueueEntry *b) {
        if (a->priority != b->priority)
            return a->priority > b->priority;
        return a->seq < b->seq;
    });
    return out;
}

bool prefix_matches(const std::string &prefix_key, const std::string &full_key)
{
    if (prefix_key.size() >= full_key.size())
        return false;
    if (full_key.compare(0, prefix_key.size(), prefix_key) != 0)
        return false;
    const char last = prefix_key.back();
    return last == ':' || last == '/' || full_key[prefix_key.size()] == '/';
}

} // namespace

void QueueScheduler::enqueue(QueueEntry e)
{
    if (e.id.empty())
        return;
    for (auto &existing : items_)
        if (existing.id == e.id) {
            existing.priority = e.priority;
            existing.conflict_keys = std::move(e.conflict_keys);
            return;
        }
    e.seq = next_seq_++;
    items_.push_back(std::move(e));
}

bool QueueScheduler::remove(const std::string &id)
{
    const size_t before = items_.size();
    items_.erase(std::remove_if(items_.begin(), items_.end(), [&](const QueueEntry &e) { return e.id == id; }),
                 items_.end());
    return items_.size() != before;
}

void QueueScheduler::clear()
{
    items_.clear();
}

void QueueScheduler::set_paused(bool paused)
{
    paused_ = paused;
}

bool QueueScheduler::paused() const
{
    return paused_;
}

size_t QueueScheduler::size() const
{
    return items_.size();
}

void QueueScheduler::set_running(std::vector<RunningEntry> running)
{
    running_ = std::move(running);
}

std::vector<std::string> QueueScheduler::select_dispatchable(int max_running) const
{
    std::vector<std::string> result;
    const int room = max_running - static_cast<int>(running_.size());
    if (paused_ || room <= 0)
        return result;

    std::vector<std::string> used_keys;
    for (const auto &r : running_)
        for (const auto &k : r.conflict_keys)
            if (!k.empty())
                used_keys.push_back(k);

    for (const QueueEntry *e : sorted_items(items_)) {
        if (static_cast<int>(result.size()) >= room)
            break;
        bool conflict = false;
        for (const auto &ck : e->conflict_keys) {
            if (ck.empty())
                continue;
            for (const auto &uk : used_keys)
                if (keys_conflict(ck, uk)) {
                    conflict = true;
                    break;
                }
            if (conflict)
                break;
        }
        if (conflict)
            continue;
        result.push_back(e->id);
        for (const auto &ck : e->conflict_keys)
            if (!ck.empty())
                used_keys.push_back(ck);
    }
    return result;
}

std::vector<std::string> QueueScheduler::pending_ids() const
{
    std::vector<std::string> out;
    for (const QueueEntry *e : sorted_items(items_))
        out.push_back(e->id);
    return out;
}

std::string QueueScheduler::conflict_key_for(const std::string &dst)
{
    std::string s = dst;
    std::replace(s.begin(), s.end(), '\\', '/');
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    while (s.size() > 1 && s.back() == '/' && s[s.size() - 2] != ':')
        s.pop_back();
    while (s.size() > 2 && s.back() == '/')
        s.pop_back();
    return s;
}

bool QueueScheduler::keys_conflict(const std::string &a, const std::string &b)
{
    if (a.empty() || b.empty())
        return false;
    if (a == b)
        return true;
    return prefix_matches(a, b) || prefix_matches(b, a);
}

int priority_for_trigger(const std::string &trigger)
{
    if (trigger == "manual" || trigger == "preview")
        return kPrioManual;
    return kPrioScheduled;
}

} // namespace rl
