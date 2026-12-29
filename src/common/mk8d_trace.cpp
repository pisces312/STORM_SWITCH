// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <android/log.h>
#include <fmt/format.h>
#include <unistd.h>

#include "common/mk8d_trace.h"

namespace Common::Mk8dTrace {
namespace {

constexpr size_t MaxThreads = 128;
constexpr size_t CoreCount = 4;
constexpr size_t FaultSlotCount = CoreCount * 2;
constexpr u64 SlowLockUs = 5'000;
constexpr u64 SlowWorkUs = 50'000;
constexpr unsigned SlowLinesPerGroup = 2;
constexpr char LogTag[] = "StormMK8D";

struct EventInfo {
    const char* group;
    const char* name;
    u64 slow_us;
};

constexpr std::array Events{
    EventInfo{"cpu", "reschedule", 0},
    EventInfo{"cpu", "guest_run", 0},
    EventInfo{"cpu", "exit_guard", SlowLockUs},
    EventInfo{"cpu", "irq_guard", SlowLockUs},
    EventInfo{"cpu", "irq_hold", SlowLockUs},
    EventInfo{"nce", "context_lock", SlowLockUs},
    EventInfo{"nce", "param_lock", SlowLockUs},
    EventInfo{"nce", "signal", SlowLockUs},
    EventInfo{"audio", "dispatch", SlowWorkUs},
    EventInfo{"audio", "handler", 0},
    EventInfo{"audio", "reply", SlowWorkUs},
    EventInfo{"gpu", "enqueue", 0},
    EventInfo{"gpu", "submit", SlowWorkUs},
    EventInfo{"gpu", "complete", 0},
    EventInfo{"gpu", "present_call", SlowWorkUs},
    EventInfo{"gpu", "wfi", 0},
    EventInfo{"gpu", "query_not_ready", 0},
    EventInfo{"host1x", "cdma_enqueue", 0},
    EventInfo{"host1x", "cdma", SlowWorkUs},
    EventInfo{"host1x", "syncpt_inc", 0},
    EventInfo{"host1x", "syncpt_wait", SlowWorkUs},
};
static_assert(Events.size() == static_cast<size_t>(Event::Count));
static_assert(std::atomic<u64>::is_always_lock_free);

u64 NowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Sample {
    u64 sequence{};
    u64 start_us{};
    u64 duration_us{};
    u64 first{};
    u64 second{};
    u64 third{};
    s64 result{};
};

// Each record has one producer. The sampler can skip a snapshot if that thread is publishing it.
struct PublishedSample {
    std::atomic<u64> version{};
    std::atomic<u64> sequence{};
    std::atomic<u64> start_us{};
    std::atomic<u64> duration_us{};
    std::atomic<u64> first{};
    std::atomic<u64> second{};
    std::atomic<u64> third{};
    std::atomic<s64> result{};

    void Write(const Sample& sample) {
        version.fetch_add(1, std::memory_order_acq_rel);
        sequence.store(sample.sequence, std::memory_order_relaxed);
        start_us.store(sample.start_us, std::memory_order_relaxed);
        duration_us.store(sample.duration_us, std::memory_order_relaxed);
        first.store(sample.first, std::memory_order_relaxed);
        second.store(sample.second, std::memory_order_relaxed);
        third.store(sample.third, std::memory_order_relaxed);
        result.store(sample.result, std::memory_order_relaxed);
        version.fetch_add(1, std::memory_order_release);
    }

    bool Read(Sample& sample) const {
        const u64 before = version.load(std::memory_order_acquire);
        if (before % 2 != 0) {
            return false;
        }
        sample = {sequence.load(std::memory_order_relaxed),
                  start_us.load(std::memory_order_relaxed),
                  duration_us.load(std::memory_order_relaxed),
                  first.load(std::memory_order_relaxed),
                  second.load(std::memory_order_relaxed),
                  third.load(std::memory_order_relaxed),
                  result.load(std::memory_order_relaxed)};
        std::atomic_thread_fence(std::memory_order_acquire);
        return before == version.load(std::memory_order_relaxed);
    }
};

} // namespace

struct EventStats {
    std::atomic<u64> started{};
    std::atomic<u64> finished{};
    std::atomic<u64> last_finish_us{};
    std::atomic<s64> last_result{};
    std::atomic<u64> slow_count{};
    PublishedSample latest;
    PublishedSample slow;

