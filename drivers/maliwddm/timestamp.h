/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Mali system timestamp (GPU_CONTROL TIMESTAMP_LO/HI) for GL timer
 * queries: what the KMD reads for the UMD, and what WRITE_VALUE
 * SYSTEM_TIMESTAMP jobs write. Pure code with no kernel headers: the driver
 * passes in its register and counter accessors, and tests/timestamp-host
 * passes simulated ones.
 *
 * 1. The rate is measured, not assumed. 7.11.47.2740 reported CNTFRQ_EL0
 *    (24 MHz) as the rate, as Linux Panfrost does, and the device read a
 *    10 ms sleep as 0.3-0.6 ms. The absolute values say why: about 4.06 s
 *    some 150 s after power-on, then 1.64 s more over the next 73 s. So
 *    the RK3576 feeds the G52 a timestamp that runs about 45 times slower
 *    than CNTVCT. The KMD pairs TIMESTAMP with CNTVCT_EL0 at StartDevice
 *    (the anchor) and again later. GPU-info parameter 42 reports the rate
 *    measured over at least MW_TS_MIN_BASELINE_MS of CNTVCT, frozen from
 *    then on. A rate outside [CNTFRQ / MW_TS_MIN_DIVISOR, 2 * CNTFRQ] is
 *    rejected, and the timer queries stay off, as with a KMD that has
 *    none. A counter that only moves while it is started would show a
 *    rate near zero; it cannot give GL one timeline, and no queries is
 *    better than wrong ones.
 *
 * 2. CYCLE_COUNT_START "starts the cycle counter, and system timestamp
 *    propagation" (kbase mali_kbase_regmap_jm_macros.h). Here it is a
 *    reference count, as in panfrost_cycle_counter_get/put: the running
 *    timestamp chain holds one, and a CPU read holds one for the length of
 *    the read. kbase_backend_get_gpu_time waits for
 *    GPU_STATUS.CYCLE_COUNT_ACTIVE before it reads; 2740 did not wait.
 *    Here the wait is bounded, because it runs at the device's interrupt
 *    level. After MW_TS_ACTIVE_GIVE_UP timed-out waits in a row, with the
 *    bit never seen, the driver stops waiting for it.
 *
 * Every function runs at one level: the device's interrupt level in the
 * driver (inside DxgkCbSynchronizeExecution or the ISR), or StartDevice
 * before anything else touches the GPU.
 */
#pragma once
#include "maliwddm_abi.h"

#define MW_TS_REG_GPU_CMD           0x030u
#define MW_TS_REG_GPU_STATUS        0x034u
#define MW_TS_REG_TIMESTAMP_LO      0x098u
#define MW_TS_REG_TIMESTAMP_HI      0x09Cu
#define MW_TS_CMD_START             0x05u
#define MW_TS_CMD_STOP              0x06u
#define MW_TS_STATUS_ACTIVE         (1u << 6)   /* GPU_STATUS.CYCLE_COUNT_ACTIVE */

#define MW_TS_MIN_BASELINE_MS       100u    /* the CNTVCT span a rate is measured over */
#define MW_TS_MIN_DIVISOR           4096u   /* the slowest rate taken: CNTFRQ / 4096 */
#define MW_TS_ACTIVE_WAIT_US        50u     /* the longest one start waits for ACTIVE */
#define MW_TS_ACTIVE_GIVE_UP        4u

/* Flags: MW_TS_STATE.Flags, and MW_ESCAPE_TIMESTAMP_DIAG_DATA.Flags. */
#define MW_TS_FLAG_ACTIVE_SEEN      0x01u   /* this read saw CYCLE_COUNT_ACTIVE */
#define MW_TS_FLAG_RATE_FROZEN      0x02u   /* rate measured and reported */
#define MW_TS_FLAG_RATE_REJECTED    0x04u   /* rate measured, out of range: no queries */
#define MW_TS_FLAG_NO_ACTIVE_BIT    0x08u   /* ACTIVE never seen: no longer waited for */
#define MW_TS_FLAG_ANCHORED         0x10u

