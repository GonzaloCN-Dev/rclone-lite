#pragma once

#include <atomic>
#include <optional>
#include <string>

namespace rl {

// RAII wrapper for a named Win32 mutex. Only the owning thread may release it (held on the acquiring thread).
class NamedMutexLock {
public:
    NamedMutexLock() = default;
    ~NamedMutexLock();
    NamedMutexLock(const NamedMutexLock &) = delete;
    NamedMutexLock &operator=(const NamedMutexLock &) = delete;
    NamedMutexLock(NamedMutexLock &&other) noexcept;
    NamedMutexLock &operator=(NamedMutexLock &&other) noexcept;

    bool valid() const { return handle_ != nullptr && owned_; }
    void release();

private:
    friend std::optional<NamedMutexLock> acquire_named_mutex(const std::wstring &, int);
    void *handle_ = nullptr;
    bool owned_ = false;
};

// timeout_ms: 0 = non-blocking probe, >0 waits up to that long. Recovers abandoned mutexes.
std::optional<NamedMutexLock> acquire_named_mutex(const std::wstring &name, int timeout_ms);

// Acquires one of Local\RcloneLiteSlot1..Slot<max_parallel> (clamped to 1..16), retrying until timeout_ms (-1 = infinite).
std::optional<NamedMutexLock> acquire_transfer_slot(int max_parallel, int timeout_ms,
                                                    const std::atomic<bool> *cancel);

// True if any of Slot1..Slot16 is currently held by another thread/process (or held overall).
bool any_transfer_slot_busy();

std::wstring job_run_mutex_name(const std::string &job_id);
std::wstring store_lock_mutex_name();

} // namespace rl
