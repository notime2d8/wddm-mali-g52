// SPDX-License-Identifier: GPL-2.0
/*
 * maliwddm's command path (docs/M5.2-PLAN.md): Render copies the UMD's
 * MW_COMMANDs into the DMA buffer's private data, SubmitCommand queues them
 * with their fence, and the hardware works through the queue one job chain
 * at a time. When a submission's last chain finishes, its fence is reported
 * DMA_COMPLETED.
 *
 * Two job slots (setting JobSlotOverlap, slots_calc.h, docs/PERF.md "Two
 * job slots"): while the head submission's last chain, a fragment chain,
 * runs on slot 0, the next submission's next chain may start on slot 1 if
 * the UMD marked it independent (MW_CMD_FLAG_OVERLAP), or with setting 2
 * if it comes from another device. That chain is the "overlap chain"
 * (OvRunning and the Ov fields); when the head completes it becomes the
 * head's running chain (PromoteOv). A submission's own chains still run
 * one after another, and fences still complete in submission order.
 *
 * The queue is shared with the ISR, so every change to it happens at the
 * device's interrupt level: inside DxgkCbSynchronizeExecution or the ISR.
 * Whether dxgkrnl connects the Mali's interrupts on this ACPI device is not
 * yet known, so a timer also polls the job status while work is in flight;
 * with working interrupts it only costs latency.
 *
 * Preemption (setting TimeSlice, off by default). The scheduler asks for it
 * with DxgkDdiPreemptCommand when a context of higher priority (dwm) has
 * work. The INF's EnablePreemption 0 only stops the policy from asking:
 * dxgkrnl still forces a preemption when a context holds the node past its
 * switch deadline (MwPreemptCommand). With TimeSlice 0 such a request is
 * answered once the queue has drained; with TimeSlice set (and
 * EnablePreemption 1 for the policy requests) a request is answered with
 * DMA_PREEMPTED once nothing of the submissions before it is on the GPU:
 * those not started are handed
 * back, a fragment chain that has run for at least TimeSlice ms is
 * soft-stopped (the Job Manager stops it between tiles and JS_TAIL says
 * where it stopped), and a vertex/tiler chain is let finish. The scheduler
 * resubmits what was handed back with new fences. A submission that was
 * stopped part way is remembered in its context, and its resubmission, the
 * next submission of that context with the same commands, continues from
 * there: running it again from the start would repeat tiler work and blend
 * finished tiles twice. Linux panfrost resumes a soft-stopped chain the same
 * way (panfrost_job_handle_err: job->jc = JS_TAIL), and Arm's kbase too
 * (kbase_gpu_complete_hw).
 */
#include "maliwddm.h"
#include "timestamp.h"
#include "wddm2.h"
#include "vsync_calc.h"

#define MW_DMA_MAGIC            0x4D57444Du /* 'MWDM' in the private data */
#define MW_DMA_BUFFER_SIZE      (16 * 1024)
/* 2048 since 7.11.46. 256 was passed by Unigine Heaven's first scene
 * (December 1, 2026): the UMD's submit failed with E2BIG and DXVK saw
 * VK_ERROR_DEVICE_LOST. The UMD lists every live buffer of the device. */
#define MW_LIST_SIZE            2048
#define MW_JOB_TIMEOUT_MS       2000
#define MW_POLL_MS              1       /* the default of the setting PollMs */
#define MW_POLL_MAX_MS          50
#define MW_STOP_SLOW_MS         100     /* a soft-stop not taken by then is counted */
#define MW_SLICE_MAX_MS         1000

/* ---- settings ---- */

/* TimeSlice, once: at passive level, from StartDevice or the DRIVERCAPS
 * query, whichever comes first. Changing it takes a restart of the adapter. */
void MwCommandSettings(MW_ADAPTER *A)
{
    ULONG v;

    if (A->SliceRead)
        return;
    v = MwSetting(A, L"TimeSlice", 0);
    A->Slice = v > MW_SLICE_MAX_MS ? MW_SLICE_MAX_MS : v;
    /* PollMs: how often the timer looks at the job status while work is in
     * flight. It finds chains whose interrupt never came, times them out
     * and takes a preemption's soft-stop. With interrupts working it only
     * runs; 1 is what the driver always did. m5test prof says who
     * collected the chains (ReapIsr against ReapPoll) before this is
     * raised. */
    v = MwSetting(A, L"PollMs", MW_POLL_MS);
    A->PollMs = v < 1 ? 1 : v > MW_POLL_MAX_MS ? MW_POLL_MAX_MS : v;
    /* PreemptAnswer (default 1): see MwPreemptCommand. */
    A->PreemptAnswer = MwSetting(A, L"PreemptAnswer", 1) != 0;
    /* VsyncTimer (default 1): the emulated vsync at the mode's own rate on
     * a high-resolution timer. 0: the 16 ms KTIMER it always was. */
    A->VsyncMode = MwSetting(A, L"VsyncTimer", 1) != 0 ? 1 : 0;
    /* JobSlotOverlap (default 1, slots_calc.h): 0 one chain at a time as
     * before 7.11.47.2774; 1 a chain the UMD marked may start beside an
     * earlier submission's fragment chain; 2 also an unmarked one of
     * another device (tests). Shape 1 (GpuMmu) runs one address space at a
     * time, so there 2 is 1 and both chains are of one process. */
    A->SlotOverlap = MwOverlapMode(MwSetting(A, L"JobSlotOverlap", MW_OVERLAP_DEFAULT));
    if (MwGpuMmu() && A->SlotOverlap > MW_OVERLAP_MARKED)
        A->SlotOverlap = MW_OVERLAP_MARKED;
    A->SliceRead = TRUE;
}

/* ---- timing (MW_ESCAPE_PERF) ---- */

/* The histogram bucket of a duration: 2^b to 2^(b+1) - 1 us. */
static ULONG Bucket(const MW_ADAPTER *A, ULONG64 Ticks)
{
    ULONG64 us = A->PerfHz != 0 ? Ticks * 1000000ULL / A->PerfHz : 0;
    ULONG b = 0;

    while (us > 1 && b < MW_PERF_BUCKETS - 1) {
        us >>= 1;
        b++;
    }
    return b;
}

static void Sample(const MW_ADAPTER *A, ULONG64 D, ULONG64 *Count, ULONG64 *Sum, ULONG64 *Max, ULONG *Hist)
{
    (*Count)++;
    *Sum += D;
    if (D > *Max)
        *Max = D;
    Hist[Bucket(A, D)]++;
}

/* A chain has been collected: the one on Slot, started at StartTick, of
 * submission s. Flags are MW_PERF_JOB_* and the slot's status. Interrupt
 * level, before the queue moves on: Running and OvRunning still count it. */
static void ChainEnded(MW_ADAPTER *A, ULONG Slot, ULONG64 StartTick, const MW_SUBMISSION *s, ULONG Flags,
                       BOOLEAN ByPoll)
{
    ULONG64 now = MwTick(), d = now - StartTick;
    ULONG running = (A->Running ? 1u : 0u) + (A->OvRunning ? 1u : 0u);

    MwBusyCredit(&A->Busy, running, now);
    A->LastChainEndTick = now;
    ULONG slot = Slot & 1;
    MW_PERF_JOB *r = &A->Ring[A->RingNext % MW_PERF_RING];

    A->SlotJobs[slot]++;
    A->SlotTicks[slot] += d;
    if (d > A->SlotMaxTicks[slot])
        A->SlotMaxTicks[slot] = d;
    A->SlotHist[slot][Bucket(A, d)]++;
    r->Fence = s->FenceId;
    r->SlotFlags = (slot << 16) | Flags | (ByPoll ? MW_PERF_JOB_BY_POLL : 0) |
                   (s->Next > 1 ? MW_PERF_JOB_SECOND : 0);
    r->SubmitTick = s->SubmitTick;
    r->StartTick = StartTick;
    r->EndTick = now;
    A->RingNext++;
    /* The GPU is idle after this one (always, one chain at a time): a
     * bubble may follow. */
    if (running <= 1)
        A->LastJobEndTick = now;
    if (ByPoll)
        A->ReapPoll++;
    else
        A->ReapIsr++;
}

/* The head's running chain has been collected. */
static void JobEnded(MW_ADAPTER *A, ULONG Flags, BOOLEAN ByPoll)
{
    ChainEnded(A, A->RunningSlot, A->JobStartTick, &A->Queue[A->QHead],
               Flags | (A->RunningOverlap ? MW_PERF_JOB_OVERLAP : 0), ByPoll);
}

/* The submission after the head (the overlap chain's). */
static MW_SUBMISSION *SecondSub(MW_ADAPTER *A)
{
    return &A->Queue[(A->QHead + 1) % MW_QUEUE_DEPTH];
}

/* ---- devices and contexts ---- */

NTSTATUS APIENTRY MwCreateDevice(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEDEVICE *Arg)
{
    MwBc("CreateDevice: flags 0x%08x (system device %u)", Arg->Flags.Value, (ULONG)Arg->Flags.SystemDevice);
    MW_DEVICE *dev = (MW_DEVICE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), MW_TAG);

    if (dev == NULL)
        return STATUS_NO_MEMORY;
    dev->Adapter = (MW_ADAPTER *)hAdapter;
    if (MwGpuMmu())
        dev->Process = (MW_PROCESS *)Arg->hKmdProcess;
    Arg->hDevice = dev;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwDestroyDevice(IN_CONST_HANDLE hDevice)
{
    /* its video decoder session ends: buffers and imports (vdecproxy.c) */
    MwVdecKmdDeviceGone((MW_DEVICE *)hDevice);
    ExFreePoolWithTag(hDevice, MW_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCreateContext(IN_CONST_HANDLE hDevice, DXGKARG_CREATECONTEXT *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), MW_TAG);

    if (ctx == NULL)
        return STATUS_NO_MEMORY;
    ctx->Device = (MW_DEVICE *)hDevice;
    if (MwGpuMmu() && Arg->Flags.VirtualAddressing) {
        const MW_VCONTEXT_CREATE *create = Arg->pPrivateDriverData;
        /* System and GDI contexts are dxgkrnl's and win32k's own: they come
         * with no private data and only ever present (kernel-built
         * buffers, MwSubmitCommandVirtual). Refusing the GDI context left
         * the session without a display mode (WinDisc 1024x768, the panel
         * dark; Vita 2026-12-14). */
        if (!Arg->Flags.SystemContext && !Arg->Flags.GdiContext &&
            (ctx->Device->Process == NULL || create == NULL ||
             Arg->PrivateDriverDataSize != sizeof(*create) ||
             create->Magic != MW_VCONTEXT_MAGIC || create->AbiVersion != MW_ABI_VERSION)) {
            ctx->Device->Adapter->VirtualRefused++;
            ctx->Device->Adapter->VirtualRefusedFlags = Arg->Flags.Value;
            MwBc("CreateContext refused (virtual, no MW_VCONTEXT_CREATE): node %u flags 0x%08x, %u bytes",
                 Arg->NodeOrdinal, Arg->Flags.Value, Arg->PrivateDriverDataSize);
            ExFreePoolWithTag(ctx, MW_TAG);
            return STATUS_NOT_SUPPORTED;
        }
        ctx->Virtual = TRUE;
    } else if (MwGpuMmu() && MwWddm2VirtualOnly != 0 && !Arg->Flags.SystemContext && !Arg->Flags.GdiContext) {
        /* Wddm2VirtualOnly (default 0): a physical-mode user driver, every
         * job of which would fault, fails here instead (docs/SETTINGS.md). */
        ctx->Device->Adapter->PhysicalRefused++;
        MwBc("CreateContext refused (physical, shape 1): node %u flags 0x%08x", Arg->NodeOrdinal, Arg->Flags.Value);
        ExFreePoolWithTag(ctx, MW_TAG);
        return STATUS_NOT_SUPPORTED;
    }
    MwBc("CreateContext: node %u engine %u flags 0x%08x", Arg->NodeOrdinal, Arg->EngineAffinity, Arg->Flags.Value);
    Arg->hContext = ctx;
    Arg->ContextInfo.DmaBufferSize = MW_DMA_BUFFER_SIZE;
    Arg->ContextInfo.DmaBufferSegmentSet = 0;           /* system memory, as viogpu3d */
    /* A virtual context: dxgmms2 maps the DMA buffers of kernel-built
     * work (win32k's GDI context; D3DKMTPresent of any context that
     * presents to the screen itself, whose pool is made at its first such
     * present) into the GPU address space, for which they must be
     * allocations of a segment. From system memory
     * VIDMM_DMA_POOL::CreateDmaBuffer follows the missing allocation:
     * bugcheck 0x3B in dxgmms2 (22631, Vita 2026-12-14, from the crash
     * notes of the GDI context and of Heaven's first Direct3D present). */
    if (ctx->Virtual)
        Arg->ContextInfo.DmaBufferSegmentSet = 1u << (MW_SEGMENT_ID - 1);
    Arg->ContextInfo.DmaBufferPrivateDataSize = sizeof(MW_DMA_PRIVATE);
    Arg->ContextInfo.AllocationListSize = MW_LIST_SIZE;
    Arg->ContextInfo.PatchLocationListSize = MW_LIST_SIZE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwDestroyContext(IN_CONST_HANDLE hContext)
{
    ExFreePoolWithTag(hContext, MW_TAG);
    return STATUS_SUCCESS;
}

/* ---- building DMA buffers ---- */

/* The DMA buffer itself is never read: SubmitCommand gets only its physical
 * address. It carries one marker word so that no submission is empty. */
static void MarkDmaBuffer(VOID **DmaBuffer)
{
    *(ULONG *)*DmaBuffer = MW_DMA_MAGIC;
    *DmaBuffer = (PUCHAR)*DmaBuffer + sizeof(ULONG);
}

/* One patch location per allocation the buffer references. Nothing in our
 * DMA buffer needs patching (GPU addresses are fixed), but WDDM 1.x VidMm
 * learns from the patch list what to make resident: with the UMD's empty
 * list the job's allocation was never mapped into the aperture (WinPE runs
 * 13-14: no MAP_APERTURE_SEGMENT for it, translation fault at its address). */
static void PatchEveryAllocation(UINT Allocations, D3DDDI_PATCHLOCATIONLIST **Out, UINT OutSize)
{
    for (UINT i = 0; i < Allocations && i < OutSize; i++) {
        RtlZeroMemory(*Out, sizeof(**Out));
        (*Out)->AllocationIndex = i;
        (*Out)->SlotId = i;
        (*Out)++;
    }
}

NTSTATUS APIENTRY MwRender(IN_CONST_HANDLE hContext, DXGKARG_RENDER *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    MW_DMA_PRIVATE *priv = (MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;
    ULONG count;

    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv) || Arg->DmaSize < sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;
    if (Arg->CommandLength % sizeof(MW_COMMAND) != 0)
        return STATUS_INVALID_PARAMETER;
    count = Arg->CommandLength / sizeof(MW_COMMAND);
    if (count > MW_MAX_COMMANDS)
        return STATUS_INVALID_PARAMETER;

    /* pCommand is the UMD's buffer, mapped in the caller's process. */
    __try {
        for (ULONG i = 0; i < count; i++) {
            MW_COMMAND c = ((const MW_COMMAND *)Arg->pCommand)[i];
            /* MW_CMD_FLAG_OVERLAP is taken whatever JobSlotOverlap says
             * (slots_calc.h); without the setting it changes nothing. */
            if (!MwCmdValid(c.Type, c.Slot, c.Jc))
                return STATUS_INVALID_PARAMETER;
            priv->Commands[i] = c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }
    priv->Count = count;
    priv->Reserved = MW_DMA_MAGIC;
    /* dxgkrnl hands the private data out again as it is. What a present
     * left here was carried out once more at this render's submission, and
     * at every render after it until the next present: a second and third
     * full blt of each frame (750 blts for 250 presents, presenttest,
     * 2026-11-27), and, once the window's surfaces had been destroyed, a
     * blt between freed allocations (the bugcheck 0x7E of that day). */
    RtlZeroMemory(&priv->Present, sizeof(priv->Present));

    PatchEveryAllocation(Arg->AllocationListSize, &Arg->pPatchLocationListOut, Arg->PatchLocationListOutSize);
    MarkDmaBuffer(&Arg->pDmaBuffer);
    {
        MW_ADAPTER *a = ctx->Device->Adapter;
        a->Renders++;
        InterlockedAdd64(&a->RenderAllocs, Arg->AllocationListSize);
        InterlockedAdd64(&a->RenderCmds, count);
        MwMaxLong(&a->RenderAllocsMax, (LONG)Arg->AllocationListSize);
        MwMaxLong(&a->RenderCmdsMax, (LONG)count);
    }
    MwVersionRendered();    /* confirms a WddmProbe once DWM is drawing */
    return STATUS_SUCCESS;
}

/* Presents are done by the CPU at submission (MwSubmitCommand): a blt from
 * the source allocation's pages, or a colour fill, into the primary (the
 * POST framebuffer) or the destination allocation's pages. Render records
 * what to do in the DMA buffer's private data and patches both allocations
 * so that VidMm makes them resident, which is when their pages are known.
 * Flips are not handled yet. */
static MW_ALLOCATION *LiveOrNull(MW_ADAPTER *A, HANDLE h)
{
    KIRQL irql;
    MW_ALLOCATION *found = NULL;

    if (h == NULL)
        return NULL;
    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs; e = e->Flink)
        if ((HANDLE)CONTAINING_RECORD(e, MW_ALLOCATION, Live) == h) {
            found = (MW_ALLOCATION *)h;
            break;
        }
    KeReleaseSpinLock(&A->LiveLock, irql);
    return found;
}

NTSTATUS APIENTRY MwPresent(IN_CONST_HANDLE hContext, DXGKARG_PRESENT *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    MW_ADAPTER *a = ctx->Device->Adapter;
    MW_DMA_PRIVATE *priv = (MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;
    MW_ALLOCATION *src = NULL, *dst = NULL;

    /* With GPU virtual addresses the union can hold
     * DXGK_PRESENTALLOCATIONINFO (the sources, then the destinations, no
     * fixed slots, no patch list), counted by NumSrcAllocations and
     * NumDstAllocations. 22631 leaves both counts 0 for the blt presents of
     * a virtual context and keeps the fixed slots (0 empty, 1 the source,
     * 2 the destination) in entries of that 32-byte type: read by the
     * counts those presents had no source and were dropped, a Direct3D
     * window stayed black (Heaven, Vita 2026-12-14). */
    if (MwGpuMmu() && (Arg->NumSrcAllocations != 0 || Arg->NumDstAllocations != 0)) {
        if (Arg->pAllocationInfo != NULL && Arg->NumSrcAllocations != 0)
            src = (MW_ALLOCATION *)Arg->pAllocationInfo[0].hDeviceSpecificAllocation;
        if (Arg->pAllocationInfo != NULL && Arg->NumDstAllocations != 0)
            dst = (MW_ALLOCATION *)Arg->pAllocationInfo[Arg->NumSrcAllocations].hDeviceSpecificAllocation;
    } else if (MwGpuMmu()) {
        /* Not trusted: only a handle that is one of our live allocations
         * is used (a slot held something else and the read of it stopped
         * the Vita, 2846). */
        const ULONG64 *raw = (const ULONG64 *)Arg->pAllocationList;
        C_ASSERT(sizeof(DXGK_PRESENTALLOCATIONINFO) == 32);
        if ((Arg->Flags.Blt || Arg->Flags.ColorFill) && raw != NULL) {
            ULONG64 q[9] = {0};
            for (ULONG i = 0; i < 9 && MmIsAddressValid((PVOID)(raw + i)) && MmIsAddressValid((PUCHAR)(raw + i) + 7); i++)
                q[i] = raw[i];
            src = LiveOrNull(a, (HANDLE)(ULONG_PTR)q[4 * DXGK_PRESENT_SOURCE_INDEX]);
            dst = LiveOrNull(a, (HANDLE)(ULONG_PTR)q[4 * DXGK_PRESENT_DESTINATION_INDEX]);
        }
    } else if (Arg->pAllocationList != NULL) {
        src = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
        dst = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
    }
    if (Arg->Flags.Blt)
        a->LastPresentShape = (Arg->NumSrcAllocations & 0xFF) | (Arg->NumDstAllocations & 0xFF) << 8 |
                              (src != NULL ? 1u << 24 : 0) | (dst != NULL ? 2u << 24 : 0);
    if (a->Hdmi.Switch) {
        MW_ALLOCATION *s_ = src;
        MW_ALLOCATION *d_ = dst;
        a->Hdmi.LastPresentFlags = (LONG)Arg->Flags.Value;
        a->Hdmi.LastPresentSrcWH = s_ != NULL ? (LONG)(s_->Width << 16 | (s_->Height & 0xFFFF) | ((s_->Flags & MW_ALLOC_PRIMARY) ? 0x8000u : 0)) : 0;
        a->Hdmi.LastPresentDstWH = d_ != NULL ? (LONG)(d_->Width << 16 | (d_->Height & 0xFFFF) | ((d_->Flags & MW_ALLOC_PRIMARY) ? 0x8000u : 0)) : 0;
        if (Arg->Flags.Blt)
            InterlockedIncrement(&a->Hdmi.PresentBltsH);
        if (Arg->Flags.ColorFill)
            InterlockedIncrement(&a->Hdmi.PresentFillsH);
    }
    if (Arg->Flags.Flip) {
        /* A flip is memory-mapped here (FlipOnVSyncMmIo): dxgkrnl calls
         * SetVidPnSourceAddress for it and there is nothing to put in a DMA
         * buffer. It also comes without the private data a blt has, which
         * the check below turned into STATUS_INVALID_PARAMETER for every
         * flip dwm made once SetDisplayMode worked (Fail_Present 0xC000000D
         * on the TaishanPi 3M; the UMD saw E_INVALIDARG and dwm rebuilt its
         * swap chain, 37 times in the trace). */
        if (priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv)) {
            RtlZeroMemory(priv, sizeof(*priv));
            priv->Reserved = MW_DMA_MAGIC;
        }
        a->PresentFlips++;
        a->Presents++;
        return STATUS_SUCCESS;
    }
    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(priv, sizeof(*priv));
    priv->Reserved = MW_DMA_MAGIC;
    if (Arg->Flags.Blt || Arg->Flags.ColorFill) {
        MW_PRESENT_OP *op = &priv->Present;
        op->Kind = Arg->Flags.ColorFill ? MW_PRESENT_FILL : MW_PRESENT_BLT;
        op->Color = Arg->Color;
        /* Rotate: the source is the desktop as Windows sees it and the
         * driver turns it for the path ("Supporting Rotation in a Display
         * Miniport Driver"; only when the flag is set, whatever the path).
         * Only a present into the framebuffer is turned (DoPresent). */
        op->Rotate = Arg->Flags.Rotate ? a->RotDeg : 0;
        /* A present's allocation list has fixed slots; an unused one has
         * no allocation. */
        op->Src = src;
        op->Dst = dst;
        /* Which allocations those were, for the look-up at submission. */
        op->SrcSerial = op->Src != NULL ? op->Src->Serial : 0;
        op->DstSerial = op->Dst != NULL ? op->Dst->Serial : 0;
        op->SrcRect = Arg->SrcRect;
        op->DstRect = Arg->DstRect;
        op->NumRects = Arg->SubRectCnt <= MW_MAX_RECTS ? Arg->SubRectCnt : 0;
        for (ULONG i = 0; i < op->NumRects; i++)
            op->Rects[i] = Arg->pDstSubRects[i];
        /* Both allocations must be resident (and their pages known). */
        for (UINT i = DXGK_PRESENT_SOURCE_INDEX;
             !MwGpuMmu() && Arg->pPatchLocationListOut != NULL &&
             i <= DXGK_PRESENT_DESTINATION_INDEX && Arg->PatchLocationListOutSize > 0; i++) {
            if (Arg->pAllocationList[i].hDeviceSpecificAllocation == NULL)
                continue;
            RtlZeroMemory(Arg->pPatchLocationListOut, sizeof(*Arg->pPatchLocationListOut));
            Arg->pPatchLocationListOut->AllocationIndex = i;
            Arg->pPatchLocationListOut->SlotId = i;
            Arg->pPatchLocationListOut++;
            Arg->PatchLocationListOutSize--;
        }
    }
    if (Arg->pDmaBuffer != NULL && Arg->DmaSize >= sizeof(ULONG))
        MarkDmaBuffer(&Arg->pDmaBuffer);
    a->Presents++;
    return STATUS_SUCCESS;
}

/* ---- allocations a present may still use ---- */

void MwAllocLive(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    Alloc->Pins = 0;
    KeAcquireSpinLock(&A->LiveLock, &irql);
    Alloc->Serial = ++A->LiveSerial;
    InsertTailList(&A->LiveAllocs, &Alloc->Live);
    KeReleaseSpinLock(&A->LiveLock, irql);
}

static void WaitForPins(MW_ALLOCATION *Alloc)
{
    /* A pin lasts one frame's copy. PASSIVE_LEVEL (DestroyAllocation,
     * BuildPagingBuffer). */
    for (ULONG i = 0; Alloc->Pins != 0 && i < 20000; i++) {
        if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
            LARGE_INTEGER ms;
            ms.QuadPart = -10000;
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        } else {
            KeStallExecutionProcessor(50);
        }
    }
}