    void Finish(const Sample& sample, u64 end_us, bool exceeded_threshold) {
        if (exceeded_threshold || sample.result < 0) {
            slow.Write(sample);
            slow_count.fetch_add(1, std::memory_order_release);
        }
        last_result.store(sample.result, std::memory_order_relaxed);
        last_finish_us.store(end_us, std::memory_order_relaxed);
        finished.fetch_add(1, std::memory_order_release);
    }

    void Reset() {
        started.store(0, std::memory_order_relaxed);
        finished.store(0, std::memory_order_relaxed);
        last_finish_us.store(0, std::memory_order_relaxed);
        last_result.store(0, std::memory_order_relaxed);
        slow_count.store(0, std::memory_order_relaxed);
        latest.Write({});
        slow.Write({});
    }
};

namespace {

struct Lane {
    std::atomic<int> tid{};
    std::array<EventStats, Events.size()> events;
};

struct CoreProgress {
    std::atomic<u64> entered{};
    std::atomic<u64> returned{};
};

enum class SlotState : u8 { Empty, Writing, Ready, Reading };

template <typename T>
struct TraceSlot {
    std::atomic<SlotState> state{};
    std::atomic<u64> count{};
    T sample{};
    u64 sample_us{};

    void Record(const T& value, bool keep_latest = false) noexcept {
        count.fetch_add(1, std::memory_order_relaxed);
        auto expected = state.load(std::memory_order_relaxed);
        if ((expected != SlotState::Empty && !(keep_latest && expected == SlotState::Ready)) ||
            !state.compare_exchange_strong(expected, SlotState::Writing,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            return;
        }
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        sample_us = static_cast<u64>(now.tv_sec) * 1'000'000 + now.tv_nsec / 1'000;
        sample = value;
        state.store(SlotState::Ready, std::memory_order_release);
    }

    bool Take(T& value, u64& time) noexcept {
        auto expected = SlotState::Ready;
        if (state.load(std::memory_order_relaxed) != expected ||
            !state.compare_exchange_strong(expected, SlotState::Reading,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            return false;
        }
        value = sample;
        time = sample_us;
        state.store(SlotState::Empty, std::memory_order_release);
        return true;
    }

    void Reset() noexcept {
        state.store(SlotState::Empty, std::memory_order_relaxed);
        count.store(0, std::memory_order_relaxed);
    }
};

static_assert(std::atomic<SlotState>::is_always_lock_free);

struct HostFaultMapping {
    u64 start{};
    u64 end{};
    u64 offset{};
    char permissions[5]{};
};

// Reserve separate slots so a write sample cannot hide a subsequent repeat-limit exit.
std::array<TraceSlot<NcePermissionFault>, FaultSlotCount> fault_slots;
std::array<TraceSlot<NceFlowSample>, static_cast<size_t>(NceFlowKind::Count)> flow_slots;
std::array<TraceSlot<NceFrameSample>, static_cast<size_t>(NceFrameEvent::Count)> frame_slots;

std::array<HostFaultMapping, FaultSlotCount> ReadHostFaultMappings(
    const std::array<bool, FaultSlotCount>& active,
    const std::array<NcePermissionFault, FaultSlotCount>& faults) {
    std::array<HostFaultMapping, FaultSlotCount> mappings{};
    std::FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) {
        return mappings;
    }

    char line[512];
    while (std::fgets(line, sizeof(line), maps)) {
        HostFaultMapping region;
        if (std::sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64, &region.start, &region.end,
                        region.permissions, &region.offset) != 4) {
            continue;
        }

        for (size_t index = 0; index < faults.size(); ++index) {
            const u64 address = faults[index].host_address & 0x00ff'ffff'ffff'ffff;
            if (active[index] && address >= region.start && address < region.end) {
                mappings[index] = region;
            }
        }
    }
    std::fclose(maps);
    return mappings;
}

std::array<Lane, MaxThreads> lanes;
std::array<CoreProgress, CoreCount> cores;
std::atomic<size_t> lane_count{};
std::atomic<u64> active_session{};
u64 session_number{};
std::jthread sampler;
thread_local u64 audio_dispatch_sequence{};

EventStats* GetStats(Event event) {
    const u64 session = active_session.load(std::memory_order_acquire);
    if (session == 0) {
        return nullptr;
    }

    struct ThreadLane {
        u64 session{};
        Lane* lane{};
    };
    thread_local ThreadLane local;
    if (local.session != session) {
        const size_t index = lane_count.fetch_add(1, std::memory_order_relaxed);
        local = {session, index < lanes.size() ? &lanes[index] : nullptr};
        if (local.lane) {
            local.lane->tid.store(gettid(), std::memory_order_release);
        }
    }
    return local.lane ? &local.lane->events[static_cast<size_t>(event)] : nullptr;
}

void Log(const std::string& line) {
    __android_log_write(ANDROID_LOG_INFO, LogTag, line.c_str());
}

struct Observer {
    u64 session;
    const void* guest_process;
    GuestFaultPageQuery query_guest_page;
    std::array<u64, FaultSlotCount> last_fault_count{};
    std::array<u64, flow_slots.size()> last_flow_count{};
    std::array<u64, Events.size()> last_started{};
    std::array<u64, Events.size()> last_finished{};
    std::array<std::array<u64, Events.size()>, MaxThreads> last_slow{};

