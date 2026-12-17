/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DisplayPort over USB-C (UsbcDp, docs/USBC-DP.md): the DW DP controller
 * and the DP half of the USBDP PHY. Firmware enters Alt Mode, powers VO1,
 * and hands off two DP lanes with HPD forced high. DP uses VP0 when the
 * panel is on a different port, VP1 with HDMI or a panel on VP0, and VP2
 * next to the panel on VP1 and HDMI on VP0 (TripleDisplay).
 *
 * Locking: every function here runs at PASSIVE_LEVEL with the caller
 * holding HwLock (hpd.c), as the HDMI mode sets do.
 */
#include "maliwddm.h"
#include "dp_calc.h"

#define PA_DP_PMU_REPAIR        0x570u
#define PD_VO1_ON               (1u << 14)
#define CRU_GATE67              0x90Cu
#define CRU_GATE68              0x910u

#define CRU_RESET61             0xAF4u
#define CRU_RESET68             0xB10u
#define CRU_RESET78             0xB38u
#define CRU_DP0_PIXEL_RESET     (1u << 1)
#define DP_SOFT_RESET           0x204u
#define VOP_AXI_LUT_CTRL        0x024u
#define VOP_PORT_CTRL_IMD       0x028u

/* VP0 experiments, selected independently via the DpFix Device Parameter.
 * DP_FIX_VP_FIRST is always on since 2756 (the fix); the others stay opt-in. */
#define DP_FIX_VP_FIRST         0x01u
#define DP_FIX_IF_FIRST         0x02u
#define DP_FIX_IF_CFG_DONE      0x04u
#define DP_FIX_PIXEL_RESET      0x08u
#define DP_FIX_PORT_REGDONE     0x10u
#define DP_FIX_LUT_AXI          0x20u
#define DP_FIX_HDMI_IF          0x40u
#define DP_FIX_VP_RESET         0x80u

static __inline void Wr(PUCHAR B, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(B + Off), V);
}

static __inline ULONG Rd(PUCHAR B, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(B + Off));
}

static __inline void Rmw(PUCHAR B, ULONG Off, ULONG Clear, ULONG Set)
{
    Wr(B, Off, (Rd(B, Off) & ~Clear) | Set);
}

static void Us(ULONG U)
{
    KeStallExecutionProcessor(U);
}

static void Ms(ULONG M)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)M * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PUCHAR MapOne(ULONG Pa, SIZE_T Len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = Pa;
    return (PUCHAR)MmMapIoSpaceEx(p, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

/* PD_VO1 up and the controller's bus clock ungated: anything else and a
 * register access is a synchronous external abort. H->Pmu and H->Cru are
 * hdmi.c's mappings. */
static BOOLEAN Powered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->Pmu == NULL || H->Cru == NULL)
        return FALSE;
    if (!(Rd(H->Pmu, PA_DP_PMU_REPAIR) & PD_VO1_ON))
        return FALSE;
    /* pclk_vo1_root (CON67 bit 3) and pclk_dp0 (CON68 bit 1): 1 is gated */
    return !(Rd(H->Cru, CRU_GATE67) & (1u << 3)) && !(Rd(H->Cru, CRU_GATE68) & (1u << 1));
}

/* ---- AUX ---- */

/* One AUX transaction (dw_dp_aux_transfer), polled: at most 16 bytes.
 * Reply: the sink's answer (0 ACK, 1 NACK, 2 DEFER, 4 I2C NACK, 8 I2C
 * DEFER). */
static NTSTATUS AuxOnce(MW_DP *D, ULONG Type, ULONG Addr, UCHAR *Buf, ULONG Len, ULONG *Reply)
{
    BOOLEAN read = (Type & 1) != 0;
    ULONG st, w;

    *Reply = 0xF;
    if (Len > 16)
        return STATUS_INVALID_PARAMETER;
    if (!read)
        for (ULONG i = 0; i < Len; i += 4) {
            w = 0;
            for (ULONG k = 0; k < 4 && i + k < Len; k++)
                w |= (ULONG)Buf[i + k] << (8 * k);
            Wr(D->Ctl, MW_DP_AUX_DATA0 + i, w);
        }
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
    Wr(D->Ctl, MW_DP_AUX_CMD, MwAuxCmd(Type, Addr, Len));
    for (w = 0; w < 1000; w++) {
        if (Rd(D->Ctl, MW_DP_GEN_INT) & (MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL))
            break;
        Us(10);
    }
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
    if (w == 1000)
        return STATUS_IO_TIMEOUT;
    st = Rd(D->Ctl, MW_DP_AUX_STATUS);
    if (MW_AUX_TIMEOUT(st))
        return STATUS_IO_TIMEOUT;
    *Reply = MW_AUX_REPLY(st);
    if (read && Len != 0 && *Reply == 0) {
        if (MW_AUX_BYTES(st) == 0 || MW_AUX_BYTES(st) - 1 != Len)
            return STATUS_DEVICE_BUSY;
        for (ULONG i = 0; i < Len; i += 4) {
            w = Rd(D->Ctl, MW_DP_AUX_DATA0 + i);
            for (ULONG k = 0; k < 4 && i + k < Len; k++)
                Buf[i + k] = (UCHAR)(w >> (8 * k));
        }
    }
    return STATUS_SUCCESS;
}

/* The DRM core's retries: native up to 32 times 500 us apart (a timeout
 * retried at once), I2C NACK final, DEFER of either kind retried. Tries
 * 1 for a quick presence check. */
static NTSTATUS Aux(MW_DP *D, ULONG Type, ULONG Addr, UCHAR *Buf, ULONG Len, ULONG Tries)
{
    NTSTATUS st = STATUS_IO_TIMEOUT;
    ULONG reply;

    for (ULONG t = 0; t < Tries; t++) {
        st = AuxOnce(D, Type, Addr, Buf, Len, &reply);
        if (st == STATUS_IO_TIMEOUT)
            continue;
        if (NT_SUCCESS(st) && reply == 0)
            return STATUS_SUCCESS;
        if (NT_SUCCESS(st) && (reply == 1 || reply == 4))
            return STATUS_DEVICE_PROTOCOL_ERROR;
        Us(500);
    }
    D->AuxFails++;
    return NT_SUCCESS(st) ? STATUS_IO_DEVICE_ERROR : st;
}

