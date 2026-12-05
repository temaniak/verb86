#pragma once

#include "controller_api.hpp"
#include "larc_parameters.hpp"
#ifdef LEX480_EXTERNAL_ROM
#include "rom_v410.hpp"
#endif
#include <AudioToolbox/AudioToolbox.h>
#include <dispatch/dispatch.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace factory {

struct Preset {
    AUPreset au;
    unsigned board;
    unsigned family;
    unsigned faders;
    std::array<unsigned, 25> words;
};
// Generated from the local 4.10 factory records. The first two entries are
// the original Hall and Delay defaults, with their original AU program IDs.
#include "factory-reverbs.inc"
static_assert(presets.size() <= 256);

inline const Preset* find(SInt32 number) {
    const auto it = std::find_if(presets.begin(), presets.end(),
        [=](const Preset& preset) { return preset.au.presetNumber == number; });
    return it != presets.end() ? &*it : nullptr;
}

// Factory property calls run on the control side. Notify outside the lock
// so hosts can re-read the parameter list or remove their listener.
class Observers {
    struct Entry {
        AudioUnitPropertyID property;
        AudioUnitPropertyListenerProc proc;
        void* context;
    };
    std::mutex guard;
    std::shared_ptr<const std::vector<Entry>> list;
public:
    static bool dependsOnPreset(AudioUnitPropertyID p) {
        return p == kAudioUnitProperty_PresentPreset || p == kAudioUnitProperty_ParameterList ||
               p == kAudioUnitProperty_ParameterClumpName || p == kAudioUnitProperty_ParameterValueStrings ||
               p == kAudioUnitProperty_ParameterInfo || p == kAudioUnitProperty_TailTime;
    }
    OSStatus add(AudioUnitPropertyID p, AudioUnitPropertyListenerProc proc, void* context) {
        if (!proc || !dependsOnPreset(p)) return kAudioUnitErr_InvalidProperty;
        std::lock_guard lock(guard);
        try {
            auto next = list ? std::make_shared<std::vector<Entry>>(*list) : std::make_shared<std::vector<Entry>>();
            next->push_back({p, proc, context});
            list = std::move(next);
        }
        catch (const std::bad_alloc&) { return kAudio_MemFullError; }
        return noErr;
    }
    OSStatus remove(AudioUnitPropertyID p, AudioUnitPropertyListenerProc proc, void* context, bool matchContext) {
        std::lock_guard lock(guard);
        if (!list) return noErr;
        try {
            auto next = std::make_shared<std::vector<Entry>>(*list);
            std::erase_if(*next, [&](const Entry& e) {
                return e.property == p && e.proc == proc && (!matchContext || e.context == context);
            });
            list = std::move(next);
        } catch (const std::bad_alloc&) { return kAudio_MemFullError; }
        return noErr;
    }
    void changed(AudioUnit unit) {
        std::shared_ptr<const std::vector<Entry>> listeners;
        {
            std::lock_guard lock(guard);
            listeners = list;
        }
        if (!listeners) return;
        for (const auto& e : *listeners)
            e.proc(e.context, unit, e.property, kAudioUnitScope_Global,
                   e.property == kAudioUnitProperty_ParameterValueStrings ? larc::program : 0);
    }
};

class Bank {
    struct Change {
        Lex480Controller* engine;
        std::uint64_t token;
        Change* next = nullptr;
        ~Change() { lex480_controller_destroy(engine); }
    };
    std::array<std::atomic<Change*>, 2> pending{};
    std::atomic<Change*> retired{};
    std::array<std::atomic<std::uint64_t>, 2> requested{};
    std::array<std::atomic<std::uint64_t>, 2> sounding{};
    std::array<std::uint64_t, 2> prepared{};
    std::atomic<std::uint64_t> serial{0};
    dispatch_semaphore_t wake = dispatch_semaphore_create(0);
    std::thread loader;
    std::atomic<bool> running{false}, signaled{false};
    std::mutex writer;
    std::array<std::string, presets.size()> paths;
    std::array<std::uint16_t, 1024> rows{}, candidates{};
#ifdef LEX480_DOPPLER_FADERS
    std::array<std::uint16_t, 1024> dopplerRows{}, dopplerCandidates{};
#endif
#ifdef LEX480_MASTERING_LEVELS
    std::array<std::uint16_t, 1024> masteringRows{}, masteringCandidates{};
#endif
    bool initialized = false;

#ifdef LEX480_EXTERNAL_ROM
    std::unique_ptr<lex480::rom::Images> romImages;
    std::mutex requestGuard;
    std::string queuedRomPath;
    std::atomic<lex480::rom::Status> status{lex480::rom::Status::Missing};
    std::atomic<bool> hasRom{false};
    static constexpr auto unprepared = UINT64_MAX;
#endif

