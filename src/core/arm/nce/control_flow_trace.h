// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/common_types.h"
#include <algorithm>
#include <array>
#include <span>

#include "common/mk8d_trace.h"

namespace Core::NCE {

constexpr u32 ControlFlowTrap = 0x00004b77; // UDF #0x4b77
constexpr u32 FrameEntryTrap = 0x00004b78;
constexpr u32 FrameSaveTrap = 0x00004b79;
constexpr u32 FrameRestoreTrap = 0x00004b7a;
constexpr size_t TargetRestore = 0xd9a74 / sizeof(u32);
constexpr u32 TargetRestoreInst = 0xa9457bfd; // LDP X29, X30, [SP, #0x50]
constexpr u32 TargetSaveInst = 0xa9057bfd;    // STP X29, X30, [SP, #0x50]
constexpr u64 LinkSlotOffset = 0x58;

struct FrameSites {
    size_t entry{};
    size_t save{};
    bool restore{};
};

constexpr FrameSites FindFrameSites(std::span<const u32> text) {
    // 20.15.0 Magic8 capture. The code segment's load address changes between runs.
    constexpr std::array tail{TargetRestoreInst, 0xa9444ff4U, 0xa94357f6U, 0xa9425ff8U,
                              0xa94167faU, 0xa8c66ffcU, 0xd61f0020U};
    if (text.size() < TargetRestore + tail.size() ||
        !std::equal(tail.begin(), tail.end(), text.begin() + TargetRestore)) {
        return {};
    }

    // Match the saves for the captured 0x60-byte frame, including the frame allocation.
    // Allow scheduling among the stores without crossing a control-flow instruction.
    constexpr std::array saves{0xa90167faU, 0xa9025ff8U, 0xa90357f6U, 0xa9044ff4U,
                               TargetSaveInst};
    for (size_t entry = TargetRestore; entry > TargetRestore - 0x1000 / sizeof(u32); --entry) {
        const bool preindex = text[entry] == 0xa9ba6ffc; // STP X28, X27, [SP, #-0x60]!
        if (!preindex && text[entry] != 0xd10183ff) { // SUB SP, SP, #0x60
            continue;
        }
        u32 found = 0;
        bool have_first_pair = preindex;
        size_t save = 0;
        for (size_t i = entry + 1; i < TargetRestore && i <= entry + 14; ++i) {
            const u32 inst = text[i];
            if ((inst & 0x7c000000) == 0x14000000 || (inst & 0xfe000000) == 0xd6000000 ||
                (inst & 0xff000010) == 0x54000000 || (inst & 0x7e000000) == 0x34000000 ||
                (inst & 0x7e000000) == 0x36000000) {
                break;
            }
            have_first_pair |= inst == 0xa9006ffc;
            for (size_t j = 0; j < saves.size(); ++j) {
                if (inst == saves[j]) {
                    found |= 1U << j;
                }
            }
            if (inst == TargetSaveInst) {
                save = i;
            }
            if (have_first_pair && found == (1U << saves.size()) - 1) {
                return {entry, save, true};
            }
        }
    }
    return {.restore = true};
}

constexpr int IndirectBranchRegister(u32 inst) {
    const u32 op = inst & 0xfffffc1f;
    const int reg = (inst >> 5) & 31;
    return (op == 0xd65f0000 || op == 0xd61f0000) && reg < 31 ? reg : -1;
}

struct LrSource {
    Common::Mk8dTrace::NceFlowSource kind{};
    u8 reg{31};
    s32 slot_offset{};
};

constexpr s32 SignExtend(u32 bits, unsigned width) {
    const u32 sign = 1U << (width - 1);
    return static_cast<s32>((bits ^ sign) - sign);
}

// Stack offsets are relative to the register value after the original instruction executes.
constexpr LrSource DecodeLrSource(u32 inst) {
    using Source = Common::Mk8dTrace::NceFlowSource;
    const u8 rt = inst & 31;
    const u8 rn = (inst >> 5) & 31;
    const bool frame_base = rn == 29 || rn == 31;
    if ((inst & 0xfe400000) == 0xa8400000 && frame_base) { // 64-bit LDP / LDNP
        const u8 rt2 = (inst >> 10) & 31;
        if ((rt == 30 || rt2 == 30) && rn != rt && rn != rt2 && rt != rt2) {
            const s32 offset = SignExtend((inst >> 15) & 127, 7) * 8;
            const u32 mode = (inst >> 23) & 3;
            const s32 base_offset = mode == 1 ? -offset : mode == 3 ? 0 : offset;
            return {Source::Stack, rn, base_offset + (rt2 == 30 ? 8 : 0)};
        }
    }
    if (rt != 30) {
        return {};
    }
    const s32 width = (inst & (1U << 30)) ? 8 : 4;
    if (frame_base && (inst & 0xbfc00000) == 0xb9400000) { // LDR unsigned offset
        return {Source::Stack, rn, static_cast<s32>((inst >> 10) & 4095) * width};
    }
    if (frame_base && (inst & 0xbfe00000) == 0xb8400000) { // LDUR / LDR pre- and post-index
        const s32 offset = SignExtend((inst >> 12) & 511, 9);
        switch ((inst >> 10) & 3) {
        case 0: return {Source::Stack, rn, offset};
        case 1: return {Source::Stack, rn, -offset};
        case 3: return {Source::Stack, rn, 0};
        }
    }
    if ((inst & 0x7fe0ffff) == 0x2a0003fe) { // MOV (ORR from WZR / XZR)
        const u8 rm = (inst >> 16) & 31;
        if (rm < 30) {
            return {Source::Gpr, rm};
        }
    }
    if ((inst & 0xfffffc00) == 0x1e260000 || (inst & 0xfffffc00) == 0x9e660000) {
        return {Source::Simd, rn}; // FMOV W30, Sn / X30, Dn
    }
    return {};
}

} // namespace Core::NCE
