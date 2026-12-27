// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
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

constexpr u64 Mk8dProgramId = 0x0100152000022000;
constexpr size_t MaxThreads = 128;
constexpr size_t CoreCount = 4;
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
    std::array<u64, Events.size()> last_started{};
    std::array<u64, Events.size()> last_finished{};
    std::array<std::array<u64, Events.size()>, MaxThreads> last_slow{};

    void Report() {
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

void Start(u64 program_id) {
    if (program_id != Mk8dProgramId || sampler.joinable()) {
        return;
    }

    // Android starts and stops one emulation session at a time. Stop runs after guest/GPU teardown.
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
        sampler = std::jthread([session](std::stop_token stop) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock{mutex};
            Observer observer{.session = session};
            while (!stop.stop_requested()) {
                wake.wait_for(lock, stop, std::chrono::seconds{1}, [] { return false; });
                observer.Report();
            }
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