    Lex480Controller* load(unsigned index, const lex480::rom::Images* imported = nullptr) const {
        char error[256]{};
        const auto* control = rows.data();
        const auto* fallback = candidates.data();
#ifdef LEX480_DOPPLER_FADERS
        if (presets[index].family == 0x0b) {
            control = dopplerRows.data();
            fallback = dopplerCandidates.data();
        }
#endif
#ifdef LEX480_MASTERING_LEVELS
        if (larc::masteringLevel(presets[index].family).coarse != larc::invalid) {
            control = masteringRows.data();
            fallback = masteringCandidates.data();
        }
#endif
        auto* engine = lex480_controller_create_with_rom(paths[index].c_str(), control, fallback,
                                                        imported, error, sizeof(error));
        if (engine) lex480_controller_set_event_trace(engine, false);
        if (engine && !lex480_controller_prepare_audio(engine)) {
            lex480_controller_destroy(engine);
            return nullptr;
        }
        return engine;
    }

    void reclaim() {
        auto* item = retired.exchange(nullptr, std::memory_order_acquire);
        while (item) {
            auto* next = item->next;
            delete item;
            item = next;
        }
    }

    bool prepare(unsigned board) {
        std::lock_guard lock(writer);
        reclaim();
        const auto token = desired(board);
        if (!initialized || prepared[board] == token) return true;
#ifdef LEX480_EXTERNAL_ROM
        if (!romImages) return true;
#endif
        auto item = std::unique_ptr<Change>(new (std::nothrow) Change{nullptr, token});
        if (item) item->engine = load(index(board, token)
#ifdef LEX480_EXTERNAL_ROM
                                      , romImages.get()
#endif
        );
        if (token != desired(board)) return true;
        if (!item || !item->engine) {
            auto expected = token;
            const auto prior = sounding[board].load(std::memory_order_acquire);
            requested[board].compare_exchange_strong(expected, prior);
            prepared[board] = prior;
            return false;
        }
        delete pending[board].exchange(item.release(), std::memory_order_acq_rel);
        prepared[board] = token;
        return true;
    }

#ifdef LEX480_EXTERNAL_ROM
    void importRequestedRom() {
        std::string path;
        {
            std::lock_guard lock(requestGuard);
            path = std::exchange(queuedRomPath, {});
        }
        if (path.empty()) return;
        using lex480::rom::Status;
        try {
            auto imported = lex480::rom::read(path);
            if (!imported) { status.store(Status::Invalid); return; }
            std::lock_guard lock(writer);
            std::array<std::unique_ptr<Change>, 2> fresh;
            if (!romImages) {
                for (unsigned i = 0; i < fresh.size(); ++i) {
                    const auto token = desired(i);
                    fresh[i] = std::make_unique<Change>(nullptr, token);
                    fresh[i]->engine = load(index(i, token), imported.get());
                    if (!fresh[i]->engine) { status.store(Status::CacheError); return; }
                }
            }
            if (!lex480::rom::rememberPath(path)) { status.store(Status::SaveError); return; }
            romImages = std::move(imported);
            for (unsigned i = 0; i < fresh.size(); ++i) {
                if (!fresh[i]) continue;
                prepared[i] = fresh[i]->token;
                delete pending[i].exchange(fresh[i].release(), std::memory_order_acq_rel);
            }
            hasRom.store(true, std::memory_order_release);
            status.store(Status::Ready, std::memory_order_release);
        } catch (const std::exception&) {
            status.store(Status::CacheError, std::memory_order_release);
        }
    }
#endif

    void wakeLoader() noexcept {
        if (running.load(std::memory_order_acquire) && !signaled.exchange(true, std::memory_order_acq_rel))
            dispatch_semaphore_signal(wake);
    }

public:
    ~Bank() { if (wake) dispatch_release(wake); }
    static unsigned index(unsigned board, std::uint64_t token) { return token ? token & 255 : board; }
    static bool hasFader(const larc::Control& control, std::uint64_t token) {
        const auto& preset = presets[index(control.board, token)];
        return preset.family == control.family && (preset.faders & (1u << control.index));
    }
    std::uint64_t desired(unsigned board) const { return requested[board].load(std::memory_order_acquire); }
#ifdef LEX480_EXTERNAL_ROM
    bool started() const { return running.load(std::memory_order_acquire); }
    bool romReady() const { return hasRom.load(std::memory_order_acquire); }
    lex480::rom::Status romStatus() const { return status.load(std::memory_order_acquire); }
    bool requestRom(std::string path) {
        std::lock_guard lock(requestGuard);
        if (path.empty() || romStatus() == lex480::rom::Status::Loading) return false;
        queuedRomPath = std::move(path);
        status.store(lex480::rom::Status::Loading, std::memory_order_release);
        wakeLoader();
        return true;
    }
#endif

