/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Two job slots at once (setting JobSlotOverlap, command.c): when a chain
 * of a later submission may start on the free slot while an earlier
 * submission's chain still runs on the other. The decisions only; Kick and
 * Reap (command.c) do the rest. Plain C, so that tests/slots-host builds it.
 *
 * The Mali-G52's job manager runs slot 0 (fragment) and slot 1
 * (vertex/tiler/compute) side by side, and Linux panfrost and kbase feed
 * both. Until 7.11.47.2774 maliwddm ran one chain at a time: FurMark at
 * 1280x720 (December 2026) showed every frame as a 150 ms vertex/tiler
 * chain on slot 1 and then a 300 ms fragment chain on slot 0, never
 * together.
 *
 * What may NOT overlap, and why the KMD cannot decide it alone:
 *
 * - The chains of one render. The UMD puts a batch's vertex/tiler chain
 *   and its fragment chain in one render (UmdMergeSubmit), and a Vulkan
 *   queue submit up to MW_MAX_COMMANDS chains. Nothing in the job chains
 *   joins them: the fragment job reads the polygon lists the tiler wrote
 *   (the tiler context's heap) and the varyings the vertex jobs wrote, and
 *   the only ordering is that the KMD starts the next command when the
 *   previous one is done. That stays so: a submission's chains run one
 *   after another, in order.
 *
 * - A later vertex/tiler chain on the tiler heap of an earlier fragment
 *   chain still running. Panfrost has one heap per device (dev->tiler_heap,
 *   pan_device.c; 128 MB for OpenGL), and every batch packs a new
 *   TILER_HEAP descriptor with bottom = base (pan_jm.c jm_emit_tiler_desc):
 *   each batch's tiler starts writing polygon lists at the heap's start.
 *   Frame N+1's tiler running beside frame N's fragment chain overwrites
 *   the lists that fragment chain is reading. pan_jm.c says the same of
 *   two contexts ("make sure no tiler jobs from other context are inserted
 *   between our tiler and fragment jobs, failing to do that might result
 *   in tiler heap corruption"). panvk on Windows has one heap too (its
 *   second heap, tiler_heap2, and the heap ring are kbase only:
 *   panvk_vX_device.c, PANVK_KBASE_OVERLAP).
 *
 * - Anything else of the same device the later chain reads or writes: a
 *   compute or vertex chain sampling a texture the earlier fragment chain
 *   renders. Panfrost submits such a writer first and relies on the
 *   kernel to order them.
 *
 * Linux panfrost does not overlap these either. Every job carries all of
 * its batch's BOs, the device's tiler heap and sample_positions among
 * them, and every BO is taken for writing ("panfrost always uses write mode
 * in its current uapi", panfrost_job.c panfrost_acquire_object_fences).
 * Slot 0 and slot 1 are two drm_sched schedulers, and a dependency on
 * another scheduler's fence waits for it to finish. So frame N+1's tiler
 * job waits for frame N's fragment job; panfrost runs both slots at once
 * only for jobs with no BO in common (other processes, whose heaps are
 * their own). The overlap that is safe is the one panvk's kbase backend
 * makes: a ring of tiler heaps, the next batch on another heap, with a
 * dependency on the last fragment job of the heap it takes
 * (panvk_vX_gpu_queue.c panvk_kbase_select_heap).
 *
 * So the KMD overlaps only what it is told is independent:
 *
 *   JobSlotOverlap 0  as before 2774: one chain at a time.
 *   JobSlotOverlap 1  (default) a chain the UMD marked MW_CMD_FLAG_OVERLAP.
 *                     No UMD marks chains yet, so this is 0 in effect
 *                     until one does (handed out as MW_UMD_FLAG_SLOT_OVERLAP).
 *   JobSlotOverlap 2  as 1, and also unmarked chains when the two
 *                     submissions come from different dxgkrnl devices (a
 *                     device has its own Panfrost device and heap). For
 *                     tests: data one process shares with another is
 *                     ordered by dxgkrnl's waits, and whether it waits for
 *                     the GPU to finish or only for the order on the node
 *                     has not been checked.
 *
 * And only this shape: the head submission (the oldest) has started all of
 * its chains and its last one is a fragment chain on slot 0; the next
 * submission's next chain is on slot 1. That is frame N's fragment beside
 * frame N+1's vertex/tiler. The head's chain never waits for the later one,
 * completions are still reported in submission order (the later
 * submission completes after the head is popped), and a preemption request
 * or a clock change stops new overlap so that the GPU drains to idle.
 */
#pragma once

#include "maliwddm_abi.h"

#ifdef _MSC_VER
#define MW_SL_INLINE static __inline
#else
#define MW_SL_INLINE static inline
#endif

#define MW_OVERLAP_OFF          0u
#define MW_OVERLAP_MARKED       1u
#define MW_OVERLAP_DEVICES      2u
#define MW_OVERLAP_DEFAULT      MW_OVERLAP_MARKED

/* The setting as the driver uses it: above 2 is 2. */
MW_SL_INLINE unsigned MwOverlapMode(unsigned long Setting)
{
    return Setting > MW_OVERLAP_DEVICES ? MW_OVERLAP_DEVICES : (unsigned)Setting;
}

/* A command of a render (MwRender): a job chain, with the timestamp kind
 * or not, the overlap flag or not, on slot 0 or 1, at a GPU address. */
MW_SL_INLINE int MwCmdValid(unsigned long Type, unsigned long Slot, unsigned long long Jc)
{
    unsigned long kind = Type & MW_CMD_TYPE_MASK;

    if (kind != MW_CMD_JOB && kind != MW_CMD_JOB_TIMESTAMP)
        return 0;
    if ((Type & ~(unsigned long)(MW_CMD_TYPE_MASK | MW_CMD_FLAG_OVERLAP)) != 0)
        return 0;
    return Slot <= 1 && Jc != 0;
}

/* What Kick sees when it may start a second chain. "Head" is the oldest
 * submission (Queue[QHead]), "Second" the one after it. */
typedef struct _MW_OV_VIEW {
    unsigned Mode;                      /* MwOverlapMode(JobSlotOverlap) */
    int GpuUp, PreemptPending, ClkPending;
    int HeadRunning;                    /* a chain of the head runs */
    unsigned HeadSlot;                  /* ... on this slot */
    int OvRunning;                      /* a chain of the second runs already */
    unsigned QCount;                    /* submissions queued, the head included */
    unsigned HeadNext, HeadCount;       /* the head's next command to start, and its commands */
    unsigned SecondNext, SecondCount;
    unsigned long long SecondResumeTail;/* nonzero: its next chain resumes a soft-stop */
    unsigned long SecondType;           /* Commands[SecondNext].Type */
    unsigned SecondSlot;                /* Commands[SecondNext].Slot */
    int SameDevice;                     /* one dxgkrnl device, or either unknown */
} MW_OV_VIEW;

#define MW_OV_START             0u      /* start Second's next chain now */
#define MW_OV_NO                1u      /* nothing to start beside the head, or not now */
#define MW_OV_UNMARKED          2u      /* the shape is there, but the chain is not marked
                                         * (and setting 2 does not allow it either) */

MW_SL_INLINE unsigned MwOvDecide(const MW_OV_VIEW *V)
{
    if (V->Mode == MW_OVERLAP_OFF || !V->GpuUp)
        return MW_OV_NO;
    if (!V->HeadRunning || V->OvRunning || V->QCount < 2)
        return MW_OV_NO;
    /* Let the GPU drain: a preemption is answered and a clock is changed
     * with nothing running. */
    if (V->PreemptPending || V->ClkPending)
        return MW_OV_NO;
    /* The head's own chains run in order: it has to have started its
     * last one, and that one has to be the fragment chain. */
    if (V->HeadNext < V->HeadCount || V->HeadSlot != 0)
        return MW_OV_NO;
    if (V->SecondNext >= V->SecondCount || V->SecondResumeTail != 0 || V->SecondSlot != 1)
        return MW_OV_NO;
    if (V->SecondType & MW_CMD_FLAG_OVERLAP)
        return MW_OV_START;
    if (V->Mode >= MW_OVERLAP_DEVICES && !V->SameDevice)
        return MW_OV_START;
    return MW_OV_UNMARKED;
}

/* Busy time with two slots: Busy is the time at least one chain ran,
 * Overlap the time two did. Credited at every chain start and end with the
 * number of chains running BEFORE the change. With one chain at a time,
 * Busy is exactly SlotTicks[0] + SlotTicks[1] (same ticks, same moments). */
typedef struct _MW_BUSY {
    unsigned long long Mark, Busy, Overlap;
} MW_BUSY;

MW_SL_INLINE void MwBusyCredit(MW_BUSY *B, unsigned Running, unsigned long long Now)
{
    if (Running != 0 && Now > B->Mark) {
        B->Busy += Now - B->Mark;
        if (Running > 1)
            B->Overlap += Now - B->Mark;
    }
    B->Mark = Now;
}