    void ReportNcePermissionFaults() {
        std::array<bool, FaultSlotCount> ready{};
        std::array<NcePermissionFault, FaultSlotCount> faults{};
        std::array<u64, FaultSlotCount> sample_times{};
        for (size_t index = 0; index < fault_slots.size(); ++index) {
            ready[index] = fault_slots[index].Take(faults[index], sample_times[index]);
        }
        if (std::none_of(ready.begin(), ready.end(), [](bool value) { return value; })) {
            return;
        }

        const auto host_mappings = ReadHostFaultMappings(ready, faults);
        for (size_t index = 0; index < faults.size(); ++index) {
            if (!ready[index]) {
                continue;
            }
            const auto& fault = faults[index];
            const auto& host = host_mappings[index];
            GuestFaultPage guest{};
            const bool have_guest = query_guest_page &&
                                    query_guest_page(guest_process, fault.guest_page, guest);
            const u64 count = fault_slots[index].count.load(std::memory_order_relaxed);
            const bool repeat_limit = fault.path == NceFaultPath::RepeatLimit;
            constexpr std::array paths{"retry", "alignment", "failed", "repeat_limit"};
            Log(fmt::format(
                "session={} mono_us={} nce_perm_fault core={} guest_tid={} count={} delta={} "
                "sample_us={} access={} pc={:#x} return_pc={:#x} fault={:#x} guest_page={:#x} "
                "guest_perms={} guest_state={:#x} guest_range={:#x}+{:#x} "
                "host_perms={} host_range={:#x}-{:#x} host_map_offset={:#x} "
                "action={} next_checked={} next_action={} path={} resume_guest={}",
                session, NowUs(), index % CoreCount, fault.guest_thread, count,
                count - last_fault_count[index], sample_times[index],
                repeat_limit ? "unchecked" : "write", fault.pc, fault.return_pc,
                fault.host_address, fault.guest_page,
                have_guest ? fmt::format("{:#x}", guest.permissions) : "unknown", guest.state,
                guest.base, guest.size, host.permissions[0] ? host.permissions : "unknown",
                host.start, host.end, host.offset,
                repeat_limit ? "not_run" : fmt::to_string(static_cast<unsigned>(fault.action)),
                fault.checked_next,
                fault.next_action, paths[static_cast<size_t>(fault.path)], fault.resume_guest));
            last_fault_count[index] = count;
        }
    }