static NTSTATUS DpcdRead(MW_DP *D, ULONG Addr, UCHAR *Buf, ULONG Len)
{
    for (ULONG o = 0; o < Len; o += 16) {
        NTSTATUS st = Aux(D, MW_AUX_NATIVE_READ, Addr + o, Buf + o, min(16, Len - o), 32);
        if (!NT_SUCCESS(st))
            return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpcdWrite(MW_DP *D, ULONG Addr, const UCHAR *Buf, ULONG Len)
{
    UCHAR b[16];

    for (ULONG o = 0; o < Len; o += 16) {
        ULONG n = min(16, Len - o);
        NTSTATUS st;
        RtlCopyMemory(b, Buf + o, n);
        st = Aux(D, MW_AUX_NATIVE_WRITE, Addr + o, b, n, 32);
        if (!NT_SUCCESS(st))
            return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpcdW1(MW_DP *D, ULONG Addr, UCHAR V)
{
    return DpcdWrite(D, Addr, &V, 1);
}

/* EDID block Block (128 bytes) over I2C-over-AUX: the segment pointer
 * (0x30) for blocks 2 and 3, the offset, 16-byte reads with MOT, an
 * address-only read to stop (drm_do_get_edid's transfers as
 * drm_dp_i2c_xfer splits them). */
static NTSTATUS EdidBlock(MW_DP *D, ULONG Block, UCHAR *Out)
{
    UCHAR seg = (UCHAR)(Block / 2), off = (UCHAR)((Block & 1) * 128);
    NTSTATUS st = STATUS_SUCCESS;

    if (seg != 0)
        st = Aux(D, MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x30, &seg, 1, 8);
    if (NT_SUCCESS(st))
        st = Aux(D, MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x50, &off, 1, 8);
    for (ULONG o = 0; NT_SUCCESS(st) && o < 128; o += 16)
        st = Aux(D, MW_AUX_I2C_READ | MW_AUX_I2C_MOT, 0x50, Out + o, 16, 8);
    (void)Aux(D, MW_AUX_I2C_READ, 0x50, NULL, 0, 2);
    return st;
}

static BOOLEAN EdidOk(const UCHAR *E)
{
    static const UCHAR hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    UCHAR sum = 0;

    for (ULONG i = 0; i < 128; i++)
        sum = (UCHAR)(sum + E[i]);
    return sum == 0 && RtlCompareMemory(E, hdr, 8) == 8;
}

/* ---- the PHY's DP half (phy-rockchip-usbdp.c rk_udphy_dp_phy_configure) ---- */

/* The link rate: DP_CMN_RSTN low, TX_LINK_BW, no SSC, DP_CMN_RSTN high,
 * the ROPLL's lock; with the controller's PHY interface in P3 around it
 * and the lanes and transmitters set after (dw_dp_phy_configure). */
static NTSTATUS PhyRate(MW_DP *D, ULONG Rate)
{
    ULONG bw = MwUdphyBw(Rate), v = 0;

    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, MW_DP_PHYIF_PD_MASK, MW_DP_PHYIF_PD(3));
    Rmw(D->Pma, MW_UDPHY_DP_RSTN, MW_UDPHY_DP_CMN_RSTN, 0);
    Rmw(D->Pma, MW_UDPHY_DP_LINK, 3u << 5, bw << 5);
    Rmw(D->Pma, MW_UDPHY_SSC_EN, 1u << 1, 0);
    Rmw(D->Pma, MW_UDPHY_DP_RSTN, 0, MW_UDPHY_DP_CMN_RSTN);
    for (ULONG i = 0; i < 100; i++) {
        v = Rd(D->Pma, MW_UDPHY_ROPLL_DONE);
        if ((v & 3) == 3)
            break;
        Us(10);
    }
    D->RopllDone = v;
    if ((v & 3) != 3)
        return STATUS_DEVICE_NOT_READY;
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 3u << 6, MW_DP_PHYIF_LANES(MW_DP_LANES));
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, MW_DP_PHYIF_PD_MASK, MW_DP_PHYIF_PD(0));
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xFu << 8, MW_DP_PHYIF_XMIT(MW_DP_LANES));
    return STATUS_SUCCESS;
}

/* Swing and pre-emphasis on both lanes' pads, then the same to the sink
 * (dw_dp_link_train_update_vs_emph). */
static NTSTATUS UpdateDrive(MW_DP *D, ULONG Rate)
{
    ULONG bw = MwUdphyBw(Rate);
    UCHAR set[MW_DP_LANES];

    for (ULONG l = 0; l < MW_DP_LANES; l++) {
        ULONG pad = D->Pad[l];
        UCHAR drv[4];
        Rmw(D->Pma, MW_UDPHY_TX_CLK(pad), 1u << 1, MwUdphyTxClkInv(bw) ? 1u << 1 : 0);
        MwUdphyDrive(bw, D->Train.Vs[l], D->Train.Pe[l], drv);
        for (ULONG i = 0; i < 4; i++)
            Wr(D->Pma, MW_UDPHY_TX_DRV(pad, i), drv[i]);
        set[l] = MwDpLaneSet(&D->Train, l);
    }
    return DpcdWrite(D, MW_DPCD_LANE0_SET, set, MW_DP_LANES);
}

static NTSTATUS SetPattern(MW_DP *D, ULONG Tps)
{
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_SCRAMBLE_DIS, (Tps != 0 && Tps != 4) ? MW_DP_CCTL_SCRAMBLE_DIS : 0);
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xF, MW_DP_PHYIF_TPS(Tps));
    return DpcdW1(D, MW_DPCD_TRAINING_PAT, MwDpPatternDpcd(Tps));
}

/* One full training at Rate (dw_dp_link_configure, _clock_recovery,
 * _channel_equalization). Trace: Dp_TrainStep (1 configure, 2 clock
 * recovery, 3 equalisation, 4 done) and Dp_TrainStatus (the last 0x202..
 * 0x205). */
