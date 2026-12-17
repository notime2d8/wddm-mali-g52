// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/slots_calc.h: when maliwddm starts a second job chain
 * beside a running one (JobSlotOverlap), the render command check, and the
 * busy time with two slots.
 *
 * Besides the decision itself, a model of command.c's Kick/Reap/PromoteOv
 * runs queues of submissions through it (the FurMark shape, and random
 * ones) and checks what the driver has to keep:
 *   - a submission's chains run one after another, in order;
 *   - at most one chain per slot, and only the head's and the next one's;
 *   - fences complete in submission order, each after all of its chains;
 *   - setting 0, and setting 1 with no marked chain, never run two chains;
 *   - setting 2 overlaps unmarked chains of different devices only;
 *   - no overlap starts while a clock change or a preemption waits;
 *   - Busy is the union of the chains' run times, Overlap their
 *     intersection, and with one chain at a time Busy is the slot sum.
 */
#include <stdio.h>
#include <string.h>
#include "slots_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ---- the render command check ---- */

static void commands(void)
{
    CHECK(MwCmdValid(MW_CMD_JOB, 0, 0x1000), "a job on slot 0");
    CHECK(MwCmdValid(MW_CMD_JOB, 1, 0x1000), "a job on slot 1");
    CHECK(MwCmdValid(MW_CMD_JOB_TIMESTAMP, 1, 0x1000), "a timestamp job");
    CHECK(MwCmdValid(MW_CMD_JOB | MW_CMD_FLAG_OVERLAP, 1, 0x1000), "a marked job");
    CHECK(MwCmdValid(MW_CMD_JOB_TIMESTAMP | MW_CMD_FLAG_OVERLAP, 0, 0x1000), "a marked timestamp job");
    CHECK(!MwCmdValid(0, 0, 0x1000), "kind 0");
    CHECK(!MwCmdValid(3, 0, 0x1000), "kind 3");
    CHECK(!MwCmdValid(MW_CMD_FLAG_OVERLAP, 0, 0x1000), "a flag without a kind");
    CHECK(!MwCmdValid(MW_CMD_JOB | 0x200, 0, 0x1000), "an unknown flag");
    CHECK(!MwCmdValid(MW_CMD_JOB | 0x80000000ul, 0, 0x1000), "the top bit");
    CHECK(!MwCmdValid(MW_CMD_JOB, 2, 0x1000), "slot 2");
    CHECK(!MwCmdValid(MW_CMD_JOB, 0, 0), "no chain");
    CHECK(MwOverlapMode(0) == 0 && MwOverlapMode(1) == 1 && MwOverlapMode(2) == 2 && MwOverlapMode(7) == 2 &&
              MwOverlapMode(0xFFFFFFFFul) == 2,
          "setting clamp");
    CHECK(MW_OVERLAP_DEFAULT == MW_OVERLAP_MARKED, "default 1");
}

/* ---- the decision, one condition at a time ---- */

static MW_OV_VIEW furmark(void)
{
    /* Frame N's fragment chain runs (its vertex/tiler chain is done);
     * frame N+1 waits with its marked vertex/tiler chain first. */
    MW_OV_VIEW v;
    memset(&v, 0, sizeof(v));
    v.Mode = MW_OVERLAP_MARKED;
    v.GpuUp = 1;
    v.HeadRunning = 1;
    v.HeadSlot = 0;
    v.QCount = 2;
    v.HeadNext = 2;
    v.HeadCount = 2;
    v.SecondNext = 0;
    v.SecondCount = 2;
    v.SecondType = MW_CMD_JOB | MW_CMD_FLAG_OVERLAP;
    v.SecondSlot = 1;
    v.SameDevice = 1;
    return v;
}