/* Destroyed: no present finds it from here on, and the ones copying
 * finish first. */
void MwAllocDead(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    RemoveEntryList(&Alloc->Live);
    InitializeListHead(&Alloc->Live);
    KeReleaseSpinLock(&A->LiveLock, irql);
    WaitForPins(Alloc);
}

/* Its pages are going back to VidMm (UNMAP_APERTURE_SEGMENT): a present
 * that starts now sees no pages, one that is copying finishes first. */
void MwAllocNoPages(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    Alloc->Mdl = NULL;
    KeReleaseSpinLock(&A->LiveLock, irql);
    WaitForPins(Alloc);
}

/* The allocation a present named, if it is still that one. Pinned: undo
 * with Unpin. The MDL is returned as it is under the lock (NULL: not
 * resident). */
static BOOLEAN AllocPin(MW_ADAPTER *A, MW_ALLOCATION *Alloc, ULONG64 Serial, PMDL *Mdl)
{
    KIRQL irql;
    BOOLEAN found = FALSE;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs; e = e->Flink) {
        if (CONTAINING_RECORD(e, MW_ALLOCATION, Live) == Alloc) {
            found = (BOOLEAN)(Alloc->Serial == Serial);
            break;
        }
    }
    if (found) {
        InterlockedIncrement(&Alloc->Pins);
        *Mdl = Alloc->Mdl;
    }
    KeReleaseSpinLock(&A->LiveLock, irql);
    return found;
}

static void Unpin(MW_ALLOCATION *Alloc)
{
    InterlockedDecrement(&Alloc->Pins);
}

/* The CPU view of a resident allocation, or NULL. */
static PUCHAR AllocationVa(MW_ALLOCATION *Alloc, PMDL Mdl)
{
    PUCHAR va;
    if (Alloc == NULL || Mdl == NULL)
        return NULL;
    va = (PUCHAR)MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
    return va != NULL ? va + (SIZE_T)Alloc->MdlPage * PAGE_SIZE : NULL;
}

/* ---- MW_ESCAPE_READ: a cached allocation's bytes, to the caller ----
 *
 * The Vulkan driver's window present with no Direct3D runtime: the frame
 * is copied on the GPU into an MW_ALLOC_CACHED allocation (as d3d10umd's
 * blt presents are) and read here, into the swap chain's DIB section,
 * instead of by the process from a write-combined mapping (100 to 700 MB/s,
 * the lower figure for emulated x86 code). DxgkDdiEscape runs at
 * PASSIVE_LEVEL on the calling thread, so Dst is an address of the calling
 * process; a 32-bit process's is zero-extended by its UMD.
 *
 * The allocation is found in LiveAllocs by its pointer and pinned for the
 * copy, as a present's is: a destroy or an eviction on another thread waits
 * for the pin (WaitForPins). The rows read are cleaned and invalidated
 * first, as before a blt present from such an allocation (DoPresentPinned):
 * the caches hold the frame this allocation had the last time it was read.
 * Nothing writes it through the caches, so there is never a dirty line for
 * the clean to write back over the GPU's pixels. */
NTSTATUS MwEscapeRead(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc, MW_ESCAPE_READ_DATA *D)
{
    MW_ALLOCATION *alloc, *found = NULL;
    PMDL mdl = NULL;
    PUCHAR src;
    SIZE_T have;
    KIRQL irql;
    NTSTATUS st = STATUS_SUCCESS;

    /* The probe: does this KMD have the escape? */
    if (D->hAllocation == 0 && D->Size == 0)
        return STATUS_SUCCESS;
    if (Esc->hDevice == NULL || D->Size == 0 || D->Dst == 0)
        return STATUS_INVALID_PARAMETER;
    alloc = MwAllocFromHandle(A, (D3DKMT_HANDLE)D->hAllocation);
    if (alloc == NULL)
        return STATUS_INVALID_HANDLE;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs; e = e->Flink) {
        if (CONTAINING_RECORD(e, MW_ALLOCATION, Live) == alloc) {
            found = alloc;
            break;
        }
    }
    if (found != NULL) {
        InterlockedIncrement(&found->Pins);
        mdl = found->Mdl;
    }
    KeReleaseSpinLock(&A->LiveLock, irql);
    if (found == NULL)
        return STATUS_INVALID_HANDLE;

    /* Only what the GPU wrote and nothing maps: not the display's surfaces,
     * not dxgkrnl's own, not a write-combined buffer (slow, and mapped by
     * its owner anyway). */
    if ((alloc->Flags & (MW_ALLOC_CACHED | MW_ALLOC_CPU | MW_ALLOC_PRIMARY)) != MW_ALLOC_CACHED) {
        st = STATUS_NOT_SUPPORTED;
        goto out;
    }
    have = (SIZE_T)alloc->MdlPages << PAGE_SHIFT;
    if (mdl == NULL || have == 0) {
        st = STATUS_DEVICE_NOT_READY;       /* not resident */
        goto out;
    }
    if (D->Offset > have || D->Size > have - D->Offset) {
        st = STATUS_INVALID_PARAMETER;
        goto out;
    }
    src = AllocationVa(alloc, mdl);
    if (src == NULL) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    src += (SIZE_T)D->Offset;
    MwDcCleanInvalidate(src, (SIZE_T)D->Size);
    __try {
        ProbeForWrite((PVOID)(ULONG_PTR)D->Dst, (SIZE_T)D->Size, 1);
        RtlCopyMemory((PVOID)(ULONG_PTR)D->Dst, src, (SIZE_T)D->Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        st = GetExceptionCode();
    }
    if (NT_SUCCESS(st)) {
        InterlockedIncrement(&A->EscapeReads);
        InterlockedAdd64(&A->EscapeReadBytes, (LONG64)D->Size);
    }
out:
    Unpin(alloc);
    return st;
}

static void ClipRect(RECT *R, LONG W, LONG H)
{
    if (R->left < 0) R->left = 0;
    if (R->top < 0) R->top = 0;
    if (R->right > W) R->right = W;
    if (R->bottom > H) R->bottom = H;
}

/* Carry out a present on the CPU. 32-bit pixels only. Both allocations
 * are pinned (DoPresent). */