static NTSTATUS TrainAt(MW_ADAPTER *A, MW_DP *D, ULONG Rate)
{
    UCHAR s[6] = { 0 }, b[2];
    NTSTATUS st;
    ULONG same = 0, it, eq;
    BOOLEAN cr = FALSE, ok = FALSE;

    MwLog(A, L"Dp_TrainStep", 1);
    st = PhyRate(D, Rate);
    if (!NT_SUCCESS(st)) {
        MwLog(A, L"Dp_Ropll", D->RopllDone);
        return st;
    }
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_ENH_FRAME, D->Caps.Enhanced ? MW_DP_CCTL_ENH_FRAME : 0);
    b[0] = (UCHAR)MwDpBwOfRate(Rate);
    b[1] = (UCHAR)(MW_DP_LANES | (D->Caps.Enhanced ? 0x80 : 0));
    st = DpcdWrite(D, MW_DPCD_LINK_BW_SET, b, 2);
    b[0] = 0;                                   /* no spread: the ROPLL's SSC is off */
    b[1] = D->Caps.Coding8b10b ? 1 : 0;
    if (NT_SUCCESS(st))
        st = DpcdWrite(D, MW_DPCD_DOWNSPREAD, b, 2);
    if (!NT_SUCCESS(st))
        return st;
    RtlZeroMemory(&D->Train, sizeof(D->Train));

    MwLog(A, L"Dp_TrainStep", 2);
    st = SetPattern(D, 1);
    for (it = 0; NT_SUCCESS(st) && it < 40; it++) {
        st = UpdateDrive(D, Rate);
        if (!NT_SUCCESS(st))
            break;
        Us(MwDpCrDelayUs(&D->Caps));
        st = DpcdRead(D, MW_DPCD_LANE01_STATUS, s, 6);
        if (!NT_SUCCESS(st))
            break;
        if (MwDpCrOk(s, MW_DP_LANES)) {
            cr = TRUE;
            break;
        }
        if (!MwDpAdjust(s, MW_DP_LANES, &D->Train)) {
            if (++same == 5)
                break;
        } else {
            same = 0;
        }
    }

    if (NT_SUCCESS(st) && cr) {
        MwLog(A, L"Dp_TrainStep", 3);
        eq = MwDpEqPattern(&D->Caps);
        st = SetPattern(D, eq);
        for (it = 1; NT_SUCCESS(st) && it < 5; it++) {
            st = UpdateDrive(D, Rate);
            if (!NT_SUCCESS(st))
                break;
            Us(MwDpEqDelayUs(&D->Caps));
            st = DpcdRead(D, MW_DPCD_LANE01_STATUS, s, 6);
            if (!NT_SUCCESS(st))
                break;
            if (!MwDpCrOk(s, MW_DP_LANES))
                break;
            if (MwDpEqOk(s, MW_DP_LANES)) {
                ok = TRUE;
                break;
            }
            (void)MwDpAdjust(s, MW_DP_LANES, &D->Train);
        }
    }
    (void)SetPattern(D, 0);
    MwLog(A, L"Dp_TrainStatus", (ULONG)s[0] | (ULONG)s[1] << 8 | (ULONG)s[2] << 16 | (ULONG)s[3] << 24);
    MwLog(A, L"Dp_TrainDrive", (ULONG)D->Train.Vs[0] | (ULONG)D->Train.Pe[0] << 4 |
                               (ULONG)D->Train.Vs[1] << 8 | (ULONG)D->Train.Pe[1] << 12);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_LINK_FAILED;
    MwLog(A, L"Dp_TrainStep", 4);
    return STATUS_SUCCESS;
}

/* The fastest rate the sink takes (at most HBR2) that trains and carries
 * T, stepping down as dw_dp_link_downgrade does. */
static NTSTATUS Train(MW_ADAPTER *A, MW_DP *D, const MW_TIMING *T)
{
    NTSTATUS st = STATUS_LINK_FAILED;

    for (ULONG r = MwDpStartRate(&D->Caps); r != 0; r = MwDpLowerRate(r)) {
        if (!MwDpLinkCarries(T->Clock, r, MW_DP_LANES))
            break;
        st = TrainAt(A, D, r);
        MwLog(A, L"Dp_TrainRate", r / 1000 | ((ULONG)st & 0xFFFF) << 16);
        if (NT_SUCCESS(st)) {
            D->Rate = r;
            return st;
        }
        D->TrainFails++;
    }
    D->Rate = 0;
    return st;
}

/* ---- start, presence ---- */

static const struct {
    SIZE_T Field;
    ULONG Pa;
    SIZE_T Len;
} DpRegions[] = {
    { FIELD_OFFSET(MW_DP, Ctl), MW_DP_PA, MW_DP_SIZE },
    { FIELD_OFFSET(MW_DP, Pma), MW_UDPHY_PMA_PA, MW_UDPHY_PMA_SIZE },
    { FIELD_OFFSET(MW_DP, Grf), MW_VO1_GRF_PA, PAGE_SIZE },
};

void MwDpUnmap(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;

    for (ULONG i = 0; i < ARRAYSIZE(DpRegions); i++) {
        PUCHAR *va = (PUCHAR *)((PUCHAR)D + DpRegions[i].Field);
        if (*va != NULL) {
            MmUnmapIoSpace(*va, DpRegions[i].Len);
            *va = NULL;
        }
    }
}

/* What the firmware left (Dp_Fw: LANE_MUX_EN << 16 | VO1_GRF_SOC_CON0's
 * low 16 bits), the lanes found (Dp_Pads), the controller's HPD state
 * (Dp_HpdStatus), the sink's DPCD (Dp_Caps*), the EDID and the modes.
 * TRUE: a DP sink to report. From MwHpdStart, before the children are
 * counted. */
BOOLEAN MwDpStart(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    UCHAR dpcd[16];
    ULONG mux, grf, n;
    NTSTATUS st;

    D->Present = FALSE;
    if (!Powered(A)) {
        MwLog(A, L"Dp_Off", 1);                 /* the firmware did not power PD_VO1 */
        return FALSE;
    }
    for (ULONG i = 0; i < ARRAYSIZE(DpRegions); i++) {
        PUCHAR *va = (PUCHAR *)((PUCHAR)D + DpRegions[i].Field);
        if (*va == NULL)
            *va = MapOne(DpRegions[i].Pa, DpRegions[i].Len);
        if (*va == NULL) {
            MwLog(A, L"Dp_Off", 2);
            MwDpUnmap(A);
            return FALSE;
        }
    }
    mux = Rd(D->Pma, MW_UDPHY_LANE_MUX_EN) & 0xFF;
    grf = Rd(D->Grf, MW_VO1_GRF_SOC_CON0) & 0xFFFF;
    MwLog(A, L"Dp_Fw", mux << 16 | grf);
    n = MwDpLanePads(mux, grf, D->Pad);
    MwLog(A, L"Dp_Pads", n | (ULONG)D->Pad[0] << 8 | (ULONG)D->Pad[1] << 16);
    if (n != MW_DP_LANES || !(grf & MW_VO1_HPD_SEL) || !(grf & MW_VO1_HPD_CFG) ||
        !(Rd(D->Pma, MW_UDPHY_DP_RSTN) & MW_UDPHY_DP_INIT_RSTN)) {
        MwLog(A, L"Dp_Off", 3);                 /* no alt mode from the firmware */
        return FALSE;
    }

    /* dw_dp_init_hw: no automatic fast link training, AUX reply events. */
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_FAST_LT, 0);
    Rmw(D->Ctl, MW_DP_GEN_INT_EN, 0, MW_DP_GEN_INT_AUX_REPLY);
    MwLog(A, L"Dp_HpdStatus", Rd(D->Ctl, MW_DP_HPD_STATUS));

    st = DpcdRead(D, MW_DPCD_REV, dpcd, 16);
    if (NT_SUCCESS(st) && (dpcd[0x0E] & 0x80)) {
        UCHAR ext[16];
        if (NT_SUCCESS(DpcdRead(D, MW_DPCD_EXT_CAPS, ext, 16)))
            RtlCopyMemory(dpcd, ext, 14);       /* the extended caps, keeping 0x00E/0x00F */
    }
    MwLog(A, L"Dp_CapsStatus", (ULONG)st);
    if (!NT_SUCCESS(st))
        return FALSE;
    RtlCopyMemory(D->Dpcd, dpcd, sizeof(D->Dpcd));
    MwDpCaps(dpcd, &D->Caps);
    MwLog(A, L"Dp_Caps0", (ULONG)dpcd[0] | (ULONG)dpcd[1] << 8 | (ULONG)dpcd[2] << 16 | (ULONG)dpcd[3] << 24);
    MwLog(A, L"Dp_Caps5", (ULONG)dpcd[5] | (ULONG)dpcd[6] << 8 | (ULONG)dpcd[0x0E] << 16);
    if (D->Caps.MaxLanes < MW_DP_LANES) {
        MwLog(A, L"Dp_Off", 4);                 /* a one-lane sink */
        return FALSE;
    }
    D->Present = TRUE;
    (void)MwDpReadEdid(A);
    return TRUE;
}