static void decide(void)
{
    MW_OV_VIEW v = furmark();
    CHECK(MwOvDecide(&v) == MW_OV_START, "the FurMark shape, marked");

    v = furmark(); v.Mode = MW_OVERLAP_OFF;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "setting 0");
    v = furmark(); v.GpuUp = 0;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "GPU down");
    v = furmark(); v.HeadRunning = 0;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "nothing runs: the head path starts it");
    v = furmark(); v.OvRunning = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "one overlap chain at a time");
    v = furmark(); v.QCount = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "nothing queued behind the head");
    v = furmark(); v.PreemptPending = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "a preemption waits");
    v = furmark(); v.ClkPending = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "a clock change waits");
    v = furmark(); v.HeadNext = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "the head has chains left to start");
    v = furmark(); v.HeadSlot = 1;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "the head's chain is not a fragment chain");
    v = furmark(); v.SecondNext = 2;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "the next one has nothing left to start");
    v = furmark(); v.SecondResumeTail = 0x4000;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "a resume of a soft-stop");
    v = furmark(); v.SecondSlot = 0;
    CHECK(MwOvDecide(&v) == MW_OV_NO, "a fragment chain next: slot 0 is busy");
    v = furmark(); v.SecondType = MW_CMD_JOB;
    CHECK(MwOvDecide(&v) == MW_OV_UNMARKED, "unmarked, same device, setting 1");
    v.SameDevice = 0;
    CHECK(MwOvDecide(&v) == MW_OV_UNMARKED, "unmarked, other device, setting 1");
    v.Mode = MW_OVERLAP_DEVICES;
    CHECK(MwOvDecide(&v) == MW_OV_START, "unmarked, other device, setting 2");
    v.SameDevice = 1;
    CHECK(MwOvDecide(&v) == MW_OV_UNMARKED, "unmarked, same device, setting 2");
    v = furmark(); v.SecondType = MW_CMD_JOB_TIMESTAMP | MW_CMD_FLAG_OVERLAP;
    CHECK(MwOvDecide(&v) == MW_OV_START, "a marked timestamp chain");
    v = furmark(); v.SecondNext = 1; v.SecondCount = 3;
    CHECK(MwOvDecide(&v) == MW_OV_START, "a later chain of the next one (its first ran beside the head)");
}

/* ---- busy time ---- */

static void busy(void)
{
    MW_BUSY b;
    memset(&b, 0, sizeof(b));
    /* One at a time: [10,20) and [25,40). */
    MwBusyCredit(&b, 0, 10);
    MwBusyCredit(&b, 1, 20);
    MwBusyCredit(&b, 0, 25);
    MwBusyCredit(&b, 1, 40);
    CHECK(b.Busy == 25 && b.Overlap == 0, "one at a time: %llu %llu", b.Busy, b.Overlap);
    /* [100,200) on one slot, [150,180) on the other. */
    MwBusyCredit(&b, 0, 100);
    MwBusyCredit(&b, 1, 150);
    MwBusyCredit(&b, 2, 180);
    MwBusyCredit(&b, 1, 200);
    CHECK(b.Busy == 125 && b.Overlap == 30, "two: %llu %llu", b.Busy, b.Overlap);
    /* [300,400) and [350,500): the first ends while the second runs. */
    MwBusyCredit(&b, 0, 300);
    MwBusyCredit(&b, 1, 350);
    MwBusyCredit(&b, 2, 400);
    MwBusyCredit(&b, 1, 500);
    CHECK(b.Busy == 325 && b.Overlap == 80, "staggered: %llu %llu", b.Busy, b.Overlap);
    /* A tick that goes backwards (it does not) credits nothing. */
    MwBusyCredit(&b, 1, 450);
    CHECK(b.Busy == 325 && b.Mark == 450, "backwards");
}

/* ---- a model of Kick, Reap and PromoteOv ---- */

#define QD 16
#define MAXC 8

typedef struct {
    unsigned Fence, Count, Next, Done;
    unsigned Slot[MAXC], Dur[MAXC];
    unsigned long Type[MAXC];
    int Dev, Overlapped, Unmarked;
} SUB;

typedef struct {
    unsigned Mode;
    SUB Q[QD];
    unsigned QHead, QCount;
    /* head chain */
    int Running;
    unsigned RSlot, RSub, RIdx;
    unsigned long long REnd, RStart;
    /* overlap chain */
    int Ov;
    unsigned OSlot, OSub, OIdx;
    unsigned long long OEnd, OStart;
    int Clk, Preempt;
    unsigned long long Now, Union, Both, SlotSum;
    MW_BUSY B;
    unsigned NextFence, LastNotified, Notified;
    unsigned OvStarts, Unmarked;
    int Bad;
} SIM;

