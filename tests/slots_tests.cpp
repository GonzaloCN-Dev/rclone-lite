#include "rclone.h"
#include "slots.h"
#include "test_assert.h"

#include <windows.h>
#include <process.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace {

unsigned __stdcall exit_thread_holder(void *param)
{
    HANDLE h = CreateMutexW(nullptr, TRUE, L"Local\\RcloneLiteTestAbandonedMutex");
    (void)h;
    ExitThread(0); // leaves the mutex abandoned without releasing it
    return 0;
}

} // namespace

void run_slots_tests()
{
    using namespace rl;

    {
        std::atomic<bool> t1_has{ false };
        std::atomic<bool> t1_done{ false };
        std::atomic<bool> t2_acquired_slot3{ true };
        std::thread t1([&] {
            auto l = acquire_named_mutex(L"Local\\RcloneLiteSlot3", 0);
            t1_has = l.has_value();
            while (!t1_done.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        });
        const auto deadline1 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!t1_has.load() && std::chrono::steady_clock::now() < deadline1)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!t1_has.load()) {
            t1_done = true;
            t1.join();
            test_require(false, "t1 should acquire Slot3 before timeout");
        }
        std::thread t2([&] {
            auto other = acquire_named_mutex(L"Local\\RcloneLiteSlot3", 0);
            t2_acquired_slot3 = other.has_value();
        });
        t2.join();
        test_require(!t2_acquired_slot3.load(), "named mutex held by another thread cannot be acquired with 0 timeout");
        t1_done = true;
        t1.join();
        {
            auto again = acquire_named_mutex(L"Local\\RcloneLiteSlot3", 1000);
            test_require(again.has_value(), "mutex is reacquirable after owning thread releases RAII guard");
        }
    }

    {
        // Real abandoned mutex: a raw Win32 thread exits without releasing its mutex.
        uintptr_t th = _beginthreadex(nullptr, 0, exit_thread_holder, nullptr, 0, nullptr);
        test_require(th != 0, "abandoned-mutex worker thread starts");
        WaitForSingleObject(reinterpret_cast<HANDLE>(th), 3000);
        CloseHandle(reinterpret_cast<HANDLE>(th));
        auto recovered = acquire_named_mutex(L"Local\\RcloneLiteTestAbandonedMutex", 1000);
        test_require(recovered.has_value(), "acquire treats WAIT_ABANDONED as acquired and owns the mutex");
    }

    {
        std::atomic<bool> stop{ false };
        std::atomic<bool> got_slot{ false };
        std::thread holder([&] {
            auto lease = acquire_transfer_slot(4, 1000, nullptr);
            got_slot = lease.has_value();
            while (!stop.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        });
        const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!got_slot.load() && std::chrono::steady_clock::now() < deadline2)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!got_slot.load()) {
            stop = true;
            holder.join();
            test_require(false, "holder should acquire a transfer slot before timeout");
        }
        test_require(transfer_lock_busy(), "transfer_lock_busy() reports busy while another thread holds Slot1");
        stop = true;
        holder.join();
        test_require(!transfer_lock_busy(), "transfer_lock_busy() reports free once slot mutex is released");
    }

    {
        const auto n1 = job_run_mutex_name("job-abc");
        test_require(n1.rfind(L"Local\\RcloneLiteJobRun_", 0) == 0 && n1 == job_run_mutex_name("job-abc") &&
                         n1 != job_run_mutex_name("job-abd"),
                     "job_run_mutex_name is deterministic and unique per job id");
    }
}