    void ReportNceFlow() {
        constexpr std::array kinds{"lr_restore", "branch", "signal", "halt"};
        constexpr std::array sources{"none", "gpr", "simd", "stack"};
        static_assert(kinds.size() == flow_slots.size());
        for (size_t index = 0; index < flow_slots.size(); ++index) {
            auto& slot = flow_slots[index];
            NceFlowSample sample{};
            u64 sample_us{};
            if (!slot.Take(sample, sample_us)) {
                continue;
            }
            const u64 count = slot.count.load(std::memory_order_relaxed);
            Log(fmt::format(
                "session={} nce_control_flow event={} core={} guest_tid={} sample_us={} "
                "pc={:#x} instruction={:#010x} lr={:#x} sp={:#x} target={:#x} "
                "source={} reg={} slot={:#x} signal={} si_code={} halt_reason={:#x} "
                "entry_pc={:#x} count={} delta={}",
                session, kinds[index], sample.core, ControlFlowThreadId, sample_us, sample.pc,
                sample.instruction, sample.lr, sample.sp, sample.target,
                sources[static_cast<size_t>(sample.source)], sample.reg, sample.slot, sample.signal,
                sample.si_code, sample.halt_reason, sample.entry_pc, count,
                count - last_flow_count[index]));
            last_flow_count[index] = count;
        }
    }

    void ReportNceFrames() {
        constexpr std::array events{"save", "write", "restore", "anomaly"};
        constexpr std::array results{"open", "intact", "overwritten", "unknown_write",
                                     "slot_mismatch", "unpaired"};
        static_assert(events.size() == frame_slots.size());
        for (size_t index = 0; index < frame_slots.size(); ++index) {
            NceFrameSample frame{};
            u64 sample_us{};
            if (!frame_slots[index].Take(frame, sample_us)) {
                continue;
            }
            const auto& write = frame.write;
            const auto value = [](bool known, u64 raw) {
                return known ? fmt::format("{:#x}", raw) : std::string{"unknown"};
            };
            const auto result = results[static_cast<size_t>(frame.result)];
            Log(fmt::format(
                "session={} nce_lr_frame event={} result={} sample_us={} guest_tid={} call={} "
                "core={} entry_pc={:#x} entry_sp={:#x} save_pc={:#x} save_sp={:#x} "
                "save_slot={:#x} saved_lr={} restore_pc={:#x} restore_sp={:#x} "
                "restore_slot={:#x} restored_lr={:#x} watch_mask={:#x} watch_errno={} "
                "last_write_us={} writer_guest_tid={} writer_host_tid={} writer_core={} "
                "writer_pc={:#x} writer_op={:#010x} write_addr={:#x} write_width={} "
                "slot_before={} slot_after={} path={}",
                session, events[index], result, sample_us, ControlFlowThreadId, frame.call,
                frame.core, frame.entry_pc, frame.entry_sp, frame.save_pc, frame.save_sp,
                frame.save_slot, value(frame.saved_lr_known, frame.saved_lr), frame.restore_pc,
                frame.restore_sp, frame.restore_slot, frame.restored_lr, frame.watch_mask,
                frame.watch_error, write.time_us, write.guest_tid, write.host_tid, write.core,
                write.pc, write.instruction, write.address, write.width,
                value(write.before_known, write.before), value(write.after_known, write.after),
                write.after_known ? "nce_watchpoint" : "unknown"));
        }
    }

