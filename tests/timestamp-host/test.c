/* SPDX-License-Identifier: GPL-2.0 */
/*
 * drivers/maliwddm/timestamp.h against a simulated G52: GPU_CMD, GPU_STATUS
 * and TIMESTAMP_LO/HI, with CNTVCT as the simulated time.
 *   model FREE:  TIMESTAMP runs all the time at gpu_hz. The device data of
 *                December 3, 2026 points at this, at about CNTFRQ / 45.
 *   model GATED: TIMESTAMP moves only while CYCLE_COUNT_START is on.
 * CYCLE_COUNT_ACTIVE appears a set number of GPU_STATUS reads after a
 * start, or never.
 */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "timestamp.h"

_Static_assert(sizeof(MW_COMMAND) == 16, "preserve the existing command layout");
_Static_assert(sizeof(MW_ESCAPE_TIMESTAMP_DATA) == 16, "same layout for all UMD architectures");
_Static_assert(offsetof(MW_ESCAPE_TIMESTAMP_DATA, Cycles) == 8, "timestamp alignment");
_Static_assert(MW_GPU_TIMESTAMP_FREQUENCY_PARAM < MW_GPU_PARAMS, "use existing GPU-info array");
_Static_assert(sizeof(MW_ESCAPE_TIMESTAMP_DIAG_DATA) == 96, "diag layout, all UMD architectures");
_Static_assert(offsetof(MW_ESCAPE_TIMESTAMP_DIAG_DATA, Cycles) == offsetof(MW_ESCAPE_TIMESTAMP_DATA, Cycles),
               "diag starts as the plain read");
_Static_assert(offsetof(MW_ESCAPE_TIMESTAMP_DIAG_DATA, Mode) == offsetof(MW_ESCAPE_TIMESTAMP_DATA, Reserved),
               "Mode is the plain read's Reserved");
_Static_assert(offsetof(MW_ESCAPE_TIMESTAMP_DIAG_DATA, Flags) == 64, "diag u32 block");

#define CPU_HZ 24000000ull

enum model { FREE, GATED };

struct sim {
    enum model model;
    unsigned long long cpu;         /* CNTVCT */
    unsigned long long gpu_hz;
    unsigned long long gpu_base;    /* TIMESTAMP at cpu_origin (FREE) */
    unsigned long long cpu_origin;
    unsigned long long gated;       /* GATED: ticks accumulated */
    unsigned long long gated_from;  /* cpu at the last start */
    int started;
    int active_after;               /* GPU_STATUS reads until ACTIVE; -1 never */
    int status_reads;
    int start_reads;                /* status_reads at the last start */
    unsigned starts, stops, cmd_writes;
    int hi_glitch;                  /* HI reads that come back changed */
};

static unsigned long long gpu_value(struct sim *s)
{
    if (s->model == FREE)
        return s->gpu_base + (s->cpu - s->cpu_origin) * s->gpu_hz / CPU_HZ;
    return s->gated + (s->started ? (s->cpu - s->gated_from) * s->gpu_hz / CPU_HZ : 0);
}

static mw_u32 sim_read(void *c, mw_u32 off)
{
    struct sim *s = c;
    s->cpu += 2;                    /* an MMIO read takes time */
    switch (off) {
    case MW_TS_REG_GPU_STATUS:
        s->status_reads++;
        return (s->started && s->active_after >= 0 && s->status_reads - s->start_reads > s->active_after)
            ? MW_TS_STATUS_ACTIVE : 0;
    case MW_TS_REG_TIMESTAMP_LO:
        return (mw_u32)gpu_value(s);
    case MW_TS_REG_TIMESTAMP_HI:
        if (s->hi_glitch) {
            s->hi_glitch--;
            return (mw_u32)(gpu_value(s) >> 32) + (unsigned)s->hi_glitch + 1;
        }
        return (mw_u32)(gpu_value(s) >> 32);
    }
    assert(0);
    return 0;
}

