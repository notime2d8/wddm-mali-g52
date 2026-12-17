// SPDX-License-Identifier: GPL-2.0
/*
 * What a WDDM 2.x driver has to say that a 1.3 one does not (docs/WDDM2.md,
 * P1). Nothing here runs unless WddmProbe is in effect (version.c); a 1.3
 * driver is byte for byte what it was.
 *
 * Two shapes, chosen by Services\maliwddm\Parameters\Wddm2Shape:
 *
 *   0  physical mode, corrected. Two nodes: 0 is the Mali job manager, 1 is
 *      a copy node that is the paging node. Its paging buffers are done on
 *      the CPU while they are built (memory.c), so a submission on it
 *      completes at once. No GPU virtual addressing.
 *   1  the same, and GpuMmu: VirtualAddressingSupported, the page-table
 *      description, CreateProcess, SetRootPageTable, SubmitCommandVirtual
 *      and the page-table paging operations. User jobs use process
 *      address spaces AS1-AS7; AS0 is reserved for the physical path.
 *
 * The interface facts this follows (not code) were learned from the two
 * WinMali drivers in github.com/awesomefroggy29/Panorama: Jamie's
 * claude-g615 (Mali-G615, a GPU-composited desktop at WDDM 2.0 with GpuMmu)
 * and mr4g's codex-g610 (Mali-G610). Both authors gave permission on
 * 2026-11-22 to use their work under GPL-2.0 with credit; the records are
 * kept by the project. In short:
 *   - the paging node must be a real node of its own, a copy engine: with
 *     PagingNodeIndex naming the 3D node dxgkrnl gives up at StartDevice on
 *     Windows 11 ARM64, and naming a node that does not exist makes a
 *     phantom node that crashes the scheduler later;
 *   - BuildPagingBuffer may return only STATUS_SUCCESS or
 *     STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER (anything else is bugcheck
 *     0x10E), and when it is given a DMA buffer something should be put in
 *     it;
 *   - a GpuMmu driver's paging buffers arrive through SubmitCommandVirtual,
 *     which must not be a stub (0x119);
 *   - PageTableAlignmentInBytes must not be 0 (a divide by zero in dxgmms2);
 *   - GetNodeMetadata's ordinal carries the physical adapter in its top 16
 *     bits, and its GpuMmuSupported must agree with the adapter's caps;
 *   - a display driver reporting WDDM 2.3 or later has a lost VidPN source
 *     torn down instead of paused, and 2.2 hung at LogonUI there: 2.0 is the
 *     version that worked for a display.
 */
#include "maliwddm.h"
#include "wddm2.h"

#define FITS(Size, Type, Field) (FIELD_OFFSET(Type, Field) + RTL_FIELD_SIZE(Type, Field) <= (Size))

/* ---- the copy node ---- */

static volatile LONG CopyFence;     /* last fence completed on node 1 */
static volatile LONG CopySubmits;
static volatile LONG CopyPreempts;  /* preemption requests on node 1 */

/* Every node count, paging node and GpuMmu bit below comes from MwPlan
 * (wddm2plan.h, set in DriverEntry), whose rules tests/wddm2-host checks. */
ULONG MwNodeCount(void)
{
    return MwPlan.Nodes != 0 ? MwPlan.Nodes : 1;
}

BOOLEAN MwGpuMmu(void)
{
    return MwWddmProbe != 0 && MwPlan.GpuMmu != 0;
}

typedef struct {
    MW_ADAPTER *A;
    ULONG Fence;
} MW_COPY_DONE;

static BOOLEAN SyncCopyDone(PVOID Context)
{
    MW_COPY_DONE *c = (MW_COPY_DONE *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = c->Fence;
    n.DmaCompleted.NodeOrdinal = MW_COPY_NODE;
    n.DmaCompleted.EngineOrdinal = 0;
    MwRing(MW_RING_DMA_DONE, MW_COPY_NODE, c->Fence);
    c->A->Dxgk.DxgkCbNotifyInterrupt(c->A->Dxgk.DeviceHandle, &n);
    c->A->LastNotifiedFence = c->Fence;
    c->A->LastNotifiedNode = MW_COPY_NODE;
    InterlockedExchange(&CopyFence, (LONG)c->Fence);
    c->A->Dxgk.DxgkCbQueueDpc(c->A->Dxgk.DeviceHandle);
    return TRUE;
}

/* ---- B1: copy-node packets are held, never failed ----
 * What dxgkrnl 22631 does when SubmitCommandVirtual fails on the paging
 * node is unknown, and its paging fences must retire in order. So a packet
 * this driver cannot carry out is accepted and held: it and every later
 * copy-node packet stay incomplete until a reset ends the hold.
 *   Reset: a paging flush left stale translations reachable. The running
 *          chain was faulted with ADAPTER_RESET_REQUIRED (command.c
 *          MwAbortVirtualRunning); any GPU reset removes the translations,
 *          after which the held fences complete (MwCopyHoldAfterReset).
 *   Bad:   a malformed paging buffer or an operation not carried out (the
 *          marker root -1). Never completed as if done: node 1's TDR
 *          aborts it (MwResetEngine), or an adapter reset.
 * Interrupt lock held. */
static void CopyHold(MW_ADAPTER *A, ULONG Fence, BOOLEAN NeedsReset, BOOLEAN Bad)
{
    if (!A->CopyHeld) {
        A->CopyHolds++;
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "maliwddm: copy fence %u held (%s)\n", Fence, Bad ? "not carried out" : "stale translations");
    }
    A->CopyHeld = TRUE;
    A->CopyHeldReset |= NeedsReset;
    A->CopyHeldBad |= Bad;
    A->CopyHeldFence = Fence;
}

/* After a GPU reset (interrupt lock held). Adapter: MwResetFromTimeout,
 * where dxgkrnl restarts every node itself, so the hold just ends. An
 * engine reset removed the stale translations a Reset hold waits for: its
 * fences complete now, in order. A Bad hold stays for node 1's TDR. */
void MwCopyHoldAfterReset(MW_ADAPTER *A, BOOLEAN Adapter)
{
    if (!A->CopyHeld)
        return;
    if (Adapter) {
        A->CopyHeld = A->CopyHeldReset = A->CopyHeldBad = FALSE;
        return;
    }
    A->CopyHeldReset = FALSE;
    if (!A->CopyHeldBad) {
        MW_COPY_DONE done = {A, A->CopyHeldFence};

        A->CopyHeld = FALSE;
        (void)SyncCopyDone(&done);
    }
}

