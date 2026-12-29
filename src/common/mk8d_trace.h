// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <string_view>

#include "common/common_types.h"

namespace Common::Mk8dTrace {

inline constexpr u64 ProgramId = 0x0100152000022000;
inline constexpr u64 ControlFlowThreadId = 77;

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

struct GuestFaultPage {
    u64 base;
    u64 size;
    u32 state;
    u32 permissions;
};

using GuestFaultPageQuery = bool (*)(const void* process, u64 address, GuestFaultPage& page);

enum class NceFaultPath : u8 { Retry, Alignment, Failed, RepeatLimit };

enum class NceFlowSource : u8 { None, Gpr, Simd, Stack };

#if defined(STORM_MK8D_DIAGNOSTICS)

struct NcePermissionFault {
    u64 pc;
    u64 return_pc;
    u64 host_address;
    u64 guest_page;
    u64 guest_thread;
    u8 action;
    u8 next_action;
    bool checked_next;
    NceFaultPath path;
    bool resume_guest;
};

// Called from the NCE signal handler. Only copies a sample and updates lock-free counters.
void RecordNcePermissionFault(size_t core, const NcePermissionFault& fault) noexcept;

enum class NceFlowKind : u8 { Restore, Branch, Fault, Halt, Count };

struct NceFlowSample {
    NceFlowKind kind;
    size_t core;
    u64 pc;
    u64 lr;
    u64 sp;
    u64 target{};
    u64 slot{};
    u64 entry_pc{};
    u64 halt_reason{};
    u32 instruction{};
    s32 signal{};
    s32 si_code{};
    NceFlowSource source{};
    u8 reg{31};
};

void RecordNceFlow(const NceFlowSample& sample) noexcept;

enum class NceFrameEvent : u8 { Save, Write, Restore, Anomaly, Count };
enum class NceFrameResult : u8 { Open, Intact, Overwritten, Unknown, SlotMismatch, Unpaired };

struct NceFrameWrite {
    u64 time_us{};
    u64 guest_tid{};
    u64 host_tid{};
    u64 core{};
    u64 pc{};
    u64 address{};
    u64 width{};
    u64 before{};
    u64 after{};
    u32 instruction{};
    bool before_known{};
    bool after_known{};
};

struct NceFrameSample {
    u64 call{};
    u64 core{};
    u64 entry_pc{};
    u64 entry_sp{};
    u64 save_pc{};
    u64 save_sp{};
    u64 save_slot{};
    u64 saved_lr{};
    u64 restore_pc{};
    u64 restore_sp{};
    u64 restore_slot{};
    u64 restored_lr{};
    u32 watch_mask{};
    s32 watch_error{};
    bool saved_lr_known{};
    NceFrameResult result{};
    NceFrameWrite write{};
};

void RecordNceFrame(NceFrameEvent event, const NceFrameSample& sample) noexcept;

struct EventStats;

void Start(u64 program_id, const void* guest_process = nullptr,
           GuestFaultPageQuery query_guest_page = nullptr);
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

inline void Start(u64, const void* = nullptr, GuestFaultPageQuery = nullptr) {}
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