/* The EDID and the modes from it, at the fastest rate the sink takes. */
BOOLEAN MwDpReadEdid(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    UCHAR e[MW_EDID_MAX];
    ULONG len = 0, ext;
    NTSTATUS st;
    MW_TIMING m[MW_HDMI_MODES];
    MW_SINK sink;
    ULONG n;

    st = EdidBlock(D, 0, e);
    if (NT_SUCCESS(st) && EdidOk(e)) {
        len = 128;
        ext = min((ULONG)e[126], MW_EDID_MAX / 128 - 1);
        for (ULONG b = 1; b <= ext; b++) {
            if (!NT_SUCCESS(EdidBlock(D, b, e + 128 * b)))
                break;
            len += 128;
        }
    }
    MwLog(A, L"Dp_EdidSize", len);
    MwLog(A, L"Dp_EdidStatus", (ULONG)st);
    if (MwDpClockIsDivider(D->Vp))
        n = MwDpModesDiv(len ? e : NULL, len, D->Vp, MwDpStartRate(&D->Caps), (mwh_u32)(D->ResBytes / 4), D->GpllKhz,
                         D->CpllKhz, D->TolPpm, m, MW_HDMI_MODES);
    else
        n = MwDpModes(len ? e : NULL, len, MwDpStartRate(&D->Caps), (mwh_u32)(D->ResBytes / 4), m, MW_HDMI_MODES);
    if (H->Default60)
        MwHdmiDefaultFirst(m, n);
    KeWaitForSingleObject(&H->StateLock, Executive, KernelMode, FALSE, NULL);
    RtlCopyMemory(D->Edid, e, len);
    D->EdidSize = len;
    /* DpAudio: the CTA-861 extension's basic audio bit, as for HDMI. */
    MwEdidSink(e, len, &sink);
    D->BasicAudio = sink.BasicAudio != 0;
    RtlCopyMemory(D->Modes, m, n * sizeof(MW_TIMING));
    D->ModeCount = n;
    KeReleaseMutex(&H->StateLock, FALSE);
    MwLog(A, L"Dp_Modes", n);
    MwLog(A, L"Dp_BasicAudio", D->BasicAudio);
    if (n != 0)
        MwLog(A, L"Dp_Mode0", (ULONG)m[0].HDisplay << 16 | m[0].VDisplay);
    return len != 0;
}

/* UsbcDpHotPlug: the firmware's hot-plug state (dp_calc.h MW_DP_FW_STATE)
 * under the USB-C port's GUID (edk2-rk3576 VitaUsbPort.h). FALSE: no
 * hot-plug in this firmware or with its option off (the name is not
 * found), or the firmware was in the middle of a USB-C poll (read again
 * later). PASSIVE_LEVEL, no lock held. */
static GUID MwUsbPortGuid = { 0x3cd950e1, 0x0d53, 0x49d8, { 0xab, 0x2c, 0xe8, 0x61, 0x4b, 0x15, 0x79, 0xcf } };

BOOLEAN MwDpFwRead(MW_ADAPTER *A, MW_DP_FW_STATE *S)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"VitaProUsbCDpState");
    ULONG len = sizeof(*S), attr = 0;

    UNREFERENCED_PARAMETER(A);
    RtlZeroMemory(S, sizeof(*S));
    return NT_SUCCESS(ExGetFirmwareEnvironmentVariable(&name, &MwUsbPortGuid, S, &len, &attr)) &&
           len == sizeof(*S) && S->Version == MW_DP_FW_STATE_VERSION;
}

/* Is a sink there: DPCD SINK_COUNT answers, and a branch device (an
 * adapter, DPCD 0x005 bit 0) has a sink behind it. One AUX attempt. */
BOOLEAN MwDpSinkThere(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;
    UCHAR c = 0;

    if (!D->Present || !Powered(A))
        return FALSE;
    if (!NT_SUCCESS(Aux(D, MW_AUX_NATIVE_READ, MW_DPCD_SINK_COUNT, &c, 1, 2)))
        return FALSE;
    return !(D->Dpcd[5] & 1) || (c & 0xBF) != 0;
}

/* ---- DP's video port: VP1, VP0 with the panel at home, or VP2 with
 * TripleDisplay (D->Vp) ---- */

#define DP_VP_BASE(D)       MW_VP_BASE((D)->Vp)
#define DP_VP_INT_CLR(D)    MW_VP_INT_CLR((D)->Vp)
#define DP_VP_INT_RAW(D)    MW_VP_INT_RAW((D)->Vp)
#define DP_VP_LINE_FLAG(D)  MW_VP_LINE_FLAG((D)->Vp)
#define DP_CFG_DONE(D)      MwCfgDone((D)->Vp)
#define DP_ESMART(D)        MwDpEsmartOf((D)->Vp)

static BOOLEAN VpStandby(MW_HDMI *H)
{
    MW_DP *D = &H->Dp;

    Wr(H->Vop, DP_VP_INT_CLR(D), (1u << 6) << 16 | (1u << 6));          /* DSP_HOLD_VALID */
    Wr(H->Vop, DP_VP_BASE(D) + 0x00, MW_VP_DSP_STANDBY);
    Wr(H->Vop, MW_VOP_CFG_DONE, DP_CFG_DONE(D));
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, DP_VP_INT_RAW(D)) & (1u << 6)) {
            Wr(H->Vop, DP_VP_INT_CLR(D), (1u << 6) << 16 | (1u << 6));
            return TRUE;
        }
        Us(100);
    }
    Wr(H->Vop, DP_VP_INT_CLR(D), (1u << 6) << 16 | (1u << 6));
    return FALSE;
}

/* VPLL to V->Khz with dclk_vp1 gated, then dclk_vp1_src = VPLL / Div and
 * DCLK_VP1 on it (dual_calc.h MwDclkWrites). */