/* Node 1's TDR: the held fences are aborted (returned as the last aborted
 * fence) and the hold ends. FALSE: nothing was held. */
BOOLEAN MwCopyHoldAbort(MW_ADAPTER *A, ULONG *LastAborted)
{
    if (!A->CopyHeld)
        return FALSE;
    *LastAborted = A->CopyHeldFence;
    InterlockedExchange(&CopyFence, (LONG)A->CopyHeldFence);
    A->CopyHeld = A->CopyHeldReset = A->CopyHeldBad = FALSE;
    return TRUE;
}

static BOOLEAN SyncCopySubmit(PVOID Context)
{
    MW_COPY_DONE *c = (MW_COPY_DONE *)Context;

    if (c->A->CopyHeld) {
        CopyHold(c->A, c->Fence, FALSE, FALSE);
        return TRUE;
    }
    return SyncCopyDone(c);
}

/* A submission on the copy node: its work (paging) was done on the CPU when
 * it was built, so it is complete now, unless earlier ones are held. */
NTSTATUS MwCopyNodeSubmit(MW_ADAPTER *A, ULONG Fence)
{
    MW_COPY_DONE c;
    BOOLEAN ret = FALSE;

    c.A = A;
    c.Fence = Fence;
    InterlockedIncrement(&CopySubmits);
    return A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, SyncCopySubmit, &c, 0, &ret);
}

ULONG MwCopyNodeFence(void)
{
    return (ULONG)CopyFence;
}

/* A preemption request on the copy node. Nothing is ever in flight there
 * (a submission completes inside SubmitCommand), so it is answered at once:
 * DMA_PREEMPTED with the last completed fence. Left unanswered, VidSch
 * waits on node 1 forever; answered as if for node 0 (the 3D path), the
 * wrong node's state moves. */
typedef struct {
    MW_ADAPTER *A;
    ULONG PreemptionFence;
} MW_COPY_PREEMPT;

static BOOLEAN SyncCopyPreempt(PVOID Context)
{
    MW_COPY_PREEMPT *p = (MW_COPY_PREEMPT *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    n.DmaPreempted.PreemptionFenceId = p->PreemptionFence;
    n.DmaPreempted.LastCompletedFenceId = (UINT)CopyFence;
    n.DmaPreempted.NodeOrdinal = MW_COPY_NODE;
    n.DmaPreempted.EngineOrdinal = 0;
    MwRing(MW_RING_PREEMPTED, MW_COPY_NODE, p->PreemptionFence);
    p->A->Dxgk.DxgkCbNotifyInterrupt(p->A->Dxgk.DeviceHandle, &n);
    p->A->Dxgk.DxgkCbQueueDpc(p->A->Dxgk.DeviceHandle);
    return TRUE;
}

NTSTATUS MwCopyNodePreempt(MW_ADAPTER *A, ULONG PreemptionFence)
{
    MW_COPY_PREEMPT p;
    BOOLEAN ret = FALSE;

    p.A = A;
    p.PreemptionFence = PreemptionFence;
    InterlockedIncrement(&CopyPreempts);
    return A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, SyncCopyPreempt, &p, 0, &ret);
}

/* ---- DRIVERCAPS: what a 2.x driver adds ---- */

void Mw2xDriverCaps(MW_ADAPTER *A, DXGK_DRIVERCAPS *Caps, UINT Size)
{
    const MW2_PLAN *p = &MwPlan;

    UNREFERENCED_PARAMETER(A);
    if (MwWddmProbe == 0)
        return;
    /* Two nodes, node 1 the paging node (above). */
    if (FITS(Size, DXGK_DRIVERCAPS, GpuEngineTopology))
        Caps->GpuEngineTopology.NbAsymetricProcessingNodes = p->Nodes;
    if (FITS(Size, DXGK_DRIVERCAPS, MemoryManagementCaps))
        Caps->MemoryManagementCaps.PagingNode = p->PagingNode;
    /* Implemented in command.c (and for node 1 here); the WDDM 1.2 table
     * calls it mandatory, and both WinMali drivers set it. */
    if (FITS(Size, DXGK_DRIVERCAPS, SupportPerEngineTDR))
        Caps->SupportPerEngineTDR = p->PerEngineTdr ? TRUE : FALSE;
    if (FITS(Size, DXGK_DRIVERCAPS, SchedulingCaps)) {
        Caps->SchedulingCaps.MultiEngineAware = p->MultiEngineAware;
        Caps->SchedulingCaps.CancelCommandAware = p->CancelCommandAware; /* MwCancelCommand: nothing queued in hardware to cancel */
    }
    if (FITS(Size, DXGK_DRIVERCAPS, MemoryManagementCaps)) {
        Caps->MemoryManagementCaps.VirtualAddressingSupported = p->VirtualAddressing;
        Caps->MemoryManagementCaps.GpuMmuSupported = p->GpuMmu;
    }
    if (!p->GpuMmu)
        return;
    /* VidMm's own GPU VAs (paging process, fences) above Panfrost's range
     * (32 MB to 4 GB) and below the G52's 35-bit limit. */
    if (FITS(Size, DXGK_DRIVERCAPS, InternalGpuVirtualAddressRangeStart))
        Caps->InternalGpuVirtualAddressRangeStart = p->InternalVaStart;
    if (FITS(Size, DXGK_DRIVERCAPS, InternalGpuVirtualAddressRangeEnd))
        Caps->InternalGpuVirtualAddressRangeEnd = p->InternalVaEnd;
}

/* ---- QAI ---- */

/* DXGKQAITYPE_PHYSICALADAPTERCAPS (15). The first 2.0 probe (CI run 283)
 * answered this with status 0 and two wrong values, and hung at the boot
 * spinner right after:
 *   - NumExecutionNodes 1 and PagingNodeIndex 0, the 3D node. Jamie found
 *     on hardware that dxgkrnl gives up on that (WDDM2.md, section 12);
 *   - DxgkPhysicalAdapterHandle = our own adapter context. Microsoft's
 *     reference says it is the handle "passed to the kernel mode driver as
 *     DXGKRNL_INTERFACE::DeviceHandle in DxgkDdiStartDevice", that is,
 *     dxgkrnl's own handle, which dxgkrnl then uses as its own. Jamie's
 *     driver returns that one.
 * dxgkrnl 22631 asks with OutputDataSize 0x14, which ends at Flags: the
 * fields after it are written only if they fit. */
