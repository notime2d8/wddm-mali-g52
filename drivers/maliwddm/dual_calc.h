/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Two displays at once on the TaishanPi 3M (HdmiExtend, docs/DUAL-DISPLAY.md),
 * the arithmetic and the decisions: no register is touched here.
 *
 * The hardware arrangement is what Linux runs on this board (Armbian 7.3.5
 * mainline, and the vendor 6.1 kernel's register dump of 2026-11-17 in
 * tspi3m-backup/dsi-linux-dump-2026-11-17): HDMI on VP0, the MIPI DSI panel
 * on VP2. The firmware and the single-display driver put the panel on VP0,
 * and that stays so whenever the panel is the only output in use; the
 * panel moves to VP2 only while both outputs are.
 *
 *   window      VP0 shows Esmart0 (as today); VP2 shows Esmart1. Mainline
 *               rk3576_vop_win_data: Esmart0 possible_vp_mask VP0|VP2,
 *               Esmart1 VP1|VP2, layer_sel_id on VP2: Esmart0 0, Esmart1 1,
 *               Esmart2 2 (the vendor dump's OVL_LAYER_SEL(2) 0xfff2 with
 *               Esmart2), Esmart3 3; AXI bus and read IDs as the firmware's
 *               Vop2SetSmartWin table (Esmart1: bus 0, 0x12, 0x13).
 *   overlay     RK3576_OVL_CTRL(vp) 0x600 + vp * 0x100, OVL_LAYER_SEL
 *               0x604 + vp * 0x100 (0xf: layer off), the three mixers with
 *               the firmware's four values (memory:
 *               project_rk3576_vop2_mixers_stripes), BG_MIX_CTRL 0x670 +
 *               vp * 0x100 with BG_DLY 20 on VP0 and 16 on VP1/VP2
 *               (rk3576_vop2_setup_bg_dly).
 *   clock       dclk_vp2_src from CPLL (CLKSEL_CON147 [10:8] = 1, [7:0] =
 *               div - 1), DCLK_VP2 on it (CON147 bit 13 = 0), gates
 *               GATE_CON61 bit 12 and GATE_CON62 bit 1 (mainline
 *               clk-rk3576.c). The divider rounds up as the firmware's
 *               Vop2IfConfig does: CPLL 1 GHz / 15 = 66.67 MHz for the
 *               panel's 71 MHz mode, as Linux has it (clk_summary.txt).
 *   port        MIPI0_IF_CTRL MUX 2 with PCLK_DIV: 0x8010003b
 *               (hdmi_calc.h MwVpRegsPort, the vendor dump's value).
 *
 * tests/dual-host checks all of it against the vendor dump and against
 * the single-display driver's own sequences.
 *
 * Plain C with no WDK header, so that the host test can build it.
 */
#pragma once
#include "hdmi_calc.h"

/* ---- targets, sources, and where the panel's pixels come from ---- */

#define MW_DUAL_PANEL           0u      /* target (child) 0 on a DSI boot: the panel */
#define MW_DUAL_HDMI            1u      /* target (child) 1: HDMI */
#define MW_DUAL_SOURCES         2u
#define MW_DUAL_NONE            0xFFu

/* TripleDisplay (docs/SETTINGS.md): the panel, HDMI and DisplayPort at
 * once on the RG Vita Pro, a source and a target each. The panel stays
 * where the firmware lit it (VP1 through Esmart1), HDMI is on VP0 through
 * Esmart0 as always, and DisplayPort takes the port and the window nothing
 * else uses: VP2 through Esmart2 (dp_calc.h). */
#define MW_TRI_PANEL            0u      /* target (child) 0: the panel */
#define MW_TRI_HDMI             1u      /* target (child) 1: HDMI */
#define MW_TRI_DP               2u      /* target (child) 2: DisplayPort */
#define MW_TRI_SOURCES          3u
#define MW_SRC_MAX              3u      /* the most sources there ever are */

#define MW_PANEL_VP0            0u      /* the firmware's arrangement, and the single display's */
#define MW_PANEL_VP2            2u      /* while both outputs are in use: the second port, VP2 or VP1 (MW_HDMI.PanelPort) */
#define MW_PANEL_OFF            0xFu    /* no port drives MIPI0 (HDMI alone) */

typedef struct _MW_DUAL_PATH {
    mwh_u8 Src, Tgt;
    mwh_u8 RotIdentity;         /* 1: the path's rotation is identity or not pinned */
} MW_DUAL_PATH;

/* IsSupportedVidPn's answer for a topology (hpd.c reports it as Dual_IsSup):
 * 0 fine; 1 a source with two paths (clone, not offered); 2 a target with
 * two paths; 3 a source or target that does not exist; 4 more paths than
 * there are targets; 5 source 1 rotated (only source 0 rotates, display.c's
 * rotation is the adapter's, not per source). No path at all is fine: it is
 * everything being switched off. */
#define MW_DUAL_OK              0u
#define MW_DUAL_CLONE           1u
#define MW_DUAL_TGT_TWICE       2u
#define MW_DUAL_BAD_ID          3u
#define MW_DUAL_TOO_MANY        4u
#define MW_DUAL_ROTATED         5u

/* The same rules for Sources sources (2, or 3 with TripleDisplay): one
 * path per source and per target, sources below Sources, targets below
 * Targets, at most as many paths as there are of either, only source 0
 * rotated. */
MW_HC_INLINE unsigned MwSrcCheck(const MW_DUAL_PATH *P, unsigned N, unsigned Targets, unsigned Sources)
{
    if (N > Targets || N > Sources)
        return MW_DUAL_TOO_MANY;
    for (unsigned i = 0; i < N; i++) {
        if (P[i].Src >= Sources || P[i].Tgt >= Targets)
            return MW_DUAL_BAD_ID;
        for (unsigned j = 0; j < i; j++) {
            if (P[j].Src == P[i].Src)
                return MW_DUAL_CLONE;
            if (P[j].Tgt == P[i].Tgt)
                return MW_DUAL_TGT_TWICE;
        }
        if (P[i].Src != 0 && !P[i].RotIdentity)
            return MW_DUAL_ROTATED;
    }
    return MW_DUAL_OK;
}

MW_HC_INLINE unsigned MwDualCheck(const MW_DUAL_PATH *P, unsigned N, unsigned Targets)
{
    return MwSrcCheck(P, N, Targets, MW_DUAL_SOURCES);
}

/* Each source's target in a checked topology, MW_DUAL_NONE for a source
 * without a path. Tgt has Sources entries. */
MW_HC_INLINE void MwSrcMap(const MW_DUAL_PATH *P, unsigned N, mwh_u8 *Tgt, unsigned Sources)
{
    for (unsigned s = 0; s < Sources; s++)
        Tgt[s] = MW_DUAL_NONE;
    for (unsigned i = 0; i < N; i++)
        if (P[i].Src < Sources)
            Tgt[P[i].Src] = P[i].Tgt;
}

MW_HC_INLINE void MwDualMap(const MW_DUAL_PATH *P, unsigned N, mwh_u8 Tgt[MW_DUAL_SOURCES])
{
    MwSrcMap(P, N, Tgt, MW_DUAL_SOURCES);
}

/* Where the panel goes for the outputs in use. Nothing in use (every path
 * switched off): leave it where it is. MW_PANEL_VP2 is the panel's second
 * port, whichever it is (MwDualWinPort). */
MW_HC_INLINE unsigned MwDualPanelVpFor(int PanelOn, int HdmiOn, unsigned Cur)
{
    if (PanelOn && HdmiOn)
        return MW_PANEL_VP2;
    if (PanelOn)
        return MW_PANEL_VP0;
    if (HdmiOn)
        return MW_PANEL_OFF;
    return Cur;
}

/* ---- a panel the firmware lit on VP1 or VP2 (its "home" port) ----
 *
 * The RG Vita Pro's firmware can put the panel on VP1 through Esmart1, as
 * Android has it on that handheld (edk2-rk3576 PcdVop2MipiPort 1; Android's
 * register dump of December 1, 2026: MIPI0_IF_CTRL 0x80100037, VP1
 * OVL_LAYER_SEL with Esmart1 as id 2, dclk_vp1 from VPLL). VP0 is then
 * never the panel's: HDMI and DisplayPort have it to themselves, and the
 * panel neither moves nor is restored. MIPI0_IF_CTRL says which it is:
 * EN (bit 0) with MUX (bits 3:2) 1 or 2. Anything else, 0 included, is
 * the panel on VP0 as every earlier firmware has it. */
MW_HC_INLINE unsigned MwPanelHomeOf(mwh_u32 Mipi0IfCtrl)
{
    unsigned mux = (Mipi0IfCtrl >> 2) & 3;

    if ((Mipi0IfCtrl & 1) == 0)
        return 0;
    return (mux == 1 || mux == 2) ? mux : 0;
}

/* MwDualPanelVpFor for a panel whose home is its second port (Home 1 or
 * 2): in use it is there (MW_PANEL_VP2), whatever HDMI does; not in use
 * while HDMI is, it is dark but stays on its port (MW_PANEL_OFF: only the
 * backlight goes). Home 0: MwDualPanelVpFor. */
MW_HC_INLINE unsigned MwDualPanelVpForHome(int PanelOn, int HdmiOn, unsigned Cur, unsigned Home)
{
    if (Home == 0)
        return MwDualPanelVpFor(PanelOn, HdmiOn, Cur);
    if (PanelOn)
        return MW_PANEL_VP2;
    if (HdmiOn)
        return MW_PANEL_OFF;
    return Cur;
}

/* ---- the steps from one arrangement to the next ----
 *
 * hpd.c carries them out in this order, each under HwLock:
 *   PARK       VP2 to standby, Esmart1 off, VP2's layer off, MIPI0 off VP2
 *   PANEL_VP0  the panel on VP0 (hdmi.c MwHdmiDsiRestore, board-proven)
 *   PANEL_VP2  the panel onto VP2; VP0 to standby first if it was the
 *              panel's, else VP0 (HDMI) is not touched
 *   HDMI       HDMI on VP0 at the target's timing, if VP0 does not already
 *              drive it; MIPI0 is left alone while the panel is on VP2
 *   BL_ON/OFF  the panel's backlight
 * The backlight goes off before the panel loses its port and on after it
 * has one again, as the single-display switch does it (hpd.c Apply). */
#define MW_DSTEP_PARK           1u
#define MW_DSTEP_PANEL_VP0      2u
#define MW_DSTEP_PANEL_VP2      3u
#define MW_DSTEP_HDMI           4u
#define MW_DSTEP_BL_ON          5u
#define MW_DSTEP_BL_OFF         6u
#define MW_DSTEP_MAX            6u

MW_HC_INLINE unsigned MwDualSteps(unsigned Cur, unsigned Next, int HdmiOn, mwh_u8 *Out)
{
    unsigned n = 0;

    switch (Next) {
    case MW_PANEL_VP0:
        if (Cur == MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PARK;
        if (Cur != MW_PANEL_VP0)
            Out[n++] = MW_DSTEP_PANEL_VP0;
        if (Cur == MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_ON;
        break;
    case MW_PANEL_VP2:
        if (Cur != MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PANEL_VP2;
        if (Cur == MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_ON;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    case MW_PANEL_OFF:
        if (Cur != MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_OFF;
        if (Cur == MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PARK;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    default:
        break;
    }
    return n;
}

/* MwDualSteps for a panel at home on its second port (Home 1 or 2): no
 * step ever moves, restores or parks the panel. It is lit or dark by its
 * backlight alone, and HDMI is set on VP0 when it has a path. Home 0:
 * MwDualSteps. */
MW_HC_INLINE unsigned MwDualStepsHome(unsigned Cur, unsigned Next, int HdmiOn, unsigned Home, mwh_u8 *Out)
{
    unsigned n = 0;

    if (Home == 0)
        return MwDualSteps(Cur, Next, HdmiOn, Out);
    switch (Next) {
    case MW_PANEL_VP2:
        if (Cur == MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_ON;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    case MW_PANEL_OFF:
        if (Cur != MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_OFF;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    default:
        break;
    }
    return n;
}

/* The steps packed for the trace, a nibble each, first step lowest. */
MW_HC_INLINE mwh_u32 MwDualStepsPacked(const mwh_u8 *S, unsigned N)
{
    mwh_u32 v = 0;
    for (unsigned i = 0; i < N && i < 8; i++)
        v |= (mwh_u32)(S[i] & 0xF) << (4 * i);
    return v;
}

/* ---- the window a target is shown through ---- */

#define MW_VOP_CFG_DONE         0x000u
#define MW_ESMART_BASE(i)       (0x1800u + (mwh_u32)(i) * 0x200u)
#define MW_ESMART_CTRL1         0x04u
#define MW_ESMART_AXI_CTRL      0x08u
#define MW_ESMART_REGION0_CTRL  0x10u
#define MW_ESMART_YRGB_MST      0x14u
#define MW_ESMART_VIR           0x1Cu
#define MW_ESMART_ACT_INFO      0x20u
#define MW_ESMART_DSP_INFO      0x24u
#define MW_ESMART_DSP_ST        0x28u
#define MW_ESMART_SCL_CTRL      0x30u
#define MW_ESMART_SCL_FACTOR    0x34u
#define MW_ESMART_ALPHA_MAP     0xD8u
#define MW_ESMART_PORT_SEL      0xF4u
#define MW_ESMART_DLY_NUM       0xF8u

/* CFG_DONE for one port: CFG_DONE_EN, the port's bit and its write mask
 * (Vop2SetSmartWin: CFG_DONE_EN | BIT(vp) | BIT(vp) << 16). VP0 is the
 * 0x00018001 that scanout.c and hdmi.c write. */
MW_HC_INLINE mwh_u32 MwCfgDone(unsigned Vp)
{
    return 0x8000u | (1u << Vp) | (1u << (Vp + 16));
}

typedef struct _MW_DUAL_WIN {
    mwh_u32 Esmart;             /* 0..3 */
    mwh_u32 Vp;
    mwh_u32 Mst;                /* the window's YRGB_MST register */
    mwh_u32 Vir;
    mwh_u32 CfgDone;
} MW_DUAL_WIN;

/* FALSE when nothing shows the target in this arrangement (the panel with
 * MW_PANEL_OFF). MW_PANEL_VP2 is "the panel on its second port", which is
 * Port: VP2 on the TaishanPi 3M, VP1 on the Vita Pro (hpd.c KnownPanel).
 * Esmart1 can sit on either (mainline possible_vp_mask VP1|VP2) and is on
 * AXI bus 0 like Esmart0. */
MW_HC_INLINE int MwDualWinPort(unsigned Target, unsigned PanelVp, unsigned Port, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Target == MW_DUAL_HDMI) {
        esmart = 0;
        vp = 0;
    } else if (Target == MW_DUAL_PANEL && PanelVp == MW_PANEL_VP0) {
        esmart = 0;
        vp = 0;
    } else if (Target == MW_DUAL_PANEL && PanelVp == MW_PANEL_VP2 && (Port == 1 || Port == 2)) {
        esmart = 1;
        vp = Port;
    } else {
        return 0;
    }
    W->Esmart = esmart;
    W->Vp = vp;
    W->Mst = MW_ESMART_BASE(esmart) + MW_ESMART_YRGB_MST;
    W->Vir = MW_ESMART_BASE(esmart) + MW_ESMART_VIR;
    W->CfgDone = MwCfgDone(vp);
    return 1;
}

/* Source 0's window when there is one source (no HdmiExtend): the panel's
 * while the panel is shown, HDMI's (Esmart0 on VP0) while HDMI is. With
 * the panel on VP0 (Home 0) both are Esmart0 on VP0, which is what the
 * driver always wrote. */
MW_HC_INLINE void MwSingleWin(int Hdmi, unsigned Home, MW_DUAL_WIN *W)
{
    unsigned esmart = 0, vp = 0;

    if (!Hdmi && (Home == 1 || Home == 2)) {
        esmart = 1;
        vp = Home;
    }
    W->Esmart = esmart;
    W->Vp = vp;
    W->Mst = MW_ESMART_BASE(esmart) + MW_ESMART_YRGB_MST;
    W->Vir = MW_ESMART_BASE(esmart) + MW_ESMART_VIR;
    W->CfgDone = MwCfgDone(vp);
}

/* The TaishanPi 3M's arrangement, the panel's second port VP2. */
MW_HC_INLINE int MwDualWin(unsigned Target, unsigned PanelVp, MW_DUAL_WIN *W)
{
    return MwDualWinPort(Target, PanelVp, 2, W);
}

/* TripleDisplay's three windows (the vendor kernel's rk3576_vop_win_data:
 * Esmart0 and Esmart2 can sit on VP0 or VP2, Esmart1 and Esmart3 on VP1 or
 * VP2): the panel through Esmart1 on VP1, where the firmware lit it; HDMI
 * through Esmart0 on VP0; DisplayPort through Esmart2 on VP2. FALSE for a
 * panel that is not at home on VP1 (VP2 is DisplayPort's, and a panel on
 * VP0 would have HDMI's port) and for a target there is not. */
MW_HC_INLINE int MwTriWin(unsigned Target, unsigned PanelHome, MW_DUAL_WIN *W)
{
    static const mwh_u8 esmart[MW_TRI_SOURCES] = { 1, 0, 2 };
    static const mwh_u8 vp[MW_TRI_SOURCES] = { 1, 0, 2 };

    if (Target >= MW_TRI_SOURCES || PanelHome != 1)
        return 0;
    W->Esmart = esmart[Target];
    W->Vp = vp[Target];
    W->Mst = MW_ESMART_BASE(W->Esmart) + MW_ESMART_YRGB_MST;
    W->Vir = MW_ESMART_BASE(W->Esmart) + MW_ESMART_VIR;
    W->CfgDone = MwCfgDone(W->Vp);
    return 1;
}

/* ---- a port's own registers, for VP1 and VP2 (and VP0) ----
 *
 * RK3576 VOP2 (mainline rockchip_vop2_reg.c, RK3568 layout): each video
 * port's interrupt block is 0x10 apart from 0xA0 (CLR +4, RAW +0xC), its
 * line flag 4 apart from 0x70, its own registers 0x100 apart from 0xC00. */
#define MW_VP_BASE(vp)          (0xC00u + (mwh_u32)(vp) * 0x100u)
#define MW_VP_INT_CLR(vp)       (0x0A4u + (mwh_u32)(vp) * 0x10u)
#define MW_VP_INT_RAW(vp)       (0x0ACu + (mwh_u32)(vp) * 0x10u)
#define MW_VP_LINE_FLAG(vp)     (0x070u + (mwh_u32)(vp) * 4u)

/* ---- register writes, as lists hdmi.c writes in order ---- */

typedef struct _MW_REGW {
    mwh_u32 Off, Val;
} MW_REGW;

/* An Esmart window on a port, showing W x H at Addr with Pitch bytes per
 * line, ARGB8888, no scaling, at the origin. Only registers the firmware or
 * mainline write on a window enable, each written whole: the VOP2 is not
 * read back (hdmi.c). CTRL0 is left alone (its reset value has the
 * window's scale engine number, the vendor kernel's scale_engine_num, and
 * zero CSC/R2Y, which is RGB in and out). AXI_CTRL keeps bit 16, set in
 * every Esmart of the vendor dump, enabled or not. */
#define MW_ESMART_WRITES        12u
MW_HC_INLINE unsigned MwEsmartWrites(unsigned Esmart, unsigned Vp, unsigned W, unsigned H, unsigned Pitch,
                                     mwh_u32 Addr, MW_REGW *Out)
{
    static const mwh_u8 bus[4] = { 0, 0, 1, 1 };
    static const mwh_u8 yrid[4] = { 0x10, 0x12, 0x0A, 0x0C };
    static const mwh_u8 uvrid[4] = { 0x11, 0x13, 0x0B, 0x0D };
    mwh_u32 b = MW_ESMART_BASE(Esmart & 3);
    mwh_u32 size = ((mwh_u32)H - 1) << 16 | (((mwh_u32)W - 1) & 0xFFFF);
    unsigned n = 0;

    Out[n].Off = b + MW_ESMART_PORT_SEL;   Out[n++].Val = Vp & 3;
    Out[n].Off = b + MW_ESMART_DLY_NUM;    Out[n++].Val = 0;
    Out[n].Off = b + MW_ESMART_AXI_CTRL;   Out[n++].Val = 0x00010000u | (mwh_u32)bus[Esmart & 3] << 1;
    Out[n].Off = b + MW_ESMART_CTRL1;      Out[n++].Val = (mwh_u32)yrid[Esmart & 3] << 4 | (mwh_u32)uvrid[Esmart & 3] << 12;
    Out[n].Off = b + MW_ESMART_ALPHA_MAP;  Out[n++].Val = 0xFFFFFFFFu;
    Out[n].Off = b + MW_ESMART_SCL_CTRL;   Out[n++].Val = 0;
    Out[n].Off = b + MW_ESMART_SCL_FACTOR; Out[n++].Val = 0x10001000u;
    Out[n].Off = b + MW_ESMART_VIR;        Out[n++].Val = Pitch / 4;
    Out[n].Off = b + MW_ESMART_YRGB_MST;   Out[n++].Val = Addr;
    Out[n].Off = b + MW_ESMART_ACT_INFO;   Out[n++].Val = size;
    Out[n].Off = b + MW_ESMART_DSP_INFO;   Out[n++].Val = size;
    Out[n].Off = b + MW_ESMART_DSP_ST;     Out[n++].Val = 0;
    return n;
}

/* The window's enable, written after everything else (Vop2SetSmartWin
 * enables last): REGION0_CTRL with format 0 (ARGB8888) and EN, or 0. */
MW_HC_INLINE MW_REGW MwEsmartEnable(unsigned Esmart, int On)
{
    MW_REGW w;
    w.Off = MW_ESMART_BASE(Esmart & 3) + MW_ESMART_REGION0_CTRL;
    w.Val = On ? 1u : 0u;
    return w;
}

/* A primary's row pitch the window can read: whole 32-bit words, at least
 * the width, VIR's 16 bits of words, and no more than 63 pixels of padding.
 * The Direct3D driver renders straight into DWM's primaries with
 * Panfrost's row pitch, a multiple of 64 bytes: 4352 for the panel's 1080
 * pixels, not 4320. Until 7.11.47.2767 such a primary was refused and every
 * flip on the panel copied on the CPU (12 ms each, measured 2026-12-08);
 * now the window's VIR follows the primary (scanout.c MwScanFlip). */
MW_HC_INLINE int MwScanPitchOk(mwh_u32 Width, mwh_u32 Pitch)
{
    if (Width == 0 || (Pitch & 3u) || Pitch / 4u > 0xFFFFu)
        return 0;
    return Pitch / 4u >= Width && Pitch / 4u - Width <= 63u;
}

/* A window some earlier driver instance left enabled on memory this one
 * has no page-table entry for: REGION0_CTRL bit 0 set and YRGB_MST outside
 * the framebuffer [Fb, Fb + FbBytes). With the VOP2 IOMMU on, such a window
 * faults on every read and the IOMMU stalls the whole VOP2, the panel's
 * window included, so scanout.c turns it off before it enables paging. A
 * window on the framebuffer (the firmware's, or the one handed back) stays. */
MW_HC_INLINE int MwWinLeftover(mwh_u32 Region0Ctrl, mwh_u32 Mst, unsigned long long Fb, unsigned long long FbBytes)
{
    if (!(Region0Ctrl & 1u))
        return 0;
    return !(Mst >= Fb && Mst < Fb + FbBytes);
}

/* ScanFaultRetry (docs/SETTINGS.md). An IOMMU fault while a primary is
 * shown turns scan-out off (scanout.c MwScanCheck), and until now that was
 * for the rest of the start: every flip after it a CPU copy of the whole
 * frame. With the setting, scan-out is tried again once no fault has been
 * seen for that many seconds, a few times per start at most, so that a
 * cause that is still there costs a few short stalls and not a picture
 * that keeps stopping. The setting's seconds, at most ten minutes; 0 never
 * tries again, as before. */
#define MW_SCAN_RETRY_MAX_SEC   600u
#define MW_SCAN_RETRY_TRIES     3u

MW_HC_INLINE unsigned MwScanRetrySec(mwh_u32 Setting)
{
    return Setting > MW_SCAN_RETRY_MAX_SEC ? MW_SCAN_RETRY_MAX_SEC : Setting;
}

/* Whether to try again now. Armed: the last turn-off was the fault check's
 * (scan-out switched off by hand stays off). Tries: retries so far this
 * start. Now and LastFault: interrupt time, 100 ns units; LastFault is the
 * turn-off or any fault acknowledged since. */
MW_HC_INLINE int MwScanRetryDue(unsigned Sec, unsigned Tries, int Armed, unsigned long long Now,
                                unsigned long long LastFault)
{
    if (Sec == 0 || !Armed || Tries >= MW_SCAN_RETRY_TRIES || Now < LastFault)
        return 0;
    return Now - LastFault >= (unsigned long long)Sec * 10000000ull;
}

/* Layer selection ids by port (mainline rk3576_vop_win_data layer_sel_id),
 * 0xF where the window cannot go. */
MW_HC_INLINE unsigned MwEsmartLayerId(unsigned Esmart, unsigned Vp)
{
    static const mwh_u8 id[4][3] = {
        { 2, 0xF, 0 },          /* Esmart0 */
        { 0xF, 2, 1 },          /* Esmart1 */
        { 3, 0xF, 2 },          /* Esmart2 */
        { 0xF, 3, 3 },          /* Esmart3 */
    };
    return (Esmart < 4 && Vp < 3) ? id[Esmart][Vp] : 0xFu;
}

#define MW_OVL_CTRL(vp)         (0x600u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_LAYER_SEL(vp)    (0x604u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_MIX0(vp)         (0x620u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_BG_MIX_CTRL(vp)  (0x670u + (mwh_u32)(vp) * 0x100u)

/* A port's overlay with one layer, Esmart at zpos 0: RGB overlay, the
 * layer selection, the three mixers with the firmware's values, BG_DLY.
 * Layer 0xF: the port's layers all off (a port parked). */
#define MW_OVL_WRITES           15u
MW_HC_INLINE unsigned MwOvlWrites(unsigned Vp, unsigned LayerId, MW_REGW *Out)
{
    static const mwh_u32 mix[4] = { 0x00FF01A1u, 0x00FF0060u, 0x00000020u, 0x00000074u };
    unsigned n = 0;

    Out[n].Off = MW_OVL_CTRL(Vp);      Out[n++].Val = 0;
    Out[n].Off = MW_OVL_LAYER_SEL(Vp); Out[n++].Val = 0xFFF0u | (LayerId & 0xF);
    for (unsigned m = 0; m < 3; m++)
        for (unsigned k = 0; k < 4; k++) {
            Out[n].Off = MW_OVL_MIX0(Vp) + m * 0x10u + k * 4u;
            Out[n++].Val = mix[k];
        }
    Out[n].Off = MW_OVL_BG_MIX_CTRL(Vp);
    Out[n++].Val = (Vp == 0 ? 20u : 16u) << 24;
    return n;
}

/* VP0's overlay as the firmware's Vop2Dxe leaves it on every boot that
 * lights VP0 (the register dump of the working panel-on-VP0 state,
 * December 1, 2026: OVL_LAYER_SEL(0) 0xff20; Vop2Enable's mixer values;
 * BG_DLY 20): Cluster0, never enabled, as layer 0 and Esmart0 as layer 1.
 * On a boot with the panel at home on VP1 the firmware never touches VP0,
 * and the HDMI and DisplayPort mode sets, which assume this, write it
 * first (hdmi.c MwHdmiVp0Statics). The same arrangement, not the
 * one-layer 0xfff2, so that HDMI on VP0 runs under the conditions it has
 * always run under. */
#define MW_VP0_LAYER_SEL_FW     0x0000FF20u
#define MW_VP0_OVL_WRITES       15u
MW_HC_INLINE unsigned MwVp0OvlWrites(MW_REGW *Out)
{
    unsigned n = MwOvlWrites(0, 0xF, Out);

    for (unsigned i = 0; i < n; i++)
        if (Out[i].Off == MW_OVL_LAYER_SEL(0))
            Out[i].Val = MW_VP0_LAYER_SEL_FW;
    return n;
}

/* The rest of what Vop2Init and Vop2Enable write for VP0 and nothing else
 * does: the AXI urgency for port 0 (SYS_AXI_HURRY_CTRL0/1_IMD bit 24, read
 * as 0x01000000 in the dump and under Android with DP on VP0), the post
 * urgency in VP0_COLOR_BAR_CTRL (0x00640100, hdmi.c VP0_COLOR_BAR_FW), and
 * ACM out of bypass (VP0_ACM_CTRL bit 0 clear). */
#define MW_VOP_AXI_HURRY0       0x014u
#define MW_VOP_AXI_HURRY1       0x018u
#define MW_VOP_VP0_COLOR_BAR    0xC08u
#define MW_VOP_VP0_ACM_CTRL     0xCD0u
#define MW_VP0_MISC_WRITES      4u
MW_HC_INLINE unsigned MwVp0MiscWrites(MW_REGW *Out)
{
    unsigned n = 0;

    Out[n].Off = MW_VOP_AXI_HURRY0;    Out[n++].Val = 1u << 24;
    Out[n].Off = MW_VOP_AXI_HURRY1;    Out[n++].Val = 1u << 24;
    Out[n].Off = MW_VOP_VP0_COLOR_BAR; Out[n++].Val = 0x00640100u;
    Out[n].Off = MW_VOP_VP0_ACM_CTRL;  Out[n++].Val = 0;
    return n;
}

/* ---- the port's pixel clock ---- */

#define MW_CRU_CLKSEL(n)        (0x300u + (mwh_u32)(n) * 4u)
#define MW_CRU_GATE(n)          (0x800u + (mwh_u32)(n) * 4u)
#define MW_DCLK_GPLL            0u
#define MW_DCLK_CPLL            1u
#define MW_DCLK_VPLL            2u

/* The divider for Pixel kHz from Parent kHz, rounded up so the clock is
 * never above the mode's (Vop2IfConfig: (1000000 + clock - 1) / clock with
 * CPLL taken as 1 GHz), 1 to 256. 0 for no clock. */
MW_HC_INLINE unsigned MwDclkDiv(mwh_u32 ParentKhz, mwh_u32 PixelKhz)
{
    unsigned long long d;

    if (ParentKhz == 0 || PixelKhz == 0)
        return 0;
    d = ((unsigned long long)ParentKhz + PixelKhz - 1) / PixelKhz;
    if (d < 1)
        d = 1;
    if (d > 256)
        d = 256;
    return (unsigned)d;
}

/* dclk_vp<n>_src = Parent / Div and DCLK_VP<n> on it, with both gated
 * across the change: the same four steps as hdmi.c's DclkToCru for VP0
 * (gate, DCLK_VPn back on its source, the source's mux and divider,
 * ungate). Hiword-masked writes. */
#define MW_DCLK_WRITES          5u      /* 4 on VP0, where both gates are in one register */
MW_HC_INLINE unsigned MwDclkWrites(unsigned Vp, unsigned Parent, unsigned Div, MW_REGW *Out)
{
    /* source select register, source gate (con, bit), DCLK mux bit in
     * CLKSEL_CON147, DCLK gate (con, bit) */
    static const mwh_u8 sel[3] = { 145, 146, 147 };
    static const mwh_u8 srcGate[3][2] = { { 61, 10 }, { 61, 11 }, { 61, 12 } };
    static const mwh_u8 mux[3] = { 11, 12, 13 };
    static const mwh_u8 dclkGate[3][2] = { { 61, 13 }, { 62, 0 }, { 62, 1 } };
    unsigned n = 0;

    if (Vp > 2 || Div < 1 || Div > 256)
        return 0;
    Out[n].Off = MW_CRU_GATE(dclkGate[Vp][0]);
    Out[n++].Val = (1u << dclkGate[Vp][1]) << 16 | 1u << dclkGate[Vp][1];
    Out[n].Off = MW_CRU_CLKSEL(147);
    Out[n++].Val = (1u << mux[Vp]) << 16;
    Out[n].Off = MW_CRU_CLKSEL(sel[Vp]);
    Out[n++].Val = 0x7FFu << 16 | (Parent & 7) << 8 | (Div - 1);
    if (srcGate[Vp][0] == dclkGate[Vp][0]) {
        Out[n].Off = MW_CRU_GATE(srcGate[Vp][0]);
        Out[n++].Val = ((1u << srcGate[Vp][1]) | (1u << dclkGate[Vp][1])) << 16;
    } else {
        Out[n].Off = MW_CRU_GATE(srcGate[Vp][0]);
        Out[n++].Val = (1u << srcGate[Vp][1]) << 16;
        Out[n].Off = MW_CRU_GATE(dclkGate[Vp][0]);
        Out[n++].Val = (1u << dclkGate[Vp][1]) << 16;
    }
    return n;
}

/* ---- which source a primary belongs to ---- */

typedef struct _MW_DUAL_SRCSIZE {
    int Active;
    unsigned W, H;
} MW_DUAL_SRCSIZE;

/* By its size: the committed source mode it has. The runtime does not say
 * which source a primary is for when the UMD creates it, and DescribeAllocation
 * has to report that source's refresh rate. Both sources of the same size,
 * or neither: source 0, which is what the single-source driver answers. */
MW_HC_INLINE unsigned MwDualSourceOf(unsigned W, unsigned H, const MW_DUAL_SRCSIZE S[MW_DUAL_SOURCES])
{
    int m0 = S[0].Active && S[0].W == W && S[0].H == H;
    int m1 = S[1].Active && S[1].W == W && S[1].H == H;

    return (m1 && !m0) ? 1u : 0u;
}

/* The same for Sources sources, with a hint for sources of one size (two
 * monitors at 1920x1080 is the usual case with three displays): Hint is
 * the source the primary was last flipped on (SetVidPnSourceAddress names
 * it), MW_DUAL_NONE for one never flipped. One source of that size: that
 * one. Several: the hinted one if it is among them, else the lowest. None:
 * source 0. With two sources and no hint this is MwDualSourceOf. */
MW_HC_INLINE unsigned MwSrcSourceOf(unsigned W, unsigned H, const MW_DUAL_SRCSIZE *S, unsigned Sources,
                                    unsigned Hint)
{
    unsigned first = MW_DUAL_NONE;

    for (unsigned i = 0; i < Sources; i++) {
        if (!(S[i].Active && S[i].W == W && S[i].H == H))
            continue;
        if (i == Hint)
            return i;
        if (first == MW_DUAL_NONE)
            first = i;
    }
    return first == MW_DUAL_NONE ? 0u : first;
}
