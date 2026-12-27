#!/usr/bin/env python3
"""
Ehrgeiz MIPS R3000A -> C Static Recompiler (PS-X EXE & System 12)
"""
import os, sys, struct

def r_read(reg):
    return "0u" if reg == 0 else f"cpu->r[{reg}]"

def r_write(reg, expr):
    if reg == 0:
        return f"(void)({expr});"
    return f"cpu->r[{reg}] = (uint32_t)({expr});"

def lift_insn(pc, insn):
    """Lift a single non-branch/non-jump MIPS R3000A instruction to C."""
    if insn == 0:
        return "/* nop */"
    op  = (insn >> 26) & 0x3F
    rs  = (insn >> 21) & 0x1F
    rt  = (insn >> 16) & 0x1F
    rd  = (insn >> 11) & 0x1F
    sh  = (insn >> 6)  & 0x1F
    fn  = insn & 0x3F
    imm = insn & 0xFFFF
    simm = imm - 0x10000 if (imm & 0x8000) else imm

    if op == 0x00: # SPECIAL
        if fn == 0x00: return r_write(rd, f"{r_read(rt)} << {sh}")
        if fn == 0x02: return r_write(rd, f"{r_read(rt)} >> {sh}")
        if fn == 0x03: return r_write(rd, f"(uint32_t)((int32_t){r_read(rt)} >> {sh})")
        if fn == 0x04: return r_write(rd, f"{r_read(rt)} << ({r_read(rs)} & 31u)")
        if fn == 0x06: return r_write(rd, f"{r_read(rt)} >> ({r_read(rs)} & 31u)")
        if fn == 0x07: return r_write(rd, f"(uint32_t)((int32_t){r_read(rt)} >> ({r_read(rs)} & 31u))")
        if fn == 0x0C: return f"psx_syscall(cpu, 0x{(insn >> 6) & 0xFFFFF:x}u);"
        if fn == 0x0D: return f"/* break 0x{(insn >> 6) & 0xFFFFF:x} */"
        if fn == 0x10: return r_write(rd, "cpu->hi")
        if fn == 0x11: return f"cpu->hi = {r_read(rs)};"
        if fn == 0x12: return r_write(rd, "cpu->lo")
        if fn == 0x13: return f"cpu->lo = {r_read(rs)};"
        if fn == 0x18: return f"{{ int64_t m = (int64_t)(int32_t){r_read(rs)} * (int64_t)(int32_t){r_read(rt)}; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)((uint64_t)m >> 32); }}"
        if fn == 0x19: return f"{{ uint64_t m = (uint64_t){r_read(rs)} * (uint64_t){r_read(rt)}; cpu->lo = (uint32_t)m; cpu->hi = (uint32_t)(m >> 32); }}"
        if fn == 0x1A: return f"{{ int32_t d = (int32_t){r_read(rt)}; if (d != 0) {{ cpu->lo = (uint32_t)((int32_t){r_read(rs)} / d); cpu->hi = (uint32_t)((int32_t){r_read(rs)} % d); }} }}"
        if fn == 0x1B: return f"{{ uint32_t d = {r_read(rt)}; if (d != 0) {{ cpu->lo = {r_read(rs)} / d; cpu->hi = {r_read(rs)} % d; }} }}"
        if fn in (0x20, 0x21): return r_write(rd, f"{r_read(rs)} + {r_read(rt)}")
        if fn in (0x22, 0x23): return r_write(rd, f"{r_read(rs)} - {r_read(rt)}")
        if fn == 0x24: return r_write(rd, f"{r_read(rs)} & {r_read(rt)}")
        if fn == 0x25: return r_write(rd, f"{r_read(rs)} | {r_read(rt)}")
        if fn == 0x26: return r_write(rd, f"{r_read(rs)} ^ {r_read(rt)}")
        if fn == 0x27: return r_write(rd, f"~({r_read(rs)} | {r_read(rt)})")
        if fn == 0x2A: return r_write(rd, f"((int32_t){r_read(rs)} < (int32_t){r_read(rt)}) ? 1u : 0u")
        if fn == 0x2B: return r_write(rd, f"({r_read(rs)} < {r_read(rt)}) ? 1u : 0u")
        return f"/* unhandled special fn=0x{fn:02x} @ 0x{pc:08x} */"

    if op in (0x08, 0x09): return r_write(rt, f"{r_read(rs)} + (uint32_t)({simm})")
    if op == 0x0A: return r_write(rt, f"((int32_t){r_read(rs)} < {simm}) ? 1u : 0u")
    if op == 0x0B: return r_write(rt, f"({r_read(rs)} < (uint32_t)({simm})) ? 1u : 0u")
    if op == 0x0C: return r_write(rt, f"{r_read(rs)} & 0x{imm:04x}u")
    if op == 0x0D: return r_write(rt, f"{r_read(rs)} | 0x{imm:04x}u")
    if op == 0x0E: return r_write(rt, f"{r_read(rs)} ^ 0x{imm:04x}u")
    if op == 0x0F: return r_write(rt, f"0x{imm << 16:08x}u")

    if op == 0x10: # COP0
        if rs == 0x00: return r_write(rt, f"cpu->cop0[{rd}]")
        if rs == 0x04: return f"cpu->cop0[{rd}] = {r_read(rt)};"
        return f"/* cop0 0x{insn:08x} */"

    if op == 0x12: # COP2 (GTE)
        if rs == 0x00: return r_write(rt, f"psx_gte_rdata(cpu, {rd})")
        if rs == 0x02: return r_write(rt, f"psx_gte_rctrl(cpu, {rd})")
        if rs == 0x04: return f"psx_gte_wdata(cpu, {rd}, {r_read(rt)});"
        if rs == 0x06: return f"psx_gte_wctrl(cpu, {rd}, {r_read(rt)});"
        return f"psx_cop2(cpu, 0x{insn:08x}u);"

    addr_expr = f"{r_read(rs)} + (uint32_t)({simm})"
    if op == 0x20: return r_write(rt, f"(int32_t)(int8_t)psx_r8(cpu, {addr_expr})")
    if op == 0x21: return r_write(rt, f"(int32_t)(int16_t)psx_r16(cpu, {addr_expr})")
    if op == 0x22: return r_write(rt, f"psx_lwl(cpu, {addr_expr}, {r_read(rt)})")
    if op == 0x23: return r_write(rt, f"psx_r32(cpu, {addr_expr})")
    if op == 0x24: return r_write(rt, f"psx_r8(cpu, {addr_expr})")
    if op == 0x25: return r_write(rt, f"psx_r16(cpu, {addr_expr})")
    if op == 0x26: return r_write(rt, f"psx_lwr(cpu, {addr_expr}, {r_read(rt)})")
    if op == 0x28: return f"psx_w8(cpu, {addr_expr}, (uint8_t){r_read(rt)});"
    if op == 0x29: return f"psx_w16(cpu, {addr_expr}, (uint16_t){r_read(rt)});"
    if op == 0x2A: return f"psx_swl(cpu, {addr_expr}, {r_read(rt)});"
    if op == 0x2B: return f"psx_w32(cpu, {addr_expr}, {r_read(rt)});"
    if op == 0x2E: return f"psx_swr(cpu, {addr_expr}, {r_read(rt)});"
    if op == 0x32: return f"psx_gte_wdata(cpu, {rt}, psx_r32(cpu, {addr_expr}));"
    if op == 0x3A: return f"psx_w32(cpu, {addr_expr}, psx_gte_rdata(cpu, {rt}));"
    return f"/* unhandled op=0x{op:02x} insn=0x{insn:08x} @ 0x{pc:08x} */"