C_ASSERT(RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, Flags) == 0x14);

NTSTATUS MwQueryPhysicalAdapterCaps(MW_ADAPTER *A, const DXGKARG_QUERYADAPTERINFO *Info)
{
    DXGK_PHYSICALADAPTERCAPS *c = (DXGK_PHYSICALADAPTERCAPS *)Info->pOutputData;
    UINT size = Info->OutputDataSize;
    const MW2_PLAN *p = &MwPlan;

    if (c == NULL || size < RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, Flags))
        return STATUS_BUFFER_TOO_SMALL;
    if (Info->pInputData != NULL && Info->InputDataSize >= sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) &&
        ((const DXGK_QUERYPHYSICALADAPTERCAPSIN *)Info->pInputData)->PhysicalAdapterIndex != 0)
        return STATUS_INVALID_PARAMETER;
    /* dxgkrnl asks after StartDevice; without its handle there is no right
     * answer, and a made-up one is what the first probe gave. */
    if (p->HandleIsDxgkrnls && A->Dxgk.DeviceHandle == NULL)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(c, size);
    c->NumExecutionNodes = (WORD)p->Nodes;
    c->PagingNodeIndex = (WORD)p->PagingNode;
    c->DxgkPhysicalAdapterHandle = A->Dxgk.DeviceHandle;
    c->Flags.GpuMmuSupported = p->GpuMmu;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_1)
    /* No video protected region; name a real node, not a phantom one. */
    if (FITS(size, DXGK_PHYSICALADAPTERCAPS, VPRPagingNode))
        c->VPRPagingNode = p->VprPagingNode;
#endif
    return STATUS_SUCCESS;
}

/* The G52's page tables, described to VidMm: the legacy Mali LPAE format
 * this driver already uses (maligpu.c, TRANSCFG 0) always walks four levels
 * of 9 bits over 4 KB tables, 48 bits in all. VidMm's levels are the same
 * four. The hardware translates only 35 of those bits (MMU_FEATURES 0x23),
 * so VidMm's own addresses are kept below 2^35 by the internal range in
 * DRIVERCAPS, and the UMD's by its own bounds (docs/WDDM2.md 13.2). */
NTSTATUS MwQueryGpuMmuCaps(const DXGKARG_QUERYADAPTERINFO *Info)
{
    DXGK_GPUMMUCAPS *c = (DXGK_GPUMMUCAPS *)Info->pOutputData;
    UINT size = Info->OutputDataSize;

    if (!MwGpuMmu())
        return STATUS_NOT_SUPPORTED;
    if (c == NULL || size < RTL_SIZEOF_THROUGH_FIELD(DXGK_GPUMMUCAPS, PageTableLevelCount))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(c, size);
    c->ReadOnlyMemorySupported = 1;
    c->NoExecuteMemorySupported = 1;
    c->PageTableUpdateRequireAddressSpaceIdle = 1;
    c->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    c->VirtualAddressBitCount = MwPlan.VaBits;
    c->PageTableLevelCount = MwPlan.PtLevels;
    return STATUS_SUCCESS;
}

NTSTATUS MwQueryPageTableLevelDesc(const DXGKARG_QUERYADAPTERINFO *Info)
{
    const DXGK_QUERYPAGETABLELEVELDESCIN *in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)Info->pInputData;
    DXGK_PAGE_TABLE_LEVEL_DESC *d = (DXGK_PAGE_TABLE_LEVEL_DESC *)Info->pOutputData;

    if (!MwGpuMmu())
        return STATUS_NOT_SUPPORTED;
    if (in == NULL || Info->InputDataSize < sizeof(*in) || in->PhysicalAdapterIndex != 0 ||
        in->LevelIndex >= MwPlan.PtLevels)
        return STATUS_INVALID_PARAMETER;
    if (d == NULL || Info->OutputDataSize < sizeof(*d))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(d, Info->OutputDataSize);
    d->PageTableIndexBitCount = MwPlan.PtIndexBits;
    /* A Mali walker needs bus addresses, so the 4 KB tables live in
     * system memory, outside the aperture segment's offset namespace. */
    if (MwGpuMmuPtSegment != 0)
        MwBc("ignoring GpuMmuPtSegment %u: Mali roots require system PFNs", MwGpuMmuPtSegment);
    d->PageTableSegmentId = 0;
    d->PagingProcessPageTableSegmentId = 0;
    d->PageTableSizeInBytes = MwPlan.PtSize;
    d->PageTableAlignmentInBytes = MwPlan.PtAlign;  /* never 0: dxgmms2 divides by it */
    return STATUS_SUCCESS;
}

/* WDDM 3.x asks these before StartDevice; a 1.3 or 2.0 driver is not asked.
 * Honest answers: 40 physical address bits, no IOMMU in front of the GPU,
 * no reserved ranges, and the version echoed. */
NTSTATUS MwQuery3xCaps(const DXGKARG_QUERYADAPTERINFO *Info)
{
    PVOID out = Info->pOutputData;
    UINT size = Info->OutputDataSize;

    if (out == NULL || size == 0)
        return STATUS_BUFFER_TOO_SMALL;
    switch (Info->Type) {
    case DXGKQAITYPE_WDDMDEVICECAPS:
        RtlZeroMemory(out, size);
        if (size < sizeof(DXGK_WDDMDEVICECAPS))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_WDDMDEVICECAPS *)out)->WDDMVersion = (DXGK_WDDMVERSION)MwWddmVersion;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS:
        RtlZeroMemory(out, size);
        if (size < sizeof(DXGK_PHYSICAL_MEMORY_CAPS))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_PHYSICAL_MEMORY_CAPS *)out)->HighestVisibleAddress.QuadPart = (1LL << 40) - 1;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_IOMMU_CAPS:
        RtlZeroMemory(out, size);
        return STATUS_SUCCESS;
    case DXGKQAITYPE_HARDWARERESERVEDRANGES:
    case DXGKQAITYPE_HARDWARERESERVEDRANGES2:
        if (size < sizeof(DXGK_HARDWARERESERVEDRANGES))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_HARDWARERESERVEDRANGES *)out)->NumRanges = 0;   /* the range array is dxgkrnl's */
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- the GpuMmu DDIs (shape 1) ---- */

