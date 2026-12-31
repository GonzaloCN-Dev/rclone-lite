#include "queue.h"
#include "test_assert.h"

void run_queue_tests()
{
    using namespace rl;

    test_require(priority_for_trigger("manual") == kPrioManual &&
                     priority_for_trigger("preview") == kPrioManual &&
                     priority_for_trigger("scheduled") == kPrioScheduled,
                 "priority_for_trigger maps manual/preview/scheduled correctly");

    {
        QueueScheduler qs;
        qs.enqueue({ "t1", kPrioManual, "a", 0 });
        qs.enqueue({ "t2", kPrioManual, "b", 0 });
        qs.enqueue({ "t3", kPrioManual, "c", 0 });
        qs.enqueue({ "t4", kPrioManual, "d", 0 });
        auto sel = qs.select_dispatchable(2);
        test_require(sel.size() == 2 && sel[0] == "t1" && sel[1] == "t2",
                     "FIFO order respected up to max_running=2");
        test_require(qs.size() == 4, "select_dispatchable is non-destructive (caller pops)");
    }

    {
        QueueScheduler qs;
        qs.enqueue({ "low", kPrioLow, "l", 0 });
        qs.enqueue({ "sched", kPrioScheduled, "s", 0 });
        qs.enqueue({ "high", kPrioManual, "h", 0 });
        auto sel = qs.select_dispatchable(1);
        test_require(sel.size() == 1 && sel[0] == "high", "higher priority jumps queue over earlier low-priority");
        auto all = qs.pending_ids();
        test_require(all.size() == 3 && all[0] == "high" && all[1] == "sched" && all[2] == "low",
                     "pending_ids returns priority-ordered list");

        qs.set_paused(true);
        test_require(qs.paused() && qs.select_dispatchable(10).empty() && qs.size() == 3,
                     "paused queue dispatches nothing but retains pending items");
        qs.set_paused(false);
        test_require(!qs.select_dispatchable(10).empty(), "unpausing resumes dispatch");
    }

    {
        QueueScheduler qs;
        qs.set_running({ { "r1", "gdrive:docs" } });
        qs.enqueue({ "sub", kPrioManual, QueueScheduler::conflict_key_for("gdrive:docs/subcarpeta/"), 0 });
        qs.enqueue({ "exact", kPrioManual, QueueScheduler::conflict_key_for("gdrive:docs"), 0 });
        qs.enqueue({ "other", kPrioManual, QueueScheduler::conflict_key_for("gdrive:otros"), 0 });
        qs.enqueue({ "drive_other", kPrioManual, QueueScheduler::conflict_key_for("gdrive2:docs"), 0 });
        auto sel = qs.select_dispatchable(10);
        test_require(sel.size() == 2 && sel[0] == "other" && sel[1] == "drive_other",
                     "destination prefix collisions with running tasks are held back");
    }

    {
        QueueScheduler qs;
        qs.enqueue({ "a", kPrioManual, QueueScheduler::conflict_key_for("drive:root"), 0 });
        qs.enqueue({ "a_sub", kPrioManual, QueueScheduler::conflict_key_for("drive:root/child"), 0 });
        qs.enqueue({ "b", kPrioManual, QueueScheduler::conflict_key_for("drive:root2"), 0 });
        auto sel = qs.select_dispatchable(10);
        test_require(sel.size() == 2 && sel[0] == "a" && sel[1] == "b",
                     "pending tasks colliding with an earlier pick in the same batch are not both chosen");
        test_require(!QueueScheduler::keys_conflict("drive:root2", "drive:root"),
                     "sibling name prefix root2 is not confused with child path of root");

        // Remote root collides with any folder on same remote.
        test_require(QueueScheduler::keys_conflict(QueueScheduler::conflict_key_for("gdrive:"),
                                                 QueueScheduler::conflict_key_for("gdrive:algo")),
                     "remote root key conflicts with subpaths on that remote");
        test_require(!QueueScheduler::keys_conflict(QueueScheduler::conflict_key_for("gdrive:"),
                                                  QueueScheduler::conflict_key_for("otro:algo")),
                     "different remote root does not collide");

        qs.remove("b");
        qs.remove("a");
        qs.enqueue({ "a", kPrioManual, "x", 0 });
        auto ids = qs.pending_ids();
        test_require(ids.size() == 2, "remove and re-enqueue keeps unique entries without ghost duplicates");
    }

    {
        QueueScheduler qs;
        qs.enqueue({ "dup", kPrioLow, "k1", 0 });
        qs.enqueue({ "dup", kPrioManual, "k2", 0 });
        test_require(qs.size() == 1 && qs.pending_ids()[0] == "dup", "enqueueing same id twice replaces instead of duplicating");
        qs.clear();
        test_require(qs.size() == 0, "clear empties scheduler");
    }
}