static void DoPresentPinned(MW_ADAPTER *A, const MW_PRESENT_OP *Op, PMDL SrcMdl, PMDL DstMdl)
{
    PUCHAR dst, src = NULL;
    LONG dstW, dstH, dstPitch, srcPitch = 0, srcW = 0, srcH = 0;
    ULONG n = Op->NumRects ? Op->NumRects : 1;
    ULONG64 t0 = MwTick(), longest = 0;
    UINT rot = 0;
    /* The picture's size in the framebuffer: the firmware's, or a smaller
     * source mode's that the window scales (MwScrW, scanout.c). */
    UINT sw = MwScrW(A), sh = MwScrH(A);
    ULONG dsrc = MwDualOn(A) && Op->Dst != NULL && (Op->Dst->Flags & MW_ALLOC_PRIMARY) ? MwDualSourceOfAlloc(A, Op->Dst)
                                                                                        : 0;

    if (dsrc != 0) {
        /* HdmiExtend: a primary of source 1's goes to source 1's
         * framebuffer, unrotated (rotation is source 0's). TripleDisplay:
         * source 2's to source 2's. */
        MW_SRC2 *s2 = MwSrcN(A, dsrc);
        if (s2->FbVa == NULL) {
            A->PresentSkips++;
            return;
        }
        MwScanSrcToFb(A, s2);
        dst = s2->FbVa;
        dstW = (LONG)s2->FbW;
        dstH = (LONG)s2->FbH;
        dstPitch = (LONG)s2->FbPitch;
        sw = s2->FbW;
        sh = s2->FbH;
        s2->Blts++;
    } else if (Op->Dst != NULL && (Op->Dst->Flags & MW_ALLOC_PRIMARY) && A->FbVa != NULL) {
        UINT lw, lh;
        A->Hdmi.ToFbFrom = 2;
        MwScanToFb(A);          /* a blt goes to the framebuffer: show it */
        dst = A->FbVa;
        /* Rotated, the rectangles are the desktop's and are clipped to its
         * size; MwRotCopy puts them in the framebuffer. */
        rot = Op->Rotate;
        MwRotLogicalSize(rot, sw, sh, &lw, &lh);
        dstW = (LONG)lw;
        dstH = (LONG)lh;
        dstPitch = (LONG)A->Fb.Pitch;
    } else {
        dst = AllocationVa(Op->Dst, DstMdl);
        if (dst == NULL) {
            if (Op->Dst == NULL) A->SkipDstNone++; else A->SkipDstPages++;
            A->PresentSkips++;
            return;
        }
        dstW = (LONG)Op->Dst->Width;
        dstH = (LONG)Op->Dst->Height;
        dstPitch = (LONG)(Op->Dst->Pitch ? Op->Dst->Pitch : Op->Dst->Width * 4);
    }
    if (Op->Kind == MW_PRESENT_BLT) {
        src = AllocationVa(Op->Src, SrcMdl);
        if (src == NULL) {
            A->SkipSrcPages++;
            A->PresentSkips++;
            return;
        }
        srcW = (LONG)Op->Src->Width;
        srcH = (LONG)Op->Src->Height;
        srcPitch = (LONG)(Op->Src->Pitch ? Op->Src->Pitch : Op->Src->Width * 4);
        /* A cached source the GPU drew into: the CPU's caches hold the
         * frame before it (cache.asm). The rows this present reads. */
        if ((Op->Src->Flags & (MW_ALLOC_CACHED | MW_ALLOC_CPU)) == MW_ALLOC_CACHED && srcW > 0 && srcH > 0) {
            LONG top = Op->SrcRect.top < 0 ? 0 : Op->SrcRect.top;
            LONG bottom = Op->SrcRect.bottom > srcH ? srcH : Op->SrcRect.bottom;
            if (bottom > top)
                MwDcCleanInvalidate(src + (SIZE_T)top * srcPitch, (SIZE_T)(bottom - top) * srcPitch);
        }
    }

    for (ULONG i = 0; i < n; i++) {
        RECT r = Op->NumRects ? Op->Rects[i] : Op->DstRect;
        LONG dx = Op->SrcRect.left - Op->DstRect.left, dy = Op->SrcRect.top - Op->DstRect.top;

        ClipRect(&r, dstW, dstH);
        if (Op->Kind == MW_PRESENT_BLT) {
            /* Keep the source side inside the source too. */
            if (r.left + dx < 0) r.left = -dx;
            if (r.top + dy < 0) r.top = -dy;
            if (r.right + dx > srcW) r.right = srcW - dx;
            if (r.bottom + dy > srcH) r.bottom = srcH - dy;
        }
        if (r.right <= r.left || r.bottom <= r.top)
            continue;
        if (rot != 0) {
            MW_ROT_RECT l;
            l.Left = r.left;
            l.Top = r.top;
            l.Right = r.right;
            l.Bottom = r.bottom;
            if (Op->Kind == MW_PRESENT_BLT) {
                MwRotCopy(rot, dst, dstPitch, sw, sh, src, srcPitch, dx, dy, &l);
                A->PresentBltBytes += (ULONG64)(l.Right - l.Left) * (ULONG64)(l.Bottom - l.Top) * 4;
            } else {
                MW_ROT_RECT f = MwRotRect(rot, sw, sh, &l);
                for (LONG y = f.Top; y < f.Bottom; y++) {
                    ULONG *d = (ULONG *)(dst + (SIZE_T)y * dstPitch) + f.Left;
                    for (LONG x = 0; x < f.Right - f.Left; x++)
                        d[x] = Op->Color;
                }
            }
            continue;
        }
        for (LONG y = r.top; y < r.bottom; y++) {
            ULONG *d = (ULONG *)(dst + (SIZE_T)y * dstPitch) + r.left;
            if (Op->Kind == MW_PRESENT_BLT) {
                const ULONG *s = (const ULONG *)(src + (SIZE_T)(y + dy) * srcPitch) + r.left + dx;
                RtlCopyMemory(d, s, (SIZE_T)(r.right - r.left) * 4);
                A->PresentBltBytes += (ULONG64)(r.right - r.left) * 4;
            } else {
                for (LONG x = 0; x < r.right - r.left; x++)
                    d[x] = Op->Color;
            }
        }
    }
    if (Op->Kind == MW_PRESENT_BLT)
        A->PresentBlts++;
    else
        A->PresentFills++;
    if (rot != 0)
        A->RotPresents++;
    MwTickAdd(&A->PresentBltTicks, &longest, t0);
}

/* The allocations are the ones DxgkDdiPresent saw only if they are still
 * in the list with the same number: dxgkrnl can destroy either before the
 * present's DMA buffer is submitted, and the structure is freed then. */
static void DoPresent(MW_ADAPTER *A, const MW_PRESENT_OP *Op)
{
    PMDL srcMdl = NULL, dstMdl = NULL;
    BOOLEAN src = FALSE, dst = FALSE;
    BOOLEAN needSrc = (BOOLEAN)(Op->Kind == MW_PRESENT_BLT && Op->Src != NULL);

    if (Op->Dst != NULL)
        dst = AllocPin(A, Op->Dst, Op->DstSerial, &dstMdl);
    if (needSrc)
        src = AllocPin(A, Op->Src, Op->SrcSerial, &srcMdl);
    if ((Op->Dst != NULL && !dst) || (needSrc && !src) ||
        (Op->Kind == MW_PRESENT_BLT && Op->Src == NULL)) {
        A->PresentGone++;
        A->PresentSkips++;
    } else {
        DoPresentPinned(A, Op, srcMdl, dstMdl);
    }
    if (src)
        Unpin(Op->Src);
    if (dst)
        Unpin(Op->Dst);
}

NTSTATUS APIENTRY MwPatch(IN_CONST_HANDLE hAdapter, const DXGKARG_PATCH *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    /* Nothing to patch; record where VidMm put the first allocation. */
    a->Patches++;
    a->PatchAllocations = Arg->AllocationListSize;
    a->PatchPatchLocations = Arg->PatchLocationListSubmissionLength;
    if (Arg->AllocationListSize != 0 && Arg->pAllocationList != NULL) {
        a->PatchSegment0 = Arg->pAllocationList[0].SegmentId;
        a->PatchAddress0 = (ULONG64)Arg->pAllocationList[0].PhysicalAddress.QuadPart;
    }
    return STATUS_SUCCESS;
}

/* ---- the queue, at interrupt level ---- */

static void NotifyCompleted(MW_ADAPTER *A, ULONG Fence)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = Fence;
    n.DmaCompleted.NodeOrdinal = 0;
    n.DmaCompleted.EngineOrdinal = 0;
    MwRing(MW_RING_DMA_DONE, 0, Fence);
    A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
    A->LastNotifiedFence = Fence;
    A->LastNotifiedNode = 0;
    A->LastCompletedFence = Fence;
    A->LastDoneTick = MwTick();
    A->Node0Notifies++;
    for (ULONG i = 0; i < MW_SUB_LOG; i++)
        if (A->SubLog[i].Fence == Fence && A->SubLog[i].DoneTick == 0)
            A->SubLog[i].DoneTick = A->LastDoneTick;
    A->NeedDpc = TRUE;
    (void)InterlockedCompareExchange64(&A->NotifyTick, (LONG64)MwTick(), 0);
}

/* Fence A was submitted before fence B (fences increase, and wrap). */
static BOOLEAN FenceBefore(ULONG A, ULONG B)
{
    return (LONG)(A - B) < 0;
}

/* Answer the waiting preemption request: nothing is running. Submissions
 * from before the request go back to the scheduler, which resubmits them
 * with new fences; one that ran part way leaves where it got to in its
 * context. Later submissions stay queued. */
static void FinishPreempt(MW_ADAPTER *A)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    while (A->QCount != 0) {
        MW_SUBMISSION *s = &A->Queue[A->QHead];

        if (!FenceBefore(s->FenceId, A->PreemptFence))
            break;
        if (s->Next < s->Count && (s->Next != 0 || s->ResumeTail != 0)) {
            MW_CONTEXT *c = s->Ctx;
            if (c != NULL) {
                c->ResumeValid = TRUE;
                c->ResumeGen = A->ResetGen;
                c->ResumeCount = s->Count;
                c->ResumeNext = s->Next;
                c->ResumeTail = s->ResumeTail;
                RtlCopyMemory(c->ResumeCommands, s->Commands, s->Count * sizeof(MW_COMMAND));
            } else {
                A->ResumeLost++;
            }
        }
        A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
        A->QCount--;
        A->PreemptDropped++;
    }
    n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    n.DmaPreempted.PreemptionFenceId = A->PreemptFence;
    n.DmaPreempted.LastCompletedFenceId = A->LastCompletedFence;
    n.DmaPreempted.NodeOrdinal = 0;
    n.DmaPreempted.EngineOrdinal = 0;
    MwRing(MW_RING_PREEMPTED, 0, A->PreemptFence);
    A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
    A->PreemptAnswered++;
    A->PreemptPending = FALSE;
    MwTickAdd(&A->PreemptTicks, &A->PreemptMaxTicks, A->PreemptTick);
    A->NeedDpc = TRUE;
}

/* ---- the timestamp counter (timestamp.h) ---- */

static mw_u32 TsRead(void *Context, mw_u32 Offset)
{
    return MK_RD((MK_GPU *)Context, Offset);
}

static void TsWrite(void *Context, mw_u32 Offset, mw_u32 Value)
{
    MK_WR((MK_GPU *)Context, Offset, Value);
}

static mw_u64 TsNow(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    __isb(_ARM64_BARRIER_SY);
    return (mw_u64)_ReadStatusReg(ARM64_CNTVCT_EL0);
}

static void TsHw(MW_ADAPTER *A, MW_TS_HW *H)
{
    H->Read = TsRead;
    H->Write = TsWrite;
    H->Now = TsNow;
    H->Context = &A->Gpu;
}

/* A timestamp chain about to start: hold the counter and wait (bounded,
 * MW_TS_ACTIVE_WAIT_US) until it propagates, as kbase does before it
 * reads. Held: the head's RunningTimestamp or the overlap chain's
 * OvTimestamp (the counter is counted, MwTsGet). Interrupt level. */
static void JobTimestampGet(MW_ADAPTER *A, BOOLEAN *Held)
{
    MW_TS_HW hw;
    TsHw(A, &hw);
    (void)MwTsGet(&A->Ts, &hw);
    *Held = TRUE;
}

/* A chain's counter reference, let go wherever the chain stops running:
 * done, failed, timed out, soft-stopped (a resumed chain takes a new one
 * in Kick), and reset (SyncReset). Interrupt level. */
static void TimestampLetGo(MW_ADAPTER *A, BOOLEAN *Held)
{
    if (*Held) {
        MW_TS_HW hw;
        TsHw(A, &hw);
        MwTsPut(&A->Ts, &hw);
        *Held = FALSE;
    }
}

static void StopJobTimestamp(MW_ADAPTER *A)
{
    TimestampLetGo(A, &A->RunningTimestamp);
}

static void StopOvTimestamp(MW_ADAPTER *A)
{
    TimestampLetGo(A, &A->OvTimestamp);
}

/* A submission's first chain is starting: how long it waited. */
static void MarkStarted(MW_ADAPTER *A, MW_SUBMISSION *s)
{
    if (s->Started)
        return;
    s->Started = TRUE;
    if (s->SubmitTick != 0) {
        A->WaitCount++;
        MwTickAdd(&A->WaitTicks, &A->WaitMaxTicks, s->SubmitTick);
        if (s->BehindOther) {
            ULONG64 ignored = 0;
            A->WaitOtherCount++;
            MwTickAdd(&ignored, &A->WaitOtherMaxTicks, s->SubmitTick);
        }
    }
}

/* The head completed while the next submission's chain ran beside it:
 * that chain is the (new) head's running chain now. */
static void PromoteOv(MW_ADAPTER *A)
{
    A->RunningSlot = A->OvSlot;
    A->RunningCtx = A->Queue[A->QHead].Ctx;
    A->RunningFlag = A->OvFlag;
    A->RunningTimestamp = A->OvTimestamp;
    A->RunningAs = A->OvAs;     /* and its hold on the address space */
    A->OvAs = 0;
    A->RunningOverlap = TRUE;
    A->JobStart = A->OvJobStart;
    A->JobStartTick = A->OvStartTick;
    A->StopAsked = FALSE;
    A->Running = TRUE;
    A->OvTimestamp = FALSE;
    A->OvRunning = FALSE;
}

/* Shape 1: may a chain of S run beside the head's? Only on the address
 * space the head's chain runs on, as that is bound now: the same context (the
 * mark speaks of the submission before it there) and root, and no page table changed since its last flush (AcquireVirtualAs
 * flushes then, which is left to the next chain that starts alone). */
static BOOLEAN OvSameAs(MW_ADAPTER *A, const MW_SUBMISSION *S)
{
    const MW_AS_SLOT *slot = &A->AddressSpaces.Slots[A->RunningAs];

    if (A->RunningAs == 0 || A->BindingAs != 0 || A->AsResetRequired || (S->Info & MW_SUB_REJECTED) ||
        S->Ctx == NULL || S->Ctx != A->Queue[A->QHead].Ctx || !S->Ctx->Virtual || S->Ctx->Faulted || S->Ctx->Device->Process == NULL)
        return FALSE;
    return slot->Owner == S->Ctx->Device->Process &&
           slot->Root == (ULONG64)InterlockedCompareExchange64(&S->Ctx->RootPa, 0, 0) &&
           slot->PtGen == (ULONG64)InterlockedCompareExchange64(&A->PtGen, 0, 0);
}

/* JobSlotOverlap: start the next submission's next chain on the free
 * slot beside the head's last chain, when slots_calc.h says it may. */
static void KickOverlap(MW_ADAPTER *A)
{
    MW_OV_VIEW v;
    MW_SUBMISSION *h, *n;
    const MW_COMMAND *c;
    ULONG why;

    if (A->SlotOverlap == MW_OVERLAP_OFF || !A->Running || A->OvRunning || A->QCount < 2)
        return;
    h = &A->Queue[A->QHead];
    n = SecondSub(A);
    RtlZeroMemory(&v, sizeof(v));
    v.Mode = A->SlotOverlap;
    v.GpuUp = A->GpuUp;
    v.PreemptPending = A->PreemptPending;
    v.ClkPending = A->ClkPending != 0;
    v.HeadRunning = A->Running;
    v.HeadSlot = A->RunningSlot;
    v.OvRunning = A->OvRunning;
    v.QCount = A->QCount;
    v.HeadNext = h->Next;
    v.HeadCount = h->Count;
    v.SecondNext = n->Next;
    v.SecondCount = n->Count;
    v.SecondResumeTail = n->ResumeTail;
    if (n->Next < n->Count) {
        v.SecondType = n->Commands[n->Next].Type;
        v.SecondSlot = n->Commands[n->Next].Slot;
    }
    v.SameDevice = h->Dev == NULL || n->Dev == NULL || h->Dev == n->Dev;
    why = MwOvDecide(&v);
    if (why == MW_OV_UNMARKED && !n->OvUnmarked) {
        n->OvUnmarked = TRUE;
        A->OverlapUnmarked++;
    }
    if (why != MW_OV_START)
        return;
    if (MwGpuMmu()) {
        if (!OvSameAs(A, n))
            return;
        A->OvAs = A->RunningAs;
        MwAsRetain(&A->AddressSpaces, A->OvAs, A->AddressSpaces.Slots[A->OvAs].Owner,
                   A->AddressSpaces.Slots[A->OvAs].Root);
    }

    c = &n->Commands[n->Next++];
    MarkStarted(A, n);
    n->Overlapped = TRUE;
    A->OvSlot = c->Slot;
    A->OvFlag = (A->ChainFlag++ & 1) != 0;
    A->OvJobStart = KeQueryInterruptTime();
    A->OvStartTick = MwTick();
    MwBusyCredit(&A->Busy, 1, A->OvStartTick);
    A->OvRunning = TRUE;
    A->OverlapStarts++;
    /* Only this slot's stale bits. MmuIrqStatus is left alone: it may be
     * the head's chain's fault, not yet collected. */
    (void)MkJobTakeStatus(&A->Gpu, c->Slot);
    if ((c->Type & MW_CMD_TYPE_MASK) == MW_CMD_JOB_TIMESTAMP)
        JobTimestampGet(A, &A->OvTimestamp);
    if (A->OvAs != 0)
        MkJobStartAs(&A->Gpu, c->Slot, c->Jc, A->OvFlag, A->OvAs);
    else
        MkJobStart(&A->Gpu, c->Slot, c->Jc, A->OvFlag);
}

/* Fault notifications are made under the same interrupt lock as completion.
 * A page fault has an identifiable submitted fence, so the WDDM 2.0
 * scheduler can retire it and recover the affected device. */
