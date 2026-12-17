#!/usr/bin/env python3
"""Run the production AS bind step with a simulated status register."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
header = (root / "drivers/common/maligpu.h").read_text()
regs = re.findall(r"^#define (?:AS0|AS_REG|AS_[A-Z0-9_]+)[( \t].*$", header, re.M)
source = (root / "drivers/common/maligpu.c").read_text()
set_root = source[source.index("static void VirtualAsSetRoot"):source.index("BOOLEAN MkAsProgram(")]
step = source[source.index("BOOLEAN MkAsProgramStep"):source.index("static ULONG VirtualAsFaultMask")]
stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t ULONG;
typedef uint64_t ULONG64;
typedef bool BOOLEAN;
#define TRUE true
#define FALSE false
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof(*(a)))

typedef struct {
    ULONG Commands[4];
    unsigned Count, Polls, Writes;
    ULONG TranLo, TranHi;
    bool Active, Delay;
} MK_GPU;

static ULONG read_reg(MK_GPU *gpu, ULONG reg)
{
    assert(reg == AS_REG(3) + AS_STATUS);
    gpu->Polls++;
    return gpu->Active ? AS_STATUS_ACTIVE : 0;
}

static void write_reg(MK_GPU *gpu, ULONG reg, ULONG value)
{
    assert(!gpu->Active);
    gpu->Writes++;
    if (reg == AS_REG(3) + AS_COMMAND) {
        assert(gpu->Count < 4);
        gpu->Commands[gpu->Count++] = value;
        gpu->Active = gpu->Delay;
    } else if (reg == AS_REG(3) + AS_TRANSTAB_LO) {
        assert(gpu->Count == 2);
        gpu->TranLo = value;
    } else if (reg == AS_REG(3) + AS_TRANSTAB_HI) {
        gpu->TranHi = value;
    }
}

#define MK_RD(gpu, reg) read_reg(gpu, reg)
#define MK_WR(gpu, reg, value) write_reg(gpu, reg, value)
"""
test = r"""
static void check_commands(const MK_GPU *gpu)
{
    assert(gpu->Count == 4);
    assert(gpu->Commands[0] == AS_COMMAND_LOCK);
    assert(gpu->Commands[1] == AS_COMMAND_FLUSH_MEM);
    assert(gpu->Commands[2] == AS_COMMAND_UPDATE);
    assert(gpu->Commands[3] == AS_COMMAND_UNLOCK);
    assert(gpu->TranLo == 0x23456007u && gpu->TranHi == 1);
}

int main(void)
{
    const ULONG64 root = 0x123456000ull;
    ULONG step = 0;
    MK_GPU gpu = {0};
    assert(MkAsProgramStep(&gpu, 3, root, &step));
    assert(gpu.Polls == 5);
    check_commands(&gpu);

    gpu = (MK_GPU){.Active = true, .Delay = true};
    step = 0;
    assert(!MkAsProgramStep(&gpu, 3, root, &step));
    assert(step == 0 && gpu.Writes == 0 && gpu.Polls == 1);
    for (unsigned i = 1; i <= 4; i++) {
        gpu.Active = false;
        assert(!MkAsProgramStep(&gpu, 3, root, &step));
        assert(step == i && gpu.Count == i);
        unsigned writes = gpu.Writes, polls = gpu.Polls;
        assert(!MkAsProgramStep(&gpu, 3, root, &step));
        assert(gpu.Writes == writes && gpu.Polls == polls + 1);
    }
    gpu.Active = false;
    assert(MkAsProgramStep(&gpu, 3, root, &step));
    check_commands(&gpu);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    c = Path(tmp) / "bind.c"
    exe = Path(tmp) / "bind"
    c.write_text("\n".join(regs) + "\n" + stub + set_root + step + test)
    subprocess.run([os.environ.get("CC", "clang-22"), "-std=c11", "-g", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=address,undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([exe], check=True)
print("AS programming: immediate and deferred steps passed")
