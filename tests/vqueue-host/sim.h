/* SPDX-License-Identifier: GPL-2.0 */
#pragma once

/* A G52 job manager and MMU as the shape 1 queue sees them: three job slots
 * that run until the test ends their chain, eight address spaces with the
 * LOCK/FLUSH/UPDATE/UNLOCK commands and AS_STATUS, and the job and MMU
 * interrupt registers. Nothing is translated: a fault is what the test
 * says happened. */
#define SIM_AS 8
#define SIM_SLOTS 3
#define SIM_LOG 64

struct sim_as {
    unsigned long long root;        /* TRANSTAB as latched by UPDATE */
    unsigned memattr;
    int locked;
    unsigned latency;               /* AS_STATUS reads that see ACTIVE after a command */
    unsigned busy;                  /* ... still to come */
    int hang;                       /* AS_STATUS stays ACTIVE */
    unsigned cmds[SIM_LOG], ncmds;
};

struct sim_slot {
    int active;
    unsigned as, cfg;
    unsigned long long jc;
};

struct sim_state {
    struct sim_as as[SIM_AS];
    struct sim_slot slot[SIM_SLOTS];
    unsigned job_raw, mmu_raw;
    unsigned starts, hard_stops, soft_stops;
    /* Each of these should stay 0. */
    unsigned started_unbound, started_locked, started_active, cmd_while_active, flush_unlocked;
    int trace;                      /* print every register write (shape 0 identity) */
};

extern ULONG sim_regs[0x3000 / 4];
extern struct sim_state sim;
void sim_reset(void);
void sim_done(unsigned slot);                       /* the chain on slot ended well */
void sim_fault(unsigned slot, unsigned status, unsigned long long va); /* MMU fault, the chain stalls */
void sim_job_fault(unsigned slot, unsigned js_status); /* a job fault, not the MMU */
unsigned sim_as_count(unsigned as, unsigned command);