    void Report() {
        ReportNcePermissionFaults();
        ReportNceFlow();
        ReportNceFrames();
        const u64 now = NowUs();
        unsigned slow_lines = 0;
        u64 suppressed = 0;
        const size_t seen = lane_count.load(std::memory_order_relaxed);
        std::string_view group;
        std::string line;
        const auto flush_group = [&] {
            if (!line.empty()) {
                Log(line);
                line.clear();
            }
        };

        for (size_t event = 0; event < Events.size(); ++event) {
            const auto& info = Events[event];
            if (group != info.group) {
                flush_group();
                group = info.group;
                slow_lines = 0;
            }
            u64 started = 0;
            u64 finished = 0;
            u64 last_finish = 0;
            s64 last_result = 0;
            u64 last_finished_sequence = 0;
            Sample latest;
            Sample pending;
            int latest_tid = 0;
            int last_finished_tid = 0;
            int pending_tid = 0;
            for (size_t i = 0; i < seen && i < lanes.size(); ++i) {
                const int tid = lanes[i].tid.load(std::memory_order_acquire);
                if (tid == 0) {
                    continue;
                }
                const auto& stats = lanes[i].events[event];
                const u64 done = stats.finished.load(std::memory_order_acquire);
                finished += done;
                started += stats.started.load(std::memory_order_relaxed);
                const u64 finish_us = stats.last_finish_us.load(std::memory_order_relaxed);
                if (finish_us > last_finish) {
                    last_finish = finish_us;
                    last_result = stats.last_result.load(std::memory_order_relaxed);
                    last_finished_sequence = done;
                    last_finished_tid = tid;
                }

                Sample sample;
                if (stats.latest.Read(sample) && sample.sequence != 0 && sample.start_us <= now) {
                    if (sample.start_us > latest.start_us) {
                        latest = sample;
                        latest_tid = tid;
                    }
                    if (sample.sequence > done && info.slow_us != 0 &&
                        now - sample.start_us >= info.slow_us &&
                        (pending_tid == 0 || sample.start_us < pending.start_us)) {
                        pending = sample;
                        pending_tid = tid;
                    }
                }

                const u64 slow_count = stats.slow_count.load(std::memory_order_acquire);
                if (slow_count == last_slow[i][event] || !stats.slow.Read(sample)) {
                    continue;
                }
                const u64 count = slow_count - last_slow[i][event];
                last_slow[i][event] = slow_count;
                if (slow_lines < SlowLinesPerGroup) {
                    Log(fmt::format("session={} slow={} tid={} seq={} start_us={} duration_us={} "
                                    "args=({},{},{}) rc={} extra={}",
                                    session, info.name, tid, sample.sequence, sample.start_us,
                                    sample.duration_us, sample.first, sample.second, sample.third,
                                    sample.result, count - 1));
                    ++slow_lines;
                } else {
                    suppressed += count;
                }
            }

            if (started == 0 && finished == 0) {
                continue;
            }
            if (line.empty()) {
                line = fmt::format("session={} mono_us={} {}", session, now, group);
                if (group == "cpu") {
                    for (size_t core = 0; core < cores.size(); ++core) {
                        line += fmt::format(" c{}={}/{}", core,
                                           cores[core].entered.load(std::memory_order_relaxed),
                                           cores[core].returned.load(std::memory_order_relaxed));
                    }
                }
            }
            line += fmt::format(" {}={}/{}(+{}/+{}) done={}:{}@{}/{} last={}:{}@{}({},{},{})",
                                info.name, started, finished, started - last_started[event],
                                finished - last_finished[event], last_finished_tid,
                                last_finished_sequence, last_finish, last_result, latest_tid,
                                latest.sequence, latest.start_us, latest.first, latest.second,
                                latest.third);
            if (event == static_cast<size_t>(Event::AudioHandler) && latest_tid != 0) {
                const std::array name_words{latest.second, latest.third};
                const std::string_view name{reinterpret_cast<const char*>(name_words.data()),
                                            sizeof(name_words)};
                line += fmt::format(" service={}", name.substr(0, name.find('\0')));
            }
            last_started[event] = started;
            last_finished[event] = finished;
            if (pending_tid != 0) {
                line += fmt::format(" pending={}:{}({},{},{})/{}us", pending_tid, pending.sequence,
                                    pending.first, pending.second, pending.third,
                                    now - pending.start_us);
            }
        }
        flush_group();
        if (suppressed != 0 || seen > lanes.size()) {
            Log(fmt::format("session={} mono_us={} slow_suppressed={} untracked_threads={}",
                            session, now, suppressed, seen > lanes.size() ? seen - lanes.size() : 0));
        }
    }
};

} // namespace

void RecordNcePermissionFault(size_t core, const NcePermissionFault& fault) noexcept {
    if (core >= CoreCount || active_session.load(std::memory_order_relaxed) == 0) {
        return;
    }
    const size_t index = core + (fault.path == NceFaultPath::RepeatLimit ? CoreCount : 0);
    fault_slots[index].Record(fault);
}

void RecordNceFlow(const NceFlowSample& sample) noexcept {
    if (active_session.load(std::memory_order_relaxed) != 0) {
        flow_slots[static_cast<size_t>(sample.kind)].Record(sample,
                                                           sample.kind == NceFlowKind::Restore);
    }
}

void RecordNceFrame(NceFrameEvent event, const NceFrameSample& sample) noexcept {
    if (active_session.load(std::memory_order_relaxed) != 0) {
        frame_slots[static_cast<size_t>(event)].Record(sample, event != NceFrameEvent::Anomaly);
    }
}

void Start(u64 program_id, const void* guest_process, GuestFaultPageQuery query_guest_page) {
    if (program_id != ProgramId || sampler.joinable()) {
        return;
    }

    // A new session starts only after the previous guest and GPU threads have been torn down.
    for (auto& slot : fault_slots) {
        slot.Reset();
    }
    for (auto& slot : flow_slots) {
        slot.Reset();
    }
    for (auto& slot : frame_slots) {
        slot.Reset();
    }
    for (auto& lane : lanes) {
        lane.tid.store(0, std::memory_order_relaxed);
        for (auto& stats : lane.events) {
            stats.Reset();
        }
    }
    for (auto& core : cores) {
        core.entered.store(0, std::memory_order_relaxed);
        core.returned.store(0, std::memory_order_relaxed);
    }
    lane_count.store(0, std::memory_order_relaxed);
    const u64 session = ++session_number;
    try {
        sampler = std::jthread([session, guest_process, query_guest_page](std::stop_token stop) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock{mutex};
            Observer observer{
                .session = session,
                .guest_process = guest_process,
                .query_guest_page = query_guest_page,
            };
            do {
                wake.wait_for(lock, stop, std::chrono::seconds{1}, [] { return false; });
                observer.Report();
            } while (!stop.stop_requested());
        });
    } catch (const std::system_error& error) {
        Log(fmt::format("sampler start failed: {}", error.what()));
        return;
    }
    active_session.store(session, std::memory_order_release);
    Log(fmt::format("session={} mono_us={} start program_id={:016X}", session, NowUs(), program_id));
}

