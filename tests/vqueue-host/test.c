// SPDX-License-Identifier: GPL-2.0
/*
 * tests/vqueue-host: the shape 1 (WDDM 2.0 GpuMmu) job queue of maliwddm,
 * the production code (extract.py copies it out of command.c, wddm2x.c and
 * maligpu.c), against the simulated G52 of sim.c. What docs/WDDM2.md
 * section 15 lists under "tests/vqueue-host":
 *
 * - two processes with the same GPU VA run on two address spaces, each
 *   with its own root, and a process keeps its AS while it is bound;
 * - an MMU fault is charged to its process and fence (DMA_PAGE_FAULTED),
 *   translation is turned off before the chain is stopped, the GPU is not
 *   reset, and the other process's queued work still completes;
 * - a faulted context's later submissions fault in fence order;
 * - malformed virtual submissions fault in fence order (B1);
 * - a slow AS bind yields and resumes from the poll (I3), and a bind that
 *   never finishes faults its submission and quarantines the AS;
 * - a paging FLUSH_TLB flushes every AS bound to that root before the copy
 *   fence completes; an idle AS whose flush times out is quarantined (I1);
 *   a busy one holds the fence back and asks for an adapter reset;
 * - unimplemented paging operations are refused, not completed;
 * - DestroyProcess unbinds an idle AS, refuses a busy one;
 * - without a confirmed PTE address unit no virtual job starts (I2);
 * - a preemption (TimeSlice) soft-stops a virtual chain, gives its AS
 *   back and answers; the resubmission resumes from the tail on the same
 *   AS without binding it again;
 * - shape 0 in a shape 1 build: AS0 only, no AS command, and with
 *   `make identity BASE=<rev>` the same register writes and notifications
 *   as <rev>.
 *
 * `vqueue-host trace` prints only the shape 0 run's events (identity).
 */
#include <unistd.h>
#include "prelude.h"
#include "sim.h"
#include "driver.gen.c"

BOOLEAN TestGpuMmu;
ULONG64 TestNow;

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- dxgkrnl ---- */

#define MAX_NOTES 256
static DXGKARGCB_NOTIFY_INTERRUPT_DATA notes[MAX_NOTES];
static unsigned nnotes, dpcs, resets, polls_armed;
static int tracing;

static void notify(HANDLE h, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n)
{
    (void)h;
    if (nnotes < MAX_NOTES)
        notes[nnotes] = *n;
    nnotes++;
    if (tracing)
        printf("notify %u fence %u node %u\n", (unsigned)n->InterruptType,
               n->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED ? n->DmaCompleted.SubmissionFenceId :
               n->InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED ? n->DmaPreempted.PreemptionFenceId :
               n->DmaPageFaulted.FaultedFenceId,
               n->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED ? n->DmaCompleted.NodeOrdinal : 0);
}

static BOOLEAN queue_dpc(HANDLE h)
{
    (void)h;
    dpcs++;
    return TRUE;
}

static NTSTATUS synchronize(HANDLE h, PKSYNCHRONIZE_ROUTINE r, PVOID c, ULONG msg, BOOLEAN *ret)
{
    (void)h; (void)msg;
    *ret = r(c);
    return STATUS_SUCCESS;
}

/* The parts of the driver extract.py leaves out. */
void ChainEnded(MW_ADAPTER *A, ULONG Slot, ULONG64 StartTick, const MW_SUBMISSION *s, ULONG Flags, BOOLEAN ByPoll)
{
    (void)A; (void)Slot; (void)StartTick; (void)s; (void)Flags; (void)ByPoll;
}

void JobEnded(MW_ADAPTER *A, ULONG Flags, BOOLEAN ByPoll)
{
    (void)A; (void)Flags; (void)ByPoll;
}

void MwArmPoll(MW_ADAPTER *A)
{
    (void)A;
    polls_armed++;
}

BOOLEAN MkGpuBringup(MK_GPU *Gpu)
{
    (void)Gpu;
    resets++;
    if (tracing)
        printf("bringup\n");
    for (unsigned s = 0; s < SIM_SLOTS; s++)
        sim.slot[s].active = 0;
    sim.job_raw = sim.mmu_raw = 0;
    return TRUE;
}

/* ---- the adapter ---- */

static MW_ADAPTER *adapter(BOOLEAN GpuMmu)
{
    static MW_ADAPTER a;

    sim_reset();
    memset(&a, 0, sizeof(a));
    nnotes = dpcs = resets = polls_armed = 0;
    PagingRefused = 0;
    TestGpuMmu = GpuMmu;
    TestNow = 1000;
    a.Dxgk.DeviceHandle = (HANDLE)0x1234;
    a.Dxgk.DxgkCbNotifyInterrupt = notify;
    a.Dxgk.DxgkCbQueueDpc = queue_dpc;
    a.Dxgk.DxgkCbSynchronizeExecution = synchronize;
    a.Gpu.Regs = sim_regs;
    a.Gpu.Ready = TRUE;
    a.Gpu.F.AsPresent = 0xff;
    a.Gpu.F.JsPresent = 0x7;
    a.Gpu.F.ShaderPresent = 0x7;
    a.GpuUp = TRUE;
    a.PerfHz = 1000000;
    a.SlotOverlap = MW_OVERLAP_MARKED;  /* MwCommandSettings, either shape */
#ifndef BASELINE
    a.PteAddressUnits = MW_PTE_UNITS;
#endif
    /* MkGpuBringup leaves every MMU interrupt unmasked. */
    sim_regs[MMU_INT_MASK / 4] = 0xffffffff;
    sim_regs[JOB_INT_MASK / 4] = 0xffffffff;
    return &a;
}

/* adapter.c MwInterruptRoutine */
static void isr(MW_ADAPTER *a)
{
#ifdef BASELINE
    if (a->GpuUp && MkIsr(&a->Gpu))
#else
    if (a->GpuUp && MkIsrAs(&a->Gpu, a->RunningAs != 0 ? a->RunningAs : a->OvAs))
#endif
        (void)MwJobInterrupt(a);
}

static void poll(MW_ADAPTER *a)
{
    (void)SyncPoll(a);
}

static unsigned count(DXGK_INTERRUPT_TYPE t)
{
    unsigned n = 0;
    for (unsigned i = 0; i < nnotes && i < MAX_NOTES; i++)
        n += notes[i].InterruptType == t;
    return n;
}

static const DXGKARGCB_NOTIFY_INTERRUPT_DATA *last(void)
{
    return nnotes ? &notes[nnotes - 1] : NULL;
}

static int completed(UINT fence, UINT node)
{
    const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n = last();
    return n && n->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED &&
           n->DmaCompleted.SubmissionFenceId == fence && n->DmaCompleted.NodeOrdinal == node;
}