static volatile LONG Processes, RootSets, VirtSubmits, VirtSubmits3d, PagingRefused;

NTKERNELAPI PCHAR PsGetProcessImageFileName(PEPROCESS Process);

NTSTATUS APIENTRY MwCreateProcess(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEPROCESS *Arg)
{
    MW_PROCESS *p = (MW_PROCESS *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p), MW_TAG);

    UNREFERENCED_PARAMETER(hAdapter);
    if (p == NULL)
        return STATUS_NO_MEMORY;
    p->DxgkHandle = Arg->hDxgkProcess;
    {
        const char *img = PsGetProcessImageFileName(PsGetCurrentProcess());
        for (ULONG i = 0; img != NULL && i < 15 && img[i] != 0; i++)
            p->Image[i] = img[i];
    }
    Arg->hKmdProcess = p;
    InterlockedIncrement(&Processes);
    return STATUS_SUCCESS;
}

typedef struct {
    MW_ADAPTER *Adapter;
    const MW_PROCESS *Process;
} MW_AS_DESTROY;

static BOOLEAN SyncDestroyAddressSpace(PVOID Context)
{
    const MW_AS_DESTROY *d = Context;
    MW_ADAPTER *a = d->Adapter;

    if (a->BindingAs != 0 && (a->BindingOwner == d->Process ||
        a->AddressSpaces.Slots[a->BindingAs].Owner == d->Process))
        MwCancelVirtualBind(a);
    for (ULONG i = 1; i < MW_AS_COUNT; i++) {
        MW_AS_SLOT *slot = &a->AddressSpaces.Slots[i];

        if (slot->Owner != d->Process)
            continue;
        /* VidSch drains contexts before DestroyProcess. */
        if (slot->Busy)
            return FALSE;
        BOOLEAN ok = !a->GpuUp || MkAsProgram(&a->Gpu, i, 0);
        if (!ok)
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "maliwddm: AS%u destroy timed out\n", i);
        MwAsForget(slot, !ok);
    }
    return TRUE;
}

NTSTATUS APIENTRY MwDestroyProcess(IN_CONST_HANDLE hAdapter, IN_CONST_HANDLE hKmdProcess)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    MW_AS_DESTROY d = { a, hKmdProcess };
    BOOLEAN done = FALSE;

    if (hKmdProcess == NULL)
        return STATUS_SUCCESS;
    if (a->GpuUp && !a->Stopping) {
        NTSTATUS st = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle,
                                                        SyncDestroyAddressSpace, &d, 0, &done);
        if (!NT_SUCCESS(st) || !done)
            return NT_SUCCESS(st) ? STATUS_DEVICE_BUSY : st;
    }
    ExFreePoolWithTag(hKmdProcess, MW_TAG);
    InterlockedDecrement(&Processes);
    return STATUS_SUCCESS;
}

VOID APIENTRY MwSetRootPageTable(IN_CONST_HANDLE hAdapter, const DXGKARG_SETROOTPAGETABLE *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)Arg->hContext;
    ULONG64 pa = Arg->Address.SegmentOffset;

    UNREFERENCED_PARAMETER(hAdapter);
    if (ctx != NULL) {
        if (Arg->Address.SegmentId != 0 || !MwGpuPaValid(pa))
            pa = 0;
        InterlockedExchange64(&ctx->RootPa, (LONG64)pa);
    }
    InterlockedIncrement(&RootSets);
}

SIZE_T APIENTRY MwGetRootPageTableSize(IN_CONST_HANDLE hAdapter, DXGKARG_GETROOTPAGETABLESIZE *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    /* Only asked of a 2-level description; ours is fixed at 512 entries. */
    Arg->NumberOfPte = 1u << MW_GPUMMU_INDEX_BITS;
    return PAGE_SIZE;
}

typedef struct {
    MW_ADAPTER *Adapter;
    const ULONG64 *Roots;
    UINT Count;
    ULONG Fence;
    NTSTATUS Status;            /* SUCCESS, or PENDING: held (B1) */
    BOOLEAN Notify;             /* a copy-node packet (else an immediate FLUSH_TLB) */
    BOOLEAN Bad;                /* malformed, or an operation not carried out */
} MW_PAGING_SUBMIT;

static int FlushPagingAs(void *Context, unsigned As)
{
    MW_ADAPTER *a = Context;
    MW_AS_SLOT *slot = &a->AddressSpaces.Slots[As];

    if (a->BindingAs == As) {
        MwCancelVirtualBind(a);
        return TRUE;
    }
    /* Wddm2TestStuckFlush (test only, default 0): the flush of an address
     * space with a running chain is carried out and then treated as timed
     * out, to see on the device what dxgkrnl does with
     * ADAPTER_RESET_REQUIRED (I1). A real timeout needs a broken GPU. */
    if (MkAsFlush(&a->Gpu, As) && !(MwWddm2TestStuckFlush != 0 && slot->Busy))
        return TRUE;
    if (slot->Busy) {
        /* A live chain can still reach the stale translations (I1). It is
         * stopped and faulted with ADAPTER_RESET_REQUIRED; nothing starts
         * and the paging fence is held until a GPU reset. */
        MwAbortVirtualRunning(a, As);
        return FALSE;
    }

    /* No chain can select this slot once it is quarantined. Other roots
     * in the packet still need to be flushed before fence retirement. */
    MkAsMaskFault(&a->Gpu, As);
    MwAsForget(slot, TRUE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "maliwddm: quarantined idle AS%u after paging flush timeout\n", As);
    return TRUE;
}