static void sim_write(void *c, mw_u32 off, mw_u32 v)
{
    struct sim *s = c;
    assert(off == MW_TS_REG_GPU_CMD);
    s->cmd_writes++;
    if (v == MW_TS_CMD_START) {
        s->starts++;
        if (!s->started) {
            s->started = 1;
            s->gated_from = s->cpu;
            s->start_reads = s->status_reads;
        }
    } else if (v == MW_TS_CMD_STOP) {
        s->stops++;
        if (s->started) {
            s->gated += (s->cpu - s->gated_from) * s->gpu_hz / CPU_HZ;
            s->started = 0;
        }
    } else {
        assert(0);
    }
}

static mw_u64 sim_now(void *c)
{
    struct sim *s = c;
    s->cpu += 1;
    return s->cpu;
}

static void sim_init(struct sim *s, MW_TS_HW *h, enum model m, unsigned long long gpu_hz)
{
    memset(s, 0, sizeof(*s));
    s->model = m;
    s->gpu_hz = gpu_hz;
    s->cpu = 37ull * CPU_HZ;        /* firmware time before StartDevice */
    s->gpu_base = 1000;
    s->cpu_origin = s->cpu;
    s->active_after = 3;
    h->Read = sim_read;
    h->Write = sim_write;
    h->Now = sim_now;
    h->Context = s;
}

static void advance_ms(struct sim *s, unsigned long long ms)
{
    s->cpu += ms * CPU_HZ / 1000;
}

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

/* ns between two values at a rate, as Mesa's pan_gpu_time_to_ns */
static double ns_between(mw_u64 a, mw_u64 b, mw_u64 hz)
{
    return (double)(b - a) * 1e9 / (double)hz;
}

/* within 50 ppm (one tick in 150 ms at 524 kHz is 13 ppm), at least 2 Hz */
static int near_hz(mw_u64 got, mw_u64 want)
{
    const mw_u64 tol = want / 20000 > 2 ? want / 20000 : 2;
    return got + tol >= want && got <= want + tol;
}

static int test_read_pair(void)
{
    struct sim s;
    MW_TS_HW h;
    mw_u64 v = 0;

    sim_init(&s, &h, FREE, CPU_HZ);
    s.gpu_base = 0x2ffff0000ull;
    CHECK(MwTsReadPair(&h, &v) && (v >> 32) == 2);
    s.hi_glitch = 1;                /* first HI differs: one retry */
    CHECK(MwTsReadPair(&h, &v) && (v >> 32) == 2);
    s.hi_glitch = 7;                /* HI never settles */
    CHECK(!MwTsReadPair(&h, &v));
    return 0;
}

static int test_rate_math(void)
{
    CHECK(MwTsRateHz(24000000, 24000000, CPU_HZ) == CPU_HZ);
    CHECK(MwTsRateHz(524288, 24000000, CPU_HZ) == 524288);
    CHECK(MwTsRateHz(0, 24000000, CPU_HZ) == 0);
    CHECK(MwTsRateHz(1, 0, CPU_HZ) == 0);
    {
        /* 30 days at 24 MHz on both sides, and at 1/45: past a 64-bit product */
        const mw_u64 cpu = 30ull * 86400 * CPU_HZ;
        CHECK(near_hz(MwTsRateHz(cpu, cpu, CPU_HZ), CPU_HZ));
        CHECK(near_hz(MwTsRateHz(cpu / 45, cpu, CPU_HZ), CPU_HZ / 45));
        /* a 1 GHz CNTFRQ (ARMv9.1 boards) */
        CHECK(near_hz(MwTsRateHz(100000000000ull, 100000000000ull, 1000000000ull), 1000000000ull));
    }
    return 0;
}

