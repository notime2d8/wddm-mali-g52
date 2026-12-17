// SPDX-License-Identifier: GPL-2.0
/*
 * The "RK3576 GPU" performance counter set (PCW, kernel mode), for PDH
 * consumers: perfmon, typeperf, a tray monitor. One instance, "gpu0":
 *
 *   \RK3576 GPU(gpu0)\Temperature (C)   the hotter of TSADC 3 and 5, whole C
 *   \RK3576 GPU(gpu0)\Clock (MHz)       CRU_CLKSEL_CON165 now
 *   \RK3576 GPU(gpu0)\% busy            job chains on the GPU, per interval
 *   \RK3576 GPU(gpu0)\Throttled         1 while the guard holds 594 MHz
 *   \RK3576 GPU(gpu0)\Throttled reason  0 none, 1 thermal, 2 faults (thermal_calc.h)
 *   \RK3576 GPU(gpu0)\WDDM version      20 for 2.0, 13 for 1.3
 *   \RK3576 GPU(gpu0)\WDDM fallback reason  why 1.3 (wddm2plan.h MW2_REASON_*)
 *
 * The set is described in maliwddm.man; ctrpp turns it into
 * maliwddmCounters.h (the Register/Add/Unregister helpers used here) and
 * maliwddmCounters.rc (the names, in maliwddm.sys). docs/PERFDATA.md
 * section 6.
 *
 * Independent of the WDDM version (1.3 and 2.x alike) and of dxgkrnl's
 * performance queries. It costs nothing until a consumer collects: PCW
 * calls PcwCallback, at PASSIVE_LEVEL, only then, and the callback reads
 * two TSADC registers and one CRU register. A failed registration is
 * logged (PcwRegister in the trace) and changes nothing else.
 *
 * The callback runs on a consumer's thread, at any time, also while the
 * adapter stops. MwPcwAdapter, under MwPcwLock, is the one started
 * adapter: set at the end of a successful StartDevice, cleared before the
 * TSADC and CRU mappings go away (MwAdapterStop) and at RemoveDevice. With
 * no adapter, the set has no instance.
 *
 * The same busy time also goes to other kernel drivers through the callback
 * object \Callback\VitaGpuBusy (the RG Vita Pro's vitacpufreq scales the
 * GPU clock with it): the asker notifies with a VITA_GPU_BUSY, and the
 * routine registered here fills it in. Registered while an adapter is
 * started; ExUnregisterCallback waits for a call that is running.
 */
#include "maliwddm.h"
#include "wddm2.h"

/* The structure maliwddm.man names (struct GpuValues). */
typedef struct _MW_PCW_GPU_VALUES {
    ULONG TemperatureC;
    ULONG ClockMhz;
    ULONGLONG Busy100ns;
    ULONG Throttled;
    ULONG ThrottledReason;
    ULONG WddmVersion;
    ULONG WddmFallbackReason;
} MW_PCW_GPU_VALUES;

/*
 * The ctrpp helpers register with PCW_CURRENT_VERSION, which the 26100 WDK
 * makes PCW_VERSION_2 (build 20348 and later). Windows 10 19041's
 * PcwRegister takes only PCW_VERSION_1 and fails anything else with
 * STATUS_INVALID_PARAMETER_2 (PcwRegister = 0xc00000f0 in the trace on the
 * CM5-IO Windows 10 19045), so the counters never existed there. Ask for
 * the version the running kernel knows; Windows 11 keeps PCW_VERSION_2.
 */
static ULONG MwPcwVersion(void)
{
    return RtlIsNtDdiVersionAvailable(NTDDI_WIN10_FE) ? PCW_VERSION_2 : PCW_VERSION_1;
}
#undef PCW_CURRENT_VERSION
#define PCW_CURRENT_VERSION MwPcwVersion()

#pragma warning(push)
#pragma warning(disable: 4201 4214)
#include "maliwddmCounters.h"
#pragma warning(pop)

static FAST_MUTEX MwPcwLock;
static MW_ADAPTER *MwPcwAdapter;
static BOOLEAN MwPcwRegistered;
static NTSTATUS MwPcwStatus = STATUS_UNSUCCESSFUL;

static void Values(MW_ADAPTER *A, MW_PCW_GPU_VALUES *V)
{
    long mc = 0;
    int valid = MwGpuTempMilliC(A, &mc);
    /* Time a chain ran on either slot, counted once when both did
     * (JobSlotOverlap); with one chain at a time the sum of SlotTicks. */
    ULONG64 ticks = A->Busy.Busy;

    RtlZeroMemory(V, sizeof(*V));
    V->TemperatureC = (ULONG)MwPcwTempC(valid, mc);
    V->ClockMhz = (ULONG)MwPcwMhz(MwGpuClkHzNow(A));
    V->Busy100ns = MwPcwTicksTo100ns(ticks, A->PerfHz);
    V->ThrottledReason = A->ThermOn ? MwThrottleReason(&A->Therm) : MW_THROTTLE_NONE;
    V->Throttled = V->ThrottledReason != MW_THROTTLE_NONE ? 1u : 0u;
    /* 0x2000 -> 20, 0x1300 -> 13, 0x2400 -> 24. */
    V->WddmVersion = ((MwWddmVersion >> 12) & 0xF) * 10 + ((MwWddmVersion >> 8) & 0xF);
    V->WddmFallbackReason = MwWddmFallbackReason;
}

