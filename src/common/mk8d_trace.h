// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string_view>

#include "common/common_types.h"

namespace Common::Mk8dTrace {

enum class Event : u8 {
    Reschedule,
    GuestRun,
    ExitGuard,
    InterruptGuard,
    InterruptHold,
    NceContextLock,
    NceParamLock,
    NceSignal,
    AudioDispatch,
    AudioHandler,
    AudioReply,
    GpuEnqueue,
    GpuSubmit,
    GpuComplete,
    GpuPresent,
    GpuWfi,
    GpuQueryNotReady,
    Host1xEnqueue,
    Host1xWork,
    Host1xSyncpoint,
    Host1xWait,
    Count,
};

#if defined(STORM_MK8D_DIAGNOSTICS)

struct EventStats;

void Start(u64 program_id);
void Stop();
bool Enabled();
void AudioHandler(std::string_view name);
void Point(Event event, u64 first = 0, u64 second = 0, u64 third = 0, s64 result = 0);

class Scope {
public:
    Scope() = default;
    Scope(Event event, u64 first = 0, u64 second = 0, u64 third = 0) {
        Begin(event, first, second, third);
    }
    ~Scope() {
        End();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void Begin(Event event, u64 first = 0, u64 second = 0, u64 third = 0);
    void End(s64 result = 0);
    u64 Sequence() const {
        return sequence;
    }

private:
    EventStats* stats{};
    Event event{};
    u64 sequence{};
    u64 start_us{};
    u64 first{};
    u64 second{};
    u64 third{};
};

#else

inline void Start(u64) {}
inline void Stop() {}
inline constexpr bool Enabled() { return false; }
inline void AudioHandler(std::string_view) {}
inline void Point(Event, u64 = 0, u64 = 0, u64 = 0, s64 = 0) {}

class Scope {
public:
    Scope() = default;
    Scope(Event, u64 = 0, u64 = 0, u64 = 0) {}
    void Begin(Event, u64 = 0, u64 = 0, u64 = 0) {}
    void End(s64 = 0) {}
    u64 Sequence() const { return 0; }
};

#endif

} // namespace Common::Mk8dTrace
