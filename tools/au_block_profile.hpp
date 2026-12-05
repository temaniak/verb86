// Optional diagnostic host only. Sample the calling thread from within the same
// process. The ordinary timing host has neither the sampler nor its markers.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mach/arm/thread_status.h>
#include <thread>

class BlockProfile {
public:
    BlockProfile(const char* path, const char* trace) : target(mach_thread_self()), output(std::string(trace)+".pcs") {
        auto* library = dlopen(path, RTLD_NOLOAD | RTLD_NOW);
        Dl_info info{};
        if (!library || !dladdr(dlsym(library, "Lex480ProbeFactory"), &info))
            throw std::runtime_error("Cannot locate the profiling image");
        base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
        if (const auto* selection = std::getenv("LEX480_PROFILE_RANGE")) {
            if (std::sscanf(selection, "%u-%u", &first, &last) != 2 || last <= first)
                throw std::runtime_error("Invalid profiling frame range");
        }
        worker = std::thread([this] {
            std::vector<Sample> samples;
            samples.reserve(10000);
            unsigned errors = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::microseconds(60));
                const auto before = frame.load(std::memory_order_acquire);
                const bool selected = last ? (before >= first && before < last) :
                    ((before >= 22016 && before < 24832) || (before >= 32512 && before < 41216));
                if (!selected) continue;
                arm_thread_state64_t state{};
                mach_msg_type_number_t size = ARM_THREAD_STATE64_COUNT;
                if (thread_get_state(target, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state), &size)) {
                    ++errors;
                } else if (frame.load(std::memory_order_acquire) == before) {
                    samples.push_back({before,arm_thread_state64_get_pc(state),arm_thread_state64_get_lr(state)});
                }
            }
            std::ofstream file(output);
            file << "frame,pc_from_base,lr_from_base\n";
            for (const auto& entry : samples)
                file << entry.frame << ',' << std::hex << entry.pc - base << ',' << entry.lr - base << std::dec << '\n';
            std::cerr << "Profile samples " << samples.size() << ", failed observations " << errors << '\n';
        });
    }

    ~BlockProfile() {
        stop.store(true,std::memory_order_relaxed);
        worker.join();
        mach_port_deallocate(mach_task_self(),target);
    }

    std::atomic<unsigned> frame{UINT32_MAX};
private:
    struct Sample { unsigned frame; std::uintptr_t pc, lr; };
    thread_t target;
    std::string output;
    std::uintptr_t base{};
    unsigned first = 0, last = 0;
    std::thread worker;
    std::atomic<bool> stop{false};
};