static void bad(SIM *S, const char *what)
{
    if (!S->Bad)
        printf("  model: %s (fence %u)\n", what, S->LastNotified);
    S->Bad = 1;
}

static unsigned running(const SIM *S)
{
    return (unsigned)S->Running + (unsigned)S->Ov;
}

static void start_chain(SIM *S, unsigned qi, int overlap)
{
    SUB *s = &S->Q[qi];
    unsigned k = s->Next++;
    if (s->Done != k)
        bad(S, "a chain started before the one before it in its submission ended");
    if (overlap) {
        if (S->Running && S->RSlot == s->Slot[k])
            bad(S, "two chains on one slot");
        MwBusyCredit(&S->B, running(S), S->Now);
        S->Ov = 1;
        S->OSlot = s->Slot[k];
        S->OSub = qi;
        S->OIdx = k;
        S->OStart = S->Now;
        S->OEnd = S->Now + s->Dur[k];
        s->Overlapped = 1;
        S->OvStarts++;
    } else {
        if (S->Ov)
            bad(S, "a head chain started with an overlap chain running");
        MwBusyCredit(&S->B, running(S), S->Now);
        S->Running = 1;
        S->RSlot = s->Slot[k];
        S->RSub = qi;
        S->RIdx = k;
        S->RStart = S->Now;
        S->REnd = S->Now + s->Dur[k];
    }
}

static void kick_overlap(SIM *S)
{
    MW_OV_VIEW v;
    SUB *h, *n;
    unsigned why;

    if (S->Mode == MW_OVERLAP_OFF || !S->Running || S->Ov || S->QCount < 2)
        return;
    h = &S->Q[S->QHead];
    n = &S->Q[(S->QHead + 1) % QD];
    memset(&v, 0, sizeof(v));
    v.Mode = S->Mode;
    v.GpuUp = 1;
    v.PreemptPending = S->Preempt;
    v.ClkPending = S->Clk;
    v.HeadRunning = S->Running;
    v.HeadSlot = S->RSlot;
    v.OvRunning = S->Ov;
    v.QCount = S->QCount;
    v.HeadNext = h->Next;
    v.HeadCount = h->Count;
    v.SecondNext = n->Next;
    v.SecondCount = n->Count;
    if (n->Next < n->Count) {
        v.SecondType = n->Type[n->Next];
        v.SecondSlot = n->Slot[n->Next];
    }
    v.SameDevice = h->Dev == n->Dev;
    why = MwOvDecide(&v);
    if (why == MW_OV_UNMARKED && !n->Unmarked) {
        n->Unmarked = 1;
        S->Unmarked++;
    }
    if (why != MW_OV_START)
        return;
    if (S->Clk || S->Preempt)
        bad(S, "an overlap chain started while the GPU should drain");
    if (!(n->Type[n->Next] & MW_CMD_FLAG_OVERLAP) && !(S->Mode == MW_OVERLAP_DEVICES && h->Dev != n->Dev))
        bad(S, "an unmarked chain overlapped");
    start_chain(S, (S->QHead + 1) % QD, 1);
}

static void kick(SIM *S)
{
    while (!S->Running && S->QCount != 0) {
        SUB *s = &S->Q[S->QHead];
        if (s->Next >= s->Count) {
            if (s->Done != s->Count)
                bad(S, "a fence completed before all of its chains");
            if (S->Notified && s->Fence != S->LastNotified + 1)
                bad(S, "fences out of order");
            S->LastNotified = s->Fence;
            S->Notified++;
            S->QHead = (S->QHead + 1) % QD;
            S->QCount--;
            if (S->Ov) {
                if (S->OSub != S->QHead)
                    bad(S, "the overlap chain was not of the new head");
                S->Running = 1;
                S->RSlot = S->OSlot;
                S->RSub = S->OSub;
                S->RIdx = S->OIdx;
                S->RStart = S->OStart;
                S->REnd = S->OEnd;
                S->Ov = 0;
            }
            continue;
        }
        if (S->Ov)
            break;
        if (S->Clk)
            S->Clk = 0;             /* applied: nothing runs */
        start_chain(S, S->QHead, 0);
    }
    kick_overlap(S);
    if (!S->Running && !S->Ov)
        S->Clk = 0;
}

