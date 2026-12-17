// SPDX-License-Identifier: GPL-2.0
/* The simulated G52 of sim.h. Register reads and writes of the extracted
 * driver code land here through the mock's READ/WRITE_REGISTER_ULONG. */
#include <stdio.h>
#include "ntddk.h"
#include "../../drivers/common/maligpu.h"
#include "sim.h"

ULONG sim_regs[0x3000 / 4];
struct sim_state sim;

#define R(o) sim_regs[(o) / 4]

void sim_reset(void)
{
    int trace = sim.trace;

    memset(sim_regs, 0, sizeof(sim_regs));
    memset(&sim, 0, sizeof(sim));
    sim.trace = trace;
    R(GPU_AS_PRESENT) = 0xff;
    R(GPU_JS_PRESENT) = 0x7;
}

static void end_chain(unsigned slot, ULONG status, int error)
{
    sim.slot[slot].active = 0;
    R(JS_SLOT(slot) + JS_STATUS) = status;
    sim.job_raw |= error ? 1u << (16 + slot) : 1u << slot;
}

void sim_done(unsigned slot)
{
    if (sim.slot[slot].active)
        end_chain(slot, JS_STATUS_DONE, 0);
}

void sim_fault(unsigned slot, unsigned status, unsigned long long va)
{
    unsigned as = sim.slot[slot].as;

    R(AS_REG(as) + AS_FAULTSTATUS) = status;
    R(AS_REG(as) + AS_FAULTADDRESS_LO) = (ULONG)va;
    R(AS_REG(as) + AS_FAULTADDRESS_HI) = (ULONG)(va >> 32);
    sim.mmu_raw |= 1u << as;        /* the chain stays active, stalled */
}

void sim_job_fault(unsigned slot, unsigned js_status)
{
    if (sim.slot[slot].active)
        end_chain(slot, js_status, 1);
}

unsigned sim_as_count(unsigned as, unsigned command)
{
    unsigned n = 0;

    for (unsigned i = 0; i < sim.as[as].ncmds && i < SIM_LOG; i++)
        n += sim.as[as].cmds[i] == command;
    return n;
}

static int as_of(uintptr_t off, unsigned *as, unsigned *reg)
{
    if (off < AS0 || off >= AS_REG(SIM_AS))
        return 0;
    *as = (unsigned)((off - AS0) >> 6);
    *reg = (unsigned)((off - AS0) & 0x3f);
    return 1;
}

ULONG READ_REGISTER_ULONG(volatile ULONG *p)
{
    uintptr_t off = (uintptr_t)p - (uintptr_t)sim_regs;
    unsigned as, reg;

    if (off >= sizeof(sim_regs))
        return *p;
    if (as_of(off, &as, &reg) && reg == AS_STATUS) {
        struct sim_as *a = &sim.as[as];
        if (a->hang)
            return AS_STATUS_ACTIVE;
        if (a->busy) {
            a->busy--;
            return AS_STATUS_ACTIVE;
        }
        return 0;
    }
    switch (off) {
    case JOB_INT_RAWSTAT: return sim.job_raw;
    case JOB_INT_STAT:    return sim.job_raw & R(JOB_INT_MASK);
    case MMU_INT_RAWSTAT: return sim.mmu_raw;
    case MMU_INT_STAT:    return sim.mmu_raw & R(MMU_INT_MASK);
    case GPU_INT_STAT:    return 0;
    case JOB_INT_JS_STATE: {
        ULONG v = 0;
        for (unsigned i = 0; i < SIM_SLOTS; i++)
            v |= sim.slot[i].active ? 1u << i : 0;
        return v;
    }
    default:
        return sim_regs[off / 4];
    }
}