static void VirtualFault(MW_ADAPTER *A, MW_SUBMISSION *S, NTSTATUS Status, ULONG MmuBits)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    const MW_PROCESS *process = S->Ctx != NULL ? S->Ctx->Device->Process : NULL;
    if (S->Ctx != NULL)
        S->Ctx->Faulted = TRUE;
    A->VirtFaults++;
    A->VirtFaultStatus = (ULONG)Status;
    n.InterruptType = DXGK_INTERRUPT_DMA_PAGE_FAULTED;
    n.DmaPageFaulted.FaultedFenceId = S->FenceId;
    n.DmaPageFaulted.FaultedProcessHandle = process != NULL ? process->DxgkHandle : NULL;
    n.DmaPageFaulted.FaultedPrimitiveAPISequenceNumber = (UINT64)-1;
    n.DmaPageFaulted.FaultedBindTableEntry = (UINT)-1;
    n.DmaPageFaulted.FaultedPipelineStage = DXGK_RENDER_PIPELINE_STAGE_UNKNOWN;
    if (A->AsResetRequired)
        n.DmaPageFaulted.PageFaultFlags = DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED;

    if (MmuBits != 0) {
        MW_AS_FAULT f = MwDecodeAsFault(A->Gpu.LastMmuFault);

        n.DmaPageFaulted.FaultedVirtualAddress = A->Gpu.LastFaultAddress;
        n.DmaPageFaulted.PageTableLevel = f.Level;
        if (f.Access == 3)
            n.DmaPageFaulted.PageFaultFlags |= DXGK_PAGE_FAULT_WRITE;
        A->LastFaultStatus = A->Gpu.LastMmuFault;
        A->LastFaultAddress = A->Gpu.LastFaultAddress;
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "maliwddm: AS%u context %p process %p fence %u: MMU %02x access %u source %04x VA %I64x reset %u\n",
                   A->RunningAs, S->Ctx, n.DmaPageFaulted.FaultedProcessHandle, S->FenceId,
                   f.Exception, f.Access, f.Source, A->LastFaultAddress, (UINT)A->AsResetRequired);
    } else {
        n.DmaPageFaulted.FaultErrorCode.IsDeviceSpecificCode = 1;
        n.DmaPageFaulted.FaultErrorCode.DeviceSpecificCode = (UINT)Status & 0x7fffffff;
    }
    A->LastCompletedFence = S->FenceId;
    A->NeedDpc = TRUE;
    A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
}

/* The head's chain was collected as failed, or is about to be reset away,
 * while the overlap chain runs: that one goes too (the reset that follows
 * stops it anyway), and the rest of its submission is dropped as a failed
 * head's is. Interrupt level. */
static void AbortOv(MW_ADAPTER *A)
{
    MW_SUBMISSION *n = SecondSub(A);
    ULONG js;

    if (!A->OvRunning)
        return;
    js = MkJobSlotStatus(&A->Gpu, A->OvSlot);
    MkJobHardStop(&A->Gpu, A->OvSlot);
    ChainEnded(A, A->OvSlot, A->OvStartTick, n, MW_PERF_JOB_FAILED | MW_PERF_JOB_OVERLAP | (js & 0xFF), FALSE);
    StopOvTimestamp(A);
    A->OvRunning = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->OvStartTick);
    n->Next = n->Count;
    n->ResumeTail = 0;
    A->OverlapAborts++;
    if (A->OvAs != 0) {
        /* Shape 1: off the GPU before its address space goes, and its
         * fence retired as faulted, by Kick. */
        if (!MkJobWaitIdle(&A->Gpu, A->OvSlot))
            A->AsResetRequired = TRUE;
        (void)MkJobTakeStatus(&A->Gpu, A->OvSlot);
        MwAsRelease(&A->AddressSpaces, A->OvAs);
        A->OvAs = 0;
        n->Info |= MW_SUB_REJECTED;
    }
}

/* I1: a paging flush of the running chain's address space timed out, so
 * the chain may still reach stale translations. Translation off, the chain
 * stopped, and its submission faulted: VirtualFault adds
 * DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED while AsResetRequired is set, and
 * nothing starts until a GPU reset (Kick). The paging fence that waits for
 * this is held (wddm2x.c CopyHold). Interrupt lock held. */
void MwAbortVirtualRunning(MW_ADAPTER *A, ULONG As)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG slot = A->RunningSlot;

    A->AsResetRequired = TRUE;
    if (A->OvRunning && A->OvAs == As) {
        /* Beside it, or alone while the head is collected: Kick faults
         * its submission after the reset. */
        MkAsMaskFault(gpu, As);
        (void)MkAsProgram(gpu, As, 0);
        AbortOv(A);
        if (!A->Running)
            MwAsForget(&A->AddressSpaces.Slots[As], TRUE);
    }
    if (!A->Running || A->RunningAs != As || A->QCount == 0)
        return;
    MkAsMaskFault(gpu, As);
    (void)MkAsProgram(gpu, As, 0);
    MkJobHardStop(gpu, slot);
    (void)MkJobWaitIdle(gpu, slot);
    (void)MkJobTakeStatus(gpu, slot);
    StopJobTimestamp(A);
    A->Running = FALSE;
    A->StopAsked = FALSE;
    MwAsRelease(&A->AddressSpaces, As);
    MwAsForget(&A->AddressSpaces.Slots[As], TRUE);
    VirtualFault(A, &A->Queue[A->QHead], STATUS_IO_TIMEOUT, 0);
    A->RunningAs = 0;
    A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
    A->QCount--;
    A->JobsFailed++;
}

/* The public callers hold the interrupt lock. No job has been started
 * on this slot. It stays usable: the next bind waits for the command in
 * flight and starts again at LOCK (MkAsProgramStep), so an abandoned bind
 * leaves nothing behind. Quarantining it here took all seven slots within
 * a minute of a desktop in shape 1 (a paging flush or another context's
 * turn cancels a bind many times a second), after which every submission
 * faulted with STATUS_DEVICE_BUSY: dwm left with 0x8898008d every 20 s,
 * Explorer made devices in a loop (Vita 2026-12-14). Only a bind that
 * timed out is quarantined (AcquireVirtualAs). */
void MwCancelVirtualBind(MW_ADAPTER *A)
{
    ULONG as = A->BindingAs;

    if (as != 0) {
        MkAsMaskFault(&A->Gpu, as);
        MwAsForget(&A->AddressSpaces.Slots[as], FALSE);
        A->BindingAs = 0;
    }
}

static NTSTATUS AcquireVirtualAs(MW_ADAPTER *A, MW_CONTEXT *Ctx)
{
    const MW_PROCESS *owner = Ctx->Device->Process;
    ULONG64 root = (ULONG64)InterlockedCompareExchange64(&Ctx->RootPa, 0, 0);
    ULONG as = A->BindingAs;

    if (Ctx->Faulted || owner == NULL || root == 0 || A->PteAddressUnits != MW_PTE_UNITS) {
        MwCancelVirtualBind(A);
        return STATUS_DEVICE_NOT_READY;
    }
    if (as != 0 && (A->BindingRoot != root || A->BindingOwner != owner)) {
        MwCancelVirtualBind(A);
        as = 0;
    }
    /* A quarantined slot whose command has ended is usable again: it has
     * no owner, and a bind starts at LOCK and flushes it. Not while a
     * GPU reset is owed (stale translations, MwAbortVirtualRunning). */
    for (ULONG i = 1; as == 0 && !A->AsResetRequired && i < MW_AS_COUNT; i++)
        if (A->AddressSpaces.Slots[i].Unusable && MkAsIdle(&A->Gpu, i)) {
            A->AddressSpaces.Slots[i].Unusable = FALSE;
            A->AsHealed++;
        }
    if (as == 0)
        as = MwAsChoose(&A->AddressSpaces, A->Gpu.F.AsPresent, owner);
    if (as == MW_AS_NONE)
        return STATUS_DEVICE_BUSY;

    MW_AS_SLOT *slot = &A->AddressSpaces.Slots[as];
    ULONG64 gen = (ULONG64)InterlockedCompareExchange64(&A->PtGen, 0, 0);
    /* Still bound, but page tables changed since its last flush
     * (maliwddm.h PtGen). A flush that does not end makes it a bind. */
    if (!A->BindingAs && slot->Owner == owner && slot->Root == root && slot->PtGen != gen) {
        if (MkAsFlush(&A->Gpu, as)) {
            slot->PtGen = gen;
            A->PtFlushes++;
        } else {
            slot->Root = 0;
        }
    }
    if (A->BindingAs || slot->Owner != owner || slot->Root != root) {
        ULONG64 now = MwTick();
        if (!A->BindingAs) {
            A->BindingGen = gen;
            A->BindingAs = as;
            A->BindingStep = 0;
            A->BindingRoot = root;
            A->BindingOwner = owner;
            A->BindingTick = now;
        }
        ULONG step = A->BindingStep;

        if (!MkAsProgramStep(&A->Gpu, as, root, &A->BindingStep)) {
            /* Give each in-progress command five milliseconds, sampled
             * by the queue poll DPC without spinning under the IRQ lock. */
            if (step != A->BindingStep)
                A->BindingTick = now;
            if (now - A->BindingTick < A->PerfHz / 200)
                return STATUS_PENDING;

            MwCancelVirtualBind(A);
            A->AddressSpaces.Slots[as].Unusable = TRUE;     /* until a GPU reset */
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "maliwddm: AS%u bind timed out (AS_STATUS)\n", as);
            return STATUS_IO_TIMEOUT;
        }
        if ((ULONG64)InterlockedCompareExchange64(&Ctx->RootPa, 0, 0) != root) {
            MwCancelVirtualBind(A);
            return STATUS_DEVICE_NOT_READY;
        }
        A->BindingAs = 0;
        slot->PtGen = A->BindingGen;
        MkAsUnmaskFault(&A->Gpu, as);
    }
    MwAsRetain(&A->AddressSpaces, as, owner, root);
    A->RunningAs = as;
    return STATUS_SUCCESS;
}

/* Start the next job chain, completing every submission that has none left
 * and answering a preemption request when nothing is running. Called with
 * the queue owned (interrupt level). */
static void Kick(MW_ADAPTER *A)
{
    while (!A->Running && !A->AsResetRequired && A->QCount != 0) {
        MW_SUBMISSION *s = &A->Queue[A->QHead];

        if (MwGpuMmu() && ((s->Info & MW_SUB_REJECTED) ||
            (!A->GpuUp && s->Count != 0 && s->Ctx != NULL && s->Ctx->Virtual))) {
            MwCancelVirtualBind(A);
            VirtualFault(A, s, (s->Info & MW_SUB_REJECTED) ?
                         STATUS_INVALID_PARAMETER : STATUS_DEVICE_NOT_READY, 0);
            A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
            A->QCount--;
            continue;
        }
        if (!A->GpuUp || s->Next >= s->Count) {
            if (s->Count != 0 && s->SubmitTick != 0)
                Sample(A, MwTick() - s->SubmitTick, &A->FenceCount, &A->FenceTicks, &A->FenceMaxTicks,
                       A->FenceHist);
            NotifyCompleted(A, s->FenceId);
            A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
            A->QCount--;
            /* The next submission's chain started beside this one: it is
             * the head's chain now (and the loop ends). */
            if (A->OvRunning)
                PromoteOv(A);
            continue;
        }
        /* The head stopped part way while the next submission's chain
         * runs (MaybeStop does not ask for that, but a chain can report a
         * stop by itself): nothing starts until that chain is collected. */
        if (A->OvRunning)
            break;
        if (A->PreemptPending && A->Slice != 0 && A->BindingAs == 0) {
            /* Nothing is running: answer before anything else starts. */
            if (FenceBefore(s->FenceId, A->PreemptFence) && s->Next != 0 && s->ResumeTail == 0)
                A->StopsAtBoundary++;
            FinishPreempt(A);
            continue;
        }
        /* Chains only: a kernel-built present or a null packet runs no
         * job, and win32k's GDI context has no page table to bind. */
        if (MwGpuMmu() && s->Count != 0 && s->Ctx != NULL && s->Ctx->Virtual) {
            NTSTATUS st = AcquireVirtualAs(A, s->Ctx);
            if (st == STATUS_PENDING)
                return;
            if (!NT_SUCCESS(st)) {
                VirtualFault(A, s, st, 0);
                A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
                A->QCount--;
                continue;
            }
        }
        if (A->RunningAs != 0 && A->PreemptPending && A->Slice != 0) {
            /* A deferred bind finished. Let the preemption go first. */
            MwAsRelease(&A->AddressSpaces, A->RunningAs);
            A->RunningAs = 0;
            continue;
        }
        /* No chain runs: a clock change asked for is written here, before
         * the next one starts (gpuclk_calc.h). */
        MwGpuClkBetweenChains(A);
        const MW_COMMAND *c = &s->Commands[s->Next++];
        ULONG64 jc = s->ResumeTail != 0 ? s->ResumeTail : c->Jc;
        s->ResumeTail = 0;
        MarkStarted(A, s);
        A->RunningSlot = c->Slot;
        A->RunningCtx = s->Ctx;
        A->RunningFlag = (A->ChainFlag++ & 1) != 0;
        A->RunningOverlap = FALSE;
        A->StopAsked = FALSE;
        A->JobStart = KeQueryInterruptTime();
        A->JobStartTick = MwTick();
        MwBusyCredit(&A->Busy, 0, A->JobStartTick);
        A->Running = TRUE;
        /* A bubble: this chain could have started when the last one ended. */
        if (A->LastJobEndTick != 0 && s->SubmitTick != 0 && s->SubmitTick <= A->LastJobEndTick)
            Sample(A, A->JobStartTick - A->LastJobEndTick, &A->GapCount, &A->GapTicks, &A->GapMaxTicks,
                   A->GapHist);
        A->LastJobEndTick = 0;
        (void)MkJobTakeStatus(&A->Gpu, c->Slot);
        InterlockedExchange(&A->Gpu.MmuIrqStatus, 0);
        /* Only a chain the UMD tagged (it writes a timestamp) holds the
         * counter; every other chain starts exactly as before. */
        if ((c->Type & MW_CMD_TYPE_MASK) == MW_CMD_JOB_TIMESTAMP)
            JobTimestampGet(A, &A->RunningTimestamp);
        if (A->RunningAs != 0)
            MkJobStartAs(&A->Gpu, c->Slot, jc, A->RunningFlag, A->RunningAs);
        else
            MkJobStart(&A->Gpu, c->Slot, jc, A->RunningFlag);
    }
    /* JobSlotOverlap: the next submission's chain beside the head's. */
    KickOverlap(A);
    /* TimeSlice 0 answers here only: the queue has drained, every DMA
     * buffer ran to its end and was notified complete, so the answer hands
     * nothing back and nothing is resubmitted (dxgkrnl submits nothing on
     * the node while its preemption packet waits). */
    if (!MwChainsRunning(A) && A->PreemptPending)
        FinishPreempt(A);
    if (!MwChainsRunning(A))
        MwGpuClkBetweenChains(A);
}

/* With a preemption request waiting: soft-stop the running chain once it
 * has run for TimeSlice ms, so a chain just started or resumed always gets
 * that long. Vertex/tiler chains (slot 1) are short and are let finish;
 * the request is answered at the chain boundary. */
static void MaybeStop(MW_ADAPTER *A)
{
    ULONG64 now;

    if (!A->PreemptPending || !A->Running || A->Slice == 0)
        return;
    now = KeQueryInterruptTime();
    if (A->StopAsked) {
        if (!A->StopSlowSeen && (now - A->StopAskedAt) / 10000 > MW_STOP_SLOW_MS) {
            A->StopSlowSeen = TRUE;
            A->StopSlow++;
        }
        return;
    }
    if (A->RunningSlot != 0 || (now - A->JobStart) / 10000 < A->Slice)
        return;
    if (A->QCount == 0 || !FenceBefore(A->Queue[A->QHead].FenceId, A->PreemptFence))
        return;
    /* JobSlotOverlap: the next submission has a chain running or done
     * beside this one. The head is let finish, so that never two
     * submissions are handed back part way (one context keeps one resume
     * point). */
    if (A->OvRunning || (A->QCount >= 2 && SecondSub(A)->Overlapped))
        return;
    MkJobSoftStop(&A->Gpu, A->RunningSlot, A->RunningFlag);
    A->StopAsked = TRUE;
    A->StopSlowSeen = FALSE;
    A->StopAskedAt = now;
    A->SoftStops++;
}

/* The overlap chain failed while the head's chain runs: the head's goes,
 * as in AbortOv. */
static void AbortHead(MW_ADAPTER *A)
{
    MW_SUBMISSION *h = &A->Queue[A->QHead];
    ULONG js;

    if (!A->Running)
        return;
    js = MkJobSlotStatus(&A->Gpu, A->RunningSlot);
    MkJobHardStop(&A->Gpu, A->RunningSlot);
    JobEnded(A, MW_PERF_JOB_FAILED | (js & 0xFF), FALSE);
    StopJobTimestamp(A);
    A->Running = FALSE;
    A->StopAsked = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
    h->Next = h->Count;
    h->ResumeTail = 0;
    A->OverlapAborts++;
    if (A->RunningAs != 0) {
        if (!MkJobWaitIdle(&A->Gpu, A->RunningSlot))
            A->AsResetRequired = TRUE;
        (void)MkJobTakeStatus(&A->Gpu, A->RunningSlot);
        MwAsRelease(&A->AddressSpaces, A->RunningAs);
        A->RunningAs = 0;
        h->Info |= MW_SUB_REJECTED;
    }
}

/* After a failed chain: why, as LastFaultStatus and LastFaultAddress say
 * it, and the GPU started over. The failed chain's submission has already
 * been cut short; any chain still running has been aborted. */