static void chain_done(SIM *S, unsigned qi, unsigned idx, unsigned long long start)
{
    SUB *s = &S->Q[qi];
    if (s->Done != idx)
        bad(S, "a chain ended out of order");
    s->Done++;
    S->SlotSum += S->Now - start;
}

/* Advance to the next chain end, then collect and kick as the ISR does. */
static int step(SIM *S)
{
    unsigned long long t;
    if (!S->Running && !S->Ov)
        return 0;
    t = S->Running ? S->REnd : S->OEnd;
    if (S->Ov && S->OEnd < t)
        t = S->OEnd;
    if (S->Running && S->Ov) {
        if (S->RSlot == S->OSlot)
            bad(S, "two chains on one slot");
        if (S->OSub != (S->QHead + 1) % QD || S->RSub != S->QHead)
            bad(S, "a chain of neither the head nor the next one");
        S->Both += t - S->Now;
    }
    S->Union += t - S->Now;
    S->Now = t;
    if (S->Running && S->REnd == t) {
        MwBusyCredit(&S->B, running(S), S->Now);
        chain_done(S, S->RSub, S->RIdx, S->RStart);
        S->Running = 0;
    }
    if (S->Ov && S->OEnd == t) {
        MwBusyCredit(&S->B, running(S), S->Now);
        chain_done(S, S->OSub, S->OIdx, S->OStart);
        S->Ov = 0;
    }
    kick(S);
    return 1;
}

static unsigned rnd_state = 12345;
static unsigned rnd(unsigned n)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return (rnd_state >> 16) % n;
}

static int submit(SIM *S, const SUB *proto)
{
    SUB *q;
    if (S->QCount == QD)
        return 0;
    q = &S->Q[(S->QHead + S->QCount) % QD];
    *q = *proto;
    q->Fence = S->NextFence++;
    q->Next = q->Done = 0;
    q->Overlapped = q->Unmarked = 0;
    S->QCount++;
    kick(S);
    return 1;
}

static void sim_init(SIM *S, unsigned Mode)
{
    memset(S, 0, sizeof(*S));
    S->Mode = Mode;
    S->NextFence = 1;
}

/* A FurMark frame: vertex/tiler 150, fragment 300, marked or not. */
static SUB frame(int marked, int dev)
{
    SUB s;
    memset(&s, 0, sizeof(s));
    s.Count = 2;
    s.Slot[0] = 1;
    s.Dur[0] = 150;
    s.Type[0] = MW_CMD_JOB | (marked ? MW_CMD_FLAG_OVERLAP : 0);
    s.Slot[1] = 0;
    s.Dur[1] = 300;
    s.Type[1] = MW_CMD_JOB;
    s.Dev = dev;
    return s;
}

static void run_frames(SIM *S, unsigned frames, int marked, int alternate_devices)
{
    unsigned sent = 0;
    while (sent < frames || S->QCount) {
        while (sent < frames && S->QCount < 2) {
            SUB f = frame(marked, alternate_devices ? (int)(sent & 1) : 0);
            submit(S, &f);
            sent++;
        }
        if (!step(S))
            break;
    }
}