/* The device's case: TIMESTAMP free-running at about CNTFRQ / 45. */
static int test_measured_slow_rate(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g0, c0, g1, c1;
    mw_u32 f;
    const mw_u64 gpu_hz = 524288;   /* 2^19: CNTFRQ / 45.8 */

    sim_init(&s, &h, FREE, gpu_hz);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g0, &c0, &f));                  /* StartDevice anchor */
    CHECK((f & MW_TS_FLAG_ACTIVE_SEEN) && (f & MW_TS_FLAG_ANCHORED));
    CHECK(s.starts == 1 && s.stops == 1 && !s.started && t.Refs == 0);
    CHECK(MwTsReportedHz(&t) == 0);

    advance_ms(&s, 50);                                     /* a GPU-info too soon */
    CHECK(MwTsRead(&t, &h, &g1, &c1, &f));
    CHECK(MwTsReportedHz(&t) == 0 && !(f & MW_TS_FLAG_RATE_FROZEN));

    advance_ms(&s, 2000);                                   /* DWM's GPU-info */
    CHECK(MwTsRead(&t, &h, &g1, &c1, &f));
    CHECK(f & MW_TS_FLAG_RATE_FROZEN);
    CHECK(near_hz(MwTsReportedHz(&t), gpu_hz));
    {
        /* frozen: a later read does not move it */
        const mw_u64 before = t.GpuHz;
        advance_ms(&s, 60000);
        CHECK(MwTsRead(&t, &h, &g1, &c1, &f));
        CHECK(t.GpuHz == before);
    }
    {
        /* the probe's sleeps, read at the reported rate, and at 2740's */
        static const unsigned sleeps[] = {10, 100, 1000};
        for (unsigned i = 0; i < 3; i++) {
            CHECK(MwTsRead(&t, &h, &g0, &c0, &f));
            advance_ms(&s, sleeps[i]);
            CHECK(MwTsRead(&t, &h, &g1, &c1, &f));
            const double ms = ns_between(g0, g1, MwTsReportedHz(&t)) / 1e6;
            CHECK(ms > sleeps[i] * 0.995 && ms < sleeps[i] * 1.005 + 0.01);
            CHECK(ns_between(g0, g1, CPU_HZ) / 1e6 < sleeps[i] / 40.0);
        }
    }
    return 0;
}

/* If TIMESTAMP were the system counter, as Linux Panfrost assumes. */
static int test_measured_cntfrq(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, FREE, CPU_HZ);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    advance_ms(&s, 100);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK(near_hz(MwTsReportedHz(&t), CPU_HZ));
    return 0;
}

/* A counter that moves only while started: the rate comes out near zero,
 * is rejected, and the timer queries stay off. */
static int test_gated_rejected(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, GATED, CPU_HZ);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    advance_ms(&s, 3000);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK((f & MW_TS_FLAG_RATE_REJECTED) && !(f & MW_TS_FLAG_RATE_FROZEN));
    CHECK(MwTsReportedHz(&t) == 0 && t.GpuHz < CPU_HZ / MW_TS_MIN_DIVISOR);
    advance_ms(&s, 3000);
    CHECK(MwTsRead(&t, &h, &g, &c, &f) && MwTsReportedHz(&t) == 0);
    return 0;
}

/* A rate above 2 * CNTFRQ is rejected too. */
static int test_fast_rejected(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, FREE, 3 * CPU_HZ);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    advance_ms(&s, 200);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK((f & MW_TS_FLAG_RATE_REJECTED) && MwTsReportedHz(&t) == 0);
    return 0;
}

/* Reference counting: the running chain and an escape share the counter.
 * The sequences are the ones command.c makes: Kick (get), Reap done, fault
 * or timeout (put, then a reset for a fault), soft-stop (put) and resume
 * (get), SyncReset (put, reset), adapter stop (put, reset). */