static void FaultReset(MW_ADAPTER *A, ULONG Slot)
{
    MK_GPU *gpu = &A->Gpu;

    A->JobsFailed++;
    /* Above 600 MHz a fault may be the clock: back to 594 MHz first. */
    MwGpuClkFallback(A);
    A->LastFaultStatus = gpu->LastMmuFault;
    A->LastFaultAddress = gpu->LastFaultAddress;
    /* Not an MMU fault (a job fault such as DATA_INVALID 0x58): say which
     * slot and where the chain stood, in the same two fields. Bit 31 marks
     * it: slot in bits 8-9, the job status in the low byte, and the
     * address is JS_HEAD, the job that faulted. 7.11.47. */
    if (A->LastFaultStatus == 0 && A->LastFaultAddress == 0) {
        A->LastFaultStatus = 0x80000000u | (Slot & 3) << 8 | (A->LastJsStatus & 0xFF);
        A->LastFaultAddress = MkJobHead(gpu, Slot);
    }
    gpu->Resets++;
    if (!MkGpuBringup(gpu))
        A->GpuUp = FALSE;
    MwTsHardwareReset(&A->Ts);
}

/* Collect the head's running chain's outcome. TRUE if it finished, either
 * way, or stopped. */
static BOOLEAN ReapHead(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG slot = A->RunningSlot;
    ULONG bits;
    BOOLEAN failed;

    if (!A->Running)
        return FALSE;
    bits = MkJobTakeStatus(gpu, slot);
    ULONG mmuBits = A->RunningAs != 0 ?
        ((ULONG)gpu->MmuIrqStatus | MkAsTakeFault(gpu, A->RunningAs)) &
            ((1u << A->RunningAs) | (1u << (16 + A->RunningAs))) : (ULONG)gpu->MmuIrqStatus;
    if (bits & (1u << (16 + slot)) || mmuBits != 0) {
        A->LastJsStatus = MkJobSlotStatus(gpu, slot);
        failed = TRUE;
        if (A->LastJsStatus == JS_STATUS_STOPPED && mmuBits == 0) {
            if (!A->StopAsked) {
                A->StopUnasked++;
            } else {
                /* kbase (kbase_job_done): a soft-stopped chain has JS_HEAD
                 * equal to JS_TAIL; if not, it was wrongly marked stopped
                 * and is not to be resumed. */
                ULONG64 tail = MkJobTail(gpu, slot), head = MkJobHead(gpu, slot);
                if (tail == 0 || tail != head) {
                    A->StopBadTail++;
                } else {
                    MW_SUBMISSION *s = &A->Queue[A->QHead];
                    JobEnded(A, MW_PERF_JOB_STOPPED | JS_STATUS_STOPPED, CheckTimeout);
                    StopJobTimestamp(A);
                    A->Running = FALSE;
                    if (A->RunningAs != 0) {
                        MwAsRelease(&A->AddressSpaces, A->RunningAs);
                        A->RunningAs = 0;
                    }
                    A->StopAsked = FALSE;
                    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
                    A->StopsTaken++;
                    s->Next--;              /* this chain again, from its tail */
                    s->ResumeTail = tail;
                    return TRUE;
                }
            }
        }
    } else if (bits & (1u << slot)) {
        if (A->StopAsked)
            A->StopsRacedDone++;
        failed = FALSE;
    } else if (CheckTimeout && (KeQueryInterruptTime() - A->JobStart) / 10000 > MW_JOB_TIMEOUT_MS) {
        A->LastJsStatus = MkJobSlotStatus(gpu, slot);
        MkJobHardStop(gpu, slot);
        A->JobsTimedOut++;
        failed = TRUE;
    } else {
        return FALSE;
    }

    JobEnded(A, failed ? MW_PERF_JOB_FAILED | (A->LastJsStatus & 0xFF) : JS_STATUS_DONE, CheckTimeout);
    StopJobTimestamp(A);
    A->Running = FALSE;
    A->StopAsked = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
    if (A->RunningAs != 0) {
        ULONG as = A->RunningAs;

        MwAsRelease(&A->AddressSpaces, as);
        if (failed) {
            MW_SUBMISSION *s = &A->Queue[A->QHead];
            BOOLEAN disabled, stopped;

            /* Which job, for the probe counters (Wd_Flt*): the process,
             * the slot, the chain's first job and the one it stood at,
             * how long after its submission, and when. */
            {
                const MW_PROCESS *p = s->Ctx != NULL ? s->Ctx->Device->Process : NULL;
                ULONG n = s->Next != 0 ? s->Next - 1 : 0;
                ULONG64 head = MkJobHead(gpu, slot);

                RtlZeroMemory(A->FaultRec, sizeof(A->FaultRec));
                if (p != NULL)
                    RtlCopyMemory(&A->FaultRec[0], p->Image, 16);
                A->FaultRec[4] = slot | n << 8 | s->Count << 16;
                A->FaultRec[5] = (ULONG)s->Commands[n].Jc;
                A->FaultRec[6] = (ULONG)head;
                A->FaultRec[7] = (ULONG)((MwTick() - s->SubmitTick) * 1000000 / A->PerfHz);    /* us */
                A->FaultRec[8] = (ULONG)(KeQueryInterruptTime() / 10000000);                   /* s since boot */
                A->FaultRec[9] = s->FenceId;
            }
            MkAsMaskFault(gpu, as);
            /* A translation fault can leave the job stalled on the AS.
             * Disable translation before waiting for the slot to stop. */
            disabled = MkAsProgram(gpu, as, 0);
            if (!MkJobWaitIdle(gpu, slot))
                MkJobHardStop(gpu, slot);
            stopped = MkJobWaitIdle(gpu, slot);
            A->AsResetRequired = !disabled || !stopped;
            /* A chain beside it ran on the same address space, and the
             * fault may have been its. */
            AbortOv(A);
            VirtualFault(A, s, STATUS_DEVICE_HARDWARE_ERROR, mmuBits);
            MwAsForget(&A->AddressSpaces.Slots[as], A->AsResetRequired);
            A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
            A->QCount--;
            A->JobsFailed++;
        }
        A->RunningAs = 0;
        InterlockedExchange(&gpu->MmuIrqStatus, 0);
        if (failed)
            return TRUE;
    }
    if (!failed) {
        A->JobsDone++;
        return TRUE;
    }
    /* A fault leaves the address space stopped: start the GPU over, and
     * drop the rest of this submission (its later chains depend on it).
     * A chain of the next submission running beside it goes as well: the
     * reset would stop it, and an MMU fault may have been its. */
    A->Queue[A->QHead].Next = A->Queue[A->QHead].Count;
    A->Queue[A->QHead].ResumeTail = 0;
    AbortOv(A);
    if (MwGpuMmu())
        RtlZeroMemory(&A->AddressSpaces, sizeof(A->AddressSpaces));
    FaultReset(A, slot);
    return TRUE;
}

/* Collect the overlap chain's outcome (JobSlotOverlap). It is never
 * soft-stopped; a stop it reports is a failure. TRUE if it finished. */
static BOOLEAN ReapOv(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    MW_SUBMISSION *n = SecondSub(A);
    ULONG slot = A->OvSlot, bits, js = JS_STATUS_DONE;
    BOOLEAN failed;

    if (!A->OvRunning)
        return FALSE;
    bits = MkJobTakeStatus(gpu, slot);
    ULONG mmuBits = A->OvAs != 0 ?
        ((ULONG)gpu->MmuIrqStatus | MkAsTakeFault(gpu, A->OvAs)) &
            ((1u << A->OvAs) | (1u << (16 + A->OvAs))) : (ULONG)gpu->MmuIrqStatus;
    if (bits & (1u << (16 + slot)) || mmuBits != 0) {
        js = MkJobSlotStatus(gpu, slot);
        failed = TRUE;
    } else if (bits & (1u << slot)) {
        failed = FALSE;
    } else if (CheckTimeout && (KeQueryInterruptTime() - A->OvJobStart) / 10000 > MW_JOB_TIMEOUT_MS) {
        js = MkJobSlotStatus(gpu, slot);
        MkJobHardStop(gpu, slot);
        A->JobsTimedOut++;
        failed = TRUE;
    } else {
        return FALSE;
    }
    ChainEnded(A, slot, A->OvStartTick, n,
               MW_PERF_JOB_OVERLAP | (failed ? MW_PERF_JOB_FAILED | (js & 0xFF) : JS_STATUS_DONE), CheckTimeout);
    StopOvTimestamp(A);
    A->OvRunning = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->OvStartTick);
    if (!failed) {
        if (A->OvAs != 0) {
            MwAsRelease(&A->AddressSpaces, A->OvAs);
            A->OvAs = 0;
        }
        A->JobsDone++;
        return TRUE;
    }
    A->LastJsStatus = js;
    n->Next = n->Count;
    n->ResumeTail = 0;
    if (A->OvAs != 0) {
        /* Shape 1: as a failed head (ReapHead), no GPU reset but the
         * address space gone. The head's chain goes with it, and Kick
         * retires both fences as faulted. */
        ULONG as = A->OvAs;
        BOOLEAN disabled;

        MkAsMaskFault(gpu, as);
        disabled = MkAsProgram(gpu, as, 0);
        if (!MkJobWaitIdle(gpu, slot))
            MkJobHardStop(gpu, slot);
        if (!disabled || !MkJobWaitIdle(gpu, slot))
            A->AsResetRequired = TRUE;
        MwAsRelease(&A->AddressSpaces, as);
        A->OvAs = 0;
        n->Info |= MW_SUB_REJECTED;
        A->LastFaultStatus = mmuBits != 0 ? gpu->LastMmuFault : 0x80000000u | (slot & 3) << 8 | (js & 0xFF);
        A->LastFaultAddress = mmuBits != 0 ? gpu->LastFaultAddress : MkJobHead(gpu, slot);
        AbortHead(A);
        MwAsForget(&A->AddressSpaces.Slots[as], A->AsResetRequired);
        A->JobsFailed++;
        InterlockedExchange(&gpu->MmuIrqStatus, 0);
        return TRUE;
    }
    AbortHead(A);
    FaultReset(A, slot);
    return TRUE;
}

/* Collect what the GPU finished, on either slot. TRUE if anything did. */
static BOOLEAN Reap(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    BOOLEAN head = ReapHead(A, CheckTimeout);
    BOOLEAN ov = ReapOv(A, CheckTimeout);
    return head || ov;
}