static NTSTATUS NTAPI PcwCallback(PCW_CALLBACK_TYPE Type, PPCW_CALLBACK_INFORMATION Info, PVOID Context)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"gpu0");
    MW_PCW_GPU_VALUES v;
    NTSTATUS st = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Context);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    ExAcquireFastMutex(&MwPcwLock);
    if (MwPcwAdapter != NULL) {
        if (Type == PcwCallbackEnumerateInstances) {
            st = MwAddRk3576Gpu(Info->EnumerateInstances.Buffer, &name, 0, NULL);
        } else if (Type == PcwCallbackCollectData) {
            Values(MwPcwAdapter, &v);
            st = MwAddRk3576Gpu(Info->CollectData.Buffer, &name, 0, &v);
        }
    }
    ExReleaseFastMutex(&MwPcwLock);
    return st;
}

/* What an asker passes as Argument1 of ExNotifyCallback (vitacpufreq's
 * driver.c has the same structure). */
typedef struct _VITA_GPU_BUSY {
    ULONG Version;          /* in: 1 */
    ULONG Valid;            /* out: 1 once filled in */
    ULONGLONG Busy100ns;    /* out: job chains on the GPU since the adapter started */
} VITA_GPU_BUSY;

static PCALLBACK_OBJECT MwBusyObject;
static PVOID MwBusyRegistration;

/* At the asker's IRQL (PASSIVE or DISPATCH). The busy ticks are written
 * at interrupt level; a 64-bit read is whole on ARM64. Never more than
 * the time that passed, also with two slots running (JobSlotOverlap). */
static VOID MwBusyCallback(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    MW_ADAPTER *a = Context;
    VITA_GPU_BUSY *q = Argument1;

    UNREFERENCED_PARAMETER(Argument2);
    if (a == NULL || q == NULL || q->Version != 1)
        return;
    q->Busy100ns = MwPcwTicksTo100ns(a->Busy.Busy, a->PerfHz);
    q->Valid = 1;
}

static void MwBusyAttach(MW_ADAPTER *A)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Callback\\VitaGpuBusy");
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    if (MwBusyRegistration != NULL)
        return;
    /* OBJ_PERMANENT: without it the name goes with ExCreateCallback's own
     * handle, and the other driver makes a second object (2758 did). */
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
    st = ExCreateCallback(&MwBusyObject, &oa, TRUE, TRUE);
    if (NT_SUCCESS(st)) {
        MwBusyRegistration = ExRegisterCallback(MwBusyObject, MwBusyCallback, A);
        if (MwBusyRegistration == NULL) {
            ObDereferenceObject(MwBusyObject);
            MwBusyObject = NULL;
            st = STATUS_UNSUCCESSFUL;
        }
    }
    MwLog(A, L"GpuBusyCallback", (ULONG)st);
}

static void MwBusyDetach(void)
{
    if (MwBusyRegistration != NULL) {
        ExUnregisterCallback(MwBusyRegistration);
        MwBusyRegistration = NULL;
        ObDereferenceObject(MwBusyObject);
        MwBusyObject = NULL;
    }
}

/* DriverEntry. */
void MwPcwInit(void)
{
    ExInitializeFastMutex(&MwPcwLock);
    MwPcwAdapter = NULL;
    MwPcwStatus = MwRegisterRk3576Gpu(PcwCallback, NULL);
    MwPcwRegistered = NT_SUCCESS(MwPcwStatus);
}

/* DriverUnload: after every adapter is gone. */
void MwPcwExit(void)
{
    if (MwPcwRegistered) {
        MwUnregisterRk3576Gpu();
        MwPcwRegistered = FALSE;
    }
}

/* The end of a successful StartDevice. */
void MwPcwAttach(MW_ADAPTER *A)
{
    MwLog(A, L"PcwRegister", (ULONG)MwPcwStatus);
    MwBusyAttach(A);
    if (!MwPcwRegistered)
        return;
    ExAcquireFastMutex(&MwPcwLock);
    MwPcwAdapter = A;
    ExReleaseFastMutex(&MwPcwLock);
}

/* Before the adapter's mappings go (MwAdapterStop) and at RemoveDevice.
 * Waits for a callback that is reading this adapter. */
void MwPcwDetach(MW_ADAPTER *A)
{
    MwBusyDetach();
    if (!MwPcwRegistered)
        return;
    ExAcquireFastMutex(&MwPcwLock);
    if (MwPcwAdapter == A)
        MwPcwAdapter = NULL;
    ExReleaseFastMutex(&MwPcwLock);
}
