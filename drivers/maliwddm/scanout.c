/* Scan-out of a primary by the display controller, in place of the copy
 * to the firmware framebuffer (docs/PERF.md, stage 2).
 *
 * The RK3576's VOP2 takes one address for the window it shows, and a
 * primary's pages are wherever VidMm found them. The VOP2 has an IOMMU of
 * its own (two instances, 0x27d07e00 and 0x27d07f00, "rockchip,iommu-v2"),
 * so a primary gets a fixed range of IO addresses and its pages are entered
 * there when VidMm maps it, from the same page list the Mali's MMU is
 * given. The firmware framebuffer is entered at its own physical address,
 * so the picture the VOP2 is already showing survives the moment
 * translation is switched on, and the bugcheck screen and a hand-back have
 * something to return to.
 *
 * A flip is then two writes: ESMART0's address, and the port's "config
 * done". The window's size, stride and format are the firmware's and are
 * the primary's too, or the primary is not scanned out and is copied.
 *
 * The VOP2's own registers are only ever written here. On this SoC reading
 * them back has cost the HDMI signal before (in the firmware). The IOMMU's
 * registers are read, as Linux reads them.
 *
 * It is on from the start unless the ScanOut setting (a DWORD in Device
 * Parameters) is 0; MW_ESCAPE_SCANOUT turns it on and off while running.
 * Until 2026-11-21 it was off unless the setting was 1, so every flip on
 * a board nobody had run "m5test scan 5" on was a CPU copy: about 25 ms a
 * frame on the TaishanPi 3M's 800x1280 panel.
 *
 * Rotation does not stop it. The source mode, and so every shared
 * primary, keeps the panel's own size at every rotation and DWM draws the
 * desktop already turned into it (display.c), so a 90 or 270 degree
 * desktop is scanned out like an unturned one. The VOP2 itself cannot
 * turn a picture by 90 or 270 degrees: on the RK3576 the Esmart windows
 * can only mirror vertically and the Cluster windows only mirror
 * (rk3576_vop_win_data in mainline rockchip_vop2_reg.c). Only a primary of
 * the turned size would need that, and it is copied (MwFlipDegrees).
 *
 * If the IOMMU reports a fault while a primary is shown, MwScanCheck puts
 * the window back on the framebuffer and flips are copied from then on.
 *
 * Smaller source modes (ScaledModes, docs/DISPLAY-MODES.md). The window
 * scales: committing a source mode smaller than the firmware's sets
 * Esmart0's size, position and scaler for it (MwScanScale, values from
 * scale.h) and from then on the window reads that size, from the top left
 * of the framebuffer or from a primary of that size. So both ways of
 * putting a frame on the screen keep working unchanged: a flip of a
 * primary of that size is the same two writes (three when its stride is
 * not the framebuffer's), and the copy puts the picture where it always
 * did, in the top left corner, which is now what the window stretches.
 * The mode back at the firmware's size, the device stopping or handing
 * the display back, and D3, put the firmware's window back
 * (MwScanNativeWindow). At HdmiHpd 3 none of this runs: hdmi.c sets real
 * modes there. */

#include "maliwddm.h"

#define VOP_PA                  0x27D00000u
#define VOP_SIZE                0x8000u
#define VOP_CFG_DONE            0x0000u
#define VOP_ESMART0_YRGB_MST    0x1814u
#define VOP_MMU0                0x7E00u
#define VOP_MMU1                0x7F00u

#define VMMU_DTE_ADDR            0x00
#define VMMU_STATUS              0x04
#define VMMU_COMMAND             0x08
#define VMMU_INT_MASK            0x1C
#define VMMU_AUTO_GATING         0x24
#define VMMU_STATUS_PAGING       0x1u
#define VMMU_STATUS_STALL        0x4u
#define VMMU_CMD_ENABLE_PAGING   0
#define VMMU_CMD_DISABLE_PAGING  1
#define VMMU_CMD_ENABLE_STALL    2
#define VMMU_CMD_DISABLE_STALL   3
#define VMMU_CMD_ZAP_CACHE       4
#define VMMU_CMD_PAGE_FAULT_DONE 5
#define VMMU_PAGE_FAULT_ADDR    0x0C
#define VMMU_STATUS_FAULT        0x2u

/* IO addresses. DRAM starts at 0x40000000 on the RK3576, so the firmware
 * framebuffer, entered at its physical address, cannot be down here. */
#define SCAN_IOVA_BASE          0x10000000u
#define SCAN_PT_SPAN            0x00400000u     /* one page table: 4 MB */
/* A slot is the framebuffer's size rounded up to whole page tables, so the
 * mode the firmware set decides it: 8 MB at 1920x1080, 16 at 2560x1440,
 * 36 at 3840x2160. Six of the largest end below 0x40000000. */
#define SCAN_SLOT_BYTES         (A->ScanSlotBytes)
#define SCAN_SLOT_PAGES         (SCAN_SLOT_BYTES >> PAGE_SHIFT)
#define SCAN_TABLES             (A->ScanTablesTotal)
#define SCAN_SLOT_MAX           0x04000000u     /* 64 MB */

static __inline void W(MW_ADAPTER *A, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(A->VopVa + Off), V);
}

static __inline ULONG R(MW_ADAPTER *A, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(A->VopVa + Off));
}

/* The v2 entry: bits 31:12 of the address in place, 35:32 in 11:8, 39:36
 * in 7:4 (rk_mk_dte_v2 in Linux). */
static ULONG Entry(ULONG64 Pa, ULONG Flags)
{
    return (ULONG)(Pa & 0xFFFFF000u) | (ULONG)((Pa >> 32) & 0xF) << 8 | (ULONG)((Pa >> 36) & 0xF) << 4 | Flags;
}

static PULONG Table(MW_ADAPTER *A, ULONG Index)
{
    return (PULONG)((PUCHAR)A->ScanTables + (SIZE_T)Index * PAGE_SIZE);
}

/* The page table for an IO address, entered in the directory on first use. */
static PULONG TableFor(MW_ADAPTER *A, ULONG Iova)
{
    PULONG dt = Table(A, 0);
    ULONG d = Iova >> 22;

    if ((dt[d] & 1) == 0) {
        if (A->ScanTablesUsed >= SCAN_TABLES)
            return NULL;
        dt[d] = Entry((ULONG64)A->ScanTablesPa.QuadPart + (ULONG64)A->ScanTablesUsed * PAGE_SIZE, 1);
        A->ScanTablesUsed++;
    }
    return (PULONG)((PUCHAR)A->ScanTables +
                    (SIZE_T)(((ULONG64)(dt[d] & 0xFFFFF000u) - (ULONG64)A->ScanTablesPa.QuadPart)));
}

static BOOLEAN Enter(MW_ADAPTER *A, ULONG Iova, ULONG64 Pa)
{
    PULONG pt = TableFor(A, Iova);

    if (pt == NULL)
        return FALSE;
    pt[(Iova >> 12) & 0x3FF] = Entry(Pa, 0x2 | 0x1);    /* readable, valid */
    return TRUE;
}

static void Zap(MW_ADAPTER *A)
{
    KeMemoryBarrier();
    if (A->ScanPaging) {
        W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
        W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
    }
}

static BOOLEAN WaitStatus(MW_ADAPTER *A, ULONG Mask, ULONG Want)
{
    for (int i = 0; i < 200; i++) {
        if ((R(A, VOP_MMU0 + VMMU_STATUS) & Mask) == Want && (R(A, VOP_MMU1 + VMMU_STATUS) & Mask) == Want)
            return TRUE;
        KeStallExecutionProcessor(50);
    }
    return FALSE;
}