typedef struct _MW_TS_HW {
    mw_u32 (*Read)(void *Context, mw_u32 Offset);
    void (*Write)(void *Context, mw_u32 Offset, mw_u32 Value);
    mw_u64 (*Now)(void *Context);           /* CNTVCT_EL0 */
    void *Context;
} MW_TS_HW;

typedef struct _MW_TS_STATE {
    mw_u32 Refs;                /* holders of CYCLE_COUNT_START */
    mw_u32 Flags;               /* MW_TS_FLAG_RATE_*, NO_ACTIVE_BIT, ANCHORED */
    mw_u32 ActiveMissRun;       /* timed-out waits in a row */
    mw_u32 ActiveSeen;          /* waits that saw the bit */
    mw_u32 ActiveTimeouts;      /* waits that did not */
    mw_u32 Underflows;          /* a put without a get (a bug, counted) */
    mw_u32 Starts;              /* CYCLE_COUNT_START writes */
    mw_u32 Reanchors;           /* TIMESTAMP went backwards (a reset cleared it) */
    mw_u64 CpuHz;               /* CNTFRQ_EL0 */
    mw_u64 GpuHz;               /* the measured rate, once RATE_FROZEN or RATE_REJECTED */
    mw_u64 AnchorGpu, AnchorCpu;
    mw_u64 LastWait;            /* CNTVCT ticks the last get waited */
} MW_TS_STATE;

static __inline void MwTsInit(MW_TS_STATE *S, mw_u64 CpuHz)
{
    const MW_TS_STATE zero = {0};
    *S = zero;
    S->CpuHz = CpuHz;
}

/* The GPU was reset (fault, TDR, adapter stop). The counter is stopped in
 * hardware, so nobody holds it. The measured rate stays. */
static __inline void MwTsHardwareReset(MW_TS_STATE *S)
{
    S->Refs = 0;
}

/* If LO wrapped during the read, keep the new HI and retry with a new LO. */
static __inline int MwTsReadPair(const MW_TS_HW *H, mw_u64 *Cycles)
{
    mw_u32 hi = H->Read(H->Context, MW_TS_REG_TIMESTAMP_HI);
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        const mw_u32 lo = H->Read(H->Context, MW_TS_REG_TIMESTAMP_LO);
        const mw_u32 nextHi = H->Read(H->Context, MW_TS_REG_TIMESTAMP_HI);
        if (hi == nextHi) {
            *Cycles = ((mw_u64)hi << 32) | lo;
            return 1;
        }
        hi = nextHi;
    }
    return 0;
}

/* Take a reference; the first one starts the counter. Then wait, bounded,
 * for CYCLE_COUNT_ACTIVE. Returns MW_TS_FLAG_ACTIVE_SEEN or 0. */
static __inline mw_u32 MwTsGet(MW_TS_STATE *S, const MW_TS_HW *H)
{
    const mw_u64 limit = S->CpuHz / (1000000u / MW_TS_ACTIVE_WAIT_US);
    mw_u64 start, now;

    if (S->Refs++ == 0) {
        H->Write(H->Context, MW_TS_REG_GPU_CMD, MW_TS_CMD_START);
        S->Starts++;
    }
    S->LastWait = 0;
    if (S->Flags & MW_TS_FLAG_NO_ACTIVE_BIT)
        return 0;
    start = now = H->Now(H->Context);
    for (;;) {
        if (H->Read(H->Context, MW_TS_REG_GPU_STATUS) & MW_TS_STATUS_ACTIVE) {
            S->LastWait = now - start;
            S->ActiveSeen++;
            S->ActiveMissRun = 0;
            return MW_TS_FLAG_ACTIVE_SEEN;
        }
        now = H->Now(H->Context);
        if (now - start > limit)
            break;
    }
    S->LastWait = now - start;
    S->ActiveTimeouts++;
    if (++S->ActiveMissRun >= MW_TS_ACTIVE_GIVE_UP && S->ActiveSeen == 0)
        S->Flags |= MW_TS_FLAG_NO_ACTIVE_BIT;
    return 0;
}

