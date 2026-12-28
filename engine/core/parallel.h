#pragma once

#include "core/jobs.h"

#include "TaskScheduler.h"

#include <cstdint>

namespace fx::jobs {

// f(first, end) over [0, count) by several threads, at least `atOnce` each (fewer: by this one alone), and waits
// for them. (No long job is taken on meanwhile.)
template <class F>
void forRanges(uint32_t count, uint32_t atOnce, const F& f)
{
    if (count <= atOnce) {
        if (count)
            f(0u, count);
        return;
    }
    enki::TaskSet task(count, [&f](enki::TaskSetPartition range, uint32_t) { f(range.start, range.end); });
    task.m_MinRange = atOnce;
    scheduler().AddTaskSetToPipe(&task);
    scheduler().WaitforTask(&task, enki::TASK_PRIORITY_HIGH);
}

}  // namespace fx::jobs