static void as_command(unsigned as, ULONG v)
{
    struct sim_as *a = &sim.as[as];

    if (a->hang || a->busy)
        sim.cmd_while_active++;
    if (a->ncmds < SIM_LOG)
        a->cmds[a->ncmds] = v;
    a->ncmds++;
    switch (v) {
    case AS_COMMAND_LOCK:
        a->locked = 1;
        break;
    case AS_COMMAND_UNLOCK:
        a->locked = 0;
        break;
    case AS_COMMAND_FLUSH_PT:
    case AS_COMMAND_FLUSH_MEM:
        if (!a->locked)
            sim.flush_unlocked++;
        break;
    case AS_COMMAND_UPDATE:
        a->root = ((unsigned long long)R(AS_REG(as) + AS_TRANSTAB_HI) << 32) | R(AS_REG(as) + AS_TRANSTAB_LO);
        a->memattr = R(AS_REG(as) + AS_MEMATTR_LO);
        /* Translation off under a chain: the chain ends, as with a bus fault. */
        if (as != 0 && a->root == 0)
            for (unsigned s = 0; s < SIM_SLOTS; s++)
                if (sim.slot[s].active && sim.slot[s].as == as)
                    end_chain(s, JS_STATUS_TERMINATED, 1);
        break;
    }
    a->busy = a->latency;
}

static void start(unsigned slot)
{
    ULONG base = JS_SLOT(slot);
    ULONG cfg = R(base + JS_CONFIG_NEXT);
    unsigned as = cfg & 0xf;

    sim.starts++;
    if (as != 0 && (sim.as[as].root & 3) != 3)
        sim.started_unbound++;
    if (sim.as[as].locked)
        sim.started_locked++;
    if (sim.slot[slot].active)
        sim.started_active++;
    sim.slot[slot].active = 1;
    sim.slot[slot].as = as;
    sim.slot[slot].cfg = cfg;
    sim.slot[slot].jc = ((ULONG64)R(base + JS_HEAD_NEXT_HI) << 32) | R(base + JS_HEAD_NEXT_LO);
    R(base + JS_STATUS) = JS_STATUS_ACTIVE;
}

static void slot_command(unsigned slot, ULONG v)
{
    ULONG base = JS_SLOT(slot);

    if (!sim.slot[slot].active)
        return;
    if (v == JS_COMMAND_HARD_STOP || v == JS_COMMAND_HARD_STOP_0 || v == JS_COMMAND_HARD_STOP_1) {
        sim.hard_stops++;
        end_chain(slot, JS_STATUS_TERMINATED, 1);
    } else if (v == JS_COMMAND_SOFT_STOP || v == JS_COMMAND_SOFT_STOP_0 || v == JS_COMMAND_SOFT_STOP_1) {
        ULONG64 jc = sim.slot[slot].jc;
        sim.soft_stops++;
        R(base + JS_HEAD_LO) = R(base + JS_TAIL_LO) = (ULONG)jc;
        R(base + JS_HEAD_HI) = R(base + JS_TAIL_HI) = (ULONG)(jc >> 32);
        end_chain(slot, JS_STATUS_STOPPED, 1);
    }
}

void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v)
{
    uintptr_t off = (uintptr_t)p - (uintptr_t)sim_regs;
    unsigned as, reg;

    if (off >= sizeof(sim_regs)) {
        *p = v;
        return;
    }
    if (sim.trace)
        printf("wr %04lx %08x\n", (unsigned long)off, (unsigned)v);
    if (as_of(off, &as, &reg) && reg == AS_COMMAND) {
        as_command(as, v);
        return;
    }
    switch (off) {
    case JOB_INT_CLEAR: sim.job_raw &= ~v; return;
    case MMU_INT_CLEAR: sim.mmu_raw &= ~v; return;
    case GPU_INT_CLEAR: return;
    }
    sim_regs[off / 4] = v;
    for (unsigned s = 0; s < SIM_SLOTS; s++) {
        if (off == JS_SLOT(s) + JS_COMMAND_NEXT && v == JS_COMMAND_START)
            start(s);
        if (off == JS_SLOT(s) + JS_COMMAND)
            slot_command(s, v);
    }
}