/* Drop a reference; the last one stops the counter. */
static __inline void MwTsPut(MW_TS_STATE *S, const MW_TS_HW *H)
{
    if (S->Refs == 0) {
        S->Underflows++;
        return;
    }
    if (--S->Refs == 0)
        H->Write(H->Context, MW_TS_REG_GPU_CMD, MW_TS_CMD_STOP);
}

/* GpuSpan * CpuHz / CpuSpan, rounded, without a 128-bit product: the spans
 * are shifted down together until the product fits. */
static __inline mw_u64 MwTsRateHz(mw_u64 GpuSpan, mw_u64 CpuSpan, mw_u64 CpuHz)
{
    while (GpuSpan >= (1ull << 37) || CpuHz >= (1ull << 26)) {
        if (GpuSpan >= (1ull << 37))
            GpuSpan >>= 1;
        else
            CpuHz >>= 1;
        CpuSpan >>= 1;
    }
    if (CpuSpan == 0)
        return 0;
    return (GpuSpan * CpuHz + CpuSpan / 2) / CpuSpan;
}

/* One (TIMESTAMP, CNTVCT) pair, read together with the counter active. The
 * first pair is the anchor. The first later pair at least
 * MW_TS_MIN_BASELINE_MS on decides the rate, once. If TIMESTAMP goes
 * backwards (a GPU reset cleared it), the measurement starts over. */
static __inline void MwTsSample(MW_TS_STATE *S, mw_u64 Gpu, mw_u64 Cpu)
{
    mw_u64 hz;

    if (S->Flags & (MW_TS_FLAG_RATE_FROZEN | MW_TS_FLAG_RATE_REJECTED))
        return;
    if (!(S->Flags & MW_TS_FLAG_ANCHORED) || Gpu < S->AnchorGpu || Cpu < S->AnchorCpu) {
        if (S->Flags & MW_TS_FLAG_ANCHORED)
            S->Reanchors++;
        S->AnchorGpu = Gpu;
        S->AnchorCpu = Cpu;
        S->Flags |= MW_TS_FLAG_ANCHORED;
        return;
    }
    if (S->CpuHz == 0 || Cpu - S->AnchorCpu < S->CpuHz / 1000u * MW_TS_MIN_BASELINE_MS)
        return;
    hz = MwTsRateHz(Gpu - S->AnchorGpu, Cpu - S->AnchorCpu, S->CpuHz);
    S->GpuHz = hz;
    if (hz < S->CpuHz / MW_TS_MIN_DIVISOR || hz > 2 * S->CpuHz)
        S->Flags |= MW_TS_FLAG_RATE_REJECTED;
    else
        S->Flags |= MW_TS_FLAG_RATE_FROZEN;
}

/* The rate GPU-info reports; 0 means none, and the timer queries stay off. */
static __inline mw_u64 MwTsReportedHz(const MW_TS_STATE *S)
{
    return (S->Flags & MW_TS_FLAG_RATE_FROZEN) ? S->GpuHz : 0;
}

/* A CPU read: hold the counter, read TIMESTAMP and then CNTVCT, feed the
 * pair to the measurement, and let go. Returns 0 if TIMESTAMP never gave
 * the same HI twice. */
static __inline int MwTsRead(MW_TS_STATE *S, const MW_TS_HW *H, mw_u64 *Gpu, mw_u64 *Cpu,
                             mw_u32 *Flags)
{
    const mw_u32 seen = MwTsGet(S, H);
    const int ok = MwTsReadPair(H, Gpu);
    *Cpu = H->Now(H->Context);
    MwTsPut(S, H);
    if (ok && (seen || (S->Flags & MW_TS_FLAG_NO_ACTIVE_BIT)))
        MwTsSample(S, *Gpu, *Cpu);
    if (Flags != 0)
        *Flags = seen | S->Flags;
    return ok;
}