static int test_refcount(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, FREE, 524288);
    MwTsInit(&t, CPU_HZ);

    CHECK(MwTsRead(&t, &h, &g, &c, &f));                    /* escape alone */
    CHECK(s.starts == 1 && s.stops == 1 && t.Refs == 0);

    CHECK(MwTsGet(&t, &h) == MW_TS_FLAG_ACTIVE_SEEN);       /* Kick */
    CHECK(s.starts == 2 && t.Refs == 1 && s.started);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));                    /* escape during it */
    CHECK(s.starts == 2 && s.stops == 1 && s.started && t.Refs == 1);
    MwTsPut(&t, &h);                                        /* Reap: done */
    CHECK(s.stops == 2 && !s.started && t.Refs == 0);

    (void)MwTsGet(&t, &h);                                  /* soft-stop, resume */
    MwTsPut(&t, &h);
    (void)MwTsGet(&t, &h);
    MwTsPut(&t, &h);
    CHECK(s.starts == 4 && s.stops == 4 && t.Refs == 0);

    {
        const unsigned w = s.cmd_writes;                    /* a put with nothing held */
        MwTsPut(&t, &h);
        CHECK(t.Underflows == 1 && s.cmd_writes == w && t.Refs == 0);
    }

    /* A reset with a reference still counted (the bug class N2 named):
     * the hardware counter is stopped, and the next get must START. */
    (void)MwTsGet(&t, &h);
    s.started = 0;
    MwTsHardwareReset(&t);
    CHECK(t.Refs == 0);
    (void)MwTsGet(&t, &h);
    CHECK(s.started && s.starts == 6);
    MwTsPut(&t, &h);
    CHECK(!s.started && t.Refs == 0);

    /* The measured rate survives a reset (MwTsHardwareReset keeps it). */
    advance_ms(&s, 300);
    CHECK(MwTsRead(&t, &h, &g, &c, &f) && MwTsReportedHz(&t) != 0);
    {
        const mw_u64 hz = MwTsReportedHz(&t);
        MwTsHardwareReset(&t);
        CHECK(MwTsReportedHz(&t) == hz);
    }
    return 0;
}

/* CYCLE_COUNT_ACTIVE: waited for, bounded, and given up on if never seen. */
static int test_active_wait(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    const mw_u64 limit = CPU_HZ / (1000000u / MW_TS_ACTIVE_WAIT_US);

    sim_init(&s, &h, FREE, 524288);
    MwTsInit(&t, CPU_HZ);
    s.active_after = 20;
    CHECK(MwTsGet(&t, &h) == MW_TS_FLAG_ACTIVE_SEEN);
    CHECK(s.status_reads - s.start_reads == 21 && t.LastWait > 0 && t.LastWait <= limit);
    MwTsPut(&t, &h);

    s.active_after = -1;                                    /* never comes */
    for (unsigned i = 0; i < 4; i++) {
        const unsigned long long before = s.cpu;
        CHECK(MwTsGet(&t, &h) == 0);
        CHECK(s.cpu - before <= limit + 16);                /* bounded */
        MwTsPut(&t, &h);
    }
    /* it was seen once, so it is still waited for */
    CHECK(!(t.Flags & MW_TS_FLAG_NO_ACTIVE_BIT) && t.ActiveTimeouts == 4);

    MwTsInit(&t, CPU_HZ);                                   /* never seen at all */
    for (unsigned i = 0; i < MW_TS_ACTIVE_GIVE_UP; i++) {
        CHECK(MwTsGet(&t, &h) == 0);
        MwTsPut(&t, &h);
    }
    CHECK(t.Flags & MW_TS_FLAG_NO_ACTIVE_BIT);
    {
        const int reads = s.status_reads;
        CHECK(MwTsGet(&t, &h) == 0 && s.status_reads == reads && t.LastWait == 0);
        MwTsPut(&t, &h);
    }
    {
        /* the rate is still measured in that mode */
        mw_u64 g, c;
        mw_u32 f;
        CHECK(MwTsRead(&t, &h, &g, &c, &f));
        advance_ms(&s, 500);
        CHECK(MwTsRead(&t, &h, &g, &c, &f));
        CHECK(near_hz(MwTsReportedHz(&t), 524288));
    }
    return 0;
}

/* A read that never saw ACTIVE, while ACTIVE is still waited for, is not
 * used for the measurement: it may be a stale value. */