static BOOLEAN SyncVirtualPaging(PVOID Context)
{
    MW_PAGING_SUBMIT *s = Context;
    MW_ADAPTER *a = s->Adapter;
    MW_COPY_DONE done = {a, s->Fence};
    unsigned failed;

    /* Behind a held packet, or not to be carried out: held (B1). */
    if (s->Notify && (a->CopyHeld || s->Bad)) {
        CopyHold(a, s->Fence, FALSE, s->Bad);
        s->Status = STATUS_PENDING;
        return TRUE;
    }
    if (a->AsResetRequired) {
        if (!s->Notify) {
            s->Status = STATUS_DEVICE_NOT_READY;
            return FALSE;
        }
        CopyHold(a, s->Fence, TRUE, FALSE);
        s->Status = STATUS_PENDING;
        return TRUE;
    }
    /* With the GPU down no translation is cached anywhere: nothing to flush. */
    if (a->GpuUp) {
        for (UINT i = 0; a->BindingAs != 0 && i < s->Count; i++) {
            if (s->Roots[i] == a->BindingRoot)
                MwCancelVirtualBind(a);
        }
        failed = MwFlushPagingRoots(&a->AddressSpaces, s->Roots, s->Count, a, FlushPagingAs);
        if (failed != MW_AS_NONE) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "maliwddm: AS%u paging flush timed out\n", failed);
            if (!s->Notify) {
                s->Status = STATUS_IO_TIMEOUT;
                return FALSE;
            }
            CopyHold(a, s->Fence, TRUE, FALSE);
            s->Status = STATUS_PENDING;
            return TRUE;
        }
    }
    s->Status = STATUS_SUCCESS;
    if (!s->Notify)
        return TRUE;
    InterlockedIncrement(&CopySubmits);
    return SyncCopyDone(&done);
}

NTSTATUS APIENTRY MwSubmitCommandVirtual(IN_CONST_HANDLE hAdapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    const MW_VSUBMIT *v = Arg->pDmaBufferPrivateData;
    MW_CONTEXT *ctx = (MW_CONTEXT *)Arg->hContext;
    UINT bytes = Arg->DmaBufferUmdPrivateDataSize;

    InterlockedIncrement(&VirtSubmits);
    if (Arg->NodeOrdinal == MW_COPY_NODE && Arg->Flags.Paging && bytes == 0) {
        ULONG64 roots[MW_PAGING_RECORD_COUNT];
        MW_PAGING_SUBMIT s = {a, roots, Arg->DmaBufferSize / sizeof(ULONG64),
                             Arg->SubmissionFenceId, STATUS_DEVICE_NOT_READY, TRUE, FALSE};
        BOOLEAN done = FALSE;

        /* Only this driver's BuildPagingBuffer makes these buffers: a
         * malformed one, or a root marked -1 (an operation not carried
         * out), is held, never failed and never completed (B1). */
        if (Arg->DmaBufferSize % sizeof(ULONG64) || s.Count > RTL_NUMBER_OF(roots) ||
            Arg->DmaBufferPrivateDataSize < Arg->DmaBufferSize ||
            (s.Count != 0 && Arg->pDmaBufferPrivateData == NULL)) {
            s.Bad = TRUE;
            s.Count = 0;
        }
        if (s.Count != 0)
            RtlCopyMemory(roots, Arg->pDmaBufferPrivateData, Arg->DmaBufferSize);
        for (UINT i = 0; i < s.Count; i++)
            if (!MwGpuPaValid(roots[i]))
                s.Bad = TRUE;
        if (s.Bad)
            InterlockedIncrement(&PagingRefused);
        (void)a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, SyncVirtualPaging, &s, 0, &done);
        return STATUS_SUCCESS;
    }
    /* Node 1 also receives scheduler packets with no paging operations. */
    if (Arg->NodeOrdinal == MW_COPY_NODE && !Arg->Flags.Paging)
        return MwCopyNodeSubmit(a, Arg->SubmissionFenceId);
    if (Arg->NodeOrdinal != 0 || Arg->EngineOrdinal != 0 || Arg->Flags.Paging)
        return STATUS_INVALID_PARAMETER;

    /* Kernel-built presents and scheduler null packets still use the
     * ordered completion path. UMD private data never reaches MwSubmitCommand. */
    if (bytes == 0) {
        DXGKARG_SUBMITCOMMAND s = {0};

        s.hContext = Arg->hContext;
        s.Flags = Arg->Flags;
        s.SubmissionFenceId = Arg->SubmissionFenceId;
        if (Arg->Flags.Present) {
            s.pDmaBufferPrivateData = Arg->pDmaBufferPrivateData;
            s.DmaBufferPrivateDataSize = Arg->DmaBufferPrivateDataSize;
        }
        return MwSubmitCommand(hAdapter, &s);
    }

    InterlockedIncrement(&VirtSubmits3d);
    MwVersionRendered();    /* shape 1: dwm draws through here (the one-shot fallback's confirm) */
    if (ctx == NULL || !ctx->Virtual || ctx->Device->Process == NULL ||
        v == NULL || bytes > Arg->DmaBufferPrivateDataSize ||
        bytes < (UINT)FIELD_OFFSET(MW_VSUBMIT, Commands) || v->Magic != MW_VSUBMIT_MAGIC ||
        v->Count == 0 || v->Count > MW_MAX_COMMANDS ||
        bytes != FIELD_OFFSET(MW_VSUBMIT, Commands) + v->Count * sizeof(v->Commands[0]) ||
        !MwGpuVaValid(Arg->DmaBufferVirtualAddress, Arg->DmaBufferSize))
        return MwQueueVirtual(a, ctx, Arg->SubmissionFenceId, NULL, 0, TRUE);
    for (UINT i = 0; i < v->Count; i++) {
        const MW_COMMAND *c = &v->Commands[i];

        /* A timestamp job holds the cycle counter while it runs, as in
         * physical mode (Kick), and one marked MW_CMD_FLAG_OVERLAP may
         * start beside its own process's fragment chain (KickOverlap). */
        if (!MwCmdValid(c->Type, c->Slot, c->Jc) || (c->Jc & 7) != 0 ||
            !MwGpuVaValid(c->Jc, 32) || !(a->Gpu.F.JsPresent & (1u << c->Slot)))
            return MwQueueVirtual(a, ctx, Arg->SubmissionFenceId, NULL, 0, TRUE);
    }
    if (Arg->Flags.NullRendering)
        return MwQueueVirtual(a, ctx, Arg->SubmissionFenceId, NULL, 0, FALSE);
    return MwQueueVirtual(a, ctx, Arg->SubmissionFenceId, v->Commands, v->Count, FALSE);
}