static NTSTATUS Vp1Clock(MW_ADAPTER *A, const MW_VPLL *V)
{
    MW_HDMI *H = &A->Hdmi;
    MW_REGW w[MW_VPLL_WRITES > MW_DCLK_WRITES ? MW_VPLL_WRITES : MW_DCLK_WRITES], nw;
    ULONG n, lock = 0;

    Wr(H->Cru, MW_CRU_GATE(62), (1u << 0) << 16 | 1u << 0);           /* DCLK_VP1 gated */
    n = MwVpllWrites(V, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, w[i].Off, w[i].Val);
    for (ULONG i = 0; i < 1000; i++) {
        lock = Rd(H->Cru, MW_CRU_VPLL_CON(6));
        if (lock & MW_VPLL_LOCK)
            break;
        Us(10);
    }
    MwLog(A, L"Dp_VpllLock", lock);
    if (!(lock & MW_VPLL_LOCK))
        return STATUS_DEVICE_NOT_READY;
    nw = MwVpllNormal();
    Wr(H->Cru, nw.Off, nw.Val);
    n = MwDclkWrites(1, MW_DCLK_VPLL, V->Div, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, w[i].Off, w[i].Val);
    Us(2000);
    return STATUS_SUCCESS;
}

/* VP0's clock for DP: dclk_vp0_src = GPLL or CPLL / Div and DCLK_VP0 on
 * it, not on the HDMI PHY's pixel clock (dual_calc.h MwDclkWrites for
 * port 0: gate, CLKSEL_CON147 bit 11 = 0, CLKSEL_CON145, ungate). No PLL
 * is touched. Android: CLKSEL_CON145 = GPLL / 8 for 1080p60. VP2's
 * (TripleDisplay) the same way from dclk_vp2_src: CLKSEL_CON147 bit 13 =
 * 0 and its [10:0], gates GATE_CON61 bit 12 and GATE_CON62 bit 1. Trace:
 * Dp_Clksel145 or Dp_Clksel147, read back. */
static NTSTATUS DivClock(MW_ADAPTER *A, const MW_DP_DCLK *C)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_REGW w[MW_DCLK_WRITES];
    ULONG n = MwDclkWrites(D->Vp, C->Parent, C->Div, w);

    if (n == 0)
        return STATUS_INVALID_PARAMETER;
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, w[i].Off, w[i].Val);
    Us(2000);
    if (D->Vp == 0)
        MwLog(A, L"Dp_Clksel145", Rd(H->Cru, MW_CRU_CLKSEL(145)));
    else
        MwLog(A, L"Dp_Clksel147", Rd(H->Cru, MW_CRU_CLKSEL(147)));
    return STATUS_SUCCESS;
}

/* ---- audio (DpAudio, dp_calc.h) ---- */

/* The controller stops taking and sending audio: the SPDIF input's data
 * lane, the audio stream and timestamp SDPs and the InfoFrame. Only when
 * DpAudioSetup turned them on: otherwise nothing is written. */
static void DpAudioOff(MW_DP *D)
{
    if (!D->AudioOn)
        return;
    D->AudioOn = FALSE;
    Wr(D->Ctl, MW_DP_AUD_CONFIG1, MwDpAudConfig(Rd(D->Ctl, MW_DP_AUD_CONFIG1), FALSE));
    Rmw(D->Ctl, MW_DP_SDP_VERTICAL, MW_DP_SDP_AUD_STREAM | MW_DP_SDP_AUD_TIMESTAMP | MW_DP_SDP_BANK0_EN, 0);
    Rmw(D->Ctl, MW_DP_SDP_HORIZONTAL, MW_DP_SDP_AUD_STREAM, 0);
}

/* 2 channels of 24-bit L-PCM from the SPDIF input onto the link, once the
 * stream runs (the port feeds the controller its pixel clock): dw-dp.c
 * dw_dp_audio_hw_params, _startup and _infoframe_send. Only with the
 * firmware's spdif_tx3 clock, which says its DisplayPort audio option is on
 * and the audio driver has (or will have) the transmitter. Trace: Dp_Audio
 * (0 DpAudio is 0, 1 no clock from the firmware, 2 the sink declares no
 * audio, 3 on), Dp_AudCfg (AUD_CONFIG1 read back), Dp_AudSdp (the vertical
 * SDP control | the horizontal one << 16), Dp_AudInfo (bank 0's header). */
static void DpAudioSetup(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    int want = MwDpAudWanted(D->AudioSetting, MwDpAudClocked(Rd(H->Cru, MW_CRU_CLKSEL160), Rd(H->Cru, MW_CRU_GATE67)),
                             D->BasicAudio);

    MwLog(A, L"Dp_Audio", (ULONG)want);
    if (want != 3)
        return;
    Wr(D->Ctl, MW_DP_AUD_CONFIG1, MwDpAudConfig(Rd(D->Ctl, MW_DP_AUD_CONFIG1), TRUE));
    Us(40);                                     /* "wait for inf switch" */
    Rmw(D->Ctl, MW_DP_SDP_VERTICAL, 0, MW_DP_SDP_AUD_STREAM | MW_DP_SDP_AUD_TIMESTAMP);
    Rmw(D->Ctl, MW_DP_SDP_HORIZONTAL, 0, MW_DP_SDP_AUD_STREAM);
    Wr(D->Ctl, MW_DP_SDP_BANK0, MW_DP_AUDI_HEADER);
    Wr(D->Ctl, MW_DP_SDP_BANK0 + 4, MW_DP_AUDI_DATA0);
    for (ULONG i = 2; i < MW_DP_SDP_BANK_WORDS; i++)
        Wr(D->Ctl, MW_DP_SDP_BANK0 + 4 * i, 0);
    Rmw(D->Ctl, MW_DP_SDP_VERTICAL, 0, MW_DP_SDP_BANK0_EN);
    D->AudioOn = TRUE;
    MwLog(A, L"Dp_AudCfg", Rd(D->Ctl, MW_DP_AUD_CONFIG1));
    MwLog(A, L"Dp_AudSdp", (Rd(D->Ctl, MW_DP_SDP_VERTICAL) & 0xFFFF) | Rd(D->Ctl, MW_DP_SDP_HORIZONTAL) << 16);
    MwLog(A, L"Dp_AudInfo", Rd(D->Ctl, MW_DP_SDP_BANK0));
}

/* DP off and its port let go of: the stream, the sink to D3 (best effort),
 * the transmitters, DP0 off its port, the port to standby, its window and
 * layer off. The clocks and the PHY stay as they are. */