static int faulted(UINT fence)
{
    const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n = last();
    return n && n->InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED && n->DmaPageFaulted.FaultedFenceId == fence;
}

/* ---- shape 0 (physical mode) ---- */

static MW_CONTEXT *physical_context(MW_ADAPTER *a)
{
    DXGKARG_CREATEDEVICE d = {0};
    DXGKARG_CREATECONTEXT c = {0};

    CHECK(MwCreateDevice(a, &d) == STATUS_SUCCESS);
    CHECK(MwCreateContext(d.hDevice, &c) == STATUS_SUCCESS);
    return c.hContext;
}

static NTSTATUS render(MW_ADAPTER *a, MW_CONTEXT *ctx, UINT fence, unsigned n, const MW_COMMAND *cmds)
{
    static MW_DMA_PRIVATE priv;
    DXGKARG_SUBMITCOMMAND s = {0};

    memset(&priv, 0, sizeof(priv));
    priv.Count = n;
    priv.Reserved = MW_DMA_MAGIC;
    memcpy(priv.Commands, cmds, n * sizeof(*cmds));
    s.hContext = ctx;
    s.SubmissionFenceId = fence;
    s.pDmaBufferPrivateData = &priv;
    s.DmaBufferPrivateDataSize = sizeof(priv);
    return MwSubmitCommand(a, &s);
}

/* One physical-mode run: chains on both slots, two submissions side by
 * side (JobSlotOverlap 1, a marked chain), an MMU fault on AS0 and its
 * reset, a chain collected by the poll, a paging submission on node 1.
 * Traced, it is the identity check's event list. */
static void physical(void)
{
    MW_ADAPTER *a = adapter(FALSE);
    MW_CONTEXT *ctx = physical_context(a);
    const MW_COMMAND two[2] = {{MW_CMD_JOB, 1, 0x2000000}, {MW_CMD_JOB, 0, 0x2001000}};
    const MW_COMMAND frag = {MW_CMD_JOB, 0, 0x2002000};
    const MW_COMMAND marked = {MW_CMD_JOB | MW_CMD_FLAG_OVERLAP, 1, 0x2003000};
    const MW_COMMAND one = {MW_CMD_JOB, 1, 0x2004000};

    CHECK(render(a, ctx, 1, 2, two) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && sim.slot[1].as == 0);
    sim_done(1);
    isr(a);
    CHECK(sim.slot[0].active && sim.slot[0].as == 0);
    sim_done(0);
    isr(a);
    CHECK(completed(1, 0));

    CHECK(render(a, ctx, 2, 1, &frag) == STATUS_SUCCESS);
    CHECK(render(a, ctx, 3, 1, &marked) == STATUS_SUCCESS);
    CHECK(sim.slot[0].active && sim.slot[1].active);       /* side by side */
    sim_done(1);
    isr(a);
    sim_done(0);
    isr(a);
    CHECK(count(DXGK_INTERRUPT_DMA_COMPLETED) == 3);

    CHECK(render(a, ctx, 4, 1, &one) == STATUS_SUCCESS);
    sim_fault(1, 0xC1, 0x2004000);
    isr(a);
    CHECK(resets == 1 && completed(4, 0));

    CHECK(render(a, ctx, 5, 1, &one) == STATUS_SUCCESS);
    sim_done(1);
    TestNow += 100;
    poll(a);
    CHECK(completed(5, 0));

    {
        DXGKARG_SUBMITCOMMAND s = {0};
        s.NodeOrdinal = MW_COPY_NODE;
        s.SubmissionFenceId = 6;
        s.Flags.Paging = 1;
        CHECK(MwSubmitCommand(a, &s) == STATUS_SUCCESS && completed(6, MW_COPY_NODE));
    }
    CHECK(sim.started_active == 0 && sim.started_locked == 0);
    for (unsigned as = 1; as < SIM_AS; as++)
        CHECK(sim.as[as].ncmds == 0);
#ifndef BASELINE
    CHECK(a->RunningAs == 0 && a->BindingAs == 0);
#endif
}

#ifndef BASELINE
/* ---- shape 1 ---- */

typedef struct {
    HANDLE Process;
    MW_DEVICE *Device;
    MW_CONTEXT *Context;
    ULONG64 Root;
} CLIENT;

static CLIENT client(MW_ADAPTER *a, ULONG64 Root, HANDLE DxgkProcess)
{
    CLIENT c = {0};
    DXGKARG_CREATEPROCESS p = {0};
    DXGKARG_CREATEDEVICE d = {0};
    DXGKARG_CREATECONTEXT x = {0};
    DXGKARG_SETROOTPAGETABLE r = {0};
    MW_VCONTEXT_CREATE create = {MW_VCONTEXT_MAGIC, MW_ABI_VERSION};

    p.hDxgkProcess = DxgkProcess;
    CHECK(MwCreateProcess(a, &p) == STATUS_SUCCESS);
    d.hKmdProcess = p.hKmdProcess;
    CHECK(MwCreateDevice(a, &d) == STATUS_SUCCESS);
    /* A virtual context without the private create record is refused. */
    x.Flags.VirtualAddressing = 1;
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_NOT_SUPPORTED);
    CHECK(a->VirtualRefused >= 1);
    /* win32k's GDI context: virtual, no private data, accepted. */
    x.Flags.GdiContext = 1;
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_SUCCESS && ((MW_CONTEXT *)x.hContext)->Virtual);
    /* its DMA buffers from the segment: dxgmms2 maps them (0x3B otherwise) */
    CHECK(x.ContextInfo.DmaBufferSegmentSet == 1);
    x.Flags.GdiContext = 0;
    x.hContext = NULL;
    x.pPrivateDriverData = &create;
    x.PrivateDriverDataSize = sizeof(create);
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_SUCCESS);
    r.hContext = x.hContext;
    r.Address.SegmentOffset = Root;
    MwSetRootPageTable(a, &r);
    c.Process = p.hKmdProcess;
    c.Device = d.hDevice;
    c.Context = x.hContext;
    c.Root = Root;
    CHECK(c.Context->Virtual && c.Context->RootPa == (LONG64)Root);
    return c;
}

static NTSTATUS vsubmit(MW_ADAPTER *a, const CLIENT *c, UINT fence, unsigned slot, ULONG64 jc, ULONG magic)
{
    static MW_VSUBMIT v;
    DXGKARG_SUBMITCOMMANDVIRTUAL s = {0};

    memset(&v, 0, sizeof(v));
    v.Magic = magic;
    v.Count = 1;
    v.Commands[0].Type = MW_CMD_JOB;
    v.Commands[0].Slot = slot;
    v.Commands[0].Jc = jc;
    s.hContext = c->Context;
    s.SubmissionFenceId = fence;
    s.DmaBufferVirtualAddress = 0x10000000;
    s.DmaBufferSize = 4096;
    s.pDmaBufferPrivateData = &v;
    s.DmaBufferPrivateDataSize = sizeof(v);
    s.DmaBufferUmdPrivateDataSize = (UINT)(FIELD_OFFSET(MW_VSUBMIT, Commands) + sizeof(v.Commands[0]));
    return MwSubmitCommandVirtual(a, &s);
}