/* From the ISR, after MkIsr has collected the status. */
BOOLEAN MwJobInterrupt(MW_ADAPTER *A)
{
    if (Reap(A, FALSE))
        Kick(A);
    if (A->NeedDpc) {
        A->NeedDpc = FALSE;
        A->Dxgk.DxgkCbQueueDpc(A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

typedef struct {
    MW_ADAPTER *A;
    const MW_SUBMISSION *New;
    NTSTATUS Status;
} MW_SYNC;

static BOOLEAN SyncSubmit(PVOID Context)
{
    MW_SYNC *s = (MW_SYNC *)Context;
    MW_ADAPTER *a = s->A;

    if (a->QCount == MW_QUEUE_DEPTH) {
        s->Status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        return FALSE;
    }
    MW_SUBMISSION *q = &a->Queue[(a->QHead + a->QCount) % MW_QUEUE_DEPTH];
    MW_CONTEXT *c = s->New->Ctx;

    a->Submissions++;
    a->LastSubmitTick = MwTick();
    a->QueueDepthSum += a->QCount;
    if (a->QCount > a->QueueDepthMax)
        a->QueueDepthMax = a->QCount;

    *q = *s->New;
    q->BehindOther = a->Running && a->RunningCtx != c;
    /* The resubmission of a submission preempted part way: the context's
     * next one, with the same commands. Anything else and the saved point
     * is dropped. */
    if (c != NULL && c->ResumeValid) {
        BOOLEAN same = c->ResumeGen == a->ResetGen && c->ResumeCount == q->Count &&
                       c->ResumeNext < q->Count;
        for (ULONG i = 0; same && i < q->Count; i++)
            same = c->ResumeCommands[i].Slot == q->Commands[i].Slot &&
                   c->ResumeCommands[i].Jc == q->Commands[i].Jc;
        c->ResumeValid = FALSE;
        if (same) {
            q->Next = c->ResumeNext;
            q->ResumeTail = c->ResumeTail;
            a->Resumes++;
        } else {
            a->ResumeMismatch++;
        }
    }
    a->QCount++;
    a->LastSubmittedFence = s->New->FenceId;
    {
        MW_SUB_REC *r = &a->SubLog[a->SubLogNext++ % MW_SUB_LOG];
        r->Fence = s->New->FenceId;
        r->Info = s->New->Info;
        r->SubmitTick = a->LastSubmitTick;
        r->DoneTick = 0;
    }
    Kick(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    s->Status = STATUS_SUCCESS;
    return TRUE;
}

static BOOLEAN SyncPoll(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    a->PollRuns++;
    a->LastPollTick = MwTick();
    if (Reap(a, TRUE) || (MwGpuMmu() && !a->Running && a->QCount != 0))
        Kick(a);
    MaybeStop(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return a->QCount != 0 || a->PreemptPending;
}

static BOOLEAN Synchronize(MW_ADAPTER *A, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context)
{
    BOOLEAN ret = FALSE;
    NTSTATUS st = A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, Routine, Context, 0, &ret);
    return NT_SUCCESS(st) && ret;
}

/* Routine run synchronized with the interrupt, and so with
 * SetVidPnSourceAddress, which dxgkrnl calls at the interrupt's level and
 * under its lock. FALSE if it could not be run that way (the caller then
 * runs it as it is). Below DIRQL, never from inside such a routine. */
BOOLEAN MwSyncRun(MW_ADAPTER *A, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context)
{
    BOOLEAN ret = FALSE;

    if (A->Dxgk.DxgkCbSynchronizeExecution == NULL || A->Dxgk.DeviceHandle == NULL)
        return FALSE;
    return NT_SUCCESS(A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, Routine, Context, 0, &ret));
}

typedef struct _MW_TIMESTAMP_READ {
    MW_ADAPTER *Adapter;
    ULONG64 Cycles, CpuTicks, WaitTicks;
    mw_u32 Flags;
    ULONG64 GpuHz, AnchorCycles, AnchorCpuTicks;
    ULONG Refs, ActiveSeen, ActiveTimeouts, Starts, Reanchors, Underflows;
} MW_TIMESTAMP_READ;

static BOOLEAN SyncTimestamp(PVOID Context)
{
    MW_TIMESTAMP_READ *req = (MW_TIMESTAMP_READ *)Context;
    MW_ADAPTER *a = req->Adapter;
    MW_TS_HW hw;
    int ok;

    if (!a->GpuUp || a->Stopping)
        return FALSE;
    TsHw(a, &hw);
    ok = MwTsRead(&a->Ts, &hw, &req->Cycles, &req->CpuTicks, &req->Flags);
    req->WaitTicks = a->Ts.LastWait;
    req->GpuHz = a->Ts.GpuHz;
    req->AnchorCycles = a->Ts.AnchorGpu;
    req->AnchorCpuTicks = a->Ts.AnchorCpu;
    req->Refs = a->Ts.Refs;
    req->ActiveSeen = a->Ts.ActiveSeen;
    req->ActiveTimeouts = a->Ts.ActiveTimeouts;
    req->Starts = a->Ts.Starts;
    req->Reanchors = a->Ts.Reanchors;
    req->Underflows = a->Ts.Underflows;
    return ok != 0;
}

/* Reserved 0: the raw TIMESTAMP, as in 2740; its rate is what GPU-info
 * reports. MW_TIMESTAMP_DIAG: the same read with the measurement behind
 * it. The read is at interrupt level into the stack; the escape buffer is
 * written here, at PASSIVE. */
NTSTATUS MwEscapeTimestamp(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc)
{
    MW_ESCAPE_TIMESTAMP_DATA *d = (MW_ESCAPE_TIMESTAMP_DATA *)Esc->pPrivateDriverData;
    MW_TIMESTAMP_READ req;

    RtlZeroMemory(&req, sizeof(req));
    req.Adapter = A;
    if (d->Reserved != 0 && d->Reserved != MW_TIMESTAMP_DIAG)
        return STATUS_INVALID_PARAMETER;
    if (d->Reserved == MW_TIMESTAMP_DIAG && Esc->PrivateDriverDataSize < sizeof(MW_ESCAPE_TIMESTAMP_DIAG_DATA))
        return STATUS_INVALID_PARAMETER;
    if (!A->GpuUp || A->Stopping || !Synchronize(A, SyncTimestamp, &req))
        return STATUS_DEVICE_NOT_READY;
    d->Cycles = req.Cycles;
    if (d->Reserved == MW_TIMESTAMP_DIAG) {
        MW_ESCAPE_TIMESTAMP_DIAG_DATA *x = (MW_ESCAPE_TIMESTAMP_DIAG_DATA *)d;
        x->CpuTicks = req.CpuTicks;
        x->CpuHz = A->Ts.CpuHz;
        x->GpuHz = req.GpuHz;
        x->AnchorCycles = req.AnchorCycles;
        x->AnchorCpuTicks = req.AnchorCpuTicks;
        x->WaitTicks = req.WaitTicks;
        x->Flags = req.Flags;
        x->Refs = req.Refs;
        x->ActiveSeen = req.ActiveSeen;
        x->ActiveTimeouts = req.ActiveTimeouts;
        x->Starts = req.Starts;
        x->Reanchors = req.Reanchors;
        x->Underflows = req.Underflows;
        x->Reserved2 = 0;
    }
    return STATUS_SUCCESS;
}

/* StartDevice, right after the GPU came up and before the adapter can
 * submit or take an escape: the anchor the rate is measured from. The
 * counter runs for this one read (a few microseconds) and is stopped. */
void MwTimestampStart(MW_ADAPTER *A)
{
    MW_TS_HW hw;
    ULONG64 gpu = 0, cpu = 0;
    mw_u32 flags = 0;

    A->RunningTimestamp = FALSE;
    A->OvTimestamp = FALSE;
    MwTsInit(&A->Ts, (ULONG64)_ReadStatusReg(ARM64_CNTFRQ_EL0));
    TsHw(A, &hw);
    (void)MwTsRead(&A->Ts, &hw, &gpu, &cpu, &flags);
    MwLog(A, L"TsAnchorFlags", flags);
    MwLog(A, L"TsAnchorWait", (ULONG)A->Ts.LastWait);
    MwLog(A, L"TsAnchorGpuLo", (ULONG)gpu);
    MwLog(A, L"TsAnchorGpuHi", (ULONG)(gpu >> 32));
    MwLog(A, L"TsAnchorCpuLo", (ULONG)cpu);
    MwLog(A, L"TsAnchorCpuHi", (ULONG)(cpu >> 32));
}

static BOOLEAN SyncTimestampStop(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_TS_HW hw;

    StopJobTimestamp(a);
    StopOvTimestamp(a);
    if (a->Ts.Refs != 0 && a->Gpu.Regs != NULL) {
        TsHw(a, &hw);
        hw.Write(hw.Context, MW_TS_REG_GPU_CMD, MW_TS_CMD_STOP);
    }
    MwTsHardwareReset(&a->Ts);
    return TRUE;
}

/* Adapter stop, after MwCommandStop and before StopGpu: nobody holds the
 * counter afterwards, and a later StartDevice begins from a stopped one
 * (review N2: 2740 left RunningTimestamp set across a stop). */
void MwTimestampStop(MW_ADAPTER *A)
{
    if (A->Gpu.Regs == NULL) {
        A->RunningTimestamp = FALSE;
        A->OvTimestamp = FALSE;
        MwTsHardwareReset(&A->Ts);
        return;
    }
    if (!Synchronize(A, SyncTimestampStop, A))
        (void)SyncTimestampStop(A);
}

/* GPU-info (PASSIVE): sample both parameters under the same interrupt
 * synchronization as the live escape. An unmeasured or rejected rate
 * leaves the timestamp parameters unavailable. */
ULONG64 MwTimestampInfo(MW_ADAPTER *A, ULONG64 *Cycles)
{
    MW_TIMESTAMP_READ req;
    const mw_u32 decided = MW_TS_FLAG_RATE_FROZEN | MW_TS_FLAG_RATE_REJECTED;
    const mw_u32 previous = A->Ts.Flags;

    RtlZeroMemory(&req, sizeof(req));
    req.Adapter = A;
    if (!A->GpuUp || A->Stopping || !Synchronize(A, SyncTimestamp, &req))
        return 0;
    if (!(previous & decided) && (req.Flags & decided)) {
        MwLog(A, L"TsGpuHz", (ULONG)req.GpuHz);
        MwLog(A, L"TsFlags", req.Flags);
    }
    if (!(req.Flags & MW_TS_FLAG_RATE_FROZEN))
        return 0;
    *Cycles = req.Cycles;
    return req.GpuHz;
}

/* The fallback for interrupts that never arrive, and the job timeout. */
static VOID PollDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (a->Stopping) {
        InterlockedExchange(&a->PollArmed, 0);
        return;
    }
    if (Synchronize(a, SyncPoll, a)) {
        MwArmPoll(a);
        return;
    }
    /* Idle. A submission that raced with this saw PollArmed set and did
     * not arm the timer, so look once more after letting go. */
    InterlockedExchange(&a->PollArmed, 0);
    KeMemoryBarrier();
    if ((a->QCount != 0 || a->PreemptPending) && InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
}

void MwArmPoll(MW_ADAPTER *A)
{
    LARGE_INTEGER due;
    ULONG ms = A->PollMs != 0 ? A->PollMs : MW_POLL_MS;
    if (A->BindingAs != 0)
        ms = 1;
    due.QuadPart = -10000LL * ms;
    KeSetTimer(&A->PollTimer, due, &A->PollDpc);
}

/* ---- VSync, emulated ---- */

static BOOLEAN SyncVsync(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    /* HdmiExtend: source 0's target only while source 0 has a path. */
    if (!MwDualOn(a) || a->PathActive) {
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = a->Hdmi.ActiveTarget;     /* 0 unless HdmiHpd moved VP0 to HDMI */
        /* The flip this vsync completes: the one whose pixels are shown. */
        n.CrtcVsync.PhysicalAddress = a->CopyThread != NULL ? a->ShownAddr : a->ScanAddr;
        MwRing(MW_RING_VSYNC, n.CrtcVsync.VidPnTargetId, (ULONG64)n.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
    }
    /* And source 1's target, from the same emulated tick (hpd.c);
     * TripleDisplay's source 2's too. */
    for (ULONG src = 1; src < MwSrcCount(a); src++) {
        const MW_SRC2 *s2 = MwSrcN(a, src);
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n2 = {0};
        if (!s2->Active)
            continue;
        n2.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n2.CrtcVsync.VidPnTargetId = s2->Target;
        n2.CrtcVsync.PhysicalAddress = s2->ShownAddr;
        MwRing(MW_RING_VSYNC, n2.CrtcVsync.VidPnTargetId, (ULONG64)n2.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n2);
    }
    return TRUE;
}

/* How far the flip copy has to turn a primary, in degrees (rotate.h).
 *
 * dxgkrnl creates primaries with the panel's own, non-rotated dimensions,
 * and DWM draws its desktop into them already rotated: such a flip is
 * shown as it is, scanned out or copied, at 0 degrees, as before rotation
 * existed. A primary of the rotated size (the panel's width and height
 * exchanged) cannot be the panel's picture as it stands: it is the desktop
 * the right way up, and on a 90 or 270 degree path it is turned here. At
 * 180 degrees the size says nothing, so the RotateFlips setting decides:
 * off (the default) trusts DWM to have turned it.
 *
 * Any IRQL; reads only. */
UINT MwFlipDegrees(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UINT deg = A->RotDeg, sw = MwScrW(A), sh = MwScrH(A);

    if (deg == 0 || P == NULL)
        return 0;
    if (deg == 90 || deg == 270)
        return (P->Width == sh && P->Height == sw && P->Width != P->Height) ? deg : 0;
    return (A->RotateFlips && P->Width == sw && P->Height == sh) ? deg : 0;
}

/* The primary just made current, to the framebuffer: there is no scanout
 * engine pointed at our allocations, so a flip is a CPU copy. Only when the
 * primary changes, not on every vsync. */
static void ShowPrimary(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    PUCHAR src;
    ULONG w, h, pitch;
    ULONG64 t0 = MwTick();
    UINT sw = MwScrW(A), sh = MwScrH(A);

    if (A->FbVa == NULL || P->Mdl == NULL || A->Hdmi.Hold) {
        A->FlipCopySkips++;     /* Hold: HdmiDiag 2 keeps its test pattern on the screen */
        return;
    }
    src = (PUCHAR)MmGetSystemAddressForMdlSafe(P->Mdl, NormalPagePriority | MdlMappingNoExecute);
    if (src == NULL) {
        A->FlipCopySkips++;
        return;
    }
    src += (SIZE_T)P->MdlPage << PAGE_SHIFT;
    {
        UINT deg = MwFlipDegrees(A, P);
        if (deg != 0) {
            MW_ROT_RECT l;
            ULONG rp = P->Pitch ? P->Pitch : P->Width * 4;
            l.Left = 0;
            l.Top = 0;
            l.Right = (long)P->Width;
            l.Bottom = (long)P->Height;
            if (rp < P->Width * 4 || (SIZE_T)rp * P->Height > P->Size) {
                A->FlipCopySkips++;
                return;
            }
            MwRotCopy(deg, A->FbVa, (long)A->Fb.Pitch, sw, sh, src, (long)rp, 0, 0, &l);
            A->RotFlipCopies++;
            A->FlipCopies++;
            A->LastPath = 3;
            MwTickAdd(&A->FlipCopyTicks, &A->FlipCopyMaxTicks, t0);
            return;
        }
    }
    /* A smaller source mode's primary lands in the top left corner, which
     * is what the window scales up (scanout.c). */
    w = min(P->Width ? P->Width : sw, sw);
    h = min(P->Height ? P->Height : sh, sh);
    pitch = P->Pitch ? P->Pitch : w * 4;
    /* DirectFlip: an application's buffer is only read within itself (its
     * rows as the UMD laid them out), as MwDualCopy does. */
    if (!(P->Flags & MW_ALLOC_PRIMARY) && (pitch < w * 4 || (SIZE_T)pitch * h > P->Size)) {
        A->FlipCopySkips++;
        return;
    }
    for (ULONG y = 0; y < h; y++)
        RtlCopyMemory(A->FbVa + (SIZE_T)y * A->Fb.Pitch, src + (SIZE_T)y * pitch, (SIZE_T)w * 4);
    A->FlipCopies++;
    A->LastPath = 2;
    MwTickAdd(&A->FlipCopyTicks, &A->FlipCopyMaxTicks, t0);
}

static VOID VsyncDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_ALLOCATION *p;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (a->Stopping || !a->VsyncOn)
        return;
    /* The period the timer really keeps, which is the most flips a second
     * there can be. */
    if (a->LastVsyncTick != 0)
        MwTickAdd(&a->VsyncTicks, &a->VsyncGapMaxTicks, a->LastVsyncTick);
    a->LastVsyncTick = MwTick();
    p = a->ScanAlloc;
    /* Compare flips, not allocations. On the TaishanPi 3M the compositor
     * flipped 71 times and one frame reached the framebuffer: it flips to
     * the same primary again and again, with new pixels in it. */
    if (a->CopyThread != NULL) {
        LONG seq = a->FlipSeq;
        if (seq != a->ShownSeq) {
            if (InterlockedCompareExchange(&a->CopyBusy, 1, 0) == 0) {
                if (p != NULL && a->SourceVisible) {
                    KeSetEvent(&a->CopyEvent, IO_NO_INCREMENT, FALSE);
                } else {
                    /* Nothing to copy: the flip is done as it is. */
                    a->ShownAddr = a->ScanAddr;
                    a->ShownSeq = seq;
                    InterlockedExchange(&a->CopyBusy, 0);
                }
            } else {
                a->CopyDeferred++;      /* the previous frame is still being copied */
            }
        }
    } else {
        LONG seq = a->FlipSeq;
        if (p != NULL && seq != a->ShownSeq && a->SourceVisible) {
            ULONG64 flipped = a->FlipTick;
            ShowPrimary(a, p);
            a->ShownAlloc = p;
            a->ShownFlipTick = flipped;
            a->ShownSeq = seq;
            /* How long the flip waited for this vsync, copy included. */
            if (flipped != 0)
                MwTickAdd(&a->FlipWaitTicks, &a->FlipWaitMaxTicks, flipped);
        }
    }
    /* Flip to the vsync that reports it, either path: for a scanned-out
     * flip the wait for the tick, for a copied one the copy as well. */
    {
        LONG shown = a->ShownSeq;
        if (shown != a->ReportedSeq) {
            ULONG64 ft = a->ShownFlipTick;
            a->ReportedSeq = shown;
            if (ft != 0) {
                MwTickAdd(&a->FlipShowTicks, &a->FlipShowMaxTicks, ft);
                a->FlipShows++;
            }
        }
    }
    /* HdmiExtend: source 1's flip, if it was not scanned out at once, to
     * the copy thread; without a primary, or invisible, it is done as it is.
     * Without the copy thread it is shown as it stands (a copy takes
     * CopyLock, which a DPC cannot). TripleDisplay: source 2's the same
     * way. */
    for (ULONG src = 1; src < MwSrcCount(a); src++) {
        MW_SRC2 *s2 = MwSrcN(a, src);
        LONG seq = s2->FlipSeq;
        if (!s2->Active)
            continue;
        if (seq != s2->ShownSeq) {
            if (s2->ScanAlloc != NULL && s2->Visible && a->CopyThread != NULL) {
                if (InterlockedCompareExchange(&s2->CopyBusy, 1, 0) == 0)
                    KeSetEvent(&a->CopyEvent, IO_NO_INCREMENT, FALSE);
            } else {
                s2->ShownAddr = s2->ScanAddr;
                InterlockedExchange(&s2->ShownSeq, seq);
            }
        }
        s2->Vsyncs++;
    }
    /* An IOMMU fault turns scan-out off (scanout.c); look every 8th tick. */
    if ((a->Vsyncs & 7) == 0)
        MwScanCheck(a);
    a->Vsyncs++;
    if (Synchronize(a, SyncVsync, a))
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
}

/* The period the emulated vsync should keep now (vsync_calc.h). */
static LONGLONG VsyncWant(const MW_ADAPTER *A)
{
    return (LONGLONG)MwVsyncChoose(A->Hdmi.Switch, A->Hdmi.RefNum, A->Hdmi.RefDen, A->TimingPixelRate,
                                   A->TimingTotalW, A->TimingTotalH);
}

/* VsyncTimer 1: the high-resolution timer, one shot at a time, each tick
 * aimed at Base + n periods of interrupt time. A periodic ExSetTimer
 * counted each period from when the last tick fired, which is up to a
 * clock interrupt late: on the board it kept 17.04 ms for a 16.67 ms
 * period. Here a late tick does not move the next one. */
static void VsyncExNext(MW_ADAPTER *A)
{
    EXT_SET_PARAMETERS sp;
    LONGLONG p = A->VsyncArmed, now = (LONGLONG)KeQueryInterruptTime(), due;

    if (p <= 0)
        return;
    A->VsyncN++;
    due = A->VsyncBase + A->VsyncN * p;
    if (due <= now) {
        /* Missed one or more (a debugger, a long DPC): next one ahead. */
        A->VsyncN = (now - A->VsyncBase) / p + 1;
        due = A->VsyncBase + A->VsyncN * p;
        A->VsyncLate++;
    }
    ExInitializeSetTimerParameters(&sp);
    ExSetTimer(A->VsyncEx, -(due - now), 0, &sp);
}

/* (Re)arm at the mode's period, the first tick one period from now.
 * FALSE when it is not in use. */
static BOOLEAN VsyncExArm(MW_ADAPTER *A)
{
    LONGLONG p;

    if (A->VsyncMode == 0 || A->VsyncEx == NULL)
        return FALSE;
    p = VsyncWant(A);
    A->VsyncBase = (LONGLONG)KeQueryInterruptTime();
    A->VsyncN = 0;
    InterlockedExchange64(&A->VsyncArmed, p);
    InterlockedIncrement(&A->VsyncRearms);
    MwLog(A, L"VsyncPeriod100ns", (ULONG)p);
    VsyncExNext(A);
    return TRUE;
}

/* Cancels it and waits for a callback already running (PASSIVE_LEVEL in
 * MwCommandStop; from ControlInterrupt only the cancel). */
static void VsyncExCancel(MW_ADAPTER *A)
{
    if (A->VsyncEx == NULL)
        return;
    /* Armed 0 first: a callback running now then sets no next tick. */
    InterlockedExchange64(&A->VsyncArmed, 0);
    ExCancelTimer(A->VsyncEx, NULL);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER ms;
        ms.QuadPart = -10000;
        while (A->VsyncInCb != 0)
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        ExCancelTimer(A->VsyncEx, NULL);
    }
}

/* The high-resolution timer's tick, at DISPATCH_LEVEL: the same work as
 * the KTIMER's DPC, then the next tick. Every 64th tick it looks whether
 * the mode's period changed (a mode set does not turn the interrupt off
 * and on). */
static VOID VsyncExCallback(PEX_TIMER Timer, PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    UNREFERENCED_PARAMETER(Timer);

    InterlockedIncrement(&a->VsyncInCb);
    if (!a->Stopping && a->VsyncOn && a->VsyncArmed != 0) {
        VsyncDpc(NULL, a, NULL, NULL);
        if ((a->Vsyncs & 63) == 0 && MwVsyncRearm((mwv_u64)a->VsyncArmed, (mwv_u64)VsyncWant(a)))
            (void)VsyncExArm(a);
        else
            VsyncExNext(a);
    }
    InterlockedDecrement(&a->VsyncInCb);
}

/* DirectFlip: the window onto the framebuffer after a copy, if no later
 * flip has come meanwhile (which SetVidPnSourceAddress may have put on
 * the window already). Synchronized with the flips. */
typedef struct _DF_TOFB {
    MW_ADAPTER *A;
    LONG Seq;
} DF_TOFB;

static BOOLEAN DfToFbSync(PVOID Ctx)
{
    DF_TOFB *t = (DF_TOFB *)Ctx;

    if (t->A->FlipSeq == t->Seq) {
        t->A->Hdmi.ToFbFrom = 3;
        MwScanToFb(t->A);
    }
    return TRUE;
}

/* Copies the current primary to the framebuffer when the vsync DPC asks,
 * and then lets the next vsync report that flip. It reads which primary
 * under CopyLock, so an allocation freed meanwhile is not touched. */
static VOID CopyThread(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    KAFFINITY big = (KAFFINITY)0xF0 & KeQueryActiveProcessors();

    /* The Cortex-A72 cores are 4 to 7 on the RK3576. */
    if (big != 0)
        KeSetSystemAffinityThreadEx(big);
    KeSetPriorityThread(KeGetCurrentThread(), 15);
    for (;;) {
        KeWaitForSingleObject(&a->CopyEvent, Executive, KernelMode, FALSE, NULL);
        if (a->CopyStop)
            break;
        ExAcquireFastMutex(&a->CopyLock);
        /* HdmiExtend wakes this thread for source 1 too: source 0's copy only
         * when the vsync DPC asked for it (CopyBusy). Without HdmiExtend
         * every wake is source 0's, as it always was. */
        if (!MwDualOn(a) || a->CopyBusy) {
            LONG seq = a->FlipSeq;
            MW_ALLOCATION *p = a->ScanAlloc;
            PHYSICAL_ADDRESS addr = a->ScanAddr;
            ULONG64 flipped = a->FlipTick;

            if (p != NULL && !(p->Flags & MW_ALLOC_PRIMARY) && a->DirectFlip) {
                /* DirectFlip: DWM flipped to an application's buffer and
                 * the window did not go onto it at the flip. Entered now if
                 * it has no slot address (MwScanLateMap) and shown,
                 * synchronized with the flips (MwDfShow). What still
                 * cannot be shown is copied at most once per
                 * DirectFlipCopyMs, and the flips between are reported
                 * done with the picture before them: up to 7.11.47.2799
                 * every one was copied, 33 MB at 4K in 43 to 130 ms, back
                 * to back, and the TV run hung the whole system. */
                ULONG64 now = KeQueryInterruptTime();
                MwScanLateMap(a, p);
                if (MwDfShow(a, NULL, p, seq)) {
                    a->LastPath = 1;
                } else if (a->SourceVisible && !a->Stopping && MwDfCopyDue(now, a->DfCopyTick, a->DfCopyMs)) {
                    ULONG before = a->FlipCopies;
                    ShowPrimary(a, p);
                    if (a->FlipCopies != before) {
                        DF_TOFB t;
                        a->DfCopies++;
                        a->DfCopyTick = KeQueryInterruptTime();
                        t.A = a;
                        t.Seq = seq;
                        if (!MwSyncRun(a, DfToFbSync, &t))
                            (void)DfToFbSync(&t);
                    }
                } else {
                    a->DfCopyDrops++;
                }
            } else if (MwScanUsable(a, p)) {
                /* The display controller reads it; a flip that raced the
                 * switch is put right here. */
                if (!a->ScanShowing)
                    MwScanFlip(a, p);
                a->LastPath = 1;
            } else if (p != NULL && a->SourceVisible && !a->Stopping) {
                ShowPrimary(a, p);
                a->Hdmi.ToFbFrom = 3;
                MwScanToFb(a);
            }
            a->ShownAlloc = p;
            a->ShownAddr = addr;
            a->ShownFlipTick = flipped;
            a->ShownSeq = seq;
            if (flipped != 0)
                MwTickAdd(&a->FlipWaitTicks, &a->FlipWaitMaxTicks, flipped);
        }
        for (ULONG src = 1; src < MwSrcCount(a); src++)
            if (MwSrcN(a, src)->CopyBusy)
                MwDualCopy(a, MwSrcN(a, src));
        ExReleaseFastMutex(&a->CopyLock);
        InterlockedExchange(&a->CopyBusy, 0);
        for (ULONG src = 1; src < MwSrcCount(a); src++)
            InterlockedExchange(&MwSrcN(a, src)->CopyBusy, 0);
        /* After a fault turned scan-out off, flips come here: ScanFaultRetry
         * (scanout.c) may turn it on again. Without the setting it only
         * writes the turn-off to the registry. */
        MwScanRetry(a);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* An allocation is going away or losing its pages: the copy thread must
 * not be reading it, and must not pick it up afterwards. */
void MwCopyForget(MW_ADAPTER *A, MW_ALLOCATION *Alloc, BOOLEAN Freed)
{
    ExAcquireFastMutex(&A->CopyLock);
    if (Freed) {
        InterlockedCompareExchangePointer((PVOID volatile *)&A->ScanAlloc, NULL, Alloc);
        if (A->ShownAlloc == Alloc)
            A->ShownAlloc = NULL;
        /* HdmiExtend's source 1 and TripleDisplay's source 2; NULL
         * without them. */
        InterlockedCompareExchangePointer((PVOID volatile *)&A->Hdmi.S2.ScanAlloc, NULL, Alloc);
        InterlockedCompareExchangePointer((PVOID volatile *)&A->Hdmi.S3.ScanAlloc, NULL, Alloc);
    } else {
        /* Mdl = NULL, once the presents copying from it are done; under
         * CopyLock still, for the copy thread. */
        MwAllocNoPages(A, Alloc);
    }
    ExReleaseFastMutex(&A->CopyLock);
}

void MwCommandInit(MW_ADAPTER *A)
{
    HANDLE h;
    OBJECT_ATTRIBUTES oa;

    A->Stopping = FALSE;
    ExInitializeFastMutex(&A->CopyLock);
    KeInitializeSpinLock(&A->LiveLock);
    InitializeListHead(&A->LiveAllocs);
    KeInitializeEvent(&A->CopyEvent, SynchronizationEvent, FALSE);
    A->CopyStop = FALSE;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, CopyThread, A))) {
        if (!NT_SUCCESS(ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                  (PVOID *)&A->CopyThread, NULL)))
            A->CopyThread = NULL;       /* it runs, idle; the DPC copies */
        ZwClose(h);
    }
    KeInitializeTimer(&A->PollTimer);
    KeInitializeDpc(&A->PollDpc, PollDpc, A);
    KeInitializeTimer(&A->VsyncTimer);
    KeInitializeDpc(&A->VsyncDpc, VsyncDpc, A);
    /* Without it (it cannot fail but for memory) VsyncTimer 1 falls back
     * to the KTIMER. */
    A->VsyncEx = ExAllocateTimer(VsyncExCallback, A, EX_TIMER_HIGH_RESOLUTION);
}