void MwDpPark(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_REGW w[MW_OVL_WRITES], en;
    ULONG n;

    if (!D->Present || !Powered(A) || !MwHdmiPowered(A))
        return;
    DpAudioOff(D);
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, MW_IF_CFG_DONE_IMD);
    if (D->TestHdmiRoute) {
        Wr(H->Vop, MW_VOP_HDMI0_IF_CTRL, MW_IF_CFG_DONE_IMD);
        D->TestHdmiRoute = FALSE;
    }
    (void)DpcdW1(D, MW_DPCD_SET_POWER, 2);
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xFu << 8, 0);
    MwLog(A, L"Dp_ParkHold", VpStandby(H));
    en = MwEsmartEnable(DP_ESMART(D), FALSE);
    Wr(H->Vop, en.Off, en.Val);
    if (D->Vp != 0) {
        /* VP0 keeps its overlay as MwHdmiVp0Statics wrote it: the next mode
         * set enables the window again and that is all it needs. */
        n = MwOvlWrites(D->Vp, 0xF, w);
        for (ULONG i = 0; i < n; i++)
            Wr(H->Vop, w[i].Off, w[i].Val);
    }
    Wr(H->Vop, MW_VOP_CFG_DONE, DP_CFG_DONE(D));
    D->Live = FALSE;
    D->Rate = 0;
    RtlZeroMemory(&D->Wire, sizeof(D->Wire));
}

/* Trace the programmed stream registers. Take the readbacks at the
 * corresponding MMIO access, then flush them to the registry in one pass. */
static const ULONG DpStreamRegs[] = {
    MW_DP_VSAMPLE_CTRL, MW_DP_VINPUT_POL, MW_DP_VIDEO_CONFIG1,
    MW_DP_VIDEO_CONFIG2, MW_DP_VIDEO_CONFIG3, MW_DP_VIDEO_CONFIG4,
    MW_DP_VIDEO_CONFIG5, MW_DP_VIDEO_MSA1, MW_DP_VIDEO_MSA2,
    MW_DP_VIDEO_MSA3, MW_DP_HBLANK_INTERVAL
};

typedef enum _DP_TRACE_PHASE {
    DpTraceTrain, DpTraceCfg, DpTraceIf, DpTraceFinal, DpTracePhaseCount
} DP_TRACE_PHASE;

typedef struct _DP_MODE_TRACE {
    ULONG Write[ARRAYSIZE(DpStreamRegs)];
    ULONG Read[ARRAYSIZE(DpStreamRegs)];
    ULONG Snap[DpTracePhaseCount][ARRAYSIZE(DpStreamRegs)];
    ULONG PhaseMask;
    ULONG Fix;
    ULONG Size;
    ULONG GateBefore;
    ULONG VpResetBefore;
    ULONG PixelResetBefore;
    ULONG DspAtWrite;
    ULONG IfAtWrite;
    ULONG DisableWrite;
    ULONG DisableRead;
    ULONG EnableWrite;
    ULONG EnableRead;
} DP_MODE_TRACE;

static void TraceStream(MW_DP *D, DP_MODE_TRACE *Trace, DP_TRACE_PHASE Phase)
{
    if (Trace == NULL)
        return;

    for (ULONG i = 0; i < ARRAYSIZE(DpStreamRegs); i++)
        Trace->Snap[Phase][i] = Rd(D->Ctl, DpStreamRegs[i]);
    Trace->PhaseMask |= 1u << Phase;
}

static void StreamEnable(MW_DP *D, DP_MODE_TRACE *Trace, BOOLEAN Enable)
{
    ULONG val = (Rd(D->Ctl, MW_DP_VSAMPLE_CTRL) & ~MW_DP_VIDEO_STREAM_EN) |
                (Enable ? MW_DP_VIDEO_STREAM_EN : 0);

    Wr(D->Ctl, MW_DP_VSAMPLE_CTRL, val);
    if (Trace != NULL) {
        ULONG read = Rd(D->Ctl, MW_DP_VSAMPLE_CTRL);
        if (Enable) {
            Trace->EnableWrite = val;
            Trace->EnableRead = read;
        } else {
            Trace->DisableWrite = val;
            Trace->DisableRead = read;
        }
    }
}

static void ProgramStream(MW_HDMI *H, const MW_DP_VIDEO *V, DP_MODE_TRACE *Trace)
{
    MW_DP *D = &H->Dp;
    ULONG vals[] = {
        (Rd(D->Ctl, MW_DP_VSAMPLE_CTRL) & ~((3u << 21) | (0x1Fu << 16))) | V->Vsample,
        V->Pol, V->Cfg1, V->Cfg2, V->Cfg3, V->Cfg4, V->Cfg5,
        V->Msa1, V->Msa2, V->Msa3, V->Hblank
    };
    C_ASSERT(ARRAYSIZE(vals) == ARRAYSIZE(DpStreamRegs));

    if (Trace != NULL) {
        Trace->DspAtWrite = Rd(H->Vop, DP_VP_BASE(D));
        Trace->IfAtWrite = Rd(H->Vop, MW_VOP_DP0_IF_CTRL);
    }
    for (ULONG i = 0; i < ARRAYSIZE(DpStreamRegs); i++) {
        Wr(D->Ctl, DpStreamRegs[i], vals[i]);
        if (Trace != NULL) {
            Trace->Read[i] = Rd(D->Ctl, DpStreamRegs[i]);
            Trace->Write[i] = vals[i];
        }
    }
}