/* A virtual submission of one command of this type (vsubmit's, typed). */
static NTSTATUS vsubmit_type(MW_ADAPTER *a, const CLIENT *c, UINT fence, unsigned type, ULONG64 jc)
{
    static MW_VSUBMIT v;
    DXGKARG_SUBMITCOMMANDVIRTUAL s = {0};

    memset(&v, 0, sizeof(v));
    v.Magic = MW_VSUBMIT_MAGIC;
    v.Count = 1;
    v.Commands[0].Type = type;
    v.Commands[0].Slot = 1;
    v.Commands[0].Jc = jc;
    s.hContext = c->Context;
    s.SubmissionFenceId = fence;
    s.DmaBufferVirtualAddress = 0x10000000;
    s.DmaBufferSize = 4096;
    s.pDmaBufferPrivateData = &v;
    s.DmaBufferPrivateDataSize = sizeof(v);
    s.DmaBufferUmdPrivateDataSize = (UINT)(FIELD_OFFSET(MW_VSUBMIT, Commands) + sizeof(v.Commands[0]));
    return MwSubmitCommandVirtual(a, &s);
}

static ULONG64 transtab(unsigned as)
{
    return sim.as[as].root & ~0xfffull;
}

static void two_processes(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);
    const ULONG64 jc = 0x40000000;          /* the same VA in both */

    CHECK(vsubmit(a, &p1, 1, 1, jc, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && sim.slot[1].as == 1 && sim.slot[1].jc == jc);
    CHECK(transtab(1) == p1.Root && (sim.as[1].root & 7) == 7 && sim.as[1].memattr == 0x00888d88u);
    CHECK(sim_as_count(1, AS_COMMAND_UPDATE) == 1);
    /* P2 queues behind P1 (one chain at a time in shape 1). */
    CHECK(vsubmit(a, &p2, 2, 1, jc, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.starts == 1);
    sim_done(1);
    isr(a);
    CHECK(sim.slot[1].active && sim.slot[1].as == 2 && transtab(2) == p2.Root);
    CHECK(count(DXGK_INTERRUPT_DMA_COMPLETED) == 1 && notes[0].DmaCompleted.SubmissionFenceId == 1);
    sim_done(1);
    isr(a);
    CHECK(completed(2, 0));
    /* P1 again: AS1 still holds its root, no new bind. */
    CHECK(vsubmit(a, &p1, 3, 0, jc, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.slot[0].active && sim.slot[0].as == 1 && sim_as_count(1, AS_COMMAND_UPDATE) == 1);
    sim_done(0);
    isr(a);
    CHECK(completed(3, 0));
    CHECK(a->AddressSpaces.Slots[1].Busy == 0 && a->AddressSpaces.Slots[2].Busy == 0);
    /* Every bind: LOCK, FLUSH_MEM, UPDATE, UNLOCK; AS0 untouched. */
    CHECK(sim.as[1].ncmds == 4 && sim.as[1].cmds[0] == AS_COMMAND_LOCK && sim.as[1].cmds[1] == AS_COMMAND_FLUSH_MEM &&
          sim.as[1].cmds[2] == AS_COMMAND_UPDATE && sim.as[1].cmds[3] == AS_COMMAND_UNLOCK);
    CHECK(sim.as[0].ncmds == 0);
    CHECK(sim.started_unbound == 0 && sim.started_locked == 0 && sim.cmd_while_active == 0 && sim.flush_unlocked == 0);
    CHECK(resets == 0);
}

/* Seven processes take AS1-AS7; the eighth takes the least recently used
 * idle one. */
static void as_reuse(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT c[8];

    for (unsigned i = 0; i < 8; i++) {
        c[i] = client(a, 0x1000000ull * (i + 1), (HANDLE)(uintptr_t)(0x100 + i));
        CHECK(vsubmit(a, &c[i], 10 + i, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
        CHECK(sim.slot[1].active);
        if (i < 7)
            CHECK(sim.slot[1].as == i + 1);
        else
            CHECK(sim.slot[1].as == 1 && transtab(1) == c[7].Root);
        sim_done(1);
        isr(a);
        CHECK(completed(10 + i, 0));
    }
    CHECK(sim.started_unbound == 0 && resets == 0);
}

static void fault_isolation(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &p2, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &p1, 3, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    sim_fault(1, 0x000201C1, 0x40001234);  /* translation fault, level 1, read */
    isr(a);
    /* P1's fence 1 faulted, charged to P1, at the address. */
    CHECK(count(DXGK_INTERRUPT_DMA_PAGE_FAULTED) == 1);
    {
        const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n = &notes[0];
        CHECK(n->InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED && n->DmaPageFaulted.FaultedFenceId == 1);
        CHECK(n->DmaPageFaulted.FaultedProcessHandle == (HANDLE)0x101);
        CHECK(n->DmaPageFaulted.FaultedVirtualAddress == 0x40001234);
        CHECK(n->DmaPageFaulted.PageTableLevel == 2);
        CHECK(!(n->DmaPageFaulted.PageFaultFlags & DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED));
    }
    /* Translation was turned off (an UPDATE to root 0, which ended the
     * stalled chain without a hard stop) and AS1 freed; no reset. P2's
     * work then ran on AS1 again, bound to its own root. */
    CHECK(sim.as[1].ncmds == 12 && sim.as[1].cmds[6] == AS_COMMAND_UPDATE && sim.hard_stops == 0);
    CHECK(resets == 0 && !a->AsResetRequired);
    CHECK(sim.slot[1].active && sim.slot[1].as == 1 && transtab(1) == p2.Root);
    CHECK(a->AddressSpaces.Slots[1].Owner == p2.Process && !a->AddressSpaces.Slots[1].Unusable);
    sim_done(1);
    isr(a);
    /* P1's later submission faults in order (its context is faulted). */
    CHECK(nnotes == 3 && notes[1].InterruptType == DXGK_INTERRUPT_DMA_COMPLETED &&
          notes[1].DmaCompleted.SubmissionFenceId == 2 && faulted(3));
    CHECK(last()->DmaPageFaulted.FaultErrorCode.IsDeviceSpecificCode);
    CHECK(sim.starts == 2 && sim.started_unbound == 0);
}

/* B1: a malformed submission is queued and faults after the fences before
 * it, with STATUS_INVALID_PARAMETER as the device-specific code; its
 * context is faulted from then on (STATUS_DEVICE_NOT_READY). Each bad
 * case comes from a context of its own, so each is refused for itself. */
static int fault_code(unsigned i, NTSTATUS st)
{
    return i < nnotes && notes[i].InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED &&
           notes[i].DmaPageFaulted.FaultErrorCode.IsDeviceSpecificCode &&
           notes[i].DmaPageFaulted.FaultErrorCode.DeviceSpecificCode == ((UINT)st & 0x7fffffff);
}

static void rejected_in_order(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);
    CLIENT bad[4];

    for (unsigned i = 0; i < 4; i++)
        bad[i] = client(a, 0x22000000 + 0x1000000ull * i, (HANDLE)(uintptr_t)(0x200 + i));
    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &bad[0], 2, 1, 0x40000000, 0xBAD) == STATUS_SUCCESS);           /* magic */
    CHECK(vsubmit(a, &bad[1], 3, 2, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);  /* slot 2 */
    CHECK(vsubmit(a, &bad[2], 4, 1, 0x40000004, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);  /* misaligned */
    CHECK(vsubmit(a, &bad[3], 5, 1, 1ull << 35, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);  /* past 35 bits */
    CHECK(vsubmit(a, &bad[0], 6, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);  /* faulted context */
    CHECK(vsubmit(a, &p1, 7, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(nnotes == 0);
    sim_done(1);
    isr(a);
    CHECK(nnotes == 6 && notes[0].InterruptType == DXGK_INTERRUPT_DMA_COMPLETED);
    for (unsigned i = 1; i < 5; i++)
        CHECK(fault_code(i, STATUS_INVALID_PARAMETER) && notes[i].DmaPageFaulted.FaultedFenceId == i + 1);
    CHECK(fault_code(5, STATUS_DEVICE_NOT_READY) && notes[5].DmaPageFaulted.FaultedFenceId == 6);
    /* p1 is untouched by the others' faults. */
    CHECK(sim.slot[1].active && transtab(sim.slot[1].as) == p1.Root);
    sim_done(1);
    isr(a);
    CHECK(completed(7, 0));
    /* A physical-mode render in shape 1 is refused the same way. */
    {
        MW_COMMAND c = {MW_CMD_JOB, 1, 0x2000000};
        CHECK(render(a, p1.Context, 8, 1, &c) == STATUS_SUCCESS && faulted(8));
    }
    CHECK(sim.starts == 2);
}

/* A timestamp job (2833): accepted, holds the cycle counter while it runs
 * and lets it go when it completes; a command type that does not exist is refused. */
static void virtual_timestamp(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);

    CHECK(vsubmit_type(a, &p1, 1, MW_CMD_JOB_TIMESTAMP, 0x40000000) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && sim.slot[1].jc == 0x40000000);
    CHECK(a->RunningTimestamp);          /* the prelude's JobTimestampGet */
    sim_done(1);
    isr(a);
    CHECK(completed(1, 0));
    CHECK(!a->RunningTimestamp);
    CHECK(vsubmit_type(a, &p1, 2, MW_CMD_JOB | 0x40000000, 0x40000000) == STATUS_SUCCESS);
    CHECK(faulted(2));
    CHECK(vsubmit_type(a, &p1, 3, MW_CMD_JOB_TIMESTAMP | 0x40000000, 0x40000000) == STATUS_SUCCESS);
    CHECK(faulted(3));
    CHECK(!a->RunningTimestamp && sim.starts == 1);
}

/* I3: a bind that is slow yields to the poll; one that never finishes
 * faults its submission and the AS is not used again. */
static void slow_bind(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);

    sim.as[1].latency = 3;
    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(!sim.slot[1].active && a->BindingAs == 1);
    for (int i = 0; i < 20 && !sim.slot[1].active; i++) {
        TestNow += 100;                     /* 0.1 ms */
        poll(a);
    }
    CHECK(sim.slot[1].active && sim.slot[1].as == 1 && a->BindingAs == 0);
    CHECK(sim.cmd_while_active == 0);
    sim_done(1);
    isr(a);
    CHECK(completed(1, 0));

    sim.as[2].hang = 1;
    CHECK(vsubmit(a, &p2, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(a->BindingAs == 2 && !sim.slot[1].active);
    TestNow += 1000;                        /* 1 ms: still waiting */
    poll(a);
    CHECK(a->BindingAs == 2 && nnotes == 1);
    TestNow += 6000;                        /* past 5 ms */
    poll(a);
    CHECK(faulted(2) && a->BindingAs == 0 && a->AddressSpaces.Slots[2].Unusable);
    CHECK(!(sim_regs[MMU_INT_MASK / 4] & (1u << 2)));
    /* P2 again: AS2's command has ended, so the slot is back in use. */
    sim.as[2].hang = 0;
    p2.Context->Faulted = FALSE;            /* a new context, as dxgkrnl would make */
    CHECK(vsubmit(a, &p2, 3, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && transtab(sim.slot[1].as) == p2.Root && !a->AddressSpaces.Slots[2].Unusable);
    CHECK(sim.started_unbound == 0 && resets == 0);
}

static NTSTATUS paging(MW_ADAPTER *a, UINT fence, DXGK_BUILDPAGINGBUFFER_OPERATION op, ULONG64 root)
{
    ULONG64 dma[4] = {0}, priv[4] = {0};
    DXGKARG_BUILDPAGINGBUFFER b = {0};
    DXGKARG_SUBMITCOMMANDVIRTUAL s = {0};
    NTSTATUS st;

    b.pDmaBuffer = dma;
    b.DmaSize = sizeof(dma);
    b.pDmaBufferPrivateData = priv;
    b.DmaBufferPrivateDataSize = sizeof(priv);
    b.Operation = op;
    b.FlushTlb.RootPageTableAddress.SegmentOffset = root;
    st = MwBuildVirtualPagingMarker(&b);
    CHECK(st == STATUS_SUCCESS && b.DmaSize == sizeof(dma) - 8);
    s.NodeOrdinal = MW_COPY_NODE;
    s.Flags.Paging = 1;
    s.SubmissionFenceId = fence;
    s.DmaBufferSize = sizeof(dma) - b.DmaSize;
    s.pDmaBufferPrivateData = priv;
    s.DmaBufferPrivateDataSize = sizeof(priv);
    return MwSubmitCommandVirtual(a, &s);
}

/* The FLUSH_TLB of a paging buffer, executed at its submission. */
static void paging_flush(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);
    unsigned flushes;

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    sim_done(1);
    isr(a);
    CHECK(vsubmit(a, &p2, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    sim_done(1);
    isr(a);
    flushes = sim_as_count(2, AS_COMMAND_FLUSH_PT);

    /* An update of P1's tables: AS1 is flushed (LOCK, FLUSH_PT, UNLOCK),
     * AS2 is not, then the copy fence completes. */
    CHECK(paging(a, 100, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS);
    CHECK(sim_as_count(1, AS_COMMAND_FLUSH_PT) == 1 && sim_as_count(2, AS_COMMAND_FLUSH_PT) == flushes);
    CHECK(sim.as[1].cmds[sim.as[1].ncmds - 1] == AS_COMMAND_UNLOCK && !sim.as[1].locked);
    CHECK(completed(100, MW_COPY_NODE));
    /* Other markers (no flush) complete as they are. */
    CHECK(paging(a, 101, DXGK_OPERATION_UPDATE_PAGE_TABLE, 0) == STATUS_SUCCESS && completed(101, MW_COPY_NODE));

    /* I1, idle: the flush of AS1 times out; AS1 is quarantined and the
     * fence completes (nothing can reach the stale translations). */
    sim.as[1].hang = 1;
    CHECK(paging(a, 102, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS && completed(102, MW_COPY_NODE));
    CHECK(a->AddressSpaces.Slots[1].Unusable && a->AddressSpaces.Slots[1].Owner == NULL);
    sim.as[1].hang = 0;
    CHECK(vsubmit(a, &p1, 3, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && transtab(sim.slot[1].as) == p1.Root && !a->AddressSpaces.Slots[1].Unusable);

    /* I1, busy: P1's chain runs on its AS and the flush times out. The
     * chain is stopped and faulted with ADAPTER_RESET_REQUIRED, the paging
     * fence is held (B1: accepted, never failed), nothing new starts. */
    {
        unsigned as = sim.slot[1].as, stops = sim.hard_stops;
        MW_COPY_RESET r = {a, FALSE, 0};

        CHECK(vsubmit(a, &p2, 4, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
        sim.as[as].hang = 1;
        CHECK(paging(a, 103, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS);
        CHECK(sim.hard_stops == stops + 1 && !a->Running && a->RunningAs == 0);
        CHECK(faulted(3) && (last()->DmaPageFaulted.PageFaultFlags & DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED));
        CHECK(a->AsResetRequired && a->CopyHeld && a->CopyHeldReset && !a->CopyHeldBad &&
              a->CopyHeldFence == 103);
        sim.as[as].hang = 0;
        /* Later copy-node packets wait behind it; P2's submission waits too. */
        CHECK(paging(a, 104, DXGK_OPERATION_FLUSH_TLB, p2.Root) == STATUS_SUCCESS);
        CHECK(MwCopyNodeSubmit(a, 105) == STATUS_SUCCESS);
        CHECK(faulted(3) && a->CopyHeldFence == 105 && a->QCount == 1 && !a->Running);
        /* Node 1's TDR: the GPU starts over with node 0's queue kept, the
         * held fences are aborted, P2's submission runs on a fresh AS. */
        CHECK(Synchronize(a, SyncCopyReset, &r) && r.Held && r.LastAborted == 105);
        CHECK(resets == 1 && !a->AsResetRequired && !a->CopyHeld && CopyFence == 105);
        CHECK(a->Running && transtab(a->RunningAs) == p2.Root && !a->AddressSpaces.Slots[as].Unusable);
        sim_done(1);
        isr(a);
        CHECK(completed(4, 0));
        CHECK(paging(a, 106, DXGK_OPERATION_FLUSH_TLB, p2.Root) == STATUS_SUCCESS && completed(106, MW_COPY_NODE));
    }
    CHECK(sim.flush_unlocked == 0);

    /* Wddm2TestStuckFlush: the same with a flush that works. An idle AS
     * is flushed as usual; a running chain's is treated as timed out. */
    {
        MW_COPY_RESET r = {a, FALSE, 0};

        MwWddm2TestStuckFlush = 1;
        CHECK(paging(a, 107, DXGK_OPERATION_FLUSH_TLB, p2.Root) == STATUS_SUCCESS && completed(107, MW_COPY_NODE));
        CHECK(!a->AsResetRequired && !a->CopyHeld);
        CHECK(vsubmit(a, &p2, 5, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS && a->Running);
        CHECK(paging(a, 108, DXGK_OPERATION_FLUSH_TLB, p2.Root) == STATUS_SUCCESS);
        CHECK(!a->Running && a->RunningAs == 0 && a->QCount == 0);
        CHECK(faulted(5) && (last()->DmaPageFaulted.PageFaultFlags & DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED));
        CHECK(a->AsResetRequired && a->CopyHeld && a->CopyHeldFence == 108);
        MwWddm2TestStuckFlush = 0;
        CHECK(Synchronize(a, SyncCopyReset, &r) && r.Held && r.LastAborted == 108);
        CHECK(!a->AsResetRequired && !a->CopyHeld);
    }
}

/* Wddm2VirtualOnly: a physical-mode user context is refused at creation;
 * system and GDI contexts, and virtual ones, are not. Off: accepted. */
static void virtual_only(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    DXGKARG_CREATEPROCESS p = {0};
    DXGKARG_CREATEDEVICE d = {0};
    DXGKARG_CREATECONTEXT x = {0};

    p.hDxgkProcess = (HANDLE)0x303;
    CHECK(MwCreateProcess(a, &p) == STATUS_SUCCESS);
    d.hKmdProcess = p.hKmdProcess;
    CHECK(MwCreateDevice(a, &d) == STATUS_SUCCESS);
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_SUCCESS && !((MW_CONTEXT *)x.hContext)->Virtual);
    MwWddm2VirtualOnly = 1;
    x.hContext = NULL;
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_NOT_SUPPORTED && x.hContext == NULL && a->PhysicalRefused == 1);
    x.Flags.SystemContext = 1;
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_SUCCESS);
    x.Flags.SystemContext = 0;
    x.Flags.GdiContext = 1;
    CHECK(MwCreateContext(d.hDevice, &x) == STATUS_SUCCESS);
    (void)client(a, 0x11000000, (HANDLE)0x101);       /* virtual: still accepted */
    CHECK(a->PhysicalRefused == 1);
    MwWddm2VirtualOnly = 0;
}

/* G3: a submission's DMA_COMPLETED (after which dxgkrnl writes the
 * scheduler-signalled monitored fence) comes from the chain's interrupt,
 * and every virtual chain cleans the GPU caches when it ends, so what it
 * wrote is in memory first. */
static void completion_after_clean(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);
    unsigned before;

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK((sim.slot[1].cfg & JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE) == JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE);
    before = nnotes;
    poll(a);
    CHECK(nnotes == before);                /* nothing before the chain ends */
    sim_done(1);
    isr(a);
    CHECK(completed(1, 0));
}

/* I1 and B1 against the other two resets: node 0's TDR (SyncReset)
 * removes the stale translations, so a Reset hold's fences complete in
 * order; an adapter reset ends any hold without a notification. */
static void paging_hold_resets(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);
    unsigned as, before;

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    as = sim.slot[1].as;
    sim.as[as].hang = 1;
    CHECK(paging(a, 10, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS);
    sim.as[as].hang = 0;
    CHECK(paging(a, 11, DXGK_OPERATION_UPDATE_PAGE_TABLE, 0) == STATUS_SUCCESS);
    CHECK(faulted(1) && a->CopyHeld && a->CopyHeldFence == 11);
    a->TdrNode = 0;
    CHECK(SyncReset(a));
    CHECK(completed(11, MW_COPY_NODE) && !a->CopyHeld && !a->AsResetRequired);

    /* The same hold, ended by an adapter reset: no notification. */
    CHECK(vsubmit(a, &p1, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    as = sim.slot[1].as;
    sim.as[as].hang = 1;
    CHECK(paging(a, 12, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS);
    sim.as[as].hang = 0;
    before = nnotes;
    a->TdrNode = 0xFFFFFFFFu;
    CHECK(SyncReset(a));
    CHECK(nnotes == before && !a->CopyHeld && !a->AsResetRequired);
    CHECK(paging(a, 13, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS && completed(13, MW_COPY_NODE));

    /* With the GPU down nothing holds a translation: the fence completes. */
    a->GpuUp = FALSE;
    CHECK(paging(a, 14, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS && completed(14, MW_COPY_NODE));
}

/* B1, G2: paging operations that would move data are not carried out.
 * They are held, never completed as if done and never failed: node 1's
 * TDR aborts them. Engine resets of node 0 do not release them. */
static void paging_refused(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    MW_COPY_RESET r = {a, FALSE, 0};

    CHECK(paging(a, 200, DXGK_OPERATION_VIRTUAL_FILL, 0) == STATUS_SUCCESS);
    CHECK(a->CopyHeld && a->CopyHeldBad && !a->CopyHeldReset && a->CopyHeldFence == 200);
    CHECK(paging(a, 201, DXGK_OPERATION_VIRTUAL_TRANSFER, 0) == STATUS_SUCCESS);
    CHECK(paging(a, 202, DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, 0) == STATUS_SUCCESS);
    CHECK(paging(a, 203, DXGK_OPERATION_FLUSH_TLB, 0x1ull << 41) == STATUS_SUCCESS);
    CHECK(paging(a, 204, DXGK_OPERATION_UPDATE_PAGE_TABLE, 0) == STATUS_SUCCESS);
    CHECK(nnotes == 0 && a->CopyHeldFence == 204 && PagingRefused == 4);
    a->TdrNode = 0;
    CHECK(SyncReset(a) && nnotes == 0 && a->CopyHeld);
    CHECK(Synchronize(a, SyncCopyReset, &r) && r.Held && r.LastAborted == 204 && !a->CopyHeld);
    CHECK(paging(a, 205, DXGK_OPERATION_UPDATE_PAGE_TABLE, 0) == STATUS_SUCCESS && completed(205, MW_COPY_NODE));
    /* A malformed buffer (not a whole record) is held the same way. */
    {
        ULONG64 priv = 0;
        DXGKARG_SUBMITCOMMANDVIRTUAL s = {0};
        s.NodeOrdinal = MW_COPY_NODE;
        s.Flags.Paging = 1;
        s.SubmissionFenceId = 206;
        s.DmaBufferSize = 12;
        s.pDmaBufferPrivateData = &priv;
        s.DmaBufferPrivateDataSize = 8;
        CHECK(MwSubmitCommandVirtual(a, &s) == STATUS_SUCCESS && a->CopyHeldBad && a->CopyHeldFence == 206);
    }
    {   /* No room for the marker: INSUFFICIENT_DMA_BUFFER, nothing written. */
        ULONG64 dma = 0, priv = 0;
        DXGKARG_BUILDPAGINGBUFFER b = {0};
        b.pDmaBuffer = &dma;
        b.DmaSize = 4;
        b.pDmaBufferPrivateData = &priv;
        b.DmaBufferPrivateDataSize = 8;
        b.Operation = DXGK_OPERATION_FLUSH_TLB;
        CHECK(MwBuildVirtualPagingMarker(&b) == STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && b.DmaSize == 4);
    }
}

static void destroy_process(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    sim_done(1);
    isr(a);
    CHECK(vsubmit(a, &p2, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    /* P2 is running: its process cannot go yet. */
    CHECK(MwDestroyProcess(a, p2.Process) == STATUS_DEVICE_BUSY);
    /* P1 is idle on AS1: unbound (TRANSTAB 0) and free again. */
    CHECK(MwDestroyProcess(a, p1.Process) == STATUS_SUCCESS);
    CHECK(transtab(1) == 0 && a->AddressSpaces.Slots[1].Owner == NULL && !a->AddressSpaces.Slots[1].Unusable);
    sim_done(1);
    isr(a);
    CHECK(MwDestroyProcess(a, p2.Process) == STATUS_SUCCESS && transtab(2) == 0);
}

static void preemption(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);
    MW_PREEMPT pr = {a, 3};
    unsigned updates;

    CHECK(vsubmit(a, &p1, 1, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &p2, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    updates = sim_as_count(1, AS_COMMAND_UPDATE);
    a->Slice = 1;                           /* TimeSlice 1 ms */
    CHECK(SyncPreempt(&pr) && sim.soft_stops == 0);
    usleep(2000);
    poll(a);                                /* MaybeStop: the slice is up */
    CHECK(sim.soft_stops == 1);
    isr(a);
    CHECK(count(DXGK_INTERRUPT_DMA_PREEMPTED) == 1 && last()->DmaPreempted.PreemptionFenceId == 3);
    CHECK(a->QCount == 0 && !a->PreemptPending && a->RunningAs == 0);
    CHECK(a->AddressSpaces.Slots[1].Busy == 0 && a->AddressSpaces.Slots[1].Owner == p1.Process);
    CHECK(p1.Context->ResumeValid && p1.Context->ResumeTail == 0x40000000);
    /* Resubmitted with a new fence: resumes from its tail, AS1 as it was. */
    CHECK(vsubmit(a, &p1, 4, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(a->Resumes == 1 && sim.slot[0].active && sim.slot[0].as == 1);
    CHECK(sim_as_count(1, AS_COMMAND_UPDATE) == updates);
    sim_done(0);
    isr(a);
    CHECK(completed(4, 0) && resets == 0 && sim.started_unbound == 0);
}

/* I2: until a PTE has been matched to its MDL, no virtual job starts. */
static void pte_units(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);

    a->PteAddressUnits = MW_PTE_UNVERIFIED;
    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(faulted(1) && sim.starts == 0 && sim.as[1].ncmds == 0);
    CHECK(MwPteAddressUnits(0x12345000, 0x12345) == MW_PTE_BYTE_ADDRESS);
    CHECK(MwPteAddressUnits(0x12345, 0x12345) == MW_PTE_PFN_ADDRESS);
    CHECK(MwPteAddressUnits(0x99999000, 0x12345) == MW_PTE_UNVERIFIED);
    /* The other unit (bytes): the PTEs written are wrong, still no job. */
    a->PteAddressUnits = -MW_PTE_UNITS;
    CHECK(vsubmit(a, &p1, 2, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.starts == 0 && sim.as[1].ncmds == 0);
}

/* More submissions than the queue holds: the 17th is refused with
 * INSUFFICIENT_DMA_BUFFER (the queue-exhaustion policy is open, B1). */
static void queue_full(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);
    unsigned i;

    for (i = 1; i <= MW_QUEUE_DEPTH; i++)
        CHECK(vsubmit(a, &p1, i, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &p1, i, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
    for (i = 1; i <= MW_QUEUE_DEPTH; i++) {
        sim_done(1);
        isr(a);
    }
    CHECK(count(DXGK_INTERRUPT_DMA_COMPLETED) == MW_QUEUE_DEPTH && a->QCount == 0);
}

/* A job fault that is not an MMU fault (e.g. DATA_INVALID): the same
 * page-fault notification, no reset. */
static void job_fault(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101);

    CHECK(vsubmit(a, &p1, 1, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    sim_job_fault(1, 0x58);
    isr(a);
    CHECK(faulted(1) && last()->DmaPageFaulted.FaultedProcessHandle == (HANDLE)0x101);
    CHECK(resets == 0 && a->QCount == 0 && a->AddressSpaces.Slots[1].Owner == NULL);
}
/* ---- shape 1, JobSlotOverlap: a process's marked chain beside its own fragment chain ---- */

#define MARKED (MW_CMD_JOB | MW_CMD_FLAG_OVERLAP)

static unsigned busy_total(const MW_ADAPTER *a)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MW_AS_COUNT; i++)
        n += a->AddressSpaces.Slots[i].Busy;
    return n;
}

/* Fence 1 on slot 0, fence 2 marked on slot 1, both running on AS1. */
static MW_ADAPTER *beside(CLIENT *p1, CLIENT *p2)
{
    MW_ADAPTER *a = adapter(TRUE);

    *p1 = client(a, 0x11000000, (HANDLE)0x101);
    *p2 = client(a, 0x22000000, (HANDLE)0x202);
    CHECK(vsubmit(a, p1, 1, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit_type(a, p1, 2, MARKED, 0x40001000) == STATUS_SUCCESS);
    CHECK(sim.slot[0].active && sim.slot[1].active && sim.slot[0].as == 1 && sim.slot[1].as == 1);
    CHECK(a->OvRunning && a->OvAs == 1 && a->RunningAs == 1 && busy_total(a) == 2);
    return a;
}

static void clean(const MW_ADAPTER *a)
{
    CHECK(!a->Running && !a->OvRunning && a->RunningAs == 0 && a->OvAs == 0 && a->QCount == 0);
    CHECK(busy_total(a) == 0);
    CHECK(sim.started_unbound == 0 && sim.started_locked == 0 && sim.started_active == 0);
}

/* A third submission of another process runs after both, on its own AS. */
static void other_runs(MW_ADAPTER *a, const CLIENT *p2, UINT fence)
{
    CHECK(vsubmit(a, p2, fence, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(sim.slot[1].active && transtab(sim.slot[1].as) == p2->Root);
    sim_done(1);
    isr(a);
    CHECK(completed(fence, 0));
    clean(a);
}

static void overlap_order(void)
{
    CLIENT p1, p2;
    MW_ADAPTER *a = beside(&p1, &p2);

    /* The head first: the other becomes the head's. */
    sim_done(0);
    isr(a);
    CHECK(completed(1, 0) && a->Running && !a->OvRunning && a->RunningAs == 1 && a->OvAs == 0 && busy_total(a) == 1);
    sim_done(1);
    isr(a);
    CHECK(completed(2, 0) && nnotes == 2);
    clean(a);
    other_runs(a, &p2, 3);

    /* The second first: its fence waits for the head's. */
    a = beside(&p1, &p2);
    sim_done(1);
    isr(a);
    CHECK(nnotes == 0 && a->Running && !a->OvRunning && a->OvAs == 0 && busy_total(a) == 1);
    sim_done(0);
    isr(a);
    CHECK(nnotes == 2 && notes[0].DmaCompleted.SubmissionFenceId == 1 && completed(2, 0));
    clean(a);

    /* Both at once. */
    a = beside(&p1, &p2);
    sim_done(1);
    sim_done(0);
    isr(a);
    CHECK(nnotes == 2 && completed(2, 0));
    clean(a);
}

/* What must not run beside the head's chain. */
static void overlap_refused(void)
{
    MW_ADAPTER *a = adapter(TRUE);
    CLIENT p1 = client(a, 0x11000000, (HANDLE)0x101), p2 = client(a, 0x22000000, (HANDLE)0x202);

    CHECK(vsubmit(a, &p1, 1, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit_type(a, &p2, 2, MARKED, 0x40001000) == STATUS_SUCCESS);  /* another process */
    CHECK(sim.starts == 1);
    sim_done(0);
    isr(a);
    CHECK(completed(1, 0) && sim.slot[1].active && transtab(sim.slot[1].as) == p2.Root);
    sim_done(1);
    isr(a);
    CHECK(vsubmit(a, &p1, 3, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    a->PtGen++;                                         /* page tables changed since the bind */
    CHECK(vsubmit_type(a, &p1, 4, MARKED, 0x40001000) == STATUS_SUCCESS);
    CHECK(sim.starts == 3);
    sim_done(0);
    isr(a);
    CHECK(sim.slot[1].active && sim.starts == 4);
    sim_done(1);
    isr(a);
    CHECK(vsubmit(a, &p1, 5, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
    CHECK(vsubmit(a, &p1, 6, 1, 0x40001000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);  /* unmarked */
    CHECK(vsubmit_type(a, &p1, 7, MARKED, 0x40002000) == STATUS_SUCCESS);          /* not the next one */
    CHECK(sim.starts == 5);
    sim_done(0);
    isr(a);
    sim_done(1);
    isr(a);
    sim_done(1);
    isr(a);
    CHECK(completed(7, 0));
    clean(a);
}

/* An MMU fault, a job fault on either slot and a timeout: both fences are
 * retired as faulted, in order, and another process goes on. */
static void overlap_faults(void)
{
    CLIENT p1, p2;

    /* fence 3, of the same process, is retired with them */
    for (int kind = 0; kind < 6; kind++) {
        MW_ADAPTER *a = beside(&p1, &p2);

        CHECK(vsubmit(a, &p1, 3, 1, 0x40002000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
        CHECK(vsubmit(a, &p2, 4, 1, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
        switch (kind) {
        case 0: sim_fault(0, 0x000201C1, 0x40001234); isr(a); break;
        case 1: sim_fault(1, 0x000201C1, 0x40001234); isr(a); break;
        case 2: sim_job_fault(0, 0x58); isr(a); break;
        case 3: sim_job_fault(1, 0x58); isr(a); break;
        case 4: a->JobStart -= 3000 * 10000; poll(a); break;
        case 5:                                         /* the head done, then the other faults */
            sim_done(0);
            isr(a);
            CHECK(completed(1, 0));
            sim_fault(1, 0x000201C1, 0x40001234);
            isr(a);
            break;
        }
        CHECK(count(DXGK_INTERRUPT_DMA_PAGE_FAULTED) == (kind == 5 ? 2u : 3u));
        if (kind != 5)
            CHECK(notes[0].DmaPageFaulted.FaultedFenceId == 1);
        CHECK(notes[1].InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED && notes[1].DmaPageFaulted.FaultedFenceId == 2);
        CHECK(!sim.slot[0].active && !a->AsResetRequired);
        /* The process's unmarked submission faults too (its context is), P2's runs. */
        CHECK(a->Running && sim.slot[1].active && transtab(sim.slot[1].as) == p2.Root && busy_total(a) == 1);
        sim_done(1);
        isr(a);
        CHECK(nnotes == 4 && completed(4, 0));
        CHECK(sim.as[0].ncmds == 0 && resets == 0);
        CHECK(notes[2].InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED && notes[2].DmaPageFaulted.FaultedFenceId == 3);
        clean(a);
    }
}

/* A paging flush of the address space that times out stops both chains;
 * after the reset both fences are retired. */
static void overlap_stuck_flush(void)
{
    CLIENT p1, p2;

    for (int headDone = 0; headDone < 2; headDone++) {
        MW_ADAPTER *a = beside(&p1, &p2);
        MW_COPY_RESET r = {a, FALSE, 0};

        if (headDone) {
            sim_done(0);
            isr(a);
        }
        sim.as[1].hang = 1;
        CHECK(paging(a, 100, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS);
        CHECK(!sim.slot[0].active && !sim.slot[1].active && !a->Running && !a->OvRunning);
        CHECK(a->AsResetRequired && a->OvAs == 0 && a->RunningAs == 0);
        sim.as[1].hang = 0;
        CHECK(SyncCopyReset(&r));
        CHECK(count(DXGK_INTERRUPT_DMA_PAGE_FAULTED) == (headDone ? 1u : 2u));
        other_runs(a, &p2, 9);
    }
}

/* A flush that works leaves both running. */
static void overlap_flush(void)
{
    CLIENT p1, p2;
    MW_ADAPTER *a = beside(&p1, &p2);

    CHECK(paging(a, 100, DXGK_OPERATION_FLUSH_TLB, p1.Root) == STATUS_SUCCESS && completed(100, MW_COPY_NODE));
    CHECK(sim.slot[0].active && sim.slot[1].active);
    sim_done(0);
    sim_done(1);
    isr(a);
    CHECK(completed(2, 0));
    clean(a);
}

/* Random submissions, endings and faults of three processes: every fence is
 * retired once, in order, and nothing is left held. */
static void overlap_random(void)
{
    unsigned seed = 1;
#define RND(n) ((seed = seed * 1103515245u + 12345u) >> 16) % (n)
    unsigned overlapped = 0;

    for (int run = 0; run < 400; run++) {
        MW_ADAPTER *a = adapter(TRUE);
        CLIENT c[3];
        UINT fence = 0, seen = 0;

        for (unsigned i = 0; i < 3; i++)
            c[i] = client(a, 0x1000000ull * (i + 1), (HANDLE)(uintptr_t)(0x100 + i));
        for (int step = 0; step < 60 || a->QCount != 0; step++) {
            unsigned what = RND(10);

            if (step < 60 && what < 5 && a->QCount < 6) {
                CLIENT *p = &c[RND(5) ? 0 : RND(3)];
                if (RND(2))
                    CHECK(vsubmit(a, p, ++fence, 0, 0x40000000, MW_VSUBMIT_MAGIC) == STATUS_SUCCESS);
                else
                    CHECK(vsubmit_type(a, p, ++fence, RND(4) ? MARKED : MW_CMD_JOB, 0x40001000) == STATUS_SUCCESS);
            } else {
                unsigned s = RND(2);
                if (!sim.slot[s].active)
                    s ^= 1;
                if (sim.slot[s].active) {
                    unsigned end = RND(40);
                    if (end == 0)
                        sim_fault(s, 0x000201C1, 0x40001234);
                    else if (end == 1)
                        sim_job_fault(s, 0x58);
                    else
                        sim_done(s);
                    if (RND(8))
                        isr(a);
                    else
                        poll(a);
                } else {
                    poll(a);
                }
            }
            if (RND(12) == 0)
                a->PtGen++;
            overlapped += a->OvRunning;
            for (; seen < nnotes; seen++) {
                UINT f = notes[seen].InterruptType == DXGK_INTERRUPT_DMA_COMPLETED ?
                         notes[seen].DmaCompleted.SubmissionFenceId : notes[seen].DmaPageFaulted.FaultedFenceId;
                CHECK(f == seen + 1);
            }
            for (unsigned i = 0; i < 3; i++)
                if (c[i].Context->Faulted && a->QCount == 0)
                    c[i].Context->Faulted = FALSE;
            CHECK(!a->AsResetRequired && a->OvRunning == (a->OvAs != 0));
            if (fails || step > 2000)
                return;
        }
        CHECK(seen == fence);
        clean(a);
    }
    CHECK(overlapped > 500);
}
#endif

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "trace") == 0) {
        tracing = 1;
        sim.trace = 1;
        physical();
        return fails != 0;
    }
    physical();
#ifndef BASELINE
    two_processes();
    as_reuse();
    fault_isolation();
    rejected_in_order();
    virtual_timestamp();
    slow_bind();
    paging_flush();
    paging_hold_resets();
    completion_after_clean();
    virtual_only();
    paging_refused();
    destroy_process();
    pte_units();
    preemption();
    queue_full();
    job_fault();
    overlap_order();
    overlap_refused();
    overlap_faults();
    overlap_stuck_flush();
    overlap_flush();
    overlap_random();
#endif
    printf("vqueue-host: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