static void model_furmark(void)
{
    SIM s;

    sim_init(&s, MW_OVERLAP_OFF);
    run_frames(&s, 20, 1, 0);
    CHECK(!s.Bad && s.Notified == 20 && s.OvStarts == 0 && s.Both == 0, "setting 0: one at a time");
    CHECK(s.Now == 20 * 450, "setting 0: 450 a frame (%llu)", s.Now);
    CHECK(s.B.Busy == s.SlotSum && s.B.Busy == s.Union, "setting 0: Busy is the slot sum");

    sim_init(&s, MW_OVERLAP_MARKED);
    run_frames(&s, 20, 0, 1);
    CHECK(!s.Bad && s.OvStarts == 0 && s.Both == 0 && s.Unmarked > 0, "setting 1, unmarked: as setting 0");
    CHECK(s.Now == 20 * 450, "setting 1, unmarked: 450 a frame (%llu)", s.Now);

    sim_init(&s, MW_OVERLAP_MARKED);
    run_frames(&s, 20, 1, 0);
    CHECK(!s.Bad && s.Notified == 20, "setting 1, marked: all frames, in order");
    CHECK(s.OvStarts == 19, "setting 1, marked: each frame's tiler beside the previous fragment (%u)", s.OvStarts);
    CHECK(s.Now == 150 + 20 * 300, "setting 1, marked: fragment-bound in the model (%llu)", s.Now);
    CHECK(s.B.Busy == s.Union && s.B.Overlap == s.Both, "setting 1, marked: Busy %llu union %llu, Overlap %llu both %llu",
          s.B.Busy, s.Union, s.B.Overlap, s.Both);
    CHECK(s.B.Busy < s.SlotSum, "setting 1, marked: the slot sum counts the overlap twice");

    sim_init(&s, MW_OVERLAP_DEVICES);
    run_frames(&s, 20, 0, 0);
    CHECK(!s.Bad && s.OvStarts == 0, "setting 2, one device, unmarked: no overlap");
    sim_init(&s, MW_OVERLAP_DEVICES);
    run_frames(&s, 20, 0, 1);
    CHECK(!s.Bad && s.OvStarts == 19, "setting 2, alternating devices: overlap (%u)", s.OvStarts);

    /* A clock change waiting: the GPU drains, then the change is made. */
    sim_init(&s, MW_OVERLAP_MARKED);
    {
        SUB f = frame(1, 0);
        submit(&s, &f);
        step(&s);                   /* frame 1's tiler done, its fragment runs */
        s.Clk = 1;
        submit(&s, &f);             /* frame 2 must not start beside it */
        CHECK(!s.Ov && !s.Bad, "no overlap with a clock change waiting");
        step(&s);                   /* frame 1 done: the change is made, frame 2 starts */
        CHECK(!s.Clk && s.Running && s.Notified == 1, "the change is made between the chains");
    }
}

/* Random queues: chains on random slots, some marked, two devices. */
static void model_random(void)
{
    for (unsigned round = 0; round < 3000; round++) {
        SIM s;
        unsigned total = 1 + rnd(40), sent = 0;
        sim_init(&s, rnd(3));
        while (sent < total || s.QCount) {
            while (sent < total && s.QCount < QD && rnd(3) != 0) {
                SUB p;
                memset(&p, 0, sizeof(p));
                p.Count = 1 + rnd(MAXC);
                for (unsigned k = 0; k < p.Count; k++) {
                    p.Slot[k] = rnd(2);
                    p.Dur[k] = 1 + rnd(400);
                    p.Type[k] = (rnd(4) ? MW_CMD_JOB : MW_CMD_JOB_TIMESTAMP) | (rnd(2) ? MW_CMD_FLAG_OVERLAP : 0);
                }
                p.Dev = (int)rnd(2);
                submit(&s, &p);
                sent++;
            }
            if (rnd(8) == 0)
                s.Clk = 1;
            s.Preempt = rnd(16) == 0;
            if (!step(&s) && sent >= total && s.QCount) {
                kick(&s);
                if (!s.Running && !s.Ov && s.QCount) {
                    bad(&s, "stuck with work queued");
                    break;
                }
            }
        }
        CHECK(!s.Bad, "round %u (setting %u)", round, s.Mode);
        CHECK(s.Notified == total, "round %u: %u of %u fences", round, s.Notified, total);
        CHECK(s.B.Busy == s.Union && s.B.Overlap == s.Both, "round %u: busy %llu/%llu overlap %llu/%llu", round,
              s.B.Busy, s.Union, s.B.Overlap, s.Both);
        if (s.Mode == MW_OVERLAP_OFF)
            CHECK(s.OvStarts == 0 && s.B.Busy == s.SlotSum, "round %u: setting 0 overlapped", round);
        if (fails > 20)
            break;
    }
}

int main(void)
{
    commands();
    decide();
    busy();
    model_furmark();
    model_random();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
