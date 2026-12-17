/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the production functions extract.py copies out of command.c,
 * wddm2x.c and maligpu.c need around them on the host: the WDK types and
 * callbacks they touch (only the members they use), the adapter's fields
 * they use, and stubs for the parts of the driver this test leaves out
 * (statistics, timestamps, clocks). The driver's own structures that the
 * job queue keeps (MW_SUBMISSION, MW_CONTEXT, ...) come from maliwddm.h
 * itself (types.gen.h), and the pure headers (gpummu.h, slots_calc.h,
 * maliwddm_abi.h) are included as they are. ULONG64 is unsigned long here
 * and unsigned long long in the WDK: the Makefile lets the two meet.
 */
#pragma once
#include <stdarg.h>
#include <stdio.h>
#include "ntddk.h"              /* tests/malikm-host/mock */
#include "../../drivers/common/maligpu.h"
#include "../../include/maliwddm_abi.h"
#include "../../drivers/maliwddm/gpummu.h"
#include "../../drivers/maliwddm/slots_calc.h"

typedef unsigned int UINT;
typedef unsigned short WORD;
typedef int INT;
typedef ULONG64 UINT64, D3DGPU_VIRTUAL_ADDRESS;
typedef HANDLE const IN_CONST_HANDLE;
typedef PVOID const IN_CONST_PVOID;
typedef BOOLEAN (*PKSYNCHRONIZE_ROUTINE)(PVOID);
typedef struct { LONG left, top, right, bottom; } RECT;
#define APIENTRY
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#define InterlockedCompareExchange(p, v, c) \
    __extension__({ __typeof__(*(p) + 0) c_ = (c); __atomic_compare_exchange_n((p), &c_, (v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); c_; })
#define InterlockedCompareExchange64 InterlockedCompareExchange
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#ifndef DPFLTR_IHVVIDEO_ID
#define DPFLTR_IHVVIDEO_ID 23
#endif

#define STATUS_PENDING                  ((NTSTATUS)0x00000103)
#define STATUS_DEVICE_BUSY              ((NTSTATUS)0x80000011)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000D)
#define STATUS_NO_MEMORY                ((NTSTATUS)0xC0000017)
#define STATUS_IO_TIMEOUT               ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BB)
#define STATUS_INVALID_USER_BUFFER      ((NTSTATUS)0xC00000E8)
#define STATUS_DEVICE_HARDWARE_ERROR    ((NTSTATUS)0xC0000483)
#define STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER ((NTSTATUS)0xC01E0001)

/* ---- dxgkrnl's side: the members the extracted code uses ---- */

typedef enum {
    DXGK_INTERRUPT_DMA_COMPLETED = 1,
    DXGK_INTERRUPT_DMA_PREEMPTED,
    DXGK_INTERRUPT_DMA_FAULTED,
    DXGK_INTERRUPT_DMA_PAGE_FAULTED,
} DXGK_INTERRUPT_TYPE;

typedef enum { DXGK_RENDER_PIPELINE_STAGE_UNKNOWN = 0 } DXGK_RENDER_PIPELINE_STAGE;
typedef enum {
    DXGK_PAGE_FAULT_WRITE = 1,
    DXGK_PAGE_FAULT_FENCE_INVALID = 2,
    DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED = 4,
} DXGK_PAGE_FAULT_FLAGS;

typedef struct {
    DXGK_INTERRUPT_TYPE InterruptType;
    struct { UINT SubmissionFenceId, NodeOrdinal, EngineOrdinal; } DmaCompleted;
    struct { UINT PreemptionFenceId, LastCompletedFenceId, NodeOrdinal, EngineOrdinal; } DmaPreempted;
    struct { UINT FaultedFenceId; NTSTATUS Status; UINT NodeOrdinal, EngineOrdinal; } DmaFaulted;
    struct {
        UINT FaultedFenceId;
        UINT64 FaultedPrimitiveAPISequenceNumber;
        DXGK_RENDER_PIPELINE_STAGE FaultedPipelineStage;
        UINT FaultedBindTableEntry;
        DXGK_PAGE_FAULT_FLAGS PageFaultFlags;
        struct { UINT IsDeviceSpecificCode : 1; UINT DeviceSpecificCode : 31; } FaultErrorCode;
        UINT64 FaultedVirtualAddress;
        UINT NodeOrdinal, EngineOrdinal, PageTableLevel;
        HANDLE FaultedProcessHandle;
    } DmaPageFaulted;
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;

typedef struct {
    HANDLE DeviceHandle;
    void (*DxgkCbNotifyInterrupt)(HANDLE, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *);
    BOOLEAN (*DxgkCbQueueDpc)(HANDLE);
    NTSTATUS (*DxgkCbSynchronizeExecution)(HANDLE, PKSYNCHRONIZE_ROUTINE, PVOID, ULONG, BOOLEAN *);
} MW_DXGK;

typedef struct {
    union {
        struct { UINT Paging : 1, Present : 1, NullRendering : 1; };
        UINT Value;
    };
} DXGK_SUBMITCOMMANDFLAGS;

typedef struct {
    HANDLE hContext;
    UINT SubmissionFenceId;
    UINT NodeOrdinal, EngineOrdinal;
    DXGK_SUBMITCOMMANDFLAGS Flags;
    VOID *pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
} DXGKARG_SUBMITCOMMAND;

typedef struct {
    HANDLE hContext;
    D3DGPU_VIRTUAL_ADDRESS DmaBufferVirtualAddress;
    UINT DmaBufferSize;
    VOID *pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    UINT DmaBufferUmdPrivateDataSize;
    UINT SubmissionFenceId;
    UINT NodeOrdinal, EngineOrdinal;
    DXGK_SUBMITCOMMANDFLAGS Flags;
} DXGKARG_SUBMITCOMMANDVIRTUAL;

typedef struct {
    union { struct { UINT SystemDevice : 1; }; UINT Value; } Flags;
    HANDLE hKmdProcess;
    HANDLE hDevice;
} DXGKARG_CREATEDEVICE;

typedef struct {
    union { struct { UINT SystemContext : 1, GdiContext : 1, VirtualAddressing : 1; }; UINT Value; } Flags;
    UINT NodeOrdinal, EngineAffinity;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    HANDLE hContext;
    struct {
        UINT DmaBufferSize, DmaBufferSegmentSet, DmaBufferPrivateDataSize;
        UINT AllocationListSize, PatchLocationListSize;
    } ContextInfo;
} DXGKARG_CREATECONTEXT;

typedef struct {
    HANDLE hDxgkProcess;
    HANDLE hKmdProcess;
    union { struct { UINT SystemProcess : 1; }; UINT Value; } Flags;
} DXGKARG_CREATEPROCESS;

typedef struct { UINT SegmentId; ULONG64 SegmentOffset; } DXGK_PHYSICAL_ADDRESS_SEG;

typedef struct {
    HANDLE hContext;
    DXGK_PHYSICAL_ADDRESS_SEG Address;
} DXGKARG_SETROOTPAGETABLE;

typedef enum {
    DXGK_OPERATION_TRANSFER = 0,
    DXGK_OPERATION_FILL,
    DXGK_OPERATION_DISCARD_CONTENT,
    DXGK_OPERATION_READ_PHYSICAL,
    DXGK_OPERATION_WRITE_PHYSICAL,
    DXGK_OPERATION_MAP_APERTURE_SEGMENT,
    DXGK_OPERATION_UNMAP_APERTURE_SEGMENT,
    DXGK_OPERATION_SPECIAL_LOCK_TRANSFER,
    DXGK_OPERATION_VIRTUAL_TRANSFER,
    DXGK_OPERATION_VIRTUAL_FILL,
    DXGK_OPERATION_INIT_CONTEXT_RESOURCE,
    DXGK_OPERATION_UPDATE_PAGE_TABLE,
    DXGK_OPERATION_FLUSH_TLB,
    DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES,
    DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION,
    DXGK_OPERATION_NOTIFY_RESIDENCY,
} DXGK_BUILDPAGINGBUFFER_OPERATION;

typedef struct {
    VOID *pDmaBuffer;
    UINT DmaSize;
    VOID *pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    DXGK_BUILDPAGINGBUFFER_OPERATION Operation;
    struct { DXGK_PHYSICAL_ADDRESS_SEG RootPageTableAddress; } FlushTlb;
} DXGKARG_BUILDPAGINGBUFFER;

/* ---- the driver's own types (maliwddm.h, copied by extract.py) ---- */

#define MW_TAG                  'dwlM'
#define MW_QUEUE_DEPTH          16
#define MW_COPY_NODE            1u
#define MW_DMA_MAGIC            0x4D57444Du
#define MW_DMA_BUFFER_SIZE      0x1000
#define MW_LIST_SIZE            2048
#define MW_SEGMENT_ID           1
#define MW_JOB_TIMEOUT_MS       2000
#define MW_STOP_SLOW_MS         20
#define MW_SUB_LOG              8
#define MW_SUB_CHAINS           0x000000FFu
#define MW_SUB_PRESENT          0x00000100u
#define MW_SUB_PAGING           0x00000200u
#define MW_SUB_NOPRIV           0x00000400u
#define MW_SUB_REJECTED         0x00000800u
#define MW_RING_DMA_DONE        1
#define MW_RING_PREEMPTED       2
#define MW_HIST                 32
#define MW_PRESENT_NONE         0
#define MW_MAX_RECTS            16
typedef struct _MW_ADAPTER MW_ADAPTER;
typedef struct _MW_ALLOCATION MW_ALLOCATION;
#include "types.gen.h"

typedef struct { int Unused; } MW_TS_STATE;

/* The members of struct _MW_ADAPTER (maliwddm.h) that the extracted
 * functions use, with the same names and types. */
struct _MW_ADAPTER {
    MW_DXGK Dxgk;
    MK_GPU Gpu;
    BOOLEAN GpuUp, Stopping, NeedDpc;
    ULONG64 PerfHz;
    MW_SUBMISSION Queue[MW_QUEUE_DEPTH];
    ULONG QHead, QCount;
    MW_SUB_REC SubLog[MW_SUB_LOG];
    ULONG SubLogNext;
    BOOLEAN Running, StopAsked, StopSlowSeen, RunningFlag, RunningOverlap, RunningTimestamp;
    ULONG RunningSlot, ChainFlag;
    MW_CONTEXT *RunningCtx;
    ULONG64 JobStart, JobStartTick, StopAskedAt;
    BOOLEAN OvRunning, OvFlag, OvTimestamp;
    ULONG OvSlot, OvAs;
    ULONG64 OvJobStart, OvStartTick;
    ULONG SlotOverlap, OverlapStarts, OverlapUnmarked, OverlapAborts;
    BOOLEAN PreemptPending;
    ULONG PreemptFence, Slice, ClkPending;
    ULONG64 PreemptTick, PreemptTicks, PreemptMaxTicks;
    ULONG PreemptRequests, PreemptOverlap, PreemptIdle;
    ULONG PreemptAnswered, PreemptDropped, ResumeLost, ResumeMismatch, Resumes, StopsAtBoundary;
    ULONG ResetGen;
    ULONG LastCompletedFence, LastNotifiedFence, LastNotifiedNode, LastSubmittedFence;
    ULONG64 LastDoneTick, LastSubmitTick, LastJobEndTick, LastPollTick;
    volatile LONG64 NotifyTick;
    ULONG Node0Notifies, Submissions, Submits, PollRuns;
    ULONG64 QueueDepthSum;
    ULONG QueueDepthMax;
    volatile LONG PollArmed;
    ULONG JobsDone, JobsFailed, JobsTimedOut, LastJsStatus, LastFaultStatus;
    ULONG64 LastFaultAddress;
    ULONG SoftStops, StopSlow, StopUnasked, StopBadTail, StopsTaken, StopsRacedDone;
    ULONG64 JobTicks, JobMaxTicks;
    ULONG64 FenceCount, FenceTicks, FenceMaxTicks, GapCount, GapTicks, GapMaxTicks;
    ULONG FenceHist[MW_HIST], GapHist[MW_HIST];
    ULONG64 WaitCount, WaitTicks, WaitMaxTicks, WaitOtherCount, WaitOtherMaxTicks;
    MW_BUSY Busy;
    MW_TS_STATE Ts;
    /* shape 1 */
    MW_AS_POOL AddressSpaces;
    ULONG RunningAs;
    volatile ULONG BindingAs;
    ULONG BindingStep;
    ULONG64 BindingRoot, BindingTick;
    const void *BindingOwner;     /* const MW_PROCESS * */
    BOOLEAN AsResetRequired;
    BOOLEAN CopyHeld, CopyHeldReset, CopyHeldBad;
    ULONG CopyHeldFence, CopyHolds;
    ULONG TdrNode;
    ULONG PhysicalRefused;
    ULONG VirtualRefused;
    ULONG VirtualRefusedFlags;
    ULONG VirtFaults, VirtFaultStatus, SkipDstNone, SkipDstPages, SkipSrcPages, LastPresentShape, FaultRec[10], AsHealed, PtFlushes; volatile LONG64 PtGen; ULONG64 BindingGen;
    volatile LONG PteAddressUnits;
};

#define MwChainsRunning(A) ((A)->Running || (A)->OvRunning)

/* ---- the rest of the driver, as this test needs it ---- */

extern BOOLEAN TestGpuMmu;
static ULONG MwWddm2VirtualOnly;
static ULONG MwWddm2TestStuckFlush;
extern ULONG64 TestNow;
static inline BOOLEAN MwGpuMmu(void) { return TestGpuMmu; }
static inline ULONG MwNodeCount(void) { return 2; }
static inline ULONG64 MwTick(void) { return TestNow; }
static inline void MwRing(ULONG Code, ULONG64 A, ULONG64 B) { (void)Code; (void)A; (void)B; }
static inline void MwBc(const char *Fmt, ...) { (void)Fmt; }
static inline void MwVersionRendered(void) {}
static inline void MwTickAdd(ULONG64 *Sum, ULONG64 *Max, ULONG64 Start)
{
    ULONG64 d = TestNow - Start;
    *Sum += d;
    if (d > *Max)
        *Max = d;
}
static inline void MwGpuClkBetweenChains(MW_ADAPTER *A) { (void)A; }
static inline void MwGpuClkFallback(MW_ADAPTER *A) { (void)A; }
static inline void MwTsHardwareReset(MW_TS_STATE *T) { (void)T; }
static inline BOOLEAN MwHpdFbEnter(MW_ADAPTER *A) { (void)A; return FALSE; }
static inline void MwHpdFbLeave(MW_ADAPTER *A) { (void)A; }
static inline void DoPresent(MW_ADAPTER *A, const MW_PRESENT_OP *Op) { (void)A; (void)Op; }
static inline void Sample(const MW_ADAPTER *A, ULONG64 D, ULONG64 *Count, ULONG64 *Sum, ULONG64 *Max, ULONG *Hist)
{
    (void)A; (void)Hist;
    (*Count)++;
    *Sum += D;
    if (D > *Max)
        *Max = D;
}
static inline void JobTimestampGet(MW_ADAPTER *A, BOOLEAN *Held) { (void)A; *Held = TRUE; }
static inline void StopJobTimestamp(MW_ADAPTER *A) { A->RunningTimestamp = FALSE; }
static inline void StopOvTimestamp(MW_ADAPTER *A) { A->OvTimestamp = FALSE; }
void ChainEnded(MW_ADAPTER *A, ULONG Slot, ULONG64 StartTick, const MW_SUBMISSION *s, ULONG Flags, BOOLEAN ByPoll);
void JobEnded(MW_ADAPTER *A, ULONG Flags, BOOLEAN ByPoll);
void MwArmPoll(MW_ADAPTER *A);
void MwCancelVirtualBind(MW_ADAPTER *A);
void MwAbortVirtualRunning(MW_ADAPTER *A, ULONG As);
void MwCopyHoldAfterReset(MW_ADAPTER *A, BOOLEAN Adapter);
BOOLEAN MwCopyHoldAbort(MW_ADAPTER *A, ULONG *LastAborted);
static inline void TdrSnap(MW_ADAPTER *A) { (void)A; }
static inline void MwGpuClkResetFault(MW_ADAPTER *A) { (void)A; }
NTSTATUS MwQueueVirtual(MW_ADAPTER *A, MW_CONTEXT *Ctx, ULONG Fence,
                        const MW_COMMAND *Commands, UINT Count, BOOLEAN Rejected);
NTSTATUS MwSubmitCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *Arg);
NTSTATUS MwCopyNodeSubmit(MW_ADAPTER *A, ULONG Fence);
BOOLEAN MkGpuBringup(MK_GPU *Gpu);
static inline void MwDcClean(void *P, SIZE_T N) { (void)P; (void)N; }

/* wddm2x.c's counters */
static volatile LONG Processes, RootSets, VirtSubmits, VirtSubmits3d, CopySubmits, CopyFence, PagingRefused;
#ifndef MW_HOST_PROCESS_IMAGE
#define MW_HOST_PROCESS_IMAGE
static inline void *PsGetCurrentProcess(void) { return NULL; }
static inline char *PsGetProcessImageFileName(void *p) { (void)p; return NULL; }
#endif