static int test_unseen_not_sampled(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, FREE, 524288);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g, &c, &f) && (t.Flags & MW_TS_FLAG_ANCHORED));
    s.active_after = -1;
    advance_ms(&s, 300);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK(!(f & MW_TS_FLAG_ACTIVE_SEEN) && MwTsReportedHz(&t) == 0);
    s.active_after = 0;
    CHECK(MwTsRead(&t, &h, &g, &c, &f) && near_hz(MwTsReportedHz(&t), 524288));
    return 0;
}

/* A reset that clears TIMESTAMP before the rate is measured: anchor again. */
static int test_reanchor(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c;
    mw_u32 f;

    sim_init(&s, &h, FREE, 524288);
    MwTsInit(&t, CPU_HZ);
    s.gpu_base = 5000000;
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    advance_ms(&s, 40);
    s.gpu_base = 0;
    s.cpu_origin = s.cpu;
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK(t.Reanchors == 1 && MwTsReportedHz(&t) == 0);
    advance_ms(&s, 150);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    CHECK(near_hz(MwTsReportedHz(&t), 524288));
    return 0;
}

/* GL on the device's rate: CPU reads (the escape) and GPU-written values
 * (a timestamp chain reading the same register) on one timeline, and an
 * elapsed query nonzero and below the wall time around it. */
static int test_gl_view(void)
{
    struct sim s;
    MW_TS_HW h;
    MW_TS_STATE t;
    mw_u64 g, c, cpu0, cpu1, gpu_begin, gpu_end, other;
    mw_u32 f;

    sim_init(&s, &h, FREE, 524288);
    MwTsInit(&t, CPU_HZ);
    CHECK(MwTsRead(&t, &h, &g, &c, &f));
    advance_ms(&s, 5000);
    CHECK(MwTsRead(&t, &h, &g, &c, &f) && MwTsReportedHz(&t) != 0);
    const mw_u64 hz = MwTsReportedHz(&t);

    CHECK(MwTsRead(&t, &h, &cpu0, &c, &f));                 /* glGetInteger64v */
    advance_ms(&s, 1);
    (void)MwTsGet(&t, &h);                                  /* Kick, timestamp chain */
    CHECK(MwTsReadPair(&h, &gpu_begin));                    /* WRITE_VALUE */
    advance_ms(&s, 3);                                      /* the work */
    CHECK(MwTsRead(&t, &h, &other, &c, &f));                /* another process's read */
    CHECK(MwTsReadPair(&h, &gpu_end));                      /* WRITE_VALUE */
    MwTsPut(&t, &h);                                        /* Reap */
    advance_ms(&s, 1);
    CHECK(MwTsRead(&t, &h, &cpu1, &c, &f));                 /* glGetInteger64v */
    CHECK(t.Refs == 0 && !s.started);

    CHECK(cpu0 < gpu_begin && gpu_begin < other && other < gpu_end && gpu_end < cpu1);
    const double elapsed = ns_between(gpu_begin, gpu_end, hz);
    const double wall = ns_between(cpu0, cpu1, hz);
    CHECK(elapsed > 2.9e6 && elapsed < 3.1e6 && elapsed < wall);
    CHECK(wall > 4.9e6 && wall < 5.1e6);
    return 0;
}

int main(void)
{
    int (*const tests[])(void) = {
        test_read_pair, test_rate_math, test_measured_slow_rate, test_measured_cntfrq,
        test_gated_rejected, test_fast_rejected, test_refcount, test_active_wait,
        test_unseen_not_sampled, test_reanchor, test_gl_view,
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
        if (tests[i]())
            return 1;
    printf("timestamp-host: %u checks (ABI, HI/LO/HI, rate math, measured rate at CNTFRQ/45.8 "
           "and CNTFRQ, gated and fast rejected, refcount, ACTIVE wait, reanchor, GL view) PASS\n",
           checks);
    return 0;
}