    template<typename Boards>
    bool initialize(const std::filesystem::path& resources, Boards& boards, Observers& observers, AudioUnit owner) {
        std::lock_guard lock(writer);
        std::ifstream config(resources / "prepared-paths.txt");
        std::ifstream prom(resources / "experimental-proms.bin", std::ios::binary);
        if (!wake || !prom.read(reinterpret_cast<char*>(rows.data()), sizeof(rows)) ||
            !prom.read(reinterpret_cast<char*>(candidates.data()), sizeof(candidates))) return false;
#ifdef LEX480_DOPPLER_FADERS
        std::ifstream dopplerProm(resources / "doppler-experimental-proms.bin", std::ios::binary);
        if (!dopplerProm.read(reinterpret_cast<char*>(dopplerRows.data()), sizeof(dopplerRows)) ||
            !dopplerProm.read(reinterpret_cast<char*>(dopplerCandidates.data()), sizeof(dopplerCandidates)) ||
            dopplerProm.peek() != std::char_traits<char>::eof()) return false;
#endif
#ifdef LEX480_MASTERING_LEVELS
        std::ifstream masteringProm(resources / "mastering-experimental-proms.bin", std::ios::binary);
        if (!masteringProm.read(reinterpret_cast<char*>(masteringRows.data()), sizeof(masteringRows)) ||
            !masteringProm.read(reinterpret_cast<char*>(masteringCandidates.data()), sizeof(masteringCandidates)) ||
            masteringProm.peek() != std::char_traits<char>::eof()) return false;
#endif
        for (auto& path : paths) {
            if (!std::getline(config, path) || path.empty()) return false;
            if (std::filesystem::path(path).is_relative()) path = (resources / path).string();
        }
#ifdef LEX480_EXTERNAL_ROM
        const auto selected = lex480::rom::selectedPath();
        romImages = lex480::rom::read(selected);
        hasRom.store(romImages != nullptr, std::memory_order_release);
        if (romStatus() != lex480::rom::Status::Loading) {
            using lex480::rom::Status;
            status.store(romImages ? Status::Ready : selected.empty() ? Status::Missing : Status::Invalid);
        }
#endif
        for (unsigned i = 0; i < boards.size(); ++i) {
            auto& board = boards[i];
            board.token = desired(i);
#ifdef LEX480_EXTERNAL_ROM
            prepared[i] = unprepared;
            if (!romImages) continue;
            board.engine = load(index(i, board.token), romImages.get());
#else
            board.engine = load(index(i, board.token));
#endif
            if (!board.engine) return false;
            prepared[i] = board.token;
            sounding[i].store(board.token, std::memory_order_release);
        }
        initialized = true;
        running.store(true, std::memory_order_release);
        loader = std::thread([this, &observers, owner] {
            for (;;) {
                dispatch_semaphore_wait(wake, DISPATCH_TIME_FOREVER);
                signaled.store(false, std::memory_order_release);
                if (!running.load(std::memory_order_acquire)) return;
#ifdef LEX480_EXTERNAL_ROM
                importRequestedRom();
#endif
                for (unsigned i = 0; i < pending.size(); ++i) prepare(i);
                observers.changed(owner);
            }
        });
        // A parameter may have changed concurrently with Initialize.
#ifdef LEX480_EXTERNAL_ROM
        if (romStatus() == lex480::rom::Status::Loading ||
            (romImages && (desired(0) != prepared[0] || desired(1) != prepared[1]))) wakeLoader();
#else
        if (desired(0) != prepared[0] || desired(1) != prepared[1]) wakeLoader();
#endif
        return true;
    }

    void stop() {
        running.store(false, std::memory_order_release);
        if (loader.joinable()) {
            dispatch_semaphore_signal(wake);
            loader.join();
        }
        signaled.store(false, std::memory_order_release);
        std::lock_guard lock(writer);
        initialized = false;
        for (auto& slot : pending) delete slot.exchange(nullptr);
        reclaim();
    }

    // The RT entry only publishes an index and signals the control worker.
    // Resident Hall/Delay states are still selectable at the exact sample.
    bool select(unsigned position, std::atomic<std::uint64_t>& selectedBoard,
                bool controlThread, bool resetFactory, Observers& observers, AudioUnit owner) {
        const unsigned board = presets[position].board;
        auto token = desired(board);
        bool newState = false;
        while (resetFactory || index(board, token) != position) {
            const auto next = (1 + serial.fetch_add(1, std::memory_order_relaxed)) << 8 | position;
            if (requested[board].compare_exchange_weak(token, next, std::memory_order_acq_rel)) {
                newState = true;
                break;
            }
        }
        const bool changedBoard = selectedBoard.exchange(board, std::memory_order_acq_rel) != board;
        if (!newState && !changedBoard) return true;
        if (controlThread) {
            const bool ok = prepare(board);
            observers.changed(owner);
            return ok;
        }
        wakeLoader();
        return true;
    }

    // Single render consumer. The new owner publishes the outgoing engine
    // for destruction on the next property call or uninitialization.
    bool adopt(unsigned board, Lex480Controller*& engine, std::uint64_t& token) noexcept {
        auto* item = pending[board].exchange(nullptr, std::memory_order_acq_rel);
        if (!item) return false;
        const bool current = item->token == desired(board);
        if (current) {
            std::swap(engine, item->engine);
            token = item->token;
            sounding[board].store(token, std::memory_order_release);
        }
        item->next = retired.load(std::memory_order_relaxed);
        while (!retired.compare_exchange_strong(item->next, item, std::memory_order_release,
                                               std::memory_order_relaxed)) {}
        return current;
    }
};
static_assert(std::atomic<void*>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free);

} // namespace factory