/* RemoveDevice: after MwCommandStop; waits for a callback still running. */
void MwCommandFree(MW_ADAPTER *A)
{
    if (A->VsyncEx != NULL) {
        ExDeleteTimer(A->VsyncEx, TRUE, TRUE, NULL);
        A->VsyncEx = NULL;
    }
}

void MwCommandStop(MW_ADAPTER *A)
{
    A->Stopping = TRUE;
    KeMemoryBarrier();
    KeCancelTimer(&A->PollTimer);
    InterlockedExchange(&A->VsyncOn, 0);
    KeCancelTimer(&A->VsyncTimer);
    VsyncExCancel(A);
    KeFlushQueuedDpcs();
    InterlockedExchange(&A->PollArmed, 0);
    /* A preemption request still waiting is not answered: dxgkrnl is
     * stopping the adapter, and a chain stopped part way belongs to a
     * submission it already took back. */
    A->PreemptPending = FALSE;
    if (MwGpuMmu())
        A->BindingAs = 0;
    if (A->CopyThread != NULL) {
        PKTHREAD t = A->CopyThread;
        A->CopyStop = TRUE;
        KeSetEvent(&A->CopyEvent, IO_NO_INCREMENT, FALSE);
        {
            /* As MwHpdStop's wait: no end, logged every 5 s (Copy_StopWaitS). */
            LARGE_INTEGER step;
            ULONG waited = 0;
            step.QuadPart = -50000000ll;
            while (KeWaitForSingleObject(t, Executive, KernelMode, FALSE, &step) == STATUS_TIMEOUT) {
                waited += 5;
                MwLog(A, L"Copy_StopWaitS", waited);
            }
        }
        A->CopyThread = NULL;
        ObDereferenceObject(t);
    }
}

NTSTATUS APIENTRY MwSubmitCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    const MW_DMA_PRIVATE *priv = (const MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;
    MW_SUBMISSION sub;
    MW_SYNC sync;

    /* WddmProbe: node 1 is the copy (paging) node; its work is done on the
     * CPU when it is built (wddm2x.c). */
    if (Arg->NodeOrdinal == MW_COPY_NODE && MwNodeCount() > 1) {
        a->Submits++;
        return MwCopyNodeSubmit(a, Arg->SubmissionFenceId);
    }
    RtlZeroMemory(&sub, sizeof(sub));
    sub.FenceId = Arg->SubmissionFenceId;
    sub.SubmitTick = MwTick();
    /* The context: where a preempted submission leaves its resume point,
     * and which waits were behind another context's chain. Only compared
     * and written to with TimeSlice set. Paging submissions have none. */
    if (!Arg->Flags.Paging) {
        sub.Ctx = (MW_CONTEXT *)Arg->hContext;
        sub.Dev = sub.Ctx != NULL ? sub.Ctx->Device : NULL;     /* JobSlotOverlap 2 */
    }
    /* A present: done here, on the CPU; the submission then carries no
     * job and completes at once. */
    if (!Arg->Flags.Paging && priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv) &&
        priv->Reserved == MW_DMA_MAGIC && priv->Present.Kind != MW_PRESENT_NONE)
        /* HdmiHpd 3 can move the framebuffer under it (hpd.c UseFb). */
        if (MwHpdFbEnter(a)) {
            DoPresent(a, &priv->Present);
            MwHpdFbLeave(a);
        }
    /* Paging buffers (empty: map/unmap happen on the CPU), presents and
     * anything without our private data carry no jobs. */
    if (!Arg->Flags.Paging && priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv) &&
        priv->Reserved == MW_DMA_MAGIC && priv->Count <= MW_MAX_COMMANDS) {
        sub.Count = priv->Count;
        RtlCopyMemory(sub.Commands, priv->Commands, sub.Count * sizeof(MW_COMMAND));
    }
    if (MwGpuMmu() && sub.Count != 0)
        return MwQueueVirtual(a, sub.Ctx, sub.FenceId, NULL, 0, TRUE);
    sub.Info = (sub.Count & MW_SUB_CHAINS) | (Arg->Flags.Paging ? MW_SUB_PAGING : 0);
    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv) || priv->Reserved != MW_DMA_MAGIC)
        sub.Info |= MW_SUB_NOPRIV;
    else if (!Arg->Flags.Paging && priv->Present.Kind != MW_PRESENT_NONE)
        sub.Info |= MW_SUB_PRESENT | ((ULONG)priv->Present.Kind & 0xFF) << 16;

    sync.A = a;
    sync.New = &sub;
    sync.Status = STATUS_UNSUCCESSFUL;
    (void)Synchronize(a, SyncSubmit, &sync);
    if (NT_SUCCESS(sync.Status) && sub.Count != 0 && !a->Stopping &&
        InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
    a->Submits++;
    return sync.Status;
}

NTSTATUS MwQueueVirtual(MW_ADAPTER *A, MW_CONTEXT *Ctx, ULONG Fence,
                        const MW_COMMAND *Commands, UINT Count, BOOLEAN Rejected)
{
    MW_SUBMISSION sub = {0};
    MW_SYNC sync = { A, &sub, STATUS_DEVICE_NOT_READY };

    sub.FenceId = Fence;
    sub.SubmitTick = MwTick();
    sub.Ctx = Ctx;
    sub.Count = Count;
    sub.Info = Count | (Rejected ? MW_SUB_REJECTED : 0);
    if (Count != 0)
        RtlCopyMemory(sub.Commands, Commands, Count * sizeof(*Commands));
    (void)Synchronize(A, SyncSubmit, &sync);
    if (NT_SUCCESS(sync.Status) && !A->Stopping && InterlockedExchange(&A->PollArmed, 1) == 0)
        MwArmPoll(A);
    return sync.Status;
}

typedef struct {
    MW_ADAPTER *A;
    ULONG Fence;
} MW_PREEMPT;