void Stop() {
    if (const u64 session = active_session.exchange(0, std::memory_order_acq_rel); session != 0) {
        sampler.request_stop();
        sampler.join();
        Log(fmt::format("session={} mono_us={} stop", session, NowUs()));
    }
}

bool Enabled() {
    return active_session.load(std::memory_order_relaxed) != 0;
}

void AudioHandler(std::string_view name) {
    if (audio_dispatch_sequence == 0) {
        return;
    }
    std::array<u64, 2> words{};
    std::memcpy(words.data(), name.data(), std::min(name.size(), sizeof(words)));
    Point(Event::AudioHandler, audio_dispatch_sequence, words[0], words[1]);
}

void Point(Event event, u64 first, u64 second, u64 third, s64 result) {
    if (auto* stats = GetStats(event)) {
        const u64 now = NowUs();
        const Sample sample{stats->started.fetch_add(1, std::memory_order_relaxed) + 1,
                            now, 0, first, second, third, result};
        stats->latest.Write(sample);
        stats->Finish(sample, now, false);
    }
}

void Scope::Begin(Event new_event, u64 new_first, u64 new_second, u64 new_third) {
    stats = GetStats(new_event);
    if (!stats) {
        return;
    }

    event = new_event;
    sequence = stats->started.fetch_add(1, std::memory_order_relaxed) + 1;
    start_us = NowUs();
    first = new_first;
    second = new_second;
    third = new_third;
    stats->latest.Write({sequence, start_us, 0, first, second, third, 0});
    if (event == Event::GuestRun && first < cores.size()) {
        cores[first].entered.fetch_add(1, std::memory_order_relaxed);
    }
    if (event == Event::AudioDispatch) {
        audio_dispatch_sequence = sequence;
    }
}

void Scope::End(s64 result) {
    auto* record = std::exchange(stats, nullptr);
    if (!record) {
        return;
    }

    const u64 end_us = NowUs();
    const u64 duration_us = end_us - start_us;
    const u64 threshold_us = Events[static_cast<size_t>(event)].slow_us;
    record->Finish({sequence, start_us, duration_us, first, second, third, result}, end_us,
                   threshold_us != 0 && duration_us >= threshold_us);
    if (event == Event::GuestRun && first < cores.size()) {
        cores[first].returned.fetch_add(1, std::memory_order_relaxed);
    }
    if (event == Event::AudioDispatch) {
        audio_dispatch_sequence = 0;
    }
}

} // namespace Common::Mk8dTrace