/* ---- the two DDIs every 2.x interface must fill in ----
 * dxgkrnl refuses the adapter start without them at any interface from
 * 0x5008 on (wddm2plan.h, Mw2NeedsPowerDdis). The first two 2.0 probes on
 * the TaishanPi (2026-11-23) were refused there, after QAI 16. */

/* History-buffer timestamps against the CPU clock, at DISPATCH_LEVEL and
 * as often as every 30 ms. This driver writes no GPU timestamps into
 * history buffers, so GPU time is modelled as the performance counter
 * itself: the same counter read once for both, an exact correlation. */
static volatile LONG Calibrations, StablePowerOn;

NTSTATUS APIENTRY MwCalibrateGpuClock(IN_CONST_HANDLE hAdapter, IN UINT32 NodeOrdinal, IN UINT32 EngineOrdinal,
                                      DXGKARG_CALIBRATEGPUCLOCK *Arg)
{
    LARGE_INTEGER hz, now;

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (Arg == NULL || NodeOrdinal >= MwNodeCount())
        return STATUS_INVALID_PARAMETER;
    now = KeQueryPerformanceCounter(&hz);
    Arg->GpuFrequency = (UINT64)hz.QuadPart;
    Arg->GpuClockCounter = (UINT64)now.QuadPart;
    Arg->CpuClockCounter = (UINT64)now.QuadPart;
    InterlockedIncrement(&Calibrations);
    return STATUS_SUCCESS;
}

/* "Stable power" for profiling: the clock is fixed already (GpuClk, set
 * once at StartDevice; no DVFS here), so there is nothing to pin. */
VOID APIENTRY MwSetStablePowerState(IN_CONST_HANDLE hAdapter, const DXGKARG_SETSTABLEPOWERSTATE *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (Arg != NULL)
        InterlockedExchange(&StablePowerOn, Arg->Enabled ? 1 : 0);
}

/* ---- a path's rotation, past path-independent rotation ----
 * From display.c and hpd.c, after Identity and Rotate90..270 are set.
 * Offset0 on every path at 2.x (wddm2plan.h, Mw2RotationSupportFault):
 * without it dxgkrnl bugchecks 0x113/0x1C on a test-signed system. */
void Mw2xRotationSupport(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT *R)
{
    if (MwPlan.RotationOffset0 && Mw2PathIndependentRotation(MwDdiInterface))
        R->Offset0 = 1;
}

/* ---- paging operations a 2.x VidMm asks for ---- */

static unsigned long long MaliPte(const void *Entries, unsigned Index, int Leaf)
{
    const DXGK_PTE *p = &((const DXGK_PTE *)Entries)[Index];

    /* Segment offsets are never bus addresses. All virtual allocations
     * have system PFNs, including the separate virtual view of primaries. */
    return MwEncodePte(MwPtePa(p->PageAddress), p->Valid && !p->Zero && !p->LargePage &&
                       p->Segment == 0 && p->PhysicalAdapterIndex == 0,
                       Leaf != 0, p->ReadOnly != 0, p->NoExecute != 0);
}

static volatile LONG PtUpdates, PtEntries, PtRefusedMode;

static void CleanPtes(unsigned long long *Table, unsigned Entries)
{
    MwDcClean(Table, Entries * sizeof(*Table));
}

/* A primary can have both an aperture mapping and a process VA. Compare
 * the first system-memory leaf with the backing MDL's first PFN when both
 * views are available. A mismatched allocation or offset is not evidence.
 * The virtual queue remains disabled until a comparison establishes units. */
static void SetPteUnits(MW_ADAPTER *A, int Units, const char *How)
{
    LONG old = MW_PTE_UNVERIFIED;

    /* Units other than MW_PTE_UNITS stick: the PTEs already written are
     * wrong then, and virtual jobs stay refused. */
    if (Units == MW_PTE_UNITS)
        old = InterlockedCompareExchange(&A->PteAddressUnits, Units, MW_PTE_UNVERIFIED);
    else if (Units != MW_PTE_UNVERIFIED)
        old = InterlockedExchange(&A->PteAddressUnits, Units);
    if (Units != MW_PTE_UNVERIFIED && old != Units && old != -MW_PTE_UNITS)
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "maliwddm: virtual PTE address units %d (1 = bytes, -1 = PFN), from %s\n", Units, How);
}

/* Shape 1, StartDevice (PASSIVE): the RAM map for the I2 check below. */
void Mw2xRamRanges(MW_ADAPTER *A)
{
    PPHYSICAL_MEMORY_RANGE r;
    ULONG n = 0;

    A->RamRanges = 0;
    if (!MwGpuMmu() || (r = MmGetPhysicalMemoryRanges()) == NULL)
        return;
    for (ULONG i = 0; (r[i].BaseAddress.QuadPart != 0 || r[i].NumberOfBytes.QuadPart != 0) &&
                      n < MW_RAM_RANGES; i++) {
        A->Ram[n].Base = (ULONG64)r[i].BaseAddress.QuadPart;
        A->Ram[n].End = A->Ram[n].Base + (ULONG64)r[i].NumberOfBytes.QuadPart;
        n++;
    }
    ExFreePool(r);
    A->RamRanges = n;
    MwBc("GpuMmu: %u RAM ranges, first 0x%I64x-0x%I64x", n, n ? A->Ram[0].Base : 0, n ? A->Ram[0].End : 0);
}

/* I2: the units of DXGK_PTE.PageAddress, confirmed independently before
 * any virtual job runs. First choice, a primary with both views: its first
 * leaf against the backing MDL's first PFN. Otherwise the RAM map: every
 * valid system-memory leaf must be a RAM byte address and not a RAM page
 * number, MW_PTE_RAM_VOTES of them; one leaf that reads only as a page
 * number settles PFN units (jobs stay refused). A mismatched allocation or
 * offset is not evidence. */