/* A register of the Esmart window source 0 is shown through, by its offset
 * in the window (MW_ESMART_VIR ...): Esmart0's as ever, Esmart1's when the
 * firmware lit the panel through it (PanelHome). */
static __inline ULONG Win0Reg(const MW_ADAPTER *A, ULONG Off)
{
    return A->Win0Mst - MW_ESMART_YRGB_MST + Off;
}

/* Which port the firmware lit the panel on (dual_calc.h MwPanelHomeOf),
 * decided once per start: from the PanelPort setting when it is 0, 1 or 2,
 * else from MIPI0_IF_CTRL, read once through Vop (the VOP2 at 0x27D00000,
 * mapped by the caller). 0 on a boot without a panel, without a mapping,
 * and for a panel on VP0. Trace: Panel_IfCtrl, Panel_Home, Panel_HomeFrom
 * (0 no panel, 1 the register, 2 the setting). PASSIVE_LEVEL. */
ULONG MwPanelHomeDetect(MW_ADAPTER *A, PUCHAR Vop)
{
    ULONG set, from = 0;

    if (A->PanelHomeKnown)
        return A->PanelHome;
    A->PanelHome = 0;
    A->PanelIfCtrl = 0;
    if (!MwBacklightPresent(A)) {
        A->PanelHomeKnown = TRUE;
        MwLog(A, L"Panel_HomeFrom", 0);
        return 0;
    }
    set = MwSetting(A, L"PanelPort", 0xFFFFFFFFu);
    if (set <= 2) {
        A->PanelHome = set;
        from = 2;
    } else if (Vop != NULL) {
        A->PanelIfCtrl = READ_REGISTER_ULONG((PULONG)(Vop + 0x180));
        A->PanelHome = MwPanelHomeOf(A->PanelIfCtrl);
        from = 1;
    } else {
        return 0;               /* not decided: a later call with a mapping decides */
    }
    A->PanelHomeKnown = TRUE;
    MwLog(A, L"Panel_IfCtrl", A->PanelIfCtrl);
    MwLog(A, L"Panel_Home", A->PanelHome);
    MwLog(A, L"Panel_HomeFrom", from);
    return A->PanelHome;
}

/* Tables only; no register is touched. PASSIVE_LEVEL, after the
 * framebuffer is known. */
