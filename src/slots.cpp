#include "slots.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <thread>

namespace rl {

namespace {

bool is_acquired(DWORD w)
{
    return w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
}

} // namespace

NamedMutexLock::~NamedMutexLock()
{
    release();
}

NamedMutexLock::NamedMutexLock(NamedMutexLock &&other) noexcept
    : handle_(other.handle_), owned_(other.owned_)
{
    other.handle_ = nullptr;
    other.owned_ = false;
}

NamedMutexLock &NamedMutexLock::operator=(NamedMutexLock &&other) noexcept
{
    if (this != &other) {
        release();
        handle_ = other.handle_;
        owned_ = other.owned_;
        other.handle_ = nullptr;
        other.owned_ = false;
    }
    return *this;
}

void NamedMutexLock::release()
{
    if (handle_ && owned_)
        ReleaseMutex(static_cast<HANDLE>(handle_));
    if (handle_)
        CloseHandle(static_cast<HANDLE>(handle_));
    handle_ = nullptr;
    owned_ = false;
}

std::optional<NamedMutexLock> acquire_named_mutex(const std::wstring &name, int timeout_ms)
{
    if (name.empty())
        return std::nullopt;
    HANDLE h = CreateMutexW(nullptr, FALSE, name.c_str());
    if (!h)
        return std::nullopt;
    DWORD r = WaitForSingleObject(h, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
    if (!is_acquired(r)) {
        CloseHandle(h);
        return std::nullopt;
    }
    NamedMutexLock lock;
    lock.handle_ = h;
    lock.owned_ = true;
    return lock;
}

std::optional<NamedMutexLock> acquire_transfer_slot(int max_parallel, int timeout_ms,
                                                    const std::atomic<bool> *cancel)
{
    max_parallel = std::max(1, std::min(16, max_parallel));
    const auto deadline = timeout_ms < 0 ? (std::chrono::steady_clock::time_point::max)()
                                         : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (cancel && cancel->load())
            return std::nullopt;
        for (int i = 1; i <= max_parallel; ++i) {
            auto lock = acquire_named_mutex(L"Local\\RcloneLiteSlot" + std::to_wstring(i), 0);
            if (lock)
                return lock;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

bool any_transfer_slot_busy()
{
    bool all_free = true;
    for (int i = 1; i <= 16; ++i) {
        auto lock = acquire_named_mutex(L"Local\\RcloneLiteSlot" + std::to_wstring(i), 0);
        if (!lock) {
            all_free = false;
            break;
        }
        // lock destructor releases immediately; if this thread already owned it via a nested acquire,
        // ReleaseMutex decrements one recursion level leaving ownership intact.
    }
    return !all_free;
}

std::wstring job_run_mutex_name(const std::string &job_id)
{
    uint64_t h = 14695981039346656037ULL; // FNV-1a 64
    for (unsigned char c : job_id) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    wchar_t hex[17];
    swprintf(hex, 17, L"%016llx", static_cast<unsigned long long>(h));
    return L"Local\\RcloneLiteJobRun_" + std::wstring(hex);
}

std::wstring store_lock_mutex_name()
{
    return L"Local\\RcloneLiteStoreLock";
}

} // namespace rl