static void CheckPteAddressUnits(MW_ADAPTER *A, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *U)
{
    const DXGK_PTE *p = U->pPageTableEntries;
    MW_ALLOCATION *alloc = U->hAllocation;
    int units = MW_PTE_UNVERIFIED;
    UINT count, votes = 0;

    if (U->PageTableLevel != 0 || !U->NumPageTableEntries || A->PteAddressUnits != MW_PTE_UNVERIFIED)
        return;
    if (!U->Flags.Repeat && U->AllocationOffsetInBytes == 0 && alloc != NULL && p->Valid &&
        !p->Zero && !p->LargePage && p->Segment == 0 && p->PhysicalAdapterIndex == 0) {
        ExAcquireFastMutex(&A->MmuLock);
        if (alloc->Mapped && alloc->Mdl != NULL && alloc->Pages != 0 && alloc->MdlPages == alloc->Pages) {
            const PFN_NUMBER pfn = MmGetMdlPfnArray(alloc->Mdl)[alloc->MdlPage];
            units = MwPteAddressUnits(p->PageAddress, pfn);
        }
        ExReleaseFastMutex(&A->MmuLock);
        if (units != MW_PTE_UNVERIFIED) {
            SetPteUnits(A, units, "an MDL");
            return;
        }
    }
    if (A->RamRanges == 0)
        return;
    count = U->Flags.Repeat ? 1 : U->NumPageTableEntries;
    for (UINT i = 0; i < count && i < 64; i++) {
        const DXGK_PTE *e = &p[i];
        int r;

        if (!e->Valid || e->Zero || e->LargePage || e->Segment != 0 || e->PhysicalAdapterIndex != 0)
            continue;
        r = MwPteUnitsByRam(e->PageAddress, A->Ram, A->RamRanges);
        if (r == -MW_PTE_UNITS) {
            SetPteUnits(A, r, "the RAM map");
            return;
        }
        if (r != MW_PTE_UNITS) {
            InterlockedIncrement(&A->PteRamOther);
            continue;           /* neither: no evidence from this leaf */
        }
        votes++;
    }
    if (votes != 0 && (ULONG)InterlockedAdd(&A->PteRamVotes, (LONG)votes) >= MW_PTE_RAM_VOTES)
        SetPteUnits(A, MW_PTE_UNITS, "the RAM map");
}

static void UpdatePageTable(MW_ADAPTER *A, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *U)
{

    InterlockedIncrement(&PtUpdates);
    if (U->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL || U->PageTableAddress.CpuVirtual == NULL ||
        U->pPageTableEntries == NULL || U->Flags.Use64KBPages ||
        !MwPteRangeValid(U->PageTableLevel, U->StartIndex, U->NumPageTableEntries)) {
        InterlockedIncrement(&PtRefusedMode);
        return;
    }
    CheckPteAddressUnits(A, U);
    InterlockedIncrement64(&A->PtGen);      /* before the entries: a flush that saw this value may have missed them */
    MwApplyPtes(U->PageTableAddress.CpuVirtual, U->StartIndex, U->NumPageTableEntries,
                U->PageTableLevel, U->Flags.Repeat, U->pPageTableEntries, MaliPte, CleanPtes);
    InterlockedAdd(&PtEntries, (LONG)U->NumPageTableEntries);
}

/* From MwBuildPagingBuffer when WddmProbe is in effect: everything the
 * 1.3 path does not know. Returns TRUE if handled. Never a failure status:
 * dxgmms2 bugchecks on one (0x10E). */
BOOLEAN Mw2xPagingOp(MW_ADAPTER *A, DXGKARG_BUILDPAGINGBUFFER *Arg)
{
    switch (Arg->Operation) {
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
        if (MwGpuMmu())
            UpdatePageTable(A, &Arg->UpdatePageTable);
        return TRUE;
    case DXGK_OPERATION_FLUSH_TLB:
        if (MwGpuMmu() && Arg->pDmaBuffer == NULL) {
            ULONG64 root = Arg->FlushTlb.RootPageTableAddress.SegmentOffset;
            MW_PAGING_SUBMIT s = { A, &root, 1, 0, STATUS_DEVICE_NOT_READY, FALSE, FALSE };
            BOOLEAN done = FALSE;

            if (Arg->FlushTlb.RootPageTableAddress.SegmentId != 0)
                return FALSE;
            NTSTATUS st = A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle,
                                                            SyncVirtualPaging, &s, 0, &done);
            return NT_SUCCESS(st) && done;
        }
        return TRUE; /* the buffered flush executes in SyncVirtualPaging */
    case DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION:
        return TRUE; /* the job manager has no context allocation to upload */
    default:
        return !MwGpuMmu();
    }
}

/* CPU_VIRTUAL page updates are immediate (including initialization with
 * no DMA buffer). FLUSH_TLB is ordered at submit. A private slot carries
 * only the root PA, so no pointer from BuildPagingBuffer survives it. */
NTSTATUS MwBuildVirtualPagingMarker(DXGKARG_BUILDPAGINGBUFFER *Arg)
{
    ULONG64 root = 0;

    if (Arg->pDmaBuffer == NULL)
        return STATUS_SUCCESS;
    if (!MwPagingRoom(Arg->DmaSize, Arg->pDmaBufferPrivateData != NULL,
                      Arg->DmaBufferPrivateDataSize))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;

    switch (Arg->Operation) {
    case DXGK_OPERATION_FLUSH_TLB:
        root = Arg->FlushTlb.RootPageTableAddress.SegmentOffset;
        if (Arg->FlushTlb.RootPageTableAddress.SegmentId != 0 || !MwGpuPaValid(root))
            root = (ULONG64)-1;
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
    case DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION:
        break;
    default:
        /* Do not retire unimplemented data movement as a completed copy. */
        root = (ULONG64)-1;
        break;
    }
    RtlZeroMemory(Arg->pDmaBuffer, sizeof(root));
    RtlCopyMemory(Arg->pDmaBufferPrivateData, &root, sizeof(root));
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + sizeof(root);
    Arg->DmaSize -= sizeof(root);
    Arg->pDmaBufferPrivateData = (PUCHAR)Arg->pDmaBufferPrivateData + sizeof(root);
    Arg->DmaBufferPrivateDataSize -= sizeof(root);
    return STATUS_SUCCESS;
}

/* A paging DMA buffer handed over is given something in it: an 8-byte zero
 * marker that SubmitCommand ignores (paging submissions carry no jobs). */