static void LogModeTrace(MW_ADAPTER *A, const DP_MODE_TRACE *Trace, NTSTATUS Status)
{
    static const WCHAR hex[] = L"0123456789ABCDEF";
    static const WCHAR phases[] = L"TCIF";
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    /* Offsets are in the 0x300 bank. Change the stage and low two hex digits. */
    WCHAR name[] = L"Dp_TrW300";

    if (Trace == NULL)
        return;

    MwLog(A, L"Dp_TrMode", D->ModeSets);
    MwLog(A, L"Dp_TrStatus", (ULONG)Status);
    MwLog(A, L"Dp_TrFix", Trace->Fix);
    MwLog(A, L"Dp_TrVp", D->Vp);
    MwLog(A, L"Dp_TrSize", Trace->Size);
    MwLog(A, L"Dp_TrPhases", Trace->PhaseMask);
    MwLog(A, L"Dp_MaxLinkRate", D->Dpcd[1]);
    MwLog(A, L"Dp_MaxLaneCount", D->Caps.MaxLanes);
    MwLog(A, L"Dp_TrOffW", Trace->DisableWrite);
    MwLog(A, L"Dp_TrOffR", Trace->DisableRead);
    MwLog(A, L"Dp_TrGate61Before", Trace->GateBefore);
    MwLog(A, L"Dp_TrGate61", Rd(H->Cru, MW_CRU_GATE(61)));
    MwLog(A, L"Dp_TrGate67", Rd(H->Cru, CRU_GATE67));
    MwLog(A, L"Dp_TrGate68", Rd(H->Cru, CRU_GATE68));
    MwLog(A, L"Dp_TrReset61Before", Trace->VpResetBefore);
    MwLog(A, L"Dp_TrReset61", Rd(H->Cru, CRU_RESET61));
    MwLog(A, L"Dp_TrReset68", Rd(H->Cru, CRU_RESET68));
    MwLog(A, L"Dp_TrReset78Before", Trace->PixelResetBefore);
    MwLog(A, L"Dp_TrReset78", Rd(H->Cru, CRU_RESET78));
    MwLog(A, L"Dp_TrSoftReset", Rd(D->Ctl, DP_SOFT_RESET));
    MwLog(A, L"Dp_TrAutoGate", Rd(H->Vop, 0x008));
    MwLog(A, L"Dp_TrSys24", Rd(H->Vop, VOP_AXI_LUT_CTRL));
    MwLog(A, L"Dp_TrSys28", Rd(H->Vop, VOP_PORT_CTRL_IMD));
    MwLog(A, L"Dp_TrHdmiIf", Rd(H->Vop, MW_VOP_HDMI0_IF_CTRL));
    MwLog(A, L"Dp_TrDpIf", Rd(H->Vop, MW_VOP_DP0_IF_CTRL));
    MwLog(A, L"Dp_TrCfgDone", Rd(H->Vop, MW_VOP_CFG_DONE));
    MwLog(A, L"Dp_TrVpDsp", Rd(H->Vop, DP_VP_BASE(D)));
    MwLog(A, L"Dp_TrVpClk", Rd(H->Vop, DP_VP_BASE(D) + 0x0C));
    MwLog(A, L"Dp_TrVpInt", Rd(H->Vop, DP_VP_INT_RAW(D)));

    if (NT_SUCCESS(Status)) {
        MwLog(A, L"Dp_TrDspAtWrite", Trace->DspAtWrite);
        MwLog(A, L"Dp_TrIfAtWrite", Trace->IfAtWrite);
        MwLog(A, L"Dp_TrOnW", Trace->EnableWrite);
        MwLog(A, L"Dp_TrOnR", Trace->EnableRead);
    }
    for (ULONG i = 0; i < ARRAYSIZE(DpStreamRegs); i++) {
        name[7] = hex[(DpStreamRegs[i] >> 4) & 0xF];
        name[8] = hex[DpStreamRegs[i] & 0xF];
        if (NT_SUCCESS(Status)) {
            name[5] = L'W';
            MwLog(A, name, Trace->Write[i]);
            name[5] = L'R';
            MwLog(A, name, Trace->Read[i]);
        }
        for (ULONG phase = 0; phase < DpTracePhaseCount; phase++) {
            if (Trace->PhaseMask & (1u << phase)) {
                name[5] = phases[phase];
                MwLog(A, name, Trace->Snap[phase][i]);
            }
        }
    }
    MwLog(A, L"Dp_TrDone", D->ModeSets);
}

/* DP at T, its port scanning out FbAddr (Pitch bytes a line): VP1 through
 * Esmart1 on VPLL, VP0 through Esmart0 or VP2 through Esmart2 on a GPLL
 * or CPLL divider (D->Vp). Trace: Dp_Step (1 standby, 2 clock, 3 window, 4 timing, 5
 * link, 6 video, 7 released), Dp_Vpll or Dp_Dclk (parent << 28 | divider
 * << 20 | kHz), Dp_DclkPpm, Dp_Video5, Dp_Status. */
