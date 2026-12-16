// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Maxwell ATOM.CAS（全局比较交换）：严格解释实际发射的 IR，模拟一块全局内存；期望按 PTX atom.global.cas 独立算（Rd = 原值，原值 == 比较值时写入新值），不调翻译器。
// 编码按 Mesa NAK sm50.rs OpAtom::encode 的 CmpExch 分支：0xee00 | 子操作 15 << 52，Rd 0..8、Ra 8..16、Rb 20..28（打包：Rb 比较值、Rb+1 新值）、偏移 28..48、48 寄存器对地址、49 类型、50..52 布局。
using System;
using System.Collections.Generic;
using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.Instructions;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;

static class Probe
{
    static int G(int r) => ((int)RegisterType.Gpr << 24) | r;

    // 返回 (Rd, 地址处的内存值)；regs 初值、mem 初值由调用者给
    static (uint rd, uint mem) Run(int rd, int ra, int rb, int offset, bool e, Dictionary<int, uint> regs, ulong addr, uint memInit)
    {
        ulong raw = 0xeef0000000000000UL | (uint)rd | (ulong)(uint)ra << 8 | 7UL << 16 | (ulong)(uint)rb << 20 | ((ulong)(uint)offset & 0xfffff) << 28 | (e ? 1UL << 48 : 0);
        var ctx = new EmitterContext();
        ctx.CurrOp = new InstOp(0, raw, default, InstEmit.AtomCas, default);
        InstEmit.AtomCas(ctx);
        var registers = new Dictionary<int, uint>();
        foreach (var kv in regs) registers[G(kv.Key)] = kv.Value;
        var mem = new Dictionary<ulong, uint> { [addr] = memInit };
        var values = new Dictionary<Operand, uint>();
        int cas = 0;
        uint Read(Operand x) => x.Type switch
        {
            OperandType.Constant => (uint)x.Value,
            OperandType.Register => registers[x.Value],
            OperandType.LocalVariable => values[x],
            _ => throw new Exception("unsupported operand " + x.Type)
        };
        foreach (var op in ctx.GetOperations())
        {
            uint value;
            if (op.Inst == Instruction.AtomicCompareAndSwap)
            {
                if (op.StorageKind != StorageKind.GlobalMemory || op.SourcesCount != 4) throw new Exception($"CAS kind {op.StorageKind} sources {op.SourcesCount}");
                ulong a = Read(op.GetSource(0)) | (ulong)Read(op.GetSource(1)) << 32;
                if (!mem.ContainsKey(a)) throw new Exception($"CAS at {a:x} (expected {addr:x})");
                uint cmp = Read(op.GetSource(2)), nv = Read(op.GetSource(3));
                value = mem[a];
                if (value == cmp) mem[a] = nv;
                cas++;
            }
            else
            {
                uint x = op.SourcesCount > 0 ? Read(op.GetSource(0)) : 0;
                uint y = op.SourcesCount > 1 ? Read(op.GetSource(1)) : 0;
                value = op.Inst switch
                {
                    Instruction.Copy => x,
                    Instruction.Add => x + y,
                    Instruction.CompareLessU32 => x < y ? uint.MaxValue : 0,
                    Instruction.CompareGreaterU32 => x > y ? uint.MaxValue : 0,
                    Instruction.ConditionalSelect => x != 0 ? y : Read(op.GetSource(2)),
                    _ => throw new Exception("unsupported instruction " + op.Inst)
                };
            }
            if (op.Dest == null) continue;
            if (op.Dest.Type == OperandType.Register) registers[op.Dest.Value] = value;
            else values[op.Dest] = value;
        }
        if (cas != 1) throw new Exception($"{cas} CAS operations emitted");
        return (registers.TryGetValue(G(rd), out uint r) ? r : 0xdeadbeefu, mem[addr]);
    }

    static int Main()
    {
        // (名, Rd, Ra, Rb, 偏移, E, 寄存器, 地址, 内存初值, 期望 Rd, 期望内存)
        var cases = new (string, int, int, int, int, bool, Dictionary<int, uint>, ulong, uint, uint, uint)[]
        {
            ("相等→换入", 0, 4, 6, 0x10, true, new() { [4] = 0x1000, [5] = 0x2, [6] = 7, [7] = 99 }, 0x2_0000_1010UL, 7, 7, 99),
            ("不等→不换", 0, 4, 6, 0x10, true, new() { [4] = 0x1000, [5] = 0x2, [6] = 8, [7] = 99 }, 0x2_0000_1010UL, 7, 7, 7),
            ("低字进位到高字", 1, 4, 6, 0x20, true, new() { [4] = 0xfffffff0, [5] = 0x3, [6] = 5, [7] = 6 }, 0x4_0000_0010UL, 5, 5, 6),
            ("负偏移", 2, 8, 10, -8, true, new() { [8] = 0x100, [9] = 0x1, [10] = 0, [11] = 0xffffffff }, 0x1_0000_00f8UL, 0, 0, 0xffffffff),
            ("负偏移借位到高字", 3, 8, 10, -0x10, true, new() { [8] = 0x8, [9] = 0x5, [10] = 1, [11] = 2 }, 0x4_ffff_fff8UL, 1, 1, 2),
            ("Rd 与 Rb 同号（读先于写）", 6, 4, 6, 0, true, new() { [4] = 0x40, [5] = 0, [6] = 3, [7] = 4 }, 0x40UL, 3, 3, 4),
            ("Rb = RZ：比较 0、写 0", 0, 4, 255, 0, true, new() { [4] = 0x80, [5] = 0 }, 0x80UL, 0, 0, 0),
            ("非 .E：高字 0、忽略 Ra+1", 0, 4, 6, 4, false, new() { [4] = 0x200, [5] = 0x77, [6] = 1, [7] = 2 }, 0x204UL, 1, 1, 2),
        };
        int bad = 0;
        foreach (var (name, rd, ra, rb, off, e, regs, addr, m0, wantRd, wantMem) in cases)
        {
            try
            {
                var (gotRd, gotMem) = Run(rd, ra, rb, off, e, regs, addr, m0);
                if (gotRd != wantRd || gotMem != wantMem) throw new Exception($"Rd {gotRd:x} mem {gotMem:x}, expected Rd {wantRd:x} mem {wantMem:x}");
            }
            catch (Exception ex) { bad++; Console.WriteLine($"FAIL {name}: {ex.Message}"); }
        }
        Console.WriteLine($"ATOM.CAS strict emitted IR: {cases.Length - bad}/{cases.Length}; failures={bad}; CPU only, no GPU execution");
        return bad == 0 ? 0 : 1;
    }
}