void MwScanStart(MW_ADAPTER *A)
{
    PHYSICAL_ADDRESS lo = {0}, hi, vop;
    ULONG64 fb = (ULONG64)A->Fb.PhysicAddress.QuadPart;
    ULONG64 res = A->Hdmi.ResVa != NULL ? (ULONG64)A->Hdmi.ResPa.QuadPart : 0;
    /* UsbcDp: DP's own framebuffer, entered the same way (hpd.c MwHpdReserve). */
    ULONG64 dpr = A->Hdmi.Dp.ResVa != NULL ? (ULONG64)A->Hdmi.Dp.ResPa.QuadPart : 0;
    SIZE_T dprBytes = A->Hdmi.Dp.ResBytes;
    SIZE_T n;

    A->ScanReady = FALSE;
    A->Win0Mst = VOP_ESMART0_YRGB_MST;
    A->Win0Cfg = 0x00018001;
    /* HdmiExtend: room for both sources' primaries (DWM keeps three or so
     * per source). Without it the six there always were. TripleDisplay
     * with UsbcDp: room for a third source's. */
    A->ScanSlotCount = (A->Hdmi.ExtendSetting || A->Hdmi.Dp.Setting) && A->Hdmi.Level >= 3 ? MW_SCAN_SLOTS_DUAL
                                                                                             : MW_SCAN_SLOTS;
    if (A->Hdmi.TripleSetting && A->Hdmi.Dp.Setting && A->Hdmi.Level >= 3)
        A->ScanSlotCount = MW_SCAN_SLOTS_MAX;
    if (A->FbVa == NULL || A->FbSize == 0 || fb < 0x40000000ull || fb + A->FbSize > 0x100000000ull)
        return;
    if (res != 0 && (res < 0x40000000ull || res + A->Hdmi.ResBytes > 0x100000000ull))
        res = 0;
    if (dpr != 0 && (dpr < 0x40000000ull || dpr + dprBytes > 0x100000000ull))
        dpr = 0;
    A->ScanSlotBytes = (ULONG)((A->FbSize + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
    /* HdmiHpd level 3 (hpd.c): the driver's own framebuffer is entered at its
     * address like the firmware's, and a slot must hold a primary of its
     * size. Without it (res 0) this is what it always was. */
    if (res != 0) {
        ULONG r = (ULONG)((A->Hdmi.ResBytes + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
        if (r > A->ScanSlotBytes)
            A->ScanSlotBytes = r;
    }
    if (dpr != 0) {
        ULONG r = (ULONG)((dprBytes + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
        if (r > A->ScanSlotBytes)
            A->ScanSlotBytes = r;
    }
    if (A->ScanSlotBytes > SCAN_SLOT_MAX)
        return;
    /* DirectFlip: slots after the primaries' for MW_ALLOC_SCANOUT surfaces,
     * as many as end below 0x40000000 (DRAM), at most MW_SCAN_SLOTS_DFLIP. */
    A->ScanDfSlots = 0;
    if (MwDirectFlipOn(A)) {
        ULONG fit = (0x40000000u - SCAN_IOVA_BASE) / A->ScanSlotBytes;
        if (fit > A->ScanSlotCount)
            A->ScanDfSlots = min(fit - A->ScanSlotCount, (ULONG)MW_SCAN_SLOTS_DFLIP);
    }
    A->ScanTablesTotal = 1 + (ULONG)(((fb + A->FbSize - 1) >> 22) - (fb >> 22) + 1) +
                         (A->ScanSlotCount + A->ScanDfSlots) * (A->ScanSlotBytes / SCAN_PT_SPAN);
    if (res != 0)
        A->ScanTablesTotal += (ULONG)(((res + A->Hdmi.ResBytes - 1) >> 22) - (res >> 22) + 1);
    if (dpr != 0)
        A->ScanTablesTotal += (ULONG)(((dpr + dprBytes - 1) >> 22) - (dpr >> 22) + 1);
    hi.QuadPart = 0xFFFFFFFFll;
    n = (SIZE_T)SCAN_TABLES * PAGE_SIZE;
    A->ScanTables = MmAllocateContiguousMemorySpecifyCache(n, lo, hi, lo, MmNonCached);
    if (A->ScanTables == NULL)
        return;
    RtlZeroMemory(A->ScanTables, n);
    A->ScanTablesPa = MmGetPhysicalAddress(A->ScanTables);
    A->ScanTablesUsed = 1;                      /* the directory */
    for (ULONG64 p = fb & ~0xFFFull; p < fb + A->FbSize; p += PAGE_SIZE)
        if (!Enter(A, (ULONG)p, p))
            goto fail;
    for (ULONG64 p = res; res != 0 && p < res + A->Hdmi.ResBytes; p += PAGE_SIZE)
        if (!Enter(A, (ULONG)p, p))
            goto fail;
    for (ULONG64 p = dpr; dpr != 0 && p < dpr + dprBytes; p += PAGE_SIZE)
        if (!Enter(A, (ULONG)p, p))
            goto fail;
    vop.QuadPart = VOP_PA;
    A->VopVa = (PUCHAR)MmMapIoSpaceEx(vop, VOP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (A->VopVa == NULL)
        goto fail;
    for (int i = 0; i < (int)ARRAYSIZE(A->ScanSlot); i++)
        A->ScanSlot[i] = NULL;
    /* Source 0's window: the one the firmware's picture is in. Esmart0 on
     * VP0 unless the firmware lit the panel on VP1 or VP2 (Esmart1 then:
     * flips written to Esmart0 would never reach the panel). */
    {
        MW_DUAL_WIN win;
        MwSingleWin(FALSE, MwPanelHomeDetect(A, A->VopVa), &win);
        A->Win0Mst = win.Mst;
        A->Win0Cfg = win.CfgDone;
        MwLog(A, L"Scan_Win0", win.Esmart << 4 | win.Vp);
    }
    /* Windows an earlier instance of this driver left on its own buffers
     * (a DisplayPort or second HDMI picture, when the driver was replaced
     * without a restart): off before translation can come on, or their
     * reads fault and stall the VOP2. Scan_Leftover: one bit per Esmart. */
    {
        ULONG left = 0;
        for (ULONG e = 0; e < 4; e++) {
            ULONG b = MW_ESMART_BASE(e);
            if (MwWinLeftover(R(A, b + MW_ESMART_REGION0_CTRL), R(A, b + MW_ESMART_YRGB_MST), fb, A->FbSize)) {
                MW_REGW en = MwEsmartEnable(e, FALSE);
                W(A, en.Off, en.Val);
                left |= 1u << e;
            }
        }
        if (left != 0)
            W(A, VOP_CFG_DONE, MwCfgDone(0) | MwCfgDone(1) | MwCfgDone(2));
        MwLog(A, L"Scan_Leftover", left);
    }
    A->ScanReady = TRUE;
    A->Scaled = FALSE;
    A->WinVir = A->Fb.Pitch / 4;
    MwLog(A, L"ScanSlotBytes", A->ScanSlotBytes);
    /* On from the start unless the setting says 0 (m5test scan 4, or
     * reg add ... /v ScanOut /d 0). */
    A->ScanSetting = MwSetting(A, L"ScanOut", 1) != 0;
    MwLog(A, L"ScanOutSetting", A->ScanSetting);
    /* Off unless set: after a fault every flip is copied, as before. */
    A->ScanRetrySec = MwScanRetrySec(MwSetting(A, L"ScanFaultRetry", 0));
    A->ScanRetries = A->ScanRetriesLogged = 0;
    A->ScanAutoOffLogged = A->ScanAutoOff;
    InterlockedExchange(&A->ScanRetryArmed, 0);
    MwLog(A, L"ScanFaultRetry", A->ScanRetrySec);
    if (A->ScanSetting) {
        MW_ESCAPE_SCANOUT_DATA d = {0};
        d.Mode = 1;
        MwScanSet(A, &d);
        MwLog(A, L"ScanOutAtStart", d.Status);
    }
    return;
fail:
    MmFreeContiguousMemory(A->ScanTables);
    A->ScanTables = NULL;
}

/* DirectFlip: the DirectFlip setting (on unless it is 0; on by default
 * since December 10, 2026, after 2803 passed on the 4K TV), read once, and with it
 * DirectFlipParts. The first call is at PASSIVE_LEVEL (DriverCaps,
 * MwScanStart); later ones only read the copy. Trace DirectFlipAtStart:
 * bit 0 the setting, bits 4-5 the parts in force. */
BOOLEAN MwDirectFlipOn(MW_ADAPTER *A)
{
    if (!A->DirectFlipRead) {
        A->DirectFlip = MwSetting(A, L"DirectFlip", 1) != 0;
        A->DirectFlipParts = A->DirectFlip ? (MwSetting(A, L"DirectFlipParts", 3) & 3) : 0;
        A->DfCopyMs = A->DirectFlip ? MwDfCopyMs(MwSetting(A, L"DirectFlipCopyMs", MW_DF_COPY_MS_DEFAULT)) : 0;
        A->DirectFlipRead = TRUE;
        MwLog(A, L"DirectFlipAtStart", (A->DirectFlip ? 1u : 0u) | A->DirectFlipParts << 4);
        if (A->DirectFlip)
            MwLog(A, L"DirectFlipCopyMs", A->DfCopyMs);
    }
    return A->DirectFlip;
}

/* DirectFlip on, and this part of it told to dxgkrnl (DirectFlipParts). */
BOOLEAN MwDirectFlipPart(MW_ADAPTER *A, ULONG Part)
{
    return MwDirectFlipOn(A) && (A->DirectFlipParts & Part) != 0;
}

/* An RGBA surface (an application's buffer that DWM flips to directly;
 * every primary is BGRA) is shown with the window's RB_SWAP bit, REGION0_CTRL
 * bit 14 (rockchip_vop2_reg.c VOP2_WIN_RB_SWAP), in the same commit as its
 * address. The register is read and written only while a window has the
 * bit or is to get it: a flip of a BGRA primary to an unswapped window
 * writes nothing, as before. Any IRQL. */
#define MW_ESMART_RB_SWAP       (1u << 14)

static BOOLEAN IsRgba(const MW_ALLOCATION *P)
{
    return P != NULL && (P->Format == D3DDDIFMT_A8B8G8R8 || P->Format == D3DDDIFMT_X8B8G8R8);
}

static void WinRbSwap(MW_ADAPTER *A, ULONG Mst, BOOLEAN Want)
{
    ULONG ctrl, v, nv;
    LONG bit;

    if (Mst < 0x1800u || Mst >= 0x2000u)
        return;
    bit = 1L << ((Mst - 0x1800u) >> 9);
    if (!Want && !(A->RbSwapMask & bit))
        return;
    ctrl = Mst - MW_ESMART_YRGB_MST + MW_ESMART_REGION0_CTRL;
    v = R(A, ctrl);
    nv = Want ? v | MW_ESMART_RB_SWAP : v & ~MW_ESMART_RB_SWAP;
    if (nv != v)
        W(A, ctrl, nv);
    if (Want)
        InterlockedOr(&A->RbSwapMask, bit);
    else
        InterlockedAnd(&A->RbSwapMask, ~bit);
}

/* The window Mst is of has a padded primary's VIR: the one it had before,
 * in the same commit as the address that follows. Any IRQL. */
static void PadVirHome(MW_ADAPTER *A, ULONG Mst)
{
    if (!A->PadVir || Mst != A->PadVirMst)
        return;
    W(A, Mst - MW_ESMART_YRGB_MST + MW_ESMART_VIR, A->PadVirHome);
    A->PadVir = FALSE;
}

/* Back to the firmware framebuffer. Any IRQL. */
void MwScanToFb(MW_ADAPTER *A)
{
    if (!A->ScanReady || !A->ScanShowing || A->Hdmi.Busy || A->Hdmi.Hold)
        return;
    if (!A->Hdmi.Switch && A->WinVir != A->Fb.Pitch / 4) {
        A->WinVir = A->Fb.Pitch / 4;
        W(A, Win0Reg(A, MW_ESMART_VIR), A->WinVir);
    }
    PadVirHome(A, A->Win0Mst);
    WinRbSwap(A, A->Win0Mst, FALSE);
    /* Source 0's window: Esmart0 on VP0 unless HdmiExtend has the panel,
     * source 0's, on VP2. */
    W(A, A->Win0Mst, A->Fb.PhysicAddress.LowPart);
    W(A, VOP_CFG_DONE, A->Win0Cfg);
    A->ScanShowing = FALSE;
    A->WinAllocPrev = A->WinAlloc;
    A->WinAlloc = NULL;
    A->ScanToFbs++;
    if (A->Hdmi.Switch)
        MwHpdBlackEvent(A, 0x20 | A->Hdmi.ToFbFrom);    /* window off a primary, onto A->Fb */
}

/* Would a flip to this allocation be scanned out? Not if the driver has to
 * turn it (MwFlipDegrees): the window cannot rotate, and the copy does. */
ULONG MwScanWhy(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    if (!A->ScanOn || !A->ScanPaging)
        return MW_SCAN_WHY_OFF;
    if (P == NULL || P->ScanIova == 0 || !P->Mapped)
        return MW_SCAN_WHY_NOT_MAPPED;
    if (MwFlipDegrees(A, P) != 0)
        return MW_SCAN_WHY_ROTATED;
    /* The committed size; the pitch may be padded (MwScanPitchOk). */
    if (A->Hdmi.Switch && (P->Width != A->Fb.Width || P->Height != A->Fb.Height ||
                           (P->Pitch != A->Fb.Pitch && !MwScanPitchOk(P->Width, P->Pitch))))
        return MW_SCAN_WHY_SIZE;
    /* Smaller source modes: only a primary of the size the window reads
     * now. Without them only primaries of the firmware's size are entered
     * (MwScanMap), which is the same condition. */
    if (!A->Hdmi.Switch && A->ScaledModes && (P->Width != MwScrW(A) || P->Height != MwScrH(A)))
        return MW_SCAN_WHY_SIZE;
    return 0;
}

BOOLEAN MwScanUsable(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    return MwScanWhy(A, P) == 0;
}

/* Acknowledge a pending page fault on either IOMMU instance, as MwScanSet
 * does. TRUE if there was one; *Addr its address. Any IRQL. */
static BOOLEAN AckFaults(MW_ADAPTER *A, ULONG *Addr)
{
    BOOLEAN fault = FALSE;

    for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
        if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
            fault = TRUE;
            *Addr = R(A, m + VMMU_PAGE_FAULT_ADDR);
            W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
            W(A, m + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
        }
    return fault;
}

/* From the vsync DPC, every few vsyncs: an IOMMU fault while a primary is
 * shown means the window reads pages that are not entered, and the
 * display stalls on every one of them. The window goes back to the
 * framebuffer, which is always entered, the faults are acknowledged as
 * MwScanSet does, and flips are copied until scan-out is turned on again.
 * Only the IOMMU's registers are read. Any IRQL. */
void MwScanCheck(MW_ADAPTER *A)
{
    BOOLEAN fault = FALSE;
    ULONG addr = 0;

    if (!A->ScanReady || !A->ScanPaging)
        return;
    if (!A->ScanOn) {
        /* Flips are copied, yet translation is on: a fault now is some
         * window on memory that is not entered. It is acknowledged so the
         * VOP2 is never left stalled, and counted. */
        if (AckFaults(A, &addr)) {
            A->ScanFaults++;
            A->ScanFaultAddr = addr;
            /* ScanFaultRetry waits for a quiet spell from here. */
            InterlockedExchange64(&A->ScanFaultTick, (LONG64)KeQueryInterruptTime());
        }
        return;
    }
    for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
        if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
            fault = TRUE;
            addr = R(A, m + VMMU_PAGE_FAULT_ADDR);
        }
    if (!fault)
        return;
    InterlockedExchange(&A->ScanOn, 0);
    A->Hdmi.ToFbFrom = 5;
    MwScanToFb(A);
    MwScan2ToFb(A);
    /* The rest of the frame being read can fault again before the window
     * moves: acknowledge for a little while, about a millisecond. */
    for (int i = 0; i < 64; i++) {
        for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
            if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
                W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
                W(A, m + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
            }
        KeStallExecutionProcessor(20);
    }
    A->ScanFaults++;
    A->ScanFaultAddr = addr;
    A->ScanAutoOff++;
    /* For ScanFaultRetry (MwScanRetry): this turn-off was the check's own. */
    InterlockedExchange64(&A->ScanFaultTick, (LONG64)KeQueryInterruptTime());
    InterlockedExchange(&A->ScanRetryArmed, 1);
}

/* ScanFaultRetry: scan-out on again after a fault turned it off, once no
 * fault has been acknowledged for the setting's seconds (dual_calc.h
 * MwScanRetryDue). Translation stayed on through the turn-off, so setting
 * ScanOn is all MwScanSet's mode 1 would do; the next flip is scanned out.
 * If the cause is still there MwScanCheck turns it off again within eight
 * vsyncs, and after MW_SCAN_RETRY_TRIES it stays off for the start. Also
 * writes Scan_AutoOff, Scan_FaultAddr and Scan_Retries to the registry
 * when they change, which nothing at the vsync's level can. From the copy
 * thread after each copy, at PASSIVE_LEVEL with no lock held: it runs
 * exactly while flips are being copied. */
void MwScanRetry(MW_ADAPTER *A)
{
    ULONG off = A->ScanAutoOff;

    if (!A->ScanReady)
        return;
    if (off != A->ScanAutoOffLogged) {
        A->ScanAutoOffLogged = off;
        MwLog(A, L"Scan_AutoOff", off);
        MwLog(A, L"Scan_FaultAddr", A->ScanFaultAddr);
    }
    if (A->ScanOn || !MwScanRetryDue(A->ScanRetrySec, A->ScanRetries, A->ScanRetryArmed != 0,
                                     KeQueryInterruptTime(), (ULONG64)A->ScanFaultTick))
        return;
    /* Under MmuLock, as MwScanSet: a switch by hand meanwhile wins. */
    ExAcquireFastMutex(&A->MmuLock);
    if (A->ScanRetryArmed && !A->ScanOn && A->ScanPaging) {
        InterlockedExchange(&A->ScanRetryArmed, 0);
        A->ScanRetries++;
        InterlockedExchange(&A->ScanOn, 1);
    }
    ExReleaseFastMutex(&A->MmuLock);
    if (A->ScanRetries != A->ScanRetriesLogged) {
        A->ScanRetriesLogged = A->ScanRetries;
        MwLog(A, L"Scan_Retries", A->ScanRetries);
    }
}

/* An IOMMU instance's status (0 or 1), and its last page fault address;
 * read as MwScanCheck reads them. 0xFFFFFFFF without scan-out set up. For
 * the HDMI hot-plug trace (hpd.c). Any IRQL. */
ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    ULONG m = Which ? VOP_MMU1 : VOP_MMU0;

    *FaultAddr = 0;
    if (!A->ScanReady || A->VopVa == NULL)
        return 0xFFFFFFFFu;
    *FaultAddr = R(A, m + VMMU_PAGE_FAULT_ADDR);
    return R(A, m + VMMU_STATUS);
}

/* The adapter leaving D0 (shutdown, restart, sleep): the window on the
 * framebuffer and translation off, so that whatever runs next finds the
 * VOP2 reading physical addresses again; back on when it returns to D0 if
 * it was on. PASSIVE_LEVEL. */
void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    MW_ESCAPE_SCANOUT_DATA d = {0};

    if (!A->ScanReady)
        return;
    if (!On) {
        /* A smaller source mode: the firmware's window while in D3, the
         * scaled one back at D0. */
        A->SclResume = A->Scaled;
        MwScanNativeWindow(A);
        if (A->ScanOn || A->ScanPaging) {
            A->ScanResume = A->ScanOn != 0;
            d.Mode = 2;
            MwScanSet(A, &d);
        }
    } else {
        if (A->SclResume) {
            A->SclResume = FALSE;
            (void)MwScanScale(A, A->ScrW, A->ScrH, A->ScrHow);
        }
        if (A->ScanResume) {
            A->ScanResume = FALSE;
            d.Mode = 1;
            MwScanSet(A, &d);
        }
    }
}

/* A flip: point the window at the primary. Called at the level
 * SetVidPnSourceAddress is. */
BOOLEAN MwScanFlip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    if (!MwScanUsable(A, P) || A->Hdmi.Busy || A->Hdmi.Hold)
        return FALSE;
    /* A primary of a smaller source mode has a stride of its own. One of
     * the firmware's size has the framebuffer's, and nothing is written. */
    if (!A->Hdmi.Switch) {
        ULONG vir = (P->Pitch ? P->Pitch : P->Width * 4) / 4;
        if (vir != A->WinVir) {
            A->WinVir = vir;
            W(A, Win0Reg(A, MW_ESMART_VIR), vir);
        }
        if (A->Scaled)
            A->SclFlips++;
    } else if (P->Pitch != A->Fb.Pitch) {
        /* A padded primary: the window's VIR is its pitch, in the same
         * commit as its address. What VIR was is kept for the way back. */
        if (!A->PadVir || A->PadVirMst != A->Win0Mst) {
            A->PadVirHome = R(A, Win0Reg(A, MW_ESMART_VIR));
            A->PadVirMst = A->Win0Mst;
            A->PadVir = TRUE;
        }
        W(A, Win0Reg(A, MW_ESMART_VIR), P->Pitch / 4);
        A->PadVirFlips++;
    } else {
        PadVirHome(A, A->Win0Mst);
    }
    WinRbSwap(A, A->Win0Mst, IsRgba(P));
    if (IsRgba(P))
        A->DfRgbaFlips++;
    W(A, A->Win0Mst, P->ScanIova);
    W(A, VOP_CFG_DONE, A->Win0Cfg);
    A->ScanShowing = TRUE;
    if (A->WinAlloc != P) {
        A->WinAllocPrev = A->WinAlloc;
        A->WinAlloc = P;
    }
    A->ScanFlips++;
    return TRUE;
}

/* ---- HdmiExtend: source 1 (hpd.c has its state, dual_calc.h the windows) ----
 *
 * The same two writes as a flip of source 0, to the window source 1 is
 * shown through: Esmart0 on VP0 when it is HDMI's, Esmart1 on VP2 when it
 * is the panel's. A primary is scanned out only at the size and stride of
 * source 1's framebuffer, which is its committed mode. TripleDisplay's
 * source 2 is the same thing with its own state (S). */
ULONG MwScan2Why(MW_ADAPTER *A, const MW_SRC2 *S, MW_ALLOCATION *P)
{
    if (!A->ScanOn || !A->ScanPaging || S->WinMst == 0)
        return MW_SCAN_WHY_OFF;
    if (P == NULL || P->ScanIova == 0 || !P->Mapped)
        return MW_SCAN_WHY_NOT_MAPPED;
    if (P->Width != S->FbW || P->Height != S->FbH || P->Pitch != S->FbPitch)
        return MW_SCAN_WHY_SIZE;
    return 0;
}

/* At the level SetVidPnSourceAddress is. */
BOOLEAN MwScan2Flip(MW_ADAPTER *A, MW_SRC2 *S, MW_ALLOCATION *P)
{
    if (MwScan2Why(A, S, P) != 0 || A->Hdmi.Busy || A->Hdmi.Hold)
        return FALSE;
    WinRbSwap(A, S->WinMst, IsRgba(P));
    if (IsRgba(P))
        A->DfRgbaFlips++;
    W(A, S->WinMst, P->ScanIova);
    W(A, VOP_CFG_DONE, S->WinCfg);
    S->Showing = TRUE;
    if (S->WinAlloc != P) {
        S->WinAllocPrev = S->WinAlloc;
        S->WinAlloc = P;
    }
    S->ScanFlips++;
    return TRUE;
}

/* Source 1's or 2's window back on its framebuffer. Any IRQL. */
void MwScanSrcToFb(MW_ADAPTER *A, MW_SRC2 *S)
{
    if (!A->Hdmi.Extend || !A->ScanReady || !S->Showing || S->WinMst == 0 || A->Hdmi.Busy || A->Hdmi.Hold)
        return;
    WinRbSwap(A, S->WinMst, FALSE);
    W(A, S->WinMst, S->FbPa.LowPart);
    W(A, VOP_CFG_DONE, S->WinCfg);
    S->Showing = FALSE;
    S->WinAllocPrev = S->WinAlloc;
    S->WinAlloc = NULL;
    S->ToFbs++;
}

/* Both of them. Source 2 never shows anything without TripleDisplay. */
void MwScan2ToFb(MW_ADAPTER *A)
{
    MwScanSrcToFb(A, &A->Hdmi.S2);
    MwScanSrcToFb(A, &A->Hdmi.S3);
}

/* A window onto a framebuffer whatever it showed, for a commit that has
 * just given a source its target (hpd.c). PASSIVE_LEVEL, flips held off. */
void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa)
{
    if (A->VopVa == NULL || Mst == 0)
        return;
    PadVirHome(A, Mst);
    WinRbSwap(A, Mst, FALSE);
    W(A, Mst, Pa);
    W(A, VOP_CFG_DONE, Cfg);
}

/* A primary of one of the smaller source modes, with a stride Esmart0 can
 * take (whole 32-bit words, VIR is 16 bits of them). */
static BOOLEAN ScaledPrimary(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    ULONG pitch = P->Pitch ? P->Pitch : P->Width * 4;

    if (!A->ScaledModes || P->Width == 0 || P->Height == 0 || (pitch & 3) || pitch < P->Width * 4 ||
        pitch / 4 > 0xFFFF)
        return FALSE;
    for (ULONG i = 1; i < A->ModeCount; i++)
        if (A->Modes[i].W == P->Width && A->Modes[i].H == P->Height)
            return TRUE;
    return FALSE;
}

/* Esmart0's size, position and scaler, and the window onto the
 * framebuffer, in one commit. */
static void WriteWindow(MW_ADAPTER *A, const MW_SCL_WIN *Win)
{
    A->WinVir = A->Fb.Pitch / 4;
    W(A, Win0Reg(A, MW_ESMART_VIR), A->WinVir);
    W(A, A->Win0Mst, A->Fb.PhysicAddress.LowPart);
    W(A, Win0Reg(A, MW_ESMART_ACT_INFO), Win->ActInfo);
    W(A, Win0Reg(A, MW_ESMART_DSP_INFO), Win->DspInfo);
    W(A, Win0Reg(A, MW_ESMART_DSP_ST), Win->DspSt);
    W(A, Win0Reg(A, MW_ESMART_SCL_FACTOR), Win->SclFactor);
    W(A, Win0Reg(A, MW_ESMART_SCL_CTRL), Win->SclCtrl);
    W(A, VOP_CFG_DONE, A->Win0Cfg);
    A->ScanShowing = FALSE;
    A->WinAllocPrev = A->WinAlloc;
    A->WinAlloc = NULL;
}

/* The window for the source mode just committed (display.c): Width x Height shown
 * with scaling How (MW_SCL_*) on the firmware's timing. The framebuffer is
 * cleared first: until the next flip or copy the window shows its top
 * left corner. The firmware's size when the window was never changed
 * writes nothing at all. FALSE if the window cannot show it (no scan-out
 * set up, HdmiHpd 3, a size scale.h refuses). PASSIVE_LEVEL, from
 * CommitVidPn, UpdateActiveVidPnPresentPath and D0. */
BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How)
{
    BOOLEAN native = Width == A->Fb.Width && Height == A->Fb.Height;
    MW_SCL_WIN win;

    if (native)
        How = MW_SCL_IDENTITY;
    if (!A->ScanReady || A->VopVa == NULL || A->Hdmi.Switch)
        return native;
    if (native && !A->Scaled)
        return TRUE;
    if (!native && A->Scaled && Width == A->ScrW && Height == A->ScrH && How == A->ScrHow)
        return TRUE;
    if (!MwSclWindow(Width, Height, A->Fb.Width, A->Fb.Height, How, &win)) {
        MwLog(A, L"Fail_ScanScale", Width << 16 | (Height & 0xFFFF));
        return FALSE;
    }
    /* Under CopyLock: the copy thread is not writing the framebuffer, or
     * reading a primary of the old size, while the window changes. */
    ExAcquireFastMutex(&A->CopyLock);
    if (A->FbVa != NULL)
        RtlZeroMemory(A->FbVa, A->FbSize);
    A->ScrW = Width;
    A->ScrH = Height;
    A->ScrHow = How;
    KeMemoryBarrier();
    A->Scaled = !native;
    WriteWindow(A, &win);
    A->SclApplied++;
    ExReleaseFastMutex(&A->CopyLock);
    MwLog(A, L"Scl_Src", Width << 16 | (Height & 0xFFFF));
    MwLog(A, L"Scl_How", How);
    MwLog(A, L"Scl_Dst", win.W << 16 | (win.H & 0xFFFF));
    MwLog(A, L"Scl_DstSt", win.DspSt);
    MwLog(A, L"Scl_Factor", win.SclFactor);
    MwLog(A, L"Scl_Ctrl", win.SclCtrl);
    MwLog(A, L"Scl_Applied", A->SclApplied);
    return TRUE;
}

/* The firmware's window again, onto the framebuffer: for whatever shows
 * the framebuffer next at its own size (Basic Display after a hand-back,
 * the firmware after a restart). ScrW, ScrH and ScrHow are kept for D0.
 * Nothing if the window was never changed. PASSIVE_LEVEL. */
void MwScanNativeWindow(MW_ADAPTER *A)
{
    MW_SCL_WIN win;

    if (!A->ScanReady || A->VopVa == NULL || A->Hdmi.Switch || !A->Scaled)
        return;
    if (!MwSclWindow(A->Fb.Width, A->Fb.Height, A->Fb.Width, A->Fb.Height, MW_SCL_IDENTITY, &win))
        return;
    A->Scaled = FALSE;
    WriteWindow(A, &win);
    MwLog(A, L"Scl_Native", A->SclApplied);
}

/* DirectFlip: an application's buffer the UMD laid out for scan-out
 * (MW_ALLOC_SCANOUT, never a primary), with DirectFlip slots for it. Any
 * IRQL. */
BOOLEAN MwDfSurface(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    return P != NULL && !(P->Flags & MW_ALLOC_PRIMARY) && (P->Flags & MW_ALLOC_SCANOUT) && A->ScanDfSlots != 0;
}

/* DirectFlip: a buffer of the size of a screen shown now (dflip_calc.h
 * MwDfEagerSize): source 0's, and HdmiExtend's or TripleDisplay's others. */
static BOOLEAN DfScreenSize(MW_ADAPTER *A, const MW_ALLOCATION *P)
{
    unsigned w[3], h[3];

    w[0] = A->Hdmi.Switch ? A->Fb.Width : MwScrW(A);
    h[0] = A->Hdmi.Switch ? A->Fb.Height : MwScrH(A);
    w[1] = A->Hdmi.S2.Active ? A->Hdmi.S2.FbW : 0;
    h[1] = A->Hdmi.S2.FbH;
    w[2] = A->Hdmi.S3.Active ? A->Hdmi.S3.FbW : 0;
    h[2] = A->Hdmi.S3.FbH;
    return MwDfEagerSize(P->Width, P->Height, w, h, 3) != 0;
}

/* A window is on V, was a frame ago (the VOP2 reads the old address until
 * the frame ends), or a flip names it: its slot stays. */
static BOOLEAN DfBusy(MW_ADAPTER *A, const MW_ALLOCATION *V)
{
    const MW_SRC2 *s2 = &A->Hdmi.S2, *s3 = &A->Hdmi.S3;

    return V == A->ScanAlloc || V == A->ShownAlloc || V == A->WinAlloc || V == A->WinAllocPrev ||
           V == s2->ScanAlloc || V == s2->WinAlloc || V == s2->WinAllocPrev ||
           V == s3->ScanAlloc || V == s3->WinAlloc || V == s3->WinAllocPrev;
}

typedef struct _MW_DF_CLAIM {
    MW_ADAPTER *A;
    MW_ALLOCATION *P;
    int First, End, Slot;
    BOOLEAN Evicted;
} MW_DF_CLAIM;

/* The DirectFlip slot for C->P (dflip_calc.h MwDfPickSlot). A buffer that
 * gives its slot up loses its address here, synchronized with
 * SetVidPnSourceAddress (MwSyncRun): a flip to it from now on finds no
 * address and is entered again (MwScanLateMap), and no window is on it or
 * was a frame ago, so the entries can be rewritten. MmuLock held. */
static BOOLEAN DfClaim(PVOID Ctx)
{
    MW_DF_CLAIM *c = (MW_DF_CLAIM *)Ctx;
    MW_ADAPTER *A = c->A;
    MW_DF_SLOT sl[MW_SCAN_SLOTS_DFLIP];
    int n = c->End - c->First, evict = 0, k;

    if (n <= 0 || n > MW_SCAN_SLOTS_DFLIP) {
        c->Slot = -1;
        return TRUE;
    }
    for (int i = 0; i < n; i++) {
        MW_ALLOCATION *v = A->ScanSlot[c->First + i];
        sl[i].Alloc = v;
        sl[i].Stamp = v != NULL ? v->DfStamp : 0;
        sl[i].Busy = v != NULL && DfBusy(A, v);
    }
    k = MwDfPickSlot(sl, (unsigned)n, c->P, &evict);
    c->Slot = k < 0 ? -1 : c->First + k;
    c->Evicted = FALSE;
    if (k >= 0 && evict) {
        A->ScanSlot[c->Slot]->ScanIova = 0;
        A->ScanSlot[c->Slot] = NULL;
        c->Evicted = TRUE;
    }
    return TRUE;
}

/* VidMm has given a primary its pages (Late FALSE), or a DirectFlip
 * buffer is entered at a flip to it (Late TRUE, MwScanLateMap). Under
 * MmuLock. */
static void ScanMapIn(MW_ADAPTER *A, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages, BOOLEAN Late)
{
    int s, first, end;
    ULONG iova;
    /* DirectFlip: a surface the UMD laid out for scan-out (MW_ALLOC_SCANOUT,
     * not a primary) goes into the slots after the primaries', so that an
     * application's buffers never take a primary's place. */
    BOOLEAN df = MwDfSurface(A, P);

    if (!A->ScanReady || !((P->Flags & MW_ALLOC_PRIMARY) || df))
        return;
    if (Pages > SCAN_SLOT_PAGES) {
        if (df)
            A->DfMapWhy = MW_DF_WHY_BIG;
        return;
    }
    /* Only what the window is already set up for. At HdmiHpd 3 the mode can
     * change under a primary: dxgkrnl creates and maps the primary of the
     * new mode before CommitVidPn, while A->Fb is still the old one (board,
     * 2026-11-22: the 2560x1440 primary refused, every flip copied). So any
     * primary the window can read (MwScanPitchOk: the Direct3D driver's are
     * padded to 64 bytes a row) that fits a slot is entered, and MwScanWhy decides
     * per flip whether its size is the one on the screen. */
    if (A->Hdmi.Switch ? (!MwScanPitchOk(P->Width, P->Pitch) || P->Height == 0)
                       : !(P->Width == A->Fb.Width && P->Height == A->Fb.Height && P->Pitch == A->Fb.Pitch) &&
                         !ScaledPrimary(A, P)) {
        A->ScanMismatch++;
        A->ScanLastW = P->Width;
        A->ScanLastH = P->Height;
        A->ScanLastPitch = P->Pitch;
        if (df)
            A->DfMapWhy = MW_DF_WHY_LAYOUT;
        return;
    }
    /* DirectFlip: at map time only a buffer DWM could flip to now, of a
     * screen's size. Every flip-model buffer of any size took a slot here
     * up to 7.11.47.2799, and kept it while resident: on the 4K TV the
     * slots were full before VLC's full-screen buffers came, and every
     * flip of them was copied. Any other buffer is entered at its first
     * flip instead. */
    if (df && !Late && !DfScreenSize(A, P)) {
        A->DfSkipSize++;
        A->DfMapWhy = MW_DF_WHY_SIZE;
        return;
    }
    if (df) {
        MW_DF_CLAIM c;
        c.A = A;
        c.P = P;
        c.First = (int)A->ScanSlotCount;
        c.End = (int)(A->ScanSlotCount + A->ScanDfSlots);
        c.Slot = -1;
        c.Evicted = FALSE;
        if (!MwSyncRun(A, DfClaim, &c))
            (void)DfClaim(&c);
        s = c.Slot;
        if (s < 0) {
            A->ScanNoSlot++;
            A->DfNoSlot++;
            A->DfMapWhy = MW_DF_WHY_NOSLOT;
            return;
        }
        if (c.Evicted)
            A->DfEvicts++;
    } else {
        first = 0;
        end = (int)A->ScanSlotCount;
        for (s = first; s < end; s++)
            if (A->ScanSlot[s] == P || A->ScanSlot[s] == NULL)
                break;
        if (s == end) {
            A->ScanNoSlot++;
            return;
        }
    }
    iova = SCAN_IOVA_BASE + (ULONG)s * SCAN_SLOT_BYTES;
    for (ULONG i = 0; i < Pages; i++)
        if (!Enter(A, iova + i * PAGE_SIZE, (ULONG64)Pfn[i] << PAGE_SHIFT)) {
            A->ScanNoSlot++;
            if (df)
                A->DfMapWhy = MW_DF_WHY_TABLES;
            return;
        }
    A->ScanSlot[s] = P;
    Zap(A);
    if (df)
        P->DfStamp = (ULONG)InterlockedIncrement(&A->DfStampSeq);
    P->ScanIova = iova;
    A->ScanMaps++;
    if (df)
        A->DfMaps++;
}

void MwScanMap(MW_ADAPTER *A, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    ScanMapIn(A, P, Pfn, Pages, FALSE);
}

/* DirectFlip: DWM flipped to P and it has no slot address (never entered,
 * entered at map and given up since, or refused at map for its size):
 * entered now, from the pages it is resident in, so that the copy thread
 * can put the window on it instead of copying it. From the copy thread,
 * PASSIVE_LEVEL with CopyLock held, which keeps the pages (memory.c
 * MwCopyForget); MmuLock here, as at map, and Mapped, Mdl and MdlPages are
 * read under it. */
void MwScanLateMap(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    if (!MwDfSurface(A, P) || P->ScanIova != 0 || !A->ScanReady || !A->ScanOn || !A->ScanPaging ||
        MwFlipDegrees(A, P) != 0)
        return;
    ExAcquireFastMutex(&A->MmuLock);
    if (P->ScanIova == 0 && P->Mapped && P->Mdl != NULL && P->MdlPages != 0) {
        ScanMapIn(A, P, MmGetMdlPfnArray(P->Mdl) + P->MdlPage, P->MdlPages, TRUE);
        if (P->ScanIova != 0)
            A->DfLateMaps++;
    }
    ExReleaseFastMutex(&A->MmuLock);
}

typedef struct _MW_DF_SHOW {
    MW_ADAPTER *A;
    MW_SRC2 *S;
    MW_ALLOCATION *P;
    LONG Seq;
    BOOLEAN Done;
} MW_DF_SHOW;

/* The window onto C->P if it is still the latest flip of its source and
 * can be shown. Done: nothing to copy (shown, already on it, or a later
 * flip has come, which SetVidPnSourceAddress dealt with). Synchronized
 * with SetVidPnSourceAddress, so the two never write the window's
 * registers at once nor put an older flip over a newer one. */
static BOOLEAN DfShowSync(PVOID Ctx)
{
    MW_DF_SHOW *c = (MW_DF_SHOW *)Ctx;
    MW_ADAPTER *A = c->A;

    c->Done = FALSE;
    if (c->S == NULL) {
        if (A->FlipSeq != c->Seq) {
            c->Done = TRUE;
        } else if (MwScanUsable(A, c->P) && !A->Hdmi.Busy && !A->Hdmi.Hold) {
            if (A->ScanShowing && A->WinAlloc == c->P)
                c->Done = TRUE;
            else if (MwScanFlip(A, c->P)) {
                A->DfLateFlips++;
                c->Done = TRUE;
            }
        }
    } else {
        if (c->S->FlipSeq != c->Seq) {
            c->Done = TRUE;
        } else if (MwScan2Why(A, c->S, c->P) == 0 && !A->Hdmi.Busy && !A->Hdmi.Hold) {
            if (c->S->Showing && c->S->WinAlloc == c->P)
                c->Done = TRUE;
            else if (MwScan2Flip(A, c->S, c->P)) {
                A->DfLateFlips++;
                c->Done = TRUE;
            }
        }
    }
    return TRUE;
}

/* DirectFlip: the copy thread's flip of an application's buffer, Seq the
 * flip it was woken for, S NULL for source 0. TRUE: nothing is to be
 * copied. PASSIVE_LEVEL, CopyLock held. */
BOOLEAN MwDfShow(MW_ADAPTER *A, MW_SRC2 *S, MW_ALLOCATION *P, LONG Seq)
{
    MW_DF_SHOW c;

    c.A = A;
    c.S = S;
    c.P = P;
    c.Seq = Seq;
    c.Done = FALSE;
    if (!MwSyncRun(A, DfShowSync, &c))
        (void)DfShowSync(&c);
    return c.Done;
}

/* DirectFlip: a flip to an application's buffer (SetVidPnSourceAddress,
 * any IRQL): its stamp for MwDfPickSlot, and if the window could not go
 * onto it (Why, MW_SCAN_WHY_*; 9 invisible), its layout for the trace.
 * T_DfFlipWhy: Why in bits 0-7, bit 8 MW_ALLOC_SCANOUT, bit 9 resident,
 * bit 10 a slot address. */
void MwDfFlipNote(MW_ADAPTER *A, MW_ALLOCATION *P, ULONG Why)
{
    if (P == NULL || (P->Flags & MW_ALLOC_PRIMARY))
        return;
    P->DfStamp = (ULONG)InterlockedIncrement(&A->DfStampSeq);
    if (Why == 0)
        return;
    A->DfFlipWhy = (Why & 0xFF) | ((P->Flags & MW_ALLOC_SCANOUT) ? 0x100u : 0) | (P->Mapped ? 0x200u : 0) |
                   (P->ScanIova != 0 ? 0x400u : 0);
    A->DfFlipFlags = P->Flags;
    A->DfFlipWH = P->Width << 16 | (P->Height & 0xFFFF);
    A->DfFlipPitch = P->Pitch;
}

/* The primary is losing its pages or going away. Under MmuLock. */
void MwScanUnmap(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    ULONG iova = P->ScanIova;

    if (!A->ScanReady || iova == 0)
        return;
    P->ScanIova = 0;
    if (!(P->Flags & MW_ALLOC_PRIMARY)) {
        /* DirectFlip: an application's buffer. Only a window that is on it
         * moves; DWM's primary on the screen stays where it is. */
        if (A->WinAlloc == P) {
            A->Hdmi.ToFbFrom = 4;
            MwScanToFb(A);
        }
        if (A->Hdmi.S2.WinAlloc == P)
            MwScanSrcToFb(A, &A->Hdmi.S2);
        if (A->Hdmi.S3.WinAlloc == P)
            MwScanSrcToFb(A, &A->Hdmi.S3);
    } else {
        if (A->ScanShowing)
            A->Hdmi.ToFbFrom = 4;
        MwScanToFb(A);          /* whichever primary it was: be safe */
        MwScan2ToFb(A);         /* HdmiExtend's source 1 likewise; nothing without it */
    }
    /* The entries stay. The window moves at the next frame start, and
     * until then the VOP2 is still reading this primary: with the entries
     * cleared it faulted (IOMMU status 0x40b, seen when dwm.exe was ended
     * a dozen times in a row). It reads at most one frame from pages that
     * are no longer ours, and the next primary in the slot overwrites the
     * entries. */
    for (int s = 0; s < (int)(A->ScanSlotCount + A->ScanDfSlots); s++)
        if (A->ScanSlot[s] == P)
            A->ScanSlot[s] = NULL;
}

/* MW_ESCAPE_SCANOUT. PASSIVE_LEVEL.
 *   1: translation on if it is not, and flips scan out from now on
 *   0: flips are copied again; the window goes back to the framebuffer
 *   2: as 0, and translation off as well
 *   5: as 1, and at every start from now on; 4: as 0, and not at start
 *   anything else: only report */
NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D)
{
    if (!A->ScanReady) {
        D->Status = 0xFFFFFFFFu;
        return STATUS_SUCCESS;
    }
    if (D->Mode == 4 || D->Mode == 5) {
        MwSetSetting(A, L"ScanOut", D->Mode == 5);
        A->ScanSetting = D->Mode == 5;
        D->Mode = D->Mode == 5 ? 1 : 0;
    }
    ExAcquireFastMutex(&A->MmuLock);
    /* Switched on or off by hand (or for D3): ScanFaultRetry has nothing
     * to undo until the fault check turns it off again. */
    if (D->Mode <= 2)
        InterlockedExchange(&A->ScanRetryArmed, 0);
    if (D->Mode == 1) {
        if (!A->ScanPaging) {
            ULONG dte = Entry((ULONG64)A->ScanTablesPa.QuadPart, 1);
            for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0) {
                W(A, m + VMMU_DTE_ADDR, dte);
                W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
                W(A, m + VMMU_INT_MASK, 0);
                /* "Workaround for iommu blocked" in Linux: bit 31. */
                W(A, m + VMMU_AUTO_GATING, R(A, m + VMMU_AUTO_GATING) | 0x80000000u);
            }
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ENABLE_PAGING);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ENABLE_PAGING);
            A->ScanPaging = WaitStatus(A, VMMU_STATUS_PAGING, VMMU_STATUS_PAGING);
        }
        InterlockedExchange(&A->ScanOn, A->ScanPaging ? 1 : 0);
    } else if (D->Mode == 0 || D->Mode == 2) {
        InterlockedExchange(&A->ScanOn, 0);
        A->Hdmi.ToFbFrom = 6;
        MwScanToFb(A);
        MwScan2ToFb(A);
        if (D->Mode == 2 && A->ScanPaging) {
            LARGE_INTEGER frames;
            frames.QuadPart = -500000;          /* 50 ms: the window has moved */
            KeDelayExecutionThread(KernelMode, FALSE, &frames);
            /* A fault still pending keeps the IOMMU from stalling and so
             * from turning translation off: acknowledged first. */
            {
                ULONG addr = 0;
                if (AckFaults(A, &addr)) {
                    A->ScanFaults++;
                    A->ScanFaultAddr = addr;
                }
            }
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ENABLE_STALL);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ENABLE_STALL);
            WaitStatus(A, VMMU_STATUS_STALL, VMMU_STATUS_STALL);
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_DISABLE_PAGING);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_DISABLE_PAGING);
            A->ScanPaging = !WaitStatus(A, VMMU_STATUS_PAGING, 0);
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_DISABLE_STALL);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_DISABLE_STALL);
        }
    }
    D->Status = (A->ScanOn ? 1u : 0) | (A->ScanPaging ? 2u : 0) | (A->ScanShowing ? 4u : 0);
    D->Mmu0Status = R(A, VOP_MMU0 + VMMU_STATUS);
    D->Mmu1Status = R(A, VOP_MMU1 + VMMU_STATUS);
    /* A fault is reported once, with its address, and then cleared so
     * translation goes on. */
    for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
        if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
            A->ScanFaults++;
            A->ScanFaultAddr = R(A, m + VMMU_PAGE_FAULT_ADDR);
            W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
            W(A, m + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
        }
    D->Faults = A->ScanFaults;
    D->FaultAddr = A->ScanFaultAddr;
    D->Flips = A->ScanFlips;
    D->Maps = A->ScanMaps;
    D->ToFbs = A->ScanToFbs;
    D->Mismatch = A->ScanMismatch;
    D->NoSlot = A->ScanNoSlot;
    D->FbPa = A->Fb.PhysicAddress.LowPart;
    ExReleaseFastMutex(&A->MmuLock);
    return STATUS_SUCCESS;
}

/* The device is stopping or handing the display back: the window on the
 * framebuffer, translation off, and only then the tables freed. */
void MwScanStop(MW_ADAPTER *A)
{
    MW_ESCAPE_SCANOUT_DATA d = {0};

    if (!A->ScanReady)
        return;
    MwScanNativeWindow(A);
    d.Mode = 2;
    MwScanSet(A, &d);
    A->ScanReady = FALSE;
    if (A->VopVa != NULL && !A->ScanPaging) {
        MmUnmapIoSpace(A->VopVa, VOP_SIZE);
        A->VopVa = NULL;
        MmFreeContiguousMemory(A->ScanTables);
        A->ScanTables = NULL;
    }
    /* If translation would not go off the tables stay: the VOP2 still
     * reads the framebuffer through them. */
}