def is_control_flow(insn):
    op = (insn >> 26) & 0x3F
    fn = insn & 0x3F
    if op in (0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07):
        return True
    if op == 0x00 and fn in (0x08, 0x09):
        return True
    return False

def is_likely_code_start(code, base_addr, addr):
    off = addr - base_addr
    if off < 0 or off + 4 > len(code) or (off & 3) != 0:
        return False
    w = struct.unpack_from("<I", code, off)[0]
    if w == 0:
        return False
    op = (w >> 26) & 0x3F
    # Common valid MIPS first instructions of a function
    if op in (0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
              0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
              0x10, 0x12, 0x20, 0x21, 0x23, 0x24, 0x25, 0x28, 0x29, 0x2B):
        return True
    return False

def discover_functions(code, base_addr, entry_pc):
    end_addr = base_addr + len(code)
    funcs = {entry_pc}
    jal_targets = set()
    # 1. All JAL targets within code range
    for off in range(0, len(code), 4):
        w = struct.unpack_from("<I", code, off)[0]
        op = (w >> 26) & 0x3F
        if op == 0x03: # jal
            tgt = ((base_addr + off + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            if base_addr <= tgt < end_addr:
                funcs.add(tgt)
                jal_targets.add(tgt)

    # 1b. Stack-frame prologues ONLY if not preceded within 24 bytes by a JAL target (GCC schedules loads before addiu $sp, -N)
    for off in range(0, len(code), 4):
        w = struct.unpack_from("<I", code, off)[0]
        op = (w >> 26) & 0x3F
        if op == 0x09 and ((w >> 21) & 0x1F) == 29 and ((w >> 16) & 0x1F) == 29:
            imm = w & 0xFFFF
            if imm >= 0xE000:
                prev_w = struct.unpack_from("<I", code, off - 4)[0] if off >= 4 else 0
                addr = base_addr + off
                if not is_control_flow(prev_w) and not any((addr - k) in jal_targets for k in (4, 8, 12, 16, 20, 24)):
                    funcs.add(addr)

    # Estimate code region bounds from JAL targets + entry_pc so we don't treat data pointers as code
    code_min = min(funcs)
    code_max = max(funcs)
    # Extend code_max to end of last function (next jr $ra + 8)
    scan_off = code_max - base_addr
    while scan_off + 8 <= len(code):
        if struct.unpack_from("<I", code, scan_off)[0] == 0x03E00008:
            code_max = base_addr + scan_off + 8
            break
        scan_off += 4

    # 2. Function starts immediately after `jr $ra; <delay>` inside [code_min, code_max)
    for off in range(code_min - base_addr, min(len(code) - 12, code_max - base_addr), 4):
        if struct.unpack_from("<I", code, off)[0] == 0x03E00008:
            nxt = base_addr + off + 8
            while nxt < code_max and struct.unpack_from("<I", code, nxt - base_addr)[0] == 0:
                nxt += 4
            if nxt < code_max and is_likely_code_start(code, base_addr, nxt):
                funcs.add(nxt)

    # 3. Function pointers embedded in data/rodata pointing into [code_min, code_max)
    #    ONLY promote if immediately preceded by `jr $ra; <delay>` (never promote mid-function switch labels!)
    for off in range(0, len(code), 4):
        w = struct.unpack_from("<I", code, off)[0]
        if (w & 3) == 0 and code_min <= w < code_max and is_likely_code_start(code, base_addr, w):
            prev_off = w - base_addr - 8
            if prev_off >= 0 and struct.unpack_from("<I", code, prev_off)[0] == 0x03E00008:
                funcs.add(w)

    # 3b. Hand-written assembly coroutine continuations (e.g. `lui $r, 0x800X; ... ori/addiu $r, $r, imm`)
    for off in range(code_min - base_addr, code_max - base_addr - 20, 4):
        w = struct.unpack_from("<I", code, off)[0]
        if (w >> 26) == 0x0F: # lui
            hi = (w & 0xFFFF) << 16
            reg = (w >> 16) & 31
            if (code_min & 0xFFFF0000) <= hi <= (code_max & 0xFFFF0000):
                for k in (1, 2, 3, 4):
                    w2 = struct.unpack_from("<I", code, off + k * 4)[0]
                    op2 = (w2 >> 26) & 0x3F
                    if op2 == 0x0D and ((w2 >> 21) & 31) == reg and ((w2 >> 16) & 31) == reg:
                        tgt = hi | (w2 & 0xFFFF)
                        if (tgt & 3) == 0 and code_min <= tgt < code_max:
                            funcs.add(tgt)
                    elif op2 == 0x09 and ((w2 >> 21) & 31) == reg and ((w2 >> 16) & 31) == reg:
                        imm = w2 & 0xFFFF
                        simm = imm - 0x10000 if (imm & 0x8000) else imm
                        tgt = (hi + simm) & 0xFFFFFFFF
                        if (tgt & 3) == 0 and code_min <= tgt < code_max:
                            # Only add if target is inside the LZSS asm block (0x8006DD00..0x8006E500)
                            if 0x8006DD00 <= tgt <= 0x8006E500:
                                funcs.add(tgt)

    # 3c. Every `j` continuation (`pc + 8`) inside Ehrgeiz's hand-written LZSS coroutine block (0x8006DD00..0x8006E480)
    for pc in range(max(code_min, 0x8006DD00), min(code_max, 0x8006E480) - 8, 4):
        w = struct.unpack_from("<I", code, pc - base_addr)[0]
        if (w >> 26) == 0x02: # j
            funcs.add(pc + 8)

    # 4. Cross-function branch/jump targets (e.g. PsyQ libgte shared tails like `b 0x800B1848`)
    for _ in range(3):
        sorted_f = sorted(funcs)
        added = 0
        for i, fs in enumerate(sorted_f):
            fe = sorted_f[i + 1] if i + 1 < len(sorted_f) else code_max
            for pc in range(fs, fe, 4):
                w = struct.unpack_from("<I", code, pc - base_addr)[0]
                op = (w >> 26) & 0x3F
                tgt = None
                if op in (0x01, 0x04, 0x05, 0x06, 0x07):
                    imm = w & 0xFFFF
                    simm = imm - 0x10000 if (imm & 0x8000) else imm
                    tgt = pc + 4 + simm * 4
                elif op == 0x02:
                    tgt = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                if tgt is not None and code_min <= tgt < code_max and not (fs <= tgt < fe):
                    if tgt not in funcs:
                        funcs.add(tgt)
                        added += 1
        if added == 0:
            break

    return sorted(funcs), code_max

def recompile_psx_exe(exe_path, out_c_path, prefix="slus"):
    raw = open(exe_path, "rb").read()
    assert raw[:8] == b"PS-X EXE", f"Not a PS-X EXE: {exe_path}"
    pc0, gp0, t_addr, t_size = struct.unpack_from("<4I", raw, 0x10)
    code = raw[0x800 : 0x800 + t_size]
    end_addr = t_addr + t_size

    func_starts, code_max = discover_functions(code, t_addr, pc0)
    func_set = set(func_starts)
    print(f"[{prefix}] Loaded {os.path.basename(exe_path)}: PC=0x{pc0:08X} CODE=0x{func_starts[0]:08X}..0x{code_max:08X} ({len(func_starts)} functions discovered)")

    lines = []
    lines.append(f"/* Auto-generated by Ehrgeiz MIPS R3000A Static Recompiler from {os.path.basename(exe_path)} */")
    lines.append('#include "psx_runtime.h"')
    lines.append("")

    # Forward declarations
    for faddr in func_starts:
        lines.append(f"void func_{faddr:08X}(PsxCpu *cpu);")
    lines.append("")

    # Pre-scan all 4-byte words in the EXE that look like internal code pointers (for switch jump tables)
    all_code_ptrs = set()
    for off in range(0, len(code), 4):
        w = struct.unpack_from("<I", code, off)[0]
        if (w & 3) == 0 and func_starts[0] <= w < code_max:
            all_code_ptrs.add(w)
    sorted_code_ptrs = sorted(all_code_ptrs)
    import bisect

    # Optional PsyQ HLE overrides for USA EZ00.EXE so CD-ROM / VSync / GPU talk to native runtime
    hle_overrides = {}
    if prefix == "ez00":
        hle_overrides = {
            0x800AAA5C: "psx_hle_CdSearchFile",
            0x800AA1FC: "psx_hle_CdRead",
            0x800ADD6C: "psx_hle_ResetGraph",
            0x800AC3CC: "psx_hle_VSync",
            0x800AC544: "psx_hle_VSync",
            0x800ADEE0: "psx_hle_SetGraphDebug",
            0x800ADFF0: "psx_hle_VSyncCallback",
            0x80063884: "psx_hle_allbin_open",
            0x800638F0: "psx_hle_allbin_seek",
            0x800639CC: "psx_hle_allbin_read",
            0x80063B08: "psx_hle_allbin_close",
            0x8006966C: "psx_hle_allbin_async_load",
            0x80069824: "psx_hle_allbin_close",
            0x80069D98: "psx_hle_allbin_close",
            0x80069E0C: "psx_hle_allbin_close",
            0x800B571C: "psx_hle_SsInit",
            0x800BB88C: "psx_hle_SsInit",
            0x800BA15C: "psx_hle_SsVabOpenHead",
            0x800BA5BC: "psx_hle_SsVabTransBody",
            0x800BA67C: "psx_hle_SsVabTransCompleted",
            0x800A645C: "psx_hle_sprintf",
            0x800AE0E8: "psx_gpu_hle_DrawSync",
            0x800AE0F0: "psx_gpu_hle_DrawSync",
            0x800AE26C: "psx_gpu_hle_ClearImage",
            0x800AE2FC: "psx_gpu_hle_ClearImage",
            0x800AE394: "psx_gpu_hle_LoadImage",
            0x800B0910: "psx_gpu_hle_LoadImage",
            0x800AE3F4: "psx_gpu_hle_StoreImage",
            0x800AE454: "psx_gpu_hle_MoveImage",
            0x800AE6DC: "psx_gpu_hle_DrawOTag",
            0x800AE6E4: "psx_gpu_hle_DrawOTag",
            0x800AE74C: "psx_gpu_hle_PutDrawEnv",
            0x800AE80C: "psx_gpu_hle_DrawOTagEnv",
            0x800AE918: "psx_gpu_hle_PutDispEnv",
        }
    elif prefix == "ez00_jpn":
        hle_overrides = {
            0x800AA5A4: "psx_hle_CdSearchFile",
            0x800A9D44: "psx_hle_CdRead",
            0x800AD8B4: "psx_hle_ResetGraph",
            0x800ABF14: "psx_hle_VSync",
            0x800AC08C: "psx_hle_VSync",
            0x800ADA28: "psx_hle_SetGraphDebug",
            0x800ADB38: "psx_hle_VSyncCallback",
            0x80063478: "psx_hle_allbin_open",
            0x800634E4: "psx_hle_allbin_seek",
            0x800635C0: "psx_hle_allbin_read",
            0x800636FC: "psx_hle_allbin_close",
            0x80069260: "psx_hle_allbin_async_load",
            0x80069418: "psx_hle_allbin_close",
            0x8006998C: "psx_hle_allbin_close",
            0x80069A00: "psx_hle_allbin_close",
            0x800B4B84: "psx_hle_SsInit",
            0x800BACF4: "psx_hle_SsInit",
            0x800B95C4: "psx_hle_SsVabOpenHead",
            0x800B9A24: "psx_hle_SsVabTransBody",
            0x800B9AE4: "psx_hle_SsVabTransCompleted",
            0x800A5FA4: "psx_hle_sprintf",
            0x800ADC30: "psx_gpu_hle_DrawSync",
            0x800ADC38: "psx_gpu_hle_DrawSync",
            0x800ADDB4: "psx_gpu_hle_ClearImage",
            0x800ADE44: "psx_gpu_hle_ClearImage",
            0x800ADEDC: "psx_gpu_hle_LoadImage",
            0x800B0458: "psx_gpu_hle_LoadImage",
            0x800ADF3C: "psx_gpu_hle_StoreImage",
            0x800ADF9C: "psx_gpu_hle_MoveImage",
            0x800AE224: "psx_gpu_hle_DrawOTag",
            0x800AE22C: "psx_gpu_hle_DrawOTag",
            0x800AE294: "psx_gpu_hle_PutDrawEnv",
            0x800AE354: "psx_gpu_hle_DrawOTagEnv",
            0x800AE460: "psx_gpu_hle_PutDispEnv",
        }
    elif prefix == "arcade":
        hle_overrides = {
            0x800CBC68: "psx_hle_ResetGraph",
            0x800CBF00: "psx_hle_SetGraphDebug",
            0x800CC030: "psx_hle_VSyncCallback",
            0x800CC128: "psx_gpu_hle_DrawSync",
            0x800CC2BC: "psx_gpu_hle_ClearImage",
            0x800CC350: "psx_gpu_hle_ClearImage",
            0x800CC3EC: "psx_gpu_hle_LoadImage",
            0x800CC450: "psx_gpu_hle_StoreImage",
            0x800CC4B4: "psx_gpu_hle_MoveImage",
            0x800CC728: "psx_gpu_hle_DrawOTag",
            0x800CC79C: "psx_gpu_hle_PutDrawEnv",
            0x800CC8A0: "psx_gpu_hle_DrawOTagEnv",
            0x800CC9F4: "psx_gpu_hle_PutDispEnv",
            0x800CED2C: "psx_hle_VSync",
            0x800CEE64: "psx_hle_VSync",
            0x800E8E74: "psx_hle_SsInit",
        }

    # Lift each function
    for idx, fstart in enumerate(func_starts):
        fend = func_starts[idx + 1] if idx + 1 < len(func_starts) else code_max
        if fstart in hle_overrides:
            lines.append(f"void func_{fstart:08X}(PsxCpu *cpu) {{ {hle_overrides[fstart]}(cpu); }}")
            lines.append("")
            continue
        # Collect internal branch/jump labels for this function
        labels = set()
        has_indirect_jr = False
        for pc in range(fstart, fend, 4):
            w = struct.unpack_from("<I", code, pc - t_addr)[0]
            op = (w >> 26) & 0x3F
            fn = w & 0x3F
            rs = (w >> 21) & 0x1F
            if op == 0x00 and fn == 0x08 and rs != 31:
                has_indirect_jr = True
            if op in (0x01, 0x04, 0x05, 0x06, 0x07):
                imm = w & 0xFFFF
                simm = imm - 0x10000 if (imm & 0x8000) else imm
                tgt = pc + 4 + simm * 4
                if fstart <= tgt < fend:
                    labels.add(tgt)
            elif op == 0x02:
                tgt = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                if fstart <= tgt < fend:
                    labels.add(tgt)
        # If this function has an indirect `jr $reg`, pull all switch-table targets inside (fstart, fend)
        jr_targets = []
        if has_indirect_jr:
            lo_i = bisect.bisect_right(sorted_code_ptrs, fstart)
            hi_i = bisect.bisect_left(sorted_code_ptrs, fend)
            jr_targets = sorted_code_ptrs[lo_i:hi_i]
            labels.update(jr_targets)

        lines.append(f"void func_{fstart:08X}(PsxCpu *cpu) {{")
        lines.append("    int cond;")
        lines.append("    uint32_t tgt;")
        lines.append("    (void)cond; (void)tgt;")

        pc = fstart
        while pc < fend:
            if pc in labels:
                lines.append(f"L_{pc:08X}:;")
            w = struct.unpack_from("<I", code, pc - t_addr)[0]
            op = (w >> 26) & 0x3F
            rs = (w >> 21) & 0x1F
            rt = (w >> 16) & 0x1F
            rd = (w >> 11) & 0x1F
            fn = w & 0x3F
            imm = w & 0xFFFF
            simm = imm - 0x10000 if (imm & 0x8000) else imm

            if not is_control_flow(w):
                lines.append(f"    {lift_insn(pc, w)}")
                pc += 4
                continue

            # Control flow instruction with delay slot at pc+4
            delay_pc = pc + 4
            delay_w = struct.unpack_from("<I", code, delay_pc - t_addr)[0] if delay_pc < fend else 0
            delay_c = lift_insn(delay_pc, delay_w)

            if op == 0x02: # j
                tgt = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                lines.append(f"    {delay_c}")
                if fstart <= tgt < fend:
                    lines.append(f"    goto L_{tgt:08X};")
                elif tgt in func_set:
                    lines.append(f"    func_{tgt:08X}(cpu); return;")
                else:
                    lines.append(f"    psx_call(cpu, 0x{tgt:08X}u); return;")
            elif op == 0x03: # jal
                tgt = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                lines.append(f"    cpu->r[31] = 0x{pc+8:08X}u;")
                lines.append(f"    {delay_c}")
                if tgt in func_set:
                    lines.append(f"    func_{tgt:08X}(cpu);")
                else:
                    lines.append(f"    psx_call(cpu, 0x{tgt:08X}u);")
            elif op == 0x00 and fn == 0x08: # jr
                lines.append(f"    tgt = {r_read(rs)};")
                lines.append(f"    {delay_c}")
                if rs == 31:
                    lines.append("    return;")
                elif jr_targets:
                    lines.append("    switch (tgt) {")
                    for jt in jr_targets:
                        lines.append(f"        case 0x{jt:08X}u: goto L_{jt:08X};")
                    lines.append("        default: psx_call(cpu, tgt); return;")
                    lines.append("    }")
                else:
                    lines.append("    psx_call(cpu, tgt); return;")
            elif op == 0x00 and fn == 0x09: # jalr
                lines.append(f"    tgt = {r_read(rs)};")
                if rd != 0:
                    lines.append(f"    cpu->r[{rd}] = 0x{pc+8:08X}u;")
                lines.append(f"    {delay_c}")
                lines.append("    psx_call(cpu, tgt);")
            else: # Conditional branch
                tgt = pc + 4 + simm * 4
                if op == 0x04: cond_e = f"({r_read(rs)} == {r_read(rt)})"
                elif op == 0x05: cond_e = f"({r_read(rs)} != {r_read(rt)})"
                elif op == 0x06: cond_e = f"((int32_t){r_read(rs)} <= 0)"
                elif op == 0x07: cond_e = f"((int32_t){r_read(rs)} > 0)"
                elif op == 0x01 and rt in (0x00, 0x10): cond_e = f"((int32_t){r_read(rs)} < 0)"
                elif op == 0x01 and rt in (0x01, 0x11): cond_e = f"((int32_t){r_read(rs)} >= 0)"
                else: cond_e = "0"
                lines.append(f"    cond = {cond_e};")
                if op == 0x01 and rt in (0x10, 0x11):
                    lines.append(f"    cpu->r[31] = 0x{pc+8:08X}u;")
                    lines.append(f"    {delay_c}")
                    if fstart <= tgt < fend:
                        lines.append(f"    if (cond) goto L_{tgt:08X};")
                    elif tgt in func_set:
                        lines.append(f"    if (cond) {{ func_{tgt:08X}(cpu); }}")
                    else:
                        lines.append(f"    if (cond) {{ psx_call(cpu, 0x{tgt:08X}u); }}")
                else:
                    lines.append(f"    {delay_c}")
                    if fstart <= tgt < fend:
                        lines.append(f"    if (cond) goto L_{tgt:08X};")
                    elif tgt in func_set:
                        lines.append(f"    if (cond) {{ func_{tgt:08X}(cpu); return; }}")
                    else:
                        lines.append(f"    if (cond) {{ psx_call(cpu, 0x{tgt:08X}u); return; }}")
            if delay_pc in labels:
                lines.append(f"    goto L_skip_{pc:08X};")
                lines.append(f"L_{delay_pc:08X}:;")
                lines.append(f"    {delay_c}")
                lines.append(f"L_skip_{pc:08X}:;")
            pc += 8
        if idx + 1 < len(func_starts):
            lines.append(f"    func_{fend:08X}(cpu);")
        lines.append("}")
        lines.append("")

    # Emit dispatch table
    lines.append(f"const PsxFuncEntry {prefix}_dispatch[] = {{")
    for faddr in func_starts:
        lines.append(f"    {{ 0x{faddr:08X}u, func_{faddr:08X} }},")
    lines.append("};")
    lines.append(f"const size_t {prefix}_dispatch_count = {len(func_starts)}u;")
    lines.append(f"const uint32_t {prefix}_entry_pc = 0x{pc0:08X}u;")

    os.makedirs(os.path.dirname(out_c_path), exist_ok=True)
    with open(out_c_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print(f"[{prefix}] Wrote {out_c_path} ({len(lines)} lines)")

if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("Usage: mips_recomp.py <psx_exe> <out.c> [prefix]")
        sys.exit(1)
    recompile_psx_exe(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "slus")
