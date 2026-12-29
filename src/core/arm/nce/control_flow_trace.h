// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/common_types.h"
#include "common/mk8d_trace.h"

namespace Core::NCE {

constexpr u32 ControlFlowTrap = 0x00004b77; // UDF #0x4b77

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