NTSTATUS MwDpModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_VP_REGS r;
    MW_VPLL v;
    MW_DP_DCLK c;
    MW_DP_VIDEO vid;
    MW_TIMING sent = *T;
    MW_REGW w[MW_ESMART_WRITES > MW_OVL_WRITES ? MW_ESMART_WRITES : MW_OVL_WRITES], en;
    DP_MODE_TRACE trace, *tr = NULL;
    ULONG n, fix;
    BOOLEAN div = MwDpClockIsDivider(D->Vp) != 0;
    NTSTATUS st;

    RtlZeroMemory(&v, sizeof(v));
    RtlZeroMemory(&c, sizeof(c));
    if (!D->Present || !Powered(A) || !MwHdmiPowered(A)) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    /* UsbcDpHotPlug: HPD low means the firmware dropped the screen and may
     * soon reset the PHY for the next one: no training on it now. */
    if (D->HotPlug && !(Rd(D->Grf, MW_VO1_GRF_SOC_CON0) & MW_VO1_HPD_CFG)) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_DEVICE_NOT_CONNECTED);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (div ? !MwDpDclkFor(T->Clock, D->GpllKhz, D->CpllKhz, D->TolPpm, &c) : !MwVpllFor(T->Clock, &v)) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    D->ModeSets++;
    /* The stream registers only take writes once the port runs and feeds
     * the controller its pixel clock (they read 0 while it is in standby):
     * program them after the port leaves standby, as Linux does. Confirmed
     * on the Vita with 2755's DpFix=1, 2026-12-05. */
    fix = (D->Vp == 0 ? MwSetting(A, L"DpFix", 0) : 0) | DP_FIX_VP_FIRST;
    if (MwSetting(A, L"DpTrace", 0) != 0) {
        MwSetSetting(A, L"DpTrace", 0);
        RtlZeroMemory(&trace, sizeof(trace));
        tr = &trace;
        tr->Fix = fix;
        tr->Size = (ULONG)T->HDisplay << 16 | T->VDisplay;
        tr->GateBefore = Rd(H->Cru, MW_CRU_GATE(61));
        tr->VpResetBefore = Rd(H->Cru, CRU_RESET61);
        tr->PixelResetBefore = Rd(H->Cru, CRU_RESET78);
    }
    if (fix & DP_FIX_PIXEL_RESET)
        Wr(H->Cru, CRU_RESET78, CRU_DP0_PIXEL_RESET << 16);
    if (fix & DP_FIX_VP_RESET)
        Wr(H->Cru, CRU_RESET61, 1u << (16 + 13));  /* SRST_D_VP0 */

    MwDpVpRegs(T, D->Vp, &r);
    if (div) {
        /* The stream's TU and blanking arithmetic uses the clock that is
         * really sent. */
        sent.Clock = c.Khz;
        D->ClkParent = c.Parent;
        D->ClkDiv = c.Div;
        D->ClkKhz = c.Khz;
        MwLog(A, L"Dp_Dclk", c.Parent << 28 | c.Div << 20 | (c.Khz & 0xFFFFF));
        MwLog(A, L"Dp_DclkPpm", c.Ppm);
    } else {
        MwLog(A, L"Dp_Vpll", v.M | v.P << 10 | v.S << 16 | v.Div << 20);
    }

    /* The old stream off (its audio first), the port off DP0, the port to
     * standby. */
    DpAudioOff(D);
    StreamEnable(D, tr, FALSE);
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, (fix & DP_FIX_IF_CFG_DONE) ? 0 : MW_IF_CFG_DONE_IMD);
    MwLog(A, L"Dp_Step", 1);
    MwLog(A, L"Dp_Hold", VpStandby(H));

    MwLog(A, L"Dp_Step", 2);
    st = div ? DivClock(A, &c) : Vp1Clock(A, &v);
    if (!NT_SUCCESS(st))
        goto fail;

    MwLog(A, L"Dp_Step", 3);
    if (D->Vp == 0) {
        /* VP0's overlay, urgency and Esmart0's fixed registers, once, as
         * the firmware writes them for HDMI on VP0 (hdmi.c); HDMI0 off
         * the port in case an HDMI mode set had it. */
        MwHdmiVp0Statics(A);
        D->TestHdmiRoute = (fix & DP_FIX_HDMI_IF) != 0;
        Wr(H->Vop, MW_VOP_HDMI0_IF_CTRL, D->TestHdmiRoute ? 0x80000033u : MW_IF_CFG_DONE_IMD);
        if (fix & DP_FIX_PORT_REGDONE)
            Wr(H->Vop, VOP_PORT_CTRL_IMD, 1u << 16);  /* reg_done_frm for VP0 */
        if (fix & DP_FIX_LUT_AXI)
            Rmw(H->Vop, VOP_AXI_LUT_CTRL, 1u << 9, 0);
    } else {
        /* VP2 through Esmart2: the Esmart line buffer mode that has all
         * four windows, as Android runs this handheld (dp_calc.h), once,
         * before the window is first enabled. Trace: Dp_LbMode (the value
         * written). */
        if (D->Vp == MW_DP_TRI_VP && !D->LbDone) {
            Wr(H->Vop, MW_VOP_SYS_PD_CTRL, MW_ESMART_LB_MODE(MW_ESMART_LB_4K4K2K2K));
            D->LbDone = TRUE;
            MwLog(A, L"Dp_LbMode", MW_ESMART_LB_MODE(MW_ESMART_LB_4K4K2K2K));
        }
        n = MwOvlWrites(D->Vp, MwEsmartLayerId(DP_ESMART(D), D->Vp), w);
        for (ULONG i = 0; i < n; i++)
            Wr(H->Vop, w[i].Off, w[i].Val);
    }
    n = MwEsmartWrites(DP_ESMART(D), D->Vp, T->HDisplay, T->VDisplay, Pitch, FbAddr, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Vop, w[i].Off, w[i].Val);
    en = MwEsmartEnable(DP_ESMART(D), TRUE);
    Wr(H->Vop, en.Off, en.Val);

    /* The port's timing with STANDBY set, VP_DSP_CTRL written whole once
     * (memory: project_rk3576_vop2_single_write); DP0 on it without EN. */
    MwLog(A, L"Dp_Step", 4);
    Wr(H->Vop, DP_VP_BASE(D) + 0x0C, r.ClkCtrl);
    Wr(H->Vop, DP_VP_BASE(D) + 0x00, r.DspCtrl | MW_VP_DSP_STANDBY);
    Wr(H->Vop, DP_VP_BASE(D) + 0x48, r.HTotalHsEnd);
    Wr(H->Vop, DP_VP_BASE(D) + 0x4C, r.HActStEnd);
    Wr(H->Vop, DP_VP_BASE(D) + 0x54, r.VActStEnd);
    Wr(H->Vop, DP_VP_BASE(D) + 0x50, r.VTotalVsEnd);
    Wr(H->Vop, DP_VP_BASE(D) + 0x34, r.PostHAct);
    Wr(H->Vop, DP_VP_BASE(D) + 0x38, r.PostVAct);
    Wr(H->Vop, DP_VP_BASE(D) + 0x3C, r.PostSclFactor);
    Wr(H->Vop, DP_VP_BASE(D) + 0x40, r.PostSclCtrl);
    Wr(H->Vop, DP_VP_BASE(D) + 0x30, r.PreScan);
    Wr(H->Vop, DP_VP_LINE_FLAG(D), r.LineFlag);
    if (fix & DP_FIX_IF_CFG_DONE)
        r.IfCtrl &= ~MW_IF_CFG_DONE_IMD;
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, MwDp0IfStaged(r.IfCtrl));
    Wr(H->Vop, MW_VOP_CFG_DONE, DP_CFG_DONE(D));

    /* The link: the sink to D0 (drm_dp_link_power_up waits 1 ms), trained. */
    MwLog(A, L"Dp_Step", 5);
    if (D->Caps.Rev >= 0x11) {
        (void)DpcdW1(D, MW_DPCD_SET_POWER, 1);
        Ms(1);
    }
    st = Train(A, D, &sent);
    TraceStream(D, tr, DpTraceTrain);
    if (!NT_SUCCESS(st))
        goto fail;

    MwLog(A, L"Dp_Step", 6);
    MwDpVideo(&sent, D->Rate, MW_DP_LANES, &vid);
    if (!(fix & (DP_FIX_VP_FIRST | DP_FIX_IF_FIRST)))
        ProgramStream(H, &vid, tr);
    MwLog(A, L"Dp_Video5", vid.Cfg5);

    MwLog(A, L"Dp_Step", 7);
    if (D->Vp == 0)
        Wr(H->Vop, DP_VP_INT_CLR(D), (1u << 4) << 16 | (1u << 4));      /* POST_BUF_EMPTY, as hdmi.c VpProgram */
    Wr(H->Vop, DP_VP_BASE(D) + 0x00, r.DspCtrl);
    Wr(H->Vop, MW_VOP_CFG_DONE, DP_CFG_DONE(D));
    TraceStream(D, tr, DpTraceCfg);
    if ((fix & DP_FIX_VP_FIRST) && !(fix & DP_FIX_IF_FIRST))
        ProgramStream(H, &vid, tr);

    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, r.IfCtrl);
    if (fix & DP_FIX_IF_CFG_DONE)
        Wr(H->Vop, MW_VOP_CFG_DONE, DP_CFG_DONE(D));
    TraceStream(D, tr, DpTraceIf);
    MwLog(A, L"Dp_IfCtrl", r.IfCtrl);
    if (fix & DP_FIX_IF_FIRST)
        ProgramStream(H, &vid, tr);
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_VFIFO_OVF);
    StreamEnable(D, tr, TRUE);
    Ms(40);
    /* A video FIFO overflow says the TU or the pixel clock is wrong. */
    MwLog(A, L"Dp_GenInt", Rd(D->Ctl, MW_DP_GEN_INT));
    TraceStream(D, tr, DpTraceFinal);
    LogModeTrace(A, tr, STATUS_SUCCESS);
    MwDpRegDump(A);
    DpAudioSetup(A);
    D->Live = TRUE;
    D->Wire = *T;
    MwLog(A, L"Dp_Status", 0);
    return STATUS_SUCCESS;

fail:
    D->ModeSetFails++;
    LogModeTrace(A, tr, st);
    MwLog(A, L"Dp_Status", (ULONG)st);
    MwDpPark(A);
    return st;
}
