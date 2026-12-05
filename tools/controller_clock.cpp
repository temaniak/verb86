// Native timed test host. The audio core receives the same PCM and events as
// the reference runs, without Python timers or file activity between blocks.
#include "controller_api.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread/qos.h>
#include <thread>

namespace {

using Render = int (*)(Lex480Controller*, const std::uint32_t*, std::int32_t*, unsigned,
                       const Lex480Edit*, unsigned, Lex480Metrics*);

struct BlockTiming {
    std::uint64_t elapsedNanos;
    std::uint64_t cpuNanos;
    std::uint64_t wakeNanos;
    std::uint64_t scheduledNanos;
    Lex480Metrics core;
};

std::uint64_t threadNanos() {
    timespec stamp{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &stamp);
    return std::uint64_t{1000000000} * stamp.tv_sec + stamp.tv_nsec;
}

int run(Render render, Lex480Controller* engine, const std::uint32_t* input, unsigned frames,
        const Lex480Edit* edits, unsigned editCount, std::int32_t* output,
        unsigned blockSize, unsigned policy, BlockTiming* times) {
    if (policy == 1 && pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) != 0)
        return -3;
    mach_timebase_info_data_t clock{};
    if (mach_timebase_info(&clock) != KERN_SUCCESS || clock.numer == 0 || clock.denom == 0)
        return -3;
    const auto toNanos = [&](std::uint64_t ticks) { return ticks * clock.numer / clock.denom; };
    const auto toTicks = [&](std::uint64_t nanos) { return nanos * clock.denom / clock.numer; };
    if (policy == 2) {
        const auto period = static_cast<std::uint32_t>(toTicks(std::uint64_t{blockSize} * 1'000'000'000 / 48'000));
        thread_time_constraint_policy_data_t constraints{period, period * 2 / 3, period, TRUE};
        const auto thread = mach_thread_self();
        const auto status = thread_policy_set(thread, THREAD_TIME_CONSTRAINT_POLICY,
            reinterpret_cast<thread_policy_t>(&constraints), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        mach_port_deallocate(mach_task_self(), thread);
        if (status != KERN_SUCCESS) return -4;
    }
    const auto origin = mach_absolute_time() + toTicks(2'000'000);
    unsigned nextEdit = 0, delivered = 0;
    for (unsigned frame = 0; frame < frames; frame += blockSize) {
        const unsigned count = std::min(frames - frame, blockSize);
        std::array<Lex480Edit, 16> local{};
        unsigned size = 0;
        while (nextEdit < editCount && edits[nextEdit].offset < frame + count) {
            if (size == local.size() || edits[nextEdit].offset < frame) return -2;
            local[size] = edits[nextEdit++];
            local[size++].offset -= frame;
        }
        const auto scheduled = origin + toTicks(std::uint64_t{frame} * 1'000'000'000 / 48'000);
        while (mach_absolute_time() < scheduled)
            if (mach_wait_until(scheduled) != KERN_SUCCESS) return -3;
        auto& timing = times[frame / blockSize];
        timing = {};
        const auto started = mach_absolute_time();
        const auto cpuStart = threadNanos();
        const int written = render(engine, input + 2 * frame, output + 2 * delivered, count,
                                   local.data(), size, &timing.core);
        const auto ended = mach_absolute_time();
        timing.cpuNanos = threadNanos() - cpuStart;
        timing.elapsedNanos = toNanos(ended - started);
        timing.wakeNanos = toNanos(started - scheduled);
        timing.scheduledNanos = toNanos(ended - scheduled);
        if (written < 0) return written;
        if (static_cast<unsigned>(written) > count) return -2;
        delivered += written;
    }
    const std::uint32_t silence[2]{};
    const int flushed = render(engine, silence, output + 2 * delivered, 1, nullptr, 0, nullptr);
    if (flushed < 0) return flushed;
    return static_cast<int>(delivered) + flushed;
}

} // namespace

extern "C" int lex480_clock_run(Render render, Lex480Controller* engine, const std::uint32_t* input, unsigned frames,
                                const Lex480Edit* edits, unsigned editCount, std::int32_t* output,
                                unsigned blockSize, unsigned policy, BlockTiming* times) {
    if (!render || !engine || !input || !output || !times || frames == 0 || blockSize == 0 || blockSize > 512 ||
        (editCount && !edits)) return -2;
    int result = -3;
    try {
        std::thread worker([&] {
            result = run(render, engine, input, frames, edits, editCount, output, blockSize, policy, times);
        });
        worker.join();
    } catch (...) {
        return -3;
    }
    return result;
}