static BOOLEAN SyncPreempt(PVOID Context)
{
    MW_PREEMPT *p = (MW_PREEMPT *)Context;
    MW_ADAPTER *a = p->A;

    a->PreemptRequests++;
    if (a->PreemptPending)
        a->PreemptOverlap++;            /* answered once, with the newer fence */
    else
        a->PreemptTick = MwTick();
    if (!a->Running && a->QCount == 0)
        a->PreemptIdle++;
    a->PreemptPending = TRUE;
    a->PreemptFence = p->Fence;
    if (Reap(a, FALSE) || !a->Running)
        Kick(a);
    MaybeStop(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

NTSTATUS APIENTRY MwPreemptCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    MW_PREEMPT p;

    /* WddmProbe: the copy node answers for itself (wddm2x.c). */
    if (Arg->NodeOrdinal == MW_COPY_NODE && MwNodeCount() > 1)
        return MwCopyNodePreempt(a, Arg->PreemptionFenceId);

    InterlockedIncrement(&a->PreemptCalls);
    InterlockedExchange64(&a->LastPreemptCallTick, (LONG64)MwTick());
    InterlockedExchange((volatile LONG *)&a->LastPreemptCallFence, (LONG)Arg->PreemptionFenceId);
    /* EnablePreemption 0 (the INF) does not keep this from being called.
     * dxgmms2 (22631) has a second path: when it wants another context on
     * the node and the policy refuses (EnablePreemption 0), it sets a
     * deadline (VidSchiSwitchContextWithCheck, node +0x80/+0x88), and if
     * the same context still holds the hardware queue when it passes,
     * VidSchiCheckHwProgress -> VidSchiNeedToForcePreemptNode ->
     * VidSchiSubmitPreemptionCommand preempts anyway. Until 2026-11-25 a
     * request with TimeSlice 0 was dropped here, never answered, and
     * TdrDelay later dxgkrnl reset node 0 with the driver idle: FurMark at
     * 5.5 frames a second against dwm, 4 TDRs in 5 minutes, every snapshot
     * with nothing queued and everything notified (docs/PERF.md).
     * With TimeSlice 0 it is now answered once the queue has drained (Kick):
     * no chain is stopped and nothing is handed back. PreemptAnswer 0 drops
     * it as before. */
    if (a->Slice == 0 && !a->PreemptAnswer)
        return STATUS_SUCCESS;
    p.A = a;
    p.Fence = Arg->PreemptionFenceId;
    (void)Synchronize(a, SyncPreempt, &p);
    /* The poll timer takes the stop once the slice is up. */
    if (!a->Stopping && a->PreemptPending && InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwQueryCurrentFence(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    Arg->CurrentFence = Arg->NodeOrdinal == MW_COPY_NODE ? MwCopyNodeFence() : a->LastCompletedFence;
    return STATUS_SUCCESS;
}

/* ---- recovery ---- */

/* ms from Then to Now (performance counter), 0xFFFFFFFF for never. */
static ULONG MsSince(MW_ADAPTER *A, ULONG64 Then, ULONG64 Now)
{
    if (Then == 0 || A->PerfHz == 0 || Now < Then)
        return 0xFFFFFFFFu;
    return (ULONG)((Now - Then) * 1000 / A->PerfHz);
}

/* What the job layer looked like when dxgkrnl decided on a reset: before
 * anything is touched. At the interrupt's level. Which of these says what
 * is in docs/PERF.md ("TDRs with no job fault"). */
static void TdrSnap(MW_ADAPTER *a)
{
    LONG n = InterlockedIncrement(&a->TdrCount) - 1;
    MW_TDR_SNAP *t = &a->Tdr[n % MW_TDR_SNAPS];
    ULONG64 now = MwTick(), it = KeQueryInterruptTime();
    const MW_SUBMISSION *h = &a->Queue[a->QHead];

    RtlZeroMemory(t, sizeof(*t));
    t->Node = a->TdrNode;
    /* Bit 1: a chain of the next submission ran beside it on slot 1
     * (JobSlotOverlap); Slot and the rest are the head's chain's. */
    t->Running = (ULONG)a->Running | (a->OvRunning ? 2u : 0u);
    t->Slot = a->RunningSlot;
    t->RunMs = a->Running ? (ULONG)((it - a->JobStart) / 10000) : 0;
    if (a->Gpu.Regs != NULL && a->GpuUp) {
        t->JsStatus = MkJobSlotStatus(&a->Gpu, a->RunningSlot);
        t->JsHeadLo = (ULONG)MkJobHead(&a->Gpu, a->RunningSlot);
        t->JsTailLo = (ULONG)MkJobTail(&a->Gpu, a->RunningSlot);
        t->JobRaw = MkJobRawStat(&a->Gpu);
    }
    t->JobPending = (ULONG)a->Gpu.JobIrqStatus;
    t->QCount = a->QCount;
    if (a->QCount != 0) {
        t->HeadFence = h->FenceId;
        t->HeadNext = h->Next;
        t->HeadCount = h->Count;
        t->HeadStarted = h->Started;
        t->HeadAgeMs = MsSince(a, h->SubmitTick, now);
    }
    t->LastSubmitted = a->LastSubmittedFence;
    t->LastCompleted = a->LastCompletedFence;
    t->SinceDoneMs = MsSince(a, a->LastDoneTick, now);
    t->SinceChainEndMs = MsSince(a, a->LastChainEndTick, now);
    t->SinceIsrMs = MsSince(a, a->LastIsrTick, now);
    t->SincePollMs = MsSince(a, a->LastPollTick, now);
    t->SinceSubmitMs = MsSince(a, a->LastSubmitTick, now);
    t->PreemptPending = a->PreemptPending;
    t->PreemptMs = a->PreemptPending ? MsSince(a, a->PreemptTick, now) : 0;
    t->StopAsked = a->StopAsked;
    t->StopMs = a->StopAsked ? (ULONG)((it - a->StopAskedAt) / 10000) : 0;
    t->GpuClk = a->GpuClk;
    t->MilliC = (ULONG)a->Therm.LastMilliC;
    t->JobsDone = a->JobsDone;
    t->ClkPending = a->ClkPending;
    t->SinceDpcMs = MsSince(a, (ULONG64)a->LastDpcTick, now);
    t->NotifyPending = a->NotifyTick != 0;
    t->LastNotifiedFence = a->LastNotifiedFence;
    t->LastNotifiedNode = a->LastNotifiedNode;
    {
        ULONG c[2];
        Mw2xCounters(c, 2);         /* copy-node submits and fence */
        t->CopySubmits = c[0];
        t->CopyFence = c[1];
    }
    t->VsyncOn = (ULONG)a->VsyncOn;
    t->SinceVsyncMs = MsSince(a, a->LastVsyncTick, now);
    t->FlipsUnreported = (ULONG)(a->FlipSeq - a->ReportedSeq);
    t->SinceFlipMs = MsSince(a, a->FlipTick, now);
    t->SourceVisible = a->SourceVisible;
    t->PreemptCalls = (ULONG)a->PreemptCalls;
    t->PreemptAnswered = a->PreemptAnswered;
    t->SincePreemptMs = MsSince(a, (ULONG64)a->LastPreemptCallTick, now);
    t->LastPreemptFence = a->LastPreemptCallFence;
    {
        ULONG c[9];
        Mw2xCounters(c, 9);
        t->CopyPreempts = c[8];
    }
    t->Node0Submits = a->Submissions;
    t->Node0Notifies = a->Node0Notifies;
    for (ULONG k = 0; k < MW_SUB_LOG; k++) {
        const MW_SUB_REC *r = &a->SubLog[(a->SubLogNext - 1 - k) % MW_SUB_LOG];
        if (r->SubmitTick == 0) {
            t->Sub[k][2] = t->Sub[k][3] = 0xFFFFFFFFu;
            continue;
        }
        t->Sub[k][0] = r->Fence;
        t->Sub[k][1] = r->Info;
        t->Sub[k][2] = MsSince(a, r->SubmitTick, now);
        t->Sub[k][3] = MsSince(a, r->DoneTick, now);
    }
}

static BOOLEAN SyncTdrSnapOnly(PVOID Context)
{
    TdrSnap((MW_ADAPTER *)Context);
    return TRUE;
}

static BOOLEAN SyncReset(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    TdrSnap(a);
    if (a->Running)
        MkJobHardStop(&a->Gpu, a->RunningSlot);
    if (a->OvRunning)
        MkJobHardStop(&a->Gpu, a->OvSlot);
    StopJobTimestamp(a);
    StopOvTimestamp(a);
    a->Running = FALSE;
    a->OvRunning = FALSE;
    /* A TDR above 600 MHz: 594 MHz now, counted for the fault policy. */
    MwGpuClkResetFault(a);
    a->QHead = a->QCount = 0;
    a->NeedDpc = FALSE;
    /* A request waiting is part of what the reset recovers from, and a
     * point saved in a context refers to GPU state the reset discards. */
    a->PreemptPending = FALSE;
    a->StopAsked = FALSE;
    a->ResetGen++;
    if (MwGpuMmu()) {
        RtlZeroMemory(&a->AddressSpaces, sizeof(a->AddressSpaces));
        a->RunningAs = a->OvAs = 0;
        a->BindingAs = 0;
        a->AsResetRequired = FALSE;
    }
    if (a->Gpu.Regs != NULL) {
        a->Gpu.Resets++;
        a->GpuUp = MkGpuBringup(&a->Gpu);
    }
    MwTsHardwareReset(&a->Ts);
    /* The reset removed every cached translation (I1, B1). */
    if (MwGpuMmu())
        MwCopyHoldAfterReset(a, a->TdrNode == 0xFFFFFFFFu);
    return TRUE;
}

/* Node 1's TDR with copy-node packets held (B1). Held for stale
 * translations: the chain that could reach them was stopped
 * (MwAbortVirtualRunning) and nothing has started since, so the GPU starts
 * over with node 0's queue kept. The held fences are aborted. */
typedef struct {
    MW_ADAPTER *A;
    BOOLEAN Held;
    ULONG LastAborted;
} MW_COPY_RESET;

static BOOLEAN SyncCopyReset(PVOID Context)
{
    MW_COPY_RESET *r = (MW_COPY_RESET *)Context;
    MW_ADAPTER *a = r->A;
    BOOLEAN gpuReset = a->AsResetRequired;

    if (!MwGpuMmu())
        return TRUE;
    r->Held = MwCopyHoldAbort(a, &r->LastAborted);
    if (!gpuReset)
        return TRUE;
    if (MwChainsRunning(a)) {
        /* Something runs after all: the whole GPU, queue included. */
        a->TdrNode = 0;
        return SyncReset(a);
    }
    MwCancelVirtualBind(a);
    RtlZeroMemory(&a->AddressSpaces, sizeof(a->AddressSpaces));
    a->RunningAs = a->OvAs = 0;
    a->BindingAs = 0;
    a->AsResetRequired = FALSE;
    a->ResetGen++;
    if (a->Gpu.Regs != NULL) {
        a->Gpu.Resets++;
        a->GpuUp = MkGpuBringup(&a->Gpu);
    }
    MwTsHardwareReset(&a->Ts);
    Kick(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

NTSTATUS APIENTRY MwResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    a->TdrNode = 0xFFFFFFFFu;
    (void)Synchronize(a, SyncReset, a);
    MwTdrLogQueue(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwRestartFromTimeout(IN_CONST_HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCollectDbgInfo(IN_CONST_HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    if (Arg->pBuffer != NULL && Arg->BufferSize > 0)
        (void)RtlStringCbPrintfA((NTSTRSAFE_PSTR)Arg->pBuffer, Arg->BufferSize,
                                 "maliwddm: submitted %u completed %u running %u queued %u "
                                 "done %u failed %u timedout %u js 0x%x fault 0x%x @0x%llx "
                                 "slice %u preempt %u/%u stop %u/%u",
                                 a->LastSubmittedFence, a->LastCompletedFence, a->Running, a->QCount,
                                 a->JobsDone, a->JobsFailed, a->JobsTimedOut, a->LastJsStatus,
                                 a->LastFaultStatus, a->LastFaultAddress, a->Slice, a->PreemptPending,
                                 a->PreemptFence, a->StopAsked, a->SoftStops);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwGetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinal,
                                    DXGKARG_GETNODEMETADATA *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    RtlZeroMemory(Arg, sizeof(*Arg));
    /* WddmProbe: the ordinal carries the physical adapter in its top 16
     * bits, and node 1 is the copy (paging) node (wddm2x.c). */
    if (MwNodeCount() > 1) {
        UINT node = DXGKNODEMETADATA_GETNODEORDINAL(NodeOrdinal);
        if (DXGKNODEMETADATA_GETPHYSICALADAPTERINDEX(NodeOrdinal) != 0 || node >= MwNodeCount())
            return STATUS_INVALID_PARAMETER;
        Arg->GpuMmuSupported = MwGpuMmu();     /* the same bit as DRIVERCAPS and PHYSICALADAPTERCAPS */
        if (MwPlan.Engine[node] == MW2_ENGINE_COPY) {
            Arg->EngineType = DXGK_ENGINE_TYPE_COPY;
            (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"Mali-G52 paging");
            return STATUS_SUCCESS;
        }
    }
    Arg->EngineType = DXGK_ENGINE_TYPE_3D;
    (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"Mali-G52 job manager");
    return STATUS_SUCCESS;
}

/* ---- what WDDM 1.2+ requires of a full driver ----
 * dxgkrnl failed the adapter (code 43) right after DRIVERCAPS while these
 * five were NULL; viogpu3d fills all of them. */

NTSTATUS APIENTRY MwResetEngine(IN_CONST_HANDLE hAdapter, DXGKARG_RESETENGINE *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    if (Arg->NodeOrdinal == MW_COPY_NODE) {     /* nothing runs there */
        MW_COPY_RESET r = {a, FALSE, 0};

        a->TdrNode = Arg->NodeOrdinal;
        (void)Synchronize(a, SyncTdrSnapOnly, a);
        (void)Synchronize(a, SyncCopyReset, &r);
        MwTdrLogQueue(a);
        Arg->LastAbortedFenceId = r.Held ? r.LastAborted : MwCopyNodeFence();
        return STATUS_SUCCESS;
    }
    a->TdrNode = Arg->NodeOrdinal;
    (void)Synchronize(a, SyncReset, a);
    Arg->LastAbortedFenceId = a->LastCompletedFence;
    MwTdrLogQueue(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwQueryEngineStatus(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCancelCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_CANCELCOMMAND *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;
}

/* No vsync interrupt yet (the VOP2 is not ours to touch). */
/* Only VSync is controllable here. Before this, nothing ever raised one,
 * and on installed Windows (2026-10-17) the desktop hung right after the
 * commit: ControlInterrupt was called, then no SetVidPnSourceAddress or
 * Present ever came, while dxgkrnl's flip queue kept growing. */
NTSTATUS APIENTRY MwControlInterrupt(IN_CONST_HANDLE hAdapter, IN_CONST_DXGK_INTERRUPT_TYPE Type,
                                     IN_BOOLEAN Enable)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    if (Type != DXGK_INTERRUPT_CRTC_VSYNC)
        return STATUS_SUCCESS;
    if (a->Hdmi.Switch)
        InterlockedIncrement(Enable ? &a->Hdmi.IntOn : &a->Hdmi.IntOff);
    if (Enable) {
        if (InterlockedExchange(&a->VsyncOn, 1) == 0) {
            LARGE_INTEGER due;
            a->LastVsyncTick = 0;       /* the gap while it was off is not a period */
            if (!VsyncExArm(a)) {
                due.QuadPart = -166667;           /* 16.7 ms, relative */
                KeSetTimerEx(&a->VsyncTimer, due, 16, &a->VsyncDpc);
            }
        }
    } else if (InterlockedExchange(&a->VsyncOn, 0) != 0) {
        KeCancelTimer(&a->VsyncTimer);
        VsyncExCancel(a);
    }
    MwLog(a, L"VsyncOn", (ULONG)a->VsyncOn);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwGetScanLine(IN_CONST_HANDLE hAdapter, DXGKARG_GETSCANLINE *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->InVerticalBlank = FALSE;
    Arg->ScanLine = 0;
    return STATUS_SUCCESS;
}

/* GDI hardware acceleration (SupportKernelModeCommandBuffer). A render-only
 * adapter is never GDI's, so this is not expected to be called; it says so
 * instead of building a DMA buffer it cannot. */
NTSTATUS APIENTRY MwRenderKm(IN_CONST_HANDLE hContext, DXGKARG_RENDER *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    UNREFERENCED_PARAMETER(Arg);
    MwLog(ctx->Device->Adapter, L"RenderKmCalled", 1);
    return STATUS_NOT_SUPPORTED;
}

/* The third DDI SupportPerEngineTDR requires (with ResetEngine and
 * QueryEngineStatus): dxgkrnl said so in WinPE run 10 ("Driver reports
 * SupportPerEngineTDR cap but does not fill in all of the required DDIs")
 * and failed the start with STATUS_INVALID_PARAMETER. One engine, so
 * nothing depends on it. */
NTSTATUS APIENTRY MwQueryDependentEngineGroup(IN_CONST_HANDLE hAdapter,
                                              DXGKARG_QUERYDEPENDENTENGINEGROUP *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

/* ---- MW_ESCAPE_PERF: the queue's part ---- */

typedef struct {
    MW_ADAPTER *A;
    MW_ESCAPE_PERF_DATA *D;     /* non-paged: written at interrupt level */
} MW_PERF_SNAP;

static BOOLEAN SyncPerf(PVOID Context)
{
    MW_PERF_SNAP *p = (MW_PERF_SNAP *)Context;
    MW_ADAPTER *a = p->A;
    MW_ESCAPE_PERF_DATA *d = p->D;

    for (ULONG i = 0; i < 2; i++) {
        d->SlotJobs[i] = a->SlotJobs[i];
        d->SlotTicks[i] = a->SlotTicks[i];
        d->SlotMaxTicks[i] = a->SlotMaxTicks[i];
        RtlCopyMemory(d->SlotHist[i], a->SlotHist[i], sizeof(d->SlotHist[i]));
    }
    d->FenceCount = a->FenceCount;
    d->FenceTicks = a->FenceTicks;
    d->FenceMaxTicks = a->FenceMaxTicks;
    RtlCopyMemory(d->FenceHist, a->FenceHist, sizeof(d->FenceHist));
    d->GapCount = a->GapCount;
    d->GapTicks = a->GapTicks;
    d->GapMaxTicks = a->GapMaxTicks;
    RtlCopyMemory(d->GapHist, a->GapHist, sizeof(d->GapHist));
    d->ReapIsr = a->ReapIsr;
    d->ReapPoll = a->ReapPoll;
    d->PollRuns = a->PollRuns;
    d->QueueDepthSum = a->QueueDepthSum;
    d->QueueDepthMax = a->QueueDepthMax;
    d->Submissions = a->Submissions;
    d->RingNext = a->RingNext;
    RtlCopyMemory(d->Ring, a->Ring, sizeof(d->Ring));
    d->BusyTicks = a->Busy.Busy;
    d->OverlapTicks = a->Busy.Overlap;
    d->OverlapMode = a->SlotOverlap;
    d->OverlapStarts = a->OverlapStarts;
    d->OverlapUnmarked = a->OverlapUnmarked;
    d->OverlapAborts = a->OverlapAborts;
    return TRUE;
}

/* The queue's counters, copied at its interrupt level so one reading is
 * consistent, into D (the escape's buffer, which may be paged: the copy
 * goes through non-paged pool). Size: the caller's buffer, at least
 * MW_PERF_V1_SIZE. PASSIVE_LEVEL. */
NTSTATUS MwPerfSnapshot(MW_ADAPTER *A, MW_ESCAPE_PERF_DATA *D, ULONG Size)
{
    MW_PERF_SNAP p;
    MW_ESCAPE_PERF_DATA *tmp = (MW_ESCAPE_PERF_DATA *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*tmp), MW_TAG);

    if (tmp == NULL)
        return STATUS_NO_MEMORY;
    p.A = A;
    p.D = tmp;
    (void)Synchronize(A, SyncPerf, &p);
    for (ULONG i = 0; i < 2; i++) {
        D->SlotJobs[i] = tmp->SlotJobs[i];
        D->SlotTicks[i] = tmp->SlotTicks[i];
        D->SlotMaxTicks[i] = tmp->SlotMaxTicks[i];
        RtlCopyMemory(D->SlotHist[i], tmp->SlotHist[i], sizeof(D->SlotHist[i]));
    }
    D->FenceCount = tmp->FenceCount;
    D->FenceTicks = tmp->FenceTicks;
    D->FenceMaxTicks = tmp->FenceMaxTicks;
    RtlCopyMemory(D->FenceHist, tmp->FenceHist, sizeof(D->FenceHist));
    D->GapCount = tmp->GapCount;
    D->GapTicks = tmp->GapTicks;
    D->GapMaxTicks = tmp->GapMaxTicks;
    RtlCopyMemory(D->GapHist, tmp->GapHist, sizeof(D->GapHist));
    D->ReapIsr = tmp->ReapIsr;
    D->ReapPoll = tmp->ReapPoll;
    D->PollRuns = tmp->PollRuns;
    D->QueueDepthSum = tmp->QueueDepthSum;
    D->QueueDepthMax = tmp->QueueDepthMax;
    D->Submissions = tmp->Submissions;
    D->RingNext = tmp->RingNext;
    RtlCopyMemory(D->Ring, tmp->Ring, sizeof(D->Ring));
    if (Size >= RTL_SIZEOF_THROUGH_FIELD(MW_ESCAPE_PERF_DATA, OverlapAborts)) {
        D->BusyTicks = tmp->BusyTicks;
        D->OverlapTicks = tmp->OverlapTicks;
        D->OverlapMode = tmp->OverlapMode;
        D->OverlapStarts = tmp->OverlapStarts;
        D->OverlapUnmarked = tmp->OverlapUnmarked;
        D->OverlapAborts = tmp->OverlapAborts;
    }
    D->PollMs = A->PollMs;
    ExFreePoolWithTag(tmp, MW_TAG);
    return STATUS_SUCCESS;
}