NTSTATUS Mw2xPagingFill(DXGKARG_BUILDPAGINGBUFFER *Arg)
{
    if (Arg->pDmaBuffer == NULL || Arg->DmaSize == 0 || MwPagingMarker == 0)
        return STATUS_SUCCESS;
    if (Arg->DmaSize < 8)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    RtlZeroMemory(Arg->pDmaBuffer, 8);
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + 8;
    Arg->DmaSize -= 8;
    return STATUS_SUCCESS;
}

/* For the boot journal (probe.c): what a QAI was answered, field by field
 * for the ones a 2.x dxgkrnl decides by. From MwQueryAdapterInfo. */
void Mw2xBcQai(MW_ADAPTER *A, const DXGKARG_QUERYADAPTERINFO *Info, NTSTATUS St)
{
    ULONG t = (ULONG)Info->Type;
    UINT size = Info->OutputDataSize;

    if (!MwBcOn())
        return;
    if (!NT_SUCCESS(St) || Info->pOutputData == NULL) {
        MwBc("QAI %u answered 0x%08x", t, (ULONG)St);
        return;
    }
    switch (Info->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        const DXGK_DRIVERCAPS *c = (const DXGK_DRIVERCAPS *)Info->pOutputData;
        MwBc("QAI 1 DRIVERCAPS answered 0: WDDMVersion 0x%x, nodes %u, PagingNode %u, VA %u, GpuMmu %u, "
             "Scheduling 0x%08x, PerEngineTDR %u, SectionBackedPrimary %u",
             (ULONG)c->WDDMVersion, c->GpuEngineTopology.NbAsymetricProcessingNodes,
             c->MemoryManagementCaps.PagingNode, c->MemoryManagementCaps.VirtualAddressingSupported,
             c->MemoryManagementCaps.GpuMmuSupported, c->SchedulingCaps.Value,
             FITS(size, DXGK_DRIVERCAPS, SupportPerEngineTDR) ? (ULONG)c->SupportPerEngineTDR : 0xFFu,
             c->MemoryManagementCaps.SectionBackedPrimary);
        return;
    }
    case DXGKQAITYPE_QUERYSEGMENT4: {
        const DXGK_QUERYSEGMENTOUT4 *o = (const DXGK_QUERYSEGMENTOUT4 *)Info->pOutputData;
        const DXGK_SEGMENTDESCRIPTOR4 *d = (const DXGK_SEGMENTDESCRIPTOR4 *)o->pSegmentDescriptor;
        if (d == NULL) {
            MwBc("QAI 11 QUERYSEGMENT4 answered 0 (count pass): NbSegment %u", o->NbSegment);
            return;
        }
        MwBc("QAI 11 QUERYSEGMENT4 answered 0 (fill pass): NbSegment %u, stride %u, base 0x%I64x, "
             "size 0x%I64x, commit 0x%I64x, flags 0x%08x, paging buffer segment %u size %u private %u",
             o->NbSegment, (ULONG)o->SegmentDescriptorStride, d->BaseAddress.QuadPart, (ULONG64)d->Size,
             (ULONG64)d->CommitLimit, d->Flags.Value, o->PagingBufferSegmentId, o->PagingBufferSize,
             o->PagingBufferPrivateDataSize);
        return;
    }
    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        const DXGK_PHYSICALADAPTERCAPS *c = (const DXGK_PHYSICALADAPTERCAPS *)Info->pOutputData;
        MwBc("QAI 15 PHYSICALADAPTERCAPS answered 0: nodes %u, PagingNodeIndex %u, handle %p (%hs), "
             "flags 0x%08x, out %u bytes",
             c->NumExecutionNodes, c->PagingNodeIndex, c->DxgkPhysicalAdapterHandle,
             c->DxgkPhysicalAdapterHandle == A->Dxgk.DeviceHandle ? "dxgkrnl's" : "NOT dxgkrnl's",
             c->Flags.Value, size);
        return;
    }
    case DXGKQAITYPE_GPUMMUCAPS: {
        const DXGK_GPUMMUCAPS *c = (const DXGK_GPUMMUCAPS *)Info->pOutputData;
        MwBc("QAI 13 GPUMMUCAPS answered 0: VA bits %u, levels %u, update mode %u",
             c->VirtualAddressBitCount, c->PageTableLevelCount, (ULONG)c->PageTableUpdateMode);
        return;
    }
    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        const DXGK_PAGE_TABLE_LEVEL_DESC *d = (const DXGK_PAGE_TABLE_LEVEL_DESC *)Info->pOutputData;
        MwBc("QAI 14 PAGETABLELEVELDESC answered 0: index bits %u, segment %u, size %u, align %u",
             d->PageTableIndexBitCount, d->PageTableSegmentId, (ULONG)d->PageTableSizeInBytes,
             (ULONG)d->PageTableAlignmentInBytes);
        return;
    }
    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        const DXGKARG_HISTORYBUFFERPRECISION *h = (const DXGKARG_HISTORYBUFFERPRECISION *)Info->pOutputData;
        ULONG n = Mw2PerNodeEntries(size, sizeof(*h));
        MwBc("QAI 10 HISTORYBUFFERPRECISION answered 0: %u entries (nodes %u), bits %u, %u",
             n, MwPlan.Nodes, h[0].PrecisionBits, n > 1 ? h[1].PrecisionBits : 0xFFFFFFFFu);
        return;
    }
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        MwBc("QAI 16 DISPLAY_DRIVERCAPS_EXTENSION answered 0: 0x%08x (%u bytes)",
             size >= sizeof(ULONG) ? *(const ULONG *)Info->pOutputData : 0u, size);
        return;
    default:
        MwBc("QAI %u answered 0", t);
        return;
    }
}

/* For the watchdog. */
void Mw2xCounters(ULONG *Out, ULONG Count)
{
    ULONG v[10];
    v[0] = (ULONG)CopySubmits;
    v[1] = (ULONG)CopyFence;
    v[2] = (ULONG)Processes;
    v[3] = (ULONG)RootSets;
    v[4] = (ULONG)VirtSubmits;
    v[5] = (ULONG)VirtSubmits3d;
    v[6] = (ULONG)PtEntries;
    v[7] = (ULONG)PtRefusedMode;
    v[8] = (ULONG)CopyPreempts;
    v[9] = (ULONG)PagingRefused;     /* paging packets held as not carried out (B1) */
    for (ULONG i = 0; i < Count && i < 10; i++)
        Out[i] = v[i];
}
