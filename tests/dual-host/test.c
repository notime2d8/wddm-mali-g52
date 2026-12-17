// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/dual_calc.h (HdmiExtend, docs/DUAL-DISPLAY.md) against
 * what is known to work on the TaishanPi 3M:
 *
 *  - The panel on VP2 as the vendor 6.1 kernel ran it, from its register
 *    dump of 2026-11-17 (tspi3m-backup/dsi-linux-dump-2026-11-17,
 *    vop2-active-regs.txt): MIPI0_IF_CTRL 0x8010003b, VP2 timing words
 *    (0xe30 0x019f0008, 0xe34 0x00380358, 0xe38 0x00160516, 0xe48
 *    0x038c0008, 0xe4c 0x00380358, 0xe50 0x05250006, 0xe54 0x00160516),
 *    VP2_CLK_CTRL 0, BG_DLY 16 in 0x870's top byte, the window's size words
 *    0x04ff031f and VIR 0x320, OVL_LAYER_SEL(2) 0xfff2 for its Esmart2.
 *  - dclk_vp2 = CPLL / 15 = 66.67 MHz for the 71 MHz panel (clk_summary.txt).
 *  - For VP0, the four CRU writes of hdmi.c's DclkToCru, and CFG_DONE
 *    0x00018001 as scanout.c writes it.
 *  - The topology rules, the panel's port for each combination of outputs,
 *    and the steps between every pair of arrangements: never a port taken
 *    from the panel while its backlight is on, never the panel on two ports.
 *  - TripleDisplay: the topology rules for three sources, the three
 *    windows (Esmart1 on VP1, Esmart0 on VP0, Esmart2 on VP2), Esmart2's
 *    and VP2's overlay writes, the five CRU writes for dclk_vp2 = GPLL / 8,
 *    and which of three sources a primary is for.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/dual_calc.h"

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

/* The TaishanPi 3M's panel, as hpd.c's TspiPanel has it. */
static MW_TIMING panel(void)
{
    MW_TIMING t;
    memset(&t, 0, sizeof(t));
    t.Clock = 71000;
    t.HDisplay = 800;
    t.HSyncStart = 852;
    t.HSyncEnd = 860;
    t.HTotal = 908;
    t.VDisplay = 1280;
    t.VSyncStart = 1295;
    t.VSyncEnd = 1301;
    t.VTotal = 1317;
    return t;
}

static mwh_u32 find(const MW_REGW *W, unsigned N, mwh_u32 Off, int *Found)
{
    for (unsigned i = 0; i < N; i++)
        if (W[i].Off == Off) {
            *Found = 1;
            return W[i].Val;
        }
    *Found = 0;
    return 0;
}

static void test_vp2_against_vendor(void)
{
    MW_TIMING t = panel();
    MW_VP_REGS r;
    MW_REGW w[MW_ESMART_WRITES], o[MW_OVL_WRITES];
    unsigned n;
    int f;

    MwVpRegsPort(&t, 1, 2, &r);
    CHECK(r.IfCtrl == 0x8010003bu, "MIPI0 on VP2 0x%08x", r.IfCtrl);
    CHECK(r.PreScan == 0x019f0008u, "VP2 PRE_SCAN 0x%08x", r.PreScan);
    CHECK(r.PostHAct == 0x00380358u, "VP2 POST_DSP_HACT 0x%08x", r.PostHAct);
    CHECK(r.PostVAct == 0x00160516u, "VP2 POST_DSP_VACT 0x%08x", r.PostVAct);
    CHECK(r.HTotalHsEnd == 0x038c0008u, "VP2 HTOTAL 0x%08x", r.HTotalHsEnd);
    CHECK(r.HActStEnd == 0x00380358u, "VP2 HACT 0x%08x", r.HActStEnd);
    CHECK(r.VTotalVsEnd == 0x05250006u, "VP2 VTOTAL 0x%08x", r.VTotalVsEnd);
    CHECK(r.VActStEnd == 0x00160516u, "VP2 VACT 0x%08x", r.VActStEnd);
    CHECK(r.ClkCtrl == 0, "VP2_CLK_CTRL %u", r.ClkCtrl);
    CHECK(r.DspCtrl == MW_VP_OUT_MODE_P888, "VP2 out mode P888, no pre-dither: 0x%08x", r.DspCtrl);
    CHECK(r.PostSclFactor == 0x10001000u, "VP2 post scaler identity 0x%08x", r.PostSclFactor);

    n = MwEsmartWrites(1, 2, 800, 1280, 3200, 0x12340000u, w);
    CHECK(n == MW_ESMART_WRITES, "Esmart1 writes %u", n);
    CHECK(find(w, n, 0x1AF4, &f) == 2 && f, "Esmart1 PORT_SEL 2");
    CHECK(find(w, n, 0x1AF8, &f) == 0 && f, "Esmart1 DLY_NUM 0 (reset value 0x17)");
    CHECK(find(w, n, 0x1A20, &f) == 0x04ff031fu && f, "Esmart1 ACT_INFO as the vendor's window");
    CHECK(find(w, n, 0x1A24, &f) == 0x04ff031fu && f, "Esmart1 DSP_INFO as the vendor's window");
    CHECK(find(w, n, 0x1A1C, &f) == 0x320u && f, "Esmart1 VIR 800 words");
    CHECK(find(w, n, 0x1A14, &f) == 0x12340000u && f, "Esmart1 address");
    CHECK(find(w, n, 0x1A04, &f) == (0x12u << 4 | 0x13u << 12) && f, "Esmart1 AXI read IDs 0x12/0x13 (firmware table)");
    CHECK(find(w, n, 0x1A08, &f) == 0x00010000u && f, "Esmart1 AXI bus 0, bit 16 as in the dump");
    CHECK(find(w, n, 0x1AD8, &f) == 0xFFFFFFFFu && f, "Esmart1 alpha map opaque");
    CHECK(find(w, n, 0x1A34, &f) == 0x10001000u && f, "Esmart1 scaler identity");
    CHECK(MwEsmartEnable(1, 1).Off == 0x1A10 && MwEsmartEnable(1, 1).Val == 1, "Esmart1 enable");
    CHECK(MwEsmartEnable(1, 0).Val == 0, "Esmart1 disable");
    /* Esmart2 as the vendor kernel ran it: bus 1 (AXI_CTRL 0x00010002 in the dump). */
    n = MwEsmartWrites(2, 2, 800, 1280, 3200, 0, w);
    CHECK(find(w, n, 0x1C08, &f) == 0x00010002u && f, "Esmart2 AXI_CTRL as the dump");
    CHECK(find(w, n, 0x1CF4, &f) == 2 && f, "Esmart2 PORT_SEL as the dump");

    CHECK(MwEsmartLayerId(2, 2) == 2, "Esmart2 on VP2 is layer id 2 (dump 0xfff2)");
    CHECK(MwEsmartLayerId(1, 2) == 1, "Esmart1 on VP2 is layer id 1");
    CHECK(MwEsmartLayerId(0, 0) == 2, "Esmart0 on VP0 is layer id 2");
    CHECK(MwEsmartLayerId(1, 0) == 0xF, "Esmart1 cannot go on VP0");
    n = MwOvlWrites(2, MwEsmartLayerId(2, 2), o);
    CHECK(n == MW_OVL_WRITES, "overlay writes %u", n);
    CHECK(find(o, n, 0x804, &f) == 0xfff2u && f, "OVL_LAYER_SEL(2) as the dump");
    CHECK((find(o, n, 0x870, &f) >> 24) == 0x10 && f, "BG_DLY 16 on VP2 as the dump");
    CHECK(find(o, n, 0x800, &f) == 0 && f, "OVL_CTRL(2) RGB");
    CHECK(find(o, n, 0x820, &f) == 0x00FF01A1u && find(o, n, 0x84C, &f) == 0x74u, "VP2 mixers, the firmware's values");
    n = MwOvlWrites(0, 2, o);
    CHECK(find(o, n, 0x604, &f) == 0xfff2u && (find(o, n, 0x670, &f) >> 24) == 20, "VP0 overlay: Esmart0, BG_DLY 20");
    n = MwOvlWrites(2, 0xF, o);
    CHECK(find(o, n, 0x804, &f) == 0xffffu, "a parked VP2 has every layer off");
}

/* The Vita Pro's TD4310, as hpd.c's VitaPanel has it, and its second port
 * VP1 (the vendor 6.1 kernel's dsi_in_vp1 in rk3576-rg-vita-pro.dts). No
 * register dump of the Vita Pro's vendor kernel was available: the values
 * are checked against the firmware's Vop2IfConfig arithmetic for VP1 and
 * against what the same functions give for VP2 and VP0, which the
 * TaishanPi 3M dump and hdmi.c's board-proven constants pin down. */
static MW_TIMING vita_panel(void)
{
    MW_TIMING t;
    memset(&t, 0, sizeof(t));
    t.Clock = 140020;
    t.HDisplay = 1080;
    t.HSyncStart = 1130;
    t.HSyncEnd = 1134;
    t.HTotal = 1184;
    t.VDisplay = 1920;
    t.VSyncStart = 1935;
    t.VSyncEnd = 1939;
    t.VTotal = 1971;
    return t;
}

static void test_vita_vp1(void)
{
    MW_TIMING t = vita_panel();
    MW_VP_REGS r;
    MW_REGW w[MW_ESMART_WRITES], o[MW_OVL_WRITES], c[MW_DCLK_WRITES];
    MW_DUAL_WIN win;
    unsigned n;
    int f;

    /* 60.0 Hz at the panel's own clock, as the firmware's NativeMode. */
    CHECK((unsigned)((140020000ull + (1184u * 1971u) / 2) / (1184u * 1971u)) == 60, "Vita panel 60 Hz");

    MwVpRegsPort(&t, 1, 1, &r);
    CHECK(r.IfCtrl == 0x80100037u, "MIPI0 on VP1: MUX 1, PCLK_DIV (pixel rate 1), PIN_POL 3: 0x%08x", r.IfCtrl);
    CHECK(r.HTotalHsEnd == 0x04a00004u, "VP1 HTOTAL 1184, HSYNC 4: 0x%08x", r.HTotalHsEnd);
    CHECK(r.HActStEnd == 0x0036046eu, "VP1 HACT 54..1134: 0x%08x", r.HActStEnd);
    CHECK(r.VTotalVsEnd == 0x07b30004u, "VP1 VTOTAL 1971, VSYNC 4: 0x%08x", r.VTotalVsEnd);
    CHECK(r.VActStEnd == 0x002407a4u, "VP1 VACT 36..1956: 0x%08x", r.VActStEnd);
    CHECK(r.PostHAct == r.HActStEnd && r.PostVAct == r.VActStEnd, "VP1 post scaler passes the even panel through");
    CHECK(r.PostSclFactor == 0x10001000u && r.PostSclCtrl == 0, "VP1 post scaler identity");
    CHECK(r.PreScan == 0x022b0008u, "VP1 PRE_SCAN BG_DLY 16 + 540 - 1, HSYNC 8 minimum: 0x%08x", r.PreScan);
    CHECK(r.ClkCtrl == 0, "VP1_CLK_CTRL 0: one pixel per clock (vendor rk3576 pixel_rate 1)");
    CHECK(r.DspCtrl == MW_VP_OUT_MODE_P888, "VP1 P888");
    CHECK(r.LineFlag == (0x7a4u << 16 | 0x7a4u), "VP1 line flag at the end of the active lines");

    /* The firmware's own panel on VP0, which MwHdmiDsiRestore puts back. */
    MwVpRegsPort(&t, 1, 0, &r);
    CHECK(r.IfCtrl == 0x80000033u, "MIPI0 on VP0 as the firmware writes it: 0x%08x", r.IfCtrl);
    CHECK(r.ClkCtrl == 1, "VP0_CLK_CTRL core div 1 (two pixels per clock)");

    /* dclk_vp1_src = CPLL / 8 = 125 MHz: what Vop2IfConfig computes for the
     * panel's 140.02 MHz, and its four CRU writes for VP1. */
    CHECK(MwDclkDiv(1000000, 140020) == 8, "CPLL / 8 for the Vita panel");
    n = MwDclkWrites(1, MW_DCLK_CPLL, 8, c);
    CHECK(n == 5, "VP1 five writes (two gate registers), got %u", n);
    CHECK(c[0].Off == 0x8F8 && c[0].Val == 0x00010001u, "gate DCLK_VP1 (GATE_CON62 bit 0) 0x%x 0x%08x", c[0].Off, c[0].Val);
    CHECK(c[1].Off == 0x54C && c[1].Val == 0x10000000u, "DCLK_VP1 on its source (CLKSEL_CON147 bit 12 = 0) 0x%08x", c[1].Val);
    CHECK(c[2].Off == 0x548 && c[2].Val == (0x7FFu << 16 | 1u << 8 | 7), "dclk_vp1_src CPLL / 8 (CLKSEL_CON146) 0x%08x", c[2].Val);
    CHECK(c[3].Off == 0x8F4 && c[3].Val == 0x08000000u, "ungate dclk_vp1_src (GATE_CON61 bit 11) 0x%08x", c[3].Val);
    CHECK(c[4].Off == 0x8F8 && c[4].Val == 0x00010000u, "ungate DCLK_VP1 0x%08x", c[4].Val);

    /* Esmart1 on VP1: layer id 2, the panel's 1080 x 1920 at 4320 bytes a line. */
    CHECK(MwEsmartLayerId(1, 1) == 2, "Esmart1 on VP1 is layer id 2");
    n = MwEsmartWrites(1, 1, 1080, 1920, 4320, 0x0f000000u, w);
    CHECK(find(w, n, 0x1AF4, &f) == 1 && f, "Esmart1 PORT_SEL 1");
    CHECK(find(w, n, 0x1A20, &f) == 0x077f0437u && f, "Esmart1 ACT_INFO 1920 x 1080 - 1");
    CHECK(find(w, n, 0x1A1C, &f) == 1080u && f, "Esmart1 VIR 1080 words");
    n = MwOvlWrites(1, MwEsmartLayerId(1, 1), o);
    CHECK(find(o, n, 0x704, &f) == 0xfff2u && f, "OVL_LAYER_SEL(1) Esmart1");
    CHECK((find(o, n, 0x770, &f) >> 24) == 16 && f, "BG_DLY 16 on VP1");

    /* The second port's registers (hdmi.c's VP2 constants before PanelPort). */
    CHECK(MW_VP_INT_CLR(2) == 0x0C4 && MW_VP_INT_RAW(2) == 0x0CC && MW_VP_LINE_FLAG(2) == 0x078 &&
          MW_VP_BASE(2) == 0xE00 && MwCfgDone(2) == 0x00048004u, "VP2 registers as hdmi.c had them");
    CHECK(MW_VP_INT_CLR(0) == 0x0A4 && MW_VP_INT_RAW(0) == 0x0AC && MW_VP_LINE_FLAG(0) == 0x070 &&
          MW_VP_BASE(0) == 0xC00 && MwCfgDone(0) == 0x00018001u, "VP0 registers as hdmi.c has them");
    CHECK(MW_VP_INT_CLR(1) == 0x0B4 && MW_VP_INT_RAW(1) == 0x0BC && MW_VP_LINE_FLAG(1) == 0x074 &&
          MW_VP_BASE(1) == 0xD00 && MwCfgDone(1) == 0x00028002u, "VP1 registers");

    /* The panel's window while both outputs are in use. */
    CHECK(MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 1, &win) && win.Esmart == 1 && win.Vp == 1 &&
          win.Mst == 0x1A14 && win.CfgDone == 0x00028002u, "Vita panel on VP1 through Esmart1");
    CHECK(MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 2, &win) && win.Vp == 2 && win.CfgDone == 0x00048004u,
          "TaishanPi panel on VP2 through Esmart1");
    CHECK(MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP0, 1, &win) && win.Esmart == 0 && win.Vp == 0,
          "the panel alone stays on VP0");
    CHECK(MwDualWinPort(MW_DUAL_HDMI, MW_PANEL_VP2, 1, &win) && win.Esmart == 0 && win.Vp == 0,
          "HDMI on VP0 whatever the panel's port");
    CHECK(!MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 0, &win) && !MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 3, &win),
          "no second port 0 or 3");
    CHECK(!MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_OFF, 1, &win), "the panel off has no window");
    {
        MW_DUAL_WIN a, b;
        int ha = MwDualWin(MW_DUAL_PANEL, MW_PANEL_VP2, &a), hb = MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 2, &b);
        CHECK(ha == hb && memcmp(&a, &b, sizeof(a)) == 0, "MwDualWin is the VP2 arrangement");
    }

    /* Two sources of different sizes: a primary's source is found by size. */
    {
        MW_DUAL_SRCSIZE sz[2] = { { 1, 1080, 1920 }, { 1, 1920, 1080 } };
        CHECK(MwDualSourceOf(1920, 1080, sz) == 1 && MwDualSourceOf(1080, 1920, sz) == 0,
              "Vita panel portrait and HDMI 1080p tell apart");
        sz[0].W = 1920;
        sz[0].H = 1080;
        CHECK(MwDualSourceOf(1920, 1080, sz) == 0, "the panel rotated to 1920x1080 next to HDMI 1080p: source 0 (known limit)");
    }
}

static void test_clock(void)
{
    MW_REGW w[MW_DCLK_WRITES];
    unsigned n, div;

    div = MwDclkDiv(1000000, 71000);
    CHECK(div == 15, "CPLL / 15 for 71 MHz, got %u", div);
    CHECK(1000000 / div == 66666, "66.67 MHz as Linux's dclk_vp2");
    CHECK(MwDclkDiv(1000000, 1000000) == 1 && MwDclkDiv(1000000, 1000) == 256, "divider clamped to 1..256");
    CHECK(MwDclkDiv(0, 71000) == 0 && MwDclkDiv(1000000, 0) == 0, "no clock, no divider");
    CHECK(MwDclkDiv(1188000, 71000) == 17, "GPLL: rounded up, never above the mode");

    /* VP0: exactly hdmi.c's DclkToCru(H, 15). */
    n = MwDclkWrites(0, MW_DCLK_CPLL, 15, w);
    CHECK(n == 4, "VP0 four writes, got %u", n);
    CHECK(w[0].Off == 0x8F4 && w[0].Val == 0x20002000u, "gate DCLK_VP0 0x%x 0x%08x", w[0].Off, w[0].Val);
    CHECK(w[1].Off == 0x54C && w[1].Val == 0x08000000u, "DCLK_VP0 on its source 0x%08x", w[1].Val);
    CHECK(w[2].Off == 0x544 && w[2].Val == (0x7FFu << 16 | 1u << 8 | 14), "dclk_vp0_src CPLL/15 0x%08x", w[2].Val);
    CHECK(w[3].Off == 0x8F4 && w[3].Val == ((1u << 10 | 1u << 13) << 16), "ungate 0x%08x", w[3].Val);

    /* VP2: CLKSEL_CON147 [10:0] and bit 13, GATE_CON61 bit 12, GATE_CON62 bit 1. */
    n = MwDclkWrites(2, MW_DCLK_CPLL, 15, w);
    CHECK(n == 5, "VP2 five writes, got %u", n);
    CHECK(w[0].Off == 0x8F8 && w[0].Val == 0x00020002u, "gate DCLK_VP2 0x%x 0x%08x", w[0].Off, w[0].Val);
    CHECK(w[1].Off == 0x54C && w[1].Val == 0x20000000u, "DCLK_VP2 on dclk_vp2_src 0x%08x", w[1].Val);
    CHECK(w[2].Off == 0x54C && w[2].Val == (0x7FFu << 16 | 1u << 8 | 14), "dclk_vp2_src CPLL/15 0x%08x", w[2].Val);
    CHECK((w[2].Val >> 16 & (1u << 11 | 1u << 12 | 1u << 13)) == 0, "the source write leaves the three DCLK muxes alone");
    CHECK(w[3].Off == 0x8F4 && w[3].Val == (1u << 12) << 16, "ungate dclk_vp2_src");
    CHECK(w[4].Off == 0x8F8 && w[4].Val == (1u << 1) << 16, "ungate DCLK_VP2");
    CHECK(MwDclkWrites(3, MW_DCLK_CPLL, 15, w) == 0 && MwDclkWrites(2, MW_DCLK_CPLL, 0, w) == 0, "refused");
}

static void test_topology(void)
{
    MW_DUAL_PATH p[3];
    mwh_u8 t[2];

    CHECK(MwScanPitchOk(1080, 4320), "pitch: the panel's 1080 pixels unpadded");
    CHECK(MwScanPitchOk(1080, 4352), "pitch: padded to 64 bytes (the Direct3D driver's primaries)");
    CHECK(MwScanPitchOk(1920, 7680), "pitch: 1920 pixels");
    CHECK(!MwScanPitchOk(1080, 4316), "pitch: shorter than the width");
    CHECK(!MwScanPitchOk(1080, 4322), "pitch: not whole words");
    CHECK(MwScanPitchOk(1080, 4320 + 252), "pitch: 63 pixels of padding");
    CHECK(!MwScanPitchOk(1080, 4320 + 256), "pitch: 64 pixels of padding is someone else's layout");
    CHECK(!MwScanPitchOk(0, 0), "pitch: no width");
    CHECK(!MwScanPitchOk(65530, 65536u * 4u), "pitch: more words than VIR holds");
    CHECK(!MwWinLeftover(0, 0x50000000u, 0xF0000000ull, 0x800000ull), "leftover: a window that is off");
    CHECK(!MwWinLeftover(1, 0xF0000000u, 0xF0000000ull, 0x800000ull), "leftover: on the framebuffer's first byte");
    CHECK(!MwWinLeftover(1, 0xF07FFFFCu, 0xF0000000ull, 0x800000ull), "leftover: on its last word");
    CHECK(MwWinLeftover(1, 0xF0800000u, 0xF0000000ull, 0x800000ull), "leftover: just past the framebuffer");
    CHECK(MwWinLeftover(1, 0xEFFFF000u, 0xF0000000ull, 0x800000ull), "leftover: just below it");
    CHECK(MwWinLeftover(0x00000001u, 0xFBBBD000u, 0xF0000000ull, 0x800000ull), "leftover: an old DisplayPort framebuffer");
    CHECK(!MwWinLeftover(0x00000001u, 0xFFFFF000u, 0xFF800000ull, 0x800000ull), "leftover: a framebuffer ending at 4 GB");
    /* ScanFaultRetry: 1 s is 10000000 units of interrupt time. */
    CHECK(MwScanRetrySec(0) == 0 && MwScanRetrySec(5) == 5 && MwScanRetrySec(600) == 600 &&
              MwScanRetrySec(601) == 600 && MwScanRetrySec(0xFFFFFFFFu) == 600, "retry: the setting's seconds");
    CHECK(!MwScanRetryDue(0, 0, 1, 1000000000ull, 0), "retry: setting 0 never tries again");
    CHECK(!MwScanRetryDue(5, 0, 0, 1000000000ull, 0), "retry: scan-out switched off by hand stays off");
    CHECK(!MwScanRetryDue(5, 0, 1, 149999999ull, 100000000ull), "retry: just under 5 s after the fault");
    CHECK(MwScanRetryDue(5, 0, 1, 150000000ull, 100000000ull), "retry: 5 s after the fault");
    CHECK(MwScanRetryDue(5, 2, 1, 150000000ull, 100000000ull), "retry: the third try");
    CHECK(!MwScanRetryDue(5, 3, 1, 1000000000ull, 0), "retry: no fourth try");
    CHECK(!MwScanRetryDue(5, 0, 1, 100000000ull, 100000001ull), "retry: a fault stamped after now");
    CHECK(MwScanRetryDue(600, 0, 1, 6000000000ull + 7ull, 7ull), "retry: ten minutes, no overflow");
    CHECK(MwDualCheck(p, 0, 2) == MW_DUAL_OK, "no path: everything off");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "panel alone on source 0");
    p[0] = (MW_DUAL_PATH){ 0, 1, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "HDMI alone on source 0");
    p[0] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "HDMI alone on source 1");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    p[1] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_OK, "extend");
    MwDualMap(p, 2, t);
    CHECK(t[0] == 0 && t[1] == 1, "extend map %u %u", t[0], t[1]);
    p[0] = (MW_DUAL_PATH){ 0, 1, 0 };
    p[1] = (MW_DUAL_PATH){ 1, 0, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_OK, "extend the other way round, source 0 rotated");
    MwDualMap(p, 2, t);
    CHECK(t[0] == 1 && t[1] == 0, "swapped map");
    p[1] = (MW_DUAL_PATH){ 1, 0, 0 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_ROTATED, "source 1 rotated");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    p[1] = (MW_DUAL_PATH){ 0, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_CLONE, "clone refused");
    p[1] = (MW_DUAL_PATH){ 1, 0, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_TGT_TWICE, "two sources on the panel");
    p[1] = (MW_DUAL_PATH){ 2, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_BAD_ID, "source 2");
    p[1] = (MW_DUAL_PATH){ 1, 2, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_BAD_ID, "target 2");
    p[2] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 3, 2) == MW_DUAL_TOO_MANY, "three paths");
    MwDualMap(p, 0, t);
    CHECK(t[0] == MW_DUAL_NONE && t[1] == MW_DUAL_NONE, "empty map");

    CHECK(MwDualPanelVpFor(1, 0, MW_PANEL_VP2) == MW_PANEL_VP0, "panel alone: VP0, as the single display");
    CHECK(MwDualPanelVpFor(1, 1, MW_PANEL_VP0) == MW_PANEL_VP2, "both: panel on VP2");
    CHECK(MwDualPanelVpFor(0, 1, MW_PANEL_VP2) == MW_PANEL_OFF, "HDMI alone: panel off");
    for (unsigned c = 0; c < 3; c++) {
        unsigned cur = c == 0 ? MW_PANEL_VP0 : c == 1 ? MW_PANEL_VP2 : MW_PANEL_OFF;
        CHECK(MwDualPanelVpFor(0, 0, cur) == cur, "nothing on: stays");
    }
}

/* Every step list between every pair of arrangements, run on a model of
 * the hardware: where the panel is, whether VP0 is HDMI's, the backlight. */
static void test_steps(void)
{
    static const unsigned vps[3] = { MW_PANEL_VP0, MW_PANEL_VP2, MW_PANEL_OFF };
    mwh_u8 s[8];
    unsigned n;

    for (unsigned a = 0; a < 3; a++)
        for (unsigned b = 0; b < 3; b++)
            for (int hdmi = 0; hdmi <= 1; hdmi++) {
                unsigned cur = vps[a], next = vps[b];
                /* The model. The panel's port; VP0 is the panel's when it is
                 * on VP0, else HDMI's or nobody's; the backlight is on when
                 * the panel has a port. */
                unsigned panel = cur;
                int bl = cur != MW_PANEL_OFF, vp0hdmi = cur != MW_PANEL_VP0, ok = 1, sawHdmi = 0;
                int hdmiNeeded = hdmi && next != MW_PANEL_VP0;

                if (next == MW_PANEL_OFF && !hdmi)
                    continue;   /* the panel off means HDMI alone (MwDualPanelVpFor) */

                n = MwDualSteps(cur, next, hdmiNeeded, s);
                CHECK(n <= 8, "%u steps", n);
                for (unsigned i = 0; i < n; i++) {
                    switch (s[i]) {
                    case MW_DSTEP_PARK:
                        ok &= panel == MW_PANEL_VP2;
                        /* Going dark for good: the backlight first. */
                        if (next == MW_PANEL_OFF)
                            ok &= !bl;
                        panel = MW_PANEL_OFF;
                        break;
                    case MW_DSTEP_PANEL_VP0:
                        ok &= panel == MW_PANEL_OFF;    /* never on two ports */
                        panel = MW_PANEL_VP0;
                        vp0hdmi = 0;
                        break;
                    case MW_DSTEP_PANEL_VP2:
                        ok &= panel != MW_PANEL_VP2;
                        if (panel == MW_PANEL_VP0)
                            vp0hdmi = 0;        /* VP0 in standby, nobody's */
                        panel = MW_PANEL_VP2;
                        break;
                    case MW_DSTEP_HDMI:
                        /* The mode set takes VP0, and MIPI0 off it if the
                         * panel was there (hdmi.c VpProgram): only dark. */
                        if (panel == MW_PANEL_VP0) {
                            ok &= !bl;
                            panel = MW_PANEL_OFF;
                        }
                        vp0hdmi = 1;
                        sawHdmi = 1;
                        break;
                    case MW_DSTEP_BL_ON:
                        ok &= panel != MW_PANEL_OFF;
                        bl = 1;
                        break;
                    case MW_DSTEP_BL_OFF:
                        bl = 0;
                        break;
                    default:
                        ok = 0;
                    }
                }
                CHECK(ok, "steps from %u to %u valid", cur, next);
                CHECK(panel == next, "from %u to %u the panel ends on %u", cur, next, panel);
                CHECK(bl == (next != MW_PANEL_OFF), "from %u to %u backlight %d", cur, next, bl);
                CHECK(!hdmiNeeded || (sawHdmi && vp0hdmi), "from %u to %u HDMI set", cur, next);
                CHECK(n > 0 || (cur == next && !hdmiNeeded), "from %u to %u: steps when anything changes", cur, next);
            }

    /* The common ones, spelled out. */
    n = MwDualSteps(MW_PANEL_VP0, MW_PANEL_VP2, 1, s);
    CHECK(n == 2 && s[0] == MW_DSTEP_PANEL_VP2 && s[1] == MW_DSTEP_HDMI, "plug HDMI, extend: panel to VP2 then HDMI");
    CHECK(MwDualStepsPacked(s, n) == 0x43u, "packed 0x%x", MwDualStepsPacked(s, n));
    n = MwDualSteps(MW_PANEL_VP2, MW_PANEL_VP0, 0, s);
    CHECK(n == 2 && s[0] == MW_DSTEP_PARK && s[1] == MW_DSTEP_PANEL_VP0, "unplug: park VP2, panel back on VP0");
    n = MwDualSteps(MW_PANEL_VP2, MW_PANEL_OFF, 1, s);
    CHECK(n == 3 && s[0] == MW_DSTEP_BL_OFF && s[1] == MW_DSTEP_PARK && s[2] == MW_DSTEP_HDMI, "second screen only");
    n = MwDualSteps(MW_PANEL_OFF, MW_PANEL_VP2, 1, s);
    CHECK(n == 3 && s[0] == MW_DSTEP_PANEL_VP2 && s[1] == MW_DSTEP_BL_ON && s[2] == MW_DSTEP_HDMI, "HDMI only to extend");
    n = MwDualSteps(MW_PANEL_VP0, MW_PANEL_VP0, 0, s);
    CHECK(n == 0, "panel alone stays: nothing written");
}

static void test_windows(void)
{
    MW_DUAL_WIN w;

    CHECK(MwDualWin(MW_DUAL_HDMI, MW_PANEL_VP2, &w) && w.Esmart == 0 && w.Vp == 0 && w.Mst == 0x1814 &&
              w.CfgDone == 0x00018001u, "HDMI: Esmart0 on VP0 as scanout.c");
    CHECK(MwDualWin(MW_DUAL_PANEL, MW_PANEL_VP0, &w) && w.Mst == 0x1814 && w.Vir == 0x181C && w.CfgDone == 0x00018001u,
          "panel alone: Esmart0 on VP0, the single display's");
    CHECK(MwDualWin(MW_DUAL_PANEL, MW_PANEL_VP2, &w) && w.Esmart == 1 && w.Vp == 2 && w.Mst == 0x1A14 &&
              w.Vir == 0x1A1C && w.CfgDone == 0x00048004u, "panel with HDMI: Esmart1 on VP2, CFG_DONE 0x%08x", w.CfgDone);
    CHECK(!MwDualWin(MW_DUAL_PANEL, MW_PANEL_OFF, &w), "panel off: no window");
    CHECK(!MwDualWin(5, MW_PANEL_VP0, &w), "no such target");
    CHECK(MwCfgDone(1) == 0x00028002u, "VP1 CFG_DONE");
    /* Each window may go on its port (mainline possible_vp_mask). */
    CHECK(MwEsmartLayerId(0, 0) != 0xF && MwEsmartLayerId(1, 2) != 0xF, "windows allowed on their ports");
}

static void test_source_of(void)
{
    MW_DUAL_SRCSIZE s[2] = { { 1, 800, 1280 }, { 1, 2560, 1440 } };

    CHECK(MwDualSourceOf(800, 1280, s) == 0, "panel primary is source 0's");
    CHECK(MwDualSourceOf(2560, 1440, s) == 1, "HDMI primary is source 1's");
    CHECK(MwDualSourceOf(1920, 1080, s) == 0, "unknown size: source 0");
    s[1].Active = 0;
    CHECK(MwDualSourceOf(2560, 1440, s) == 0, "source 1 off: source 0");
    s[0] = (MW_DUAL_SRCSIZE){ 1, 2560, 1440 };
    s[1] = (MW_DUAL_SRCSIZE){ 1, 800, 1280 };
    CHECK(MwDualSourceOf(800, 1280, s) == 1 && MwDualSourceOf(2560, 1440, s) == 0, "swapped sources");
    s[1] = (MW_DUAL_SRCSIZE){ 1, 2560, 1440 };
    CHECK(MwDualSourceOf(2560, 1440, s) == 0, "same size on both: source 0");
}

/* The panel at home on VP1 (Vita Pro firmware with PcdVop2MipiPort 1), as
 * Android has it on the same handheld (register dumps of
 * December 1, 2026): MIPI0_IF_CTRL 0x80100037, Esmart1 as VP1's layer id 2
 * with port select 1. And VP0 written as the firmware leaves it, from the
 * register dump of the working panel-on-VP0 state of the same day. */
static void test_panel_home(void)
{
    static const unsigned vps[2] = { MW_PANEL_VP2, MW_PANEL_OFF };
    MW_DUAL_WIN w;
    MW_REGW o[MW_VP0_OVL_WRITES], m[MW_VP0_MISC_WRITES], e[MW_ESMART_WRITES];
    mwh_u8 s[8];
    unsigned n;
    int f;

    CHECK(MwPanelHomeOf(0x80100037u) == 1, "Android's and the VP1 firmware's MIPI0_IF_CTRL: home VP1");
    CHECK(MwPanelHomeOf(0x8010003bu) == 2, "the TaishanPi vendor kernel's: VP2");
    CHECK(MwPanelHomeOf(0x80000033u) == 0, "the firmware's panel on VP0: no home");
    CHECK(MwPanelHomeOf(0x80000030u) == 0, "MIPI0 detached (HDMI boot, DSI handoff): none");
    CHECK(MwPanelHomeOf(0x80100036u) == 0, "MUX 1 without EN: none");
    CHECK(MwPanelHomeOf(0) == 0 && MwPanelHomeOf(0xFFFFFFFFu) == 0, "0 and all ones (MUX 3): none");

    /* One source: the panel's window is Esmart1 on its port, HDMI's is
     * Esmart0 on VP0; with the panel on VP0 both are what they always were. */
    MwSingleWin(0, 1, &w);
    CHECK(w.Esmart == 1 && w.Vp == 1 && w.Mst == 0x1A14 && w.Vir == 0x1A1C && w.CfgDone == 0x00028002u,
          "panel at home on VP1: Esmart1, CFG_DONE VP1");
    MwSingleWin(1, 1, &w);
    CHECK(w.Esmart == 0 && w.Vp == 0 && w.Mst == 0x1814 && w.CfgDone == 0x00018001u, "HDMI next to it: Esmart0, VP0");
    MwSingleWin(0, 0, &w);
    CHECK(w.Mst == 0x1814 && w.Vir == 0x181C && w.CfgDone == 0x00018001u, "panel on VP0: as scanout.c always wrote");
    MwSingleWin(1, 0, &w);
    CHECK(w.Mst == 0x1814 && w.CfgDone == 0x00018001u, "HDMI with the panel on VP0: the same window");
    MwSingleWin(0, 2, &w);
    CHECK(w.Esmart == 1 && w.Vp == 2 && w.CfgDone == 0x00048004u, "home VP2");

    /* Home 0 changes nothing. */
    for (int p = 0; p <= 1; p++)
        for (int h = 0; h <= 1; h++)
            for (unsigned c = 0; c < 3; c++) {
                static const unsigned all[3] = { MW_PANEL_VP0, MW_PANEL_VP2, MW_PANEL_OFF };
                mwh_u8 s0[8], s1[8];
                unsigned next = MwDualPanelVpFor(p, h, all[c]);
                CHECK(MwDualPanelVpForHome(p, h, all[c], 0) == next, "home 0: the port as before");
                CHECK(MwDualStepsHome(all[c], next, h, 0, s1) == MwDualSteps(all[c], next, h, s0) &&
                      memcmp(s0, s1, MwDualSteps(all[c], next, h, s0)) == 0, "home 0: the steps as before");
            }

    /* At home: the panel is on its port whenever it is in use, and no step
     * ever parks it, moves it or gives it VP0; the backlight follows it. */
    CHECK(MwDualPanelVpForHome(1, 0, MW_PANEL_VP2, 1) == MW_PANEL_VP2, "panel alone stays on its port");
    CHECK(MwDualPanelVpForHome(1, 1, MW_PANEL_VP2, 1) == MW_PANEL_VP2, "both: the same port");
    CHECK(MwDualPanelVpForHome(0, 1, MW_PANEL_VP2, 1) == MW_PANEL_OFF, "HDMI alone: the panel dark");
    CHECK(MwDualPanelVpForHome(0, 0, MW_PANEL_OFF, 1) == MW_PANEL_OFF, "nothing in use: as it is");
    for (unsigned a = 0; a < 2; a++)
        for (int p = 0; p <= 1; p++)
            for (int h = 0; h <= 1; h++) {
                unsigned cur = vps[a], next = MwDualPanelVpForHome(p, h, cur, 1);
                int bl = cur != MW_PANEL_OFF, hdmi = 0, ok = 1;

                if (!p && !h)
                    continue;
                n = MwDualStepsHome(cur, next, h, 1, s);
                for (unsigned i = 0; i < n; i++) {
                    if (s[i] == MW_DSTEP_BL_ON)
                        bl = 1;
                    else if (s[i] == MW_DSTEP_BL_OFF)
                        bl = 0;
                    else if (s[i] == MW_DSTEP_HDMI)
                        hdmi = 1;
                    else
                        ok = 0;         /* PARK, PANEL_VP0, PANEL_VP2 */
                }
                CHECK(ok, "home: only backlight and HDMI steps (cur %u panel %d hdmi %d)", cur, p, h);
                CHECK(bl == p, "home: backlight on exactly when the panel is in use (cur %u panel %d hdmi %d)", cur, p, h);
                CHECK(hdmi == h, "home: HDMI set exactly when it has a path");
            }
    CHECK(MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_VP2, 1, &w) && w.Esmart == 1 && w.Vp == 1, "extend: the panel's window");
    CHECK(MwDualWinPort(MW_DUAL_HDMI, MW_PANEL_VP2, 1, &w) && w.Esmart == 0 && w.Vp == 0, "extend: HDMI's window");
    CHECK(!MwDualWinPort(MW_DUAL_PANEL, MW_PANEL_OFF, 1, &w), "extend: a dark panel has no window");

    /* VP0 as the firmware's Vop2Dxe leaves it (dump of the panel-on-VP0
     * state: V0604 0x0000ff20, V0C08 0x00640100, V0014/V0018 0x01000000). */
    n = MwVp0OvlWrites(o);
    CHECK(n == MW_VP0_OVL_WRITES, "VP0 overlay writes %u", n);
    CHECK(find(o, n, 0x600, &f) == 0 && f, "OVL_CTRL(0) RGB");
    CHECK(find(o, n, 0x604, &f) == 0x0000ff20u && f, "OVL_LAYER_SEL(0) as the firmware: Cluster0, Esmart0");
    CHECK(find(o, n, 0x620, &f) == 0x00FF01A1u && f && find(o, n, 0x64C, &f) == 0x74u && f, "mixers as Vop2Enable");
    CHECK(find(o, n, 0x670, &f) == 0x14000000u && f, "BG_DLY 20 on VP0 (Android: 0x14000003)");
    n = MwVp0MiscWrites(m);
    CHECK(n == MW_VP0_MISC_WRITES, "VP0 misc writes %u", n);
    CHECK(find(m, n, 0x014, &f) == 0x01000000u && f && find(m, n, 0x018, &f) == 0x01000000u && f, "AXI urgency, port 0");
    CHECK(find(m, n, 0xC08, &f) == 0x00640100u && f, "post urgency as the firmware's VP0");
    CHECK(find(m, n, 0xCD0, &f) == 0 && f, "ACM out of bypass");
    /* Esmart0 on port 0 as the dump has it: CTRL1 0x00011100, AXI_CTRL 0x00010000. */
    n = MwEsmartWrites(0, 0, 1920, 1080, 7680, 0x50000000u, e);
    CHECK(find(e, n, 0x1804, &f) == 0x00011100u && f, "Esmart0 CTRL1 (read IDs 0x10, 0x11) as the dump");
    CHECK(find(e, n, 0x1808, &f) == 0x00010000u && f, "Esmart0 AXI_CTRL as the dump");
    CHECK(find(e, n, 0x18F4, &f) == 0 && f, "Esmart0 PORT_SEL 0");
    CHECK(MwEsmartLayerId(0, 0) == 2 && MwEsmartLayerId(0, 1) == 0xF, "Esmart0: id 2 on VP0, cannot feed VP1");
}

/* TripleDisplay (dp_calc.h): the panel at home on VP1, HDMI on VP0 and
 * DisplayPort on VP2 as three targets from three sources. The windows are
 * the vendor 6.1 kernel's rk3576_vop_win_data (Esmart1 on VP1, Esmart0 on
 * VP0, Esmart2 on VP2, each layer id 2 on its port); VP2's clock is its
 * clk-rk3576.c dclk_vp2_src, GPLL 1188 MHz / 8 = 148.5 MHz. */
static void test_triple(void)
{
    MW_DUAL_PATH p[4] = { { 0, 0, 0 } };
    mwh_u8 t[MW_SRC_MAX];
    MW_DUAL_WIN w[MW_TRI_SOURCES], x;
    MW_REGW k[MW_DCLK_WRITES], e[MW_ESMART_WRITES];
    MW_DUAL_SRCSIZE s[MW_SRC_MAX] = { { 1, 800, 1280 }, { 1, 1920, 1080 }, { 1, 1920, 1080 } };
    unsigned n;
    int f;

    CHECK(MW_SRC_MAX == 3 && MW_TRI_SOURCES == 3 && MW_TRI_PANEL == 0 && MW_TRI_HDMI == 1 && MW_TRI_DP == 2,
          "three sources; the panel 0, HDMI 1, DP 2");
    CHECK(MwSrcCheck(p, 0, 3, 3) == MW_DUAL_OK, "no path");
    p[0] = (MW_DUAL_PATH){ 0, 0, 0 };
    p[1] = (MW_DUAL_PATH){ 1, 1, 1 };
    p[2] = (MW_DUAL_PATH){ 2, 2, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_OK, "three displays extended, source 0 rotated");
    MwSrcMap(p, 3, t, 3);
    CHECK(t[0] == 0 && t[1] == 1 && t[2] == 2, "map %u %u %u", t[0], t[1], t[2]);
    CHECK(MwSrcCheck(p, 3, 3, 2) == MW_DUAL_TOO_MANY && MwSrcCheck(p, 3, 2, 3) == MW_DUAL_TOO_MANY,
          "three paths need three sources and three targets");
    p[0] = (MW_DUAL_PATH){ 0, 2, 1 };
    p[1] = (MW_DUAL_PATH){ 2, 0, 1 };
    p[2] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_OK, "any source on any target");
    MwSrcMap(p, 3, t, 3);
    CHECK(t[0] == 2 && t[1] == 1 && t[2] == 0, "that map %u %u %u", t[0], t[1], t[2]);
    CHECK(MwSrcCheck(p, 2, 3, 3) == MW_DUAL_OK, "two of the three");
    MwSrcMap(p, 2, t, 3);
    CHECK(t[0] == 2 && t[1] == MW_DUAL_NONE && t[2] == 0, "a source without a path");
    p[0] = (MW_DUAL_PATH){ 2, 2, 1 };
    CHECK(MwSrcCheck(p, 1, 3, 3) == MW_DUAL_OK, "DP alone on source 2");
    p[0] = (MW_DUAL_PATH){ 2, 2, 0 };
    CHECK(MwSrcCheck(p, 1, 3, 3) == MW_DUAL_ROTATED, "source 2 rotated");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    p[1] = (MW_DUAL_PATH){ 2, 1, 1 };
    p[2] = (MW_DUAL_PATH){ 2, 2, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_CLONE, "clone refused");
    p[2] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_TGT_TWICE, "two sources on HDMI");
    p[2] = (MW_DUAL_PATH){ 3, 2, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_BAD_ID, "source 3");
    p[2] = (MW_DUAL_PATH){ 1, 3, 1 };
    CHECK(MwSrcCheck(p, 3, 3, 3) == MW_DUAL_BAD_ID, "target 3");
    p[3] = (MW_DUAL_PATH){ 1, 2, 1 };
    CHECK(MwSrcCheck(p, 4, 3, 3) == MW_DUAL_TOO_MANY, "four paths");
    /* Two sources: MwDualCheck and MwDualMap are the same thing. */
    p[0] = (MW_DUAL_PATH){ 0, 1, 0 };
    p[1] = (MW_DUAL_PATH){ 1, 0, 1 };
    CHECK(MwSrcCheck(p, 2, 2, 2) == MwDualCheck(p, 2, 2) && MwSrcCheck(p, 2, 2, 2) == MW_DUAL_OK, "two sources as before");
    p[1] = (MW_DUAL_PATH){ 2, 0, 1 };
    CHECK(MwDualCheck(p, 2, 3) == MW_DUAL_BAD_ID, "without TripleDisplay there is no source 2");

    /* The three windows: distinct, each allowed on its port. */
    for (unsigned i = 0; i < MW_TRI_SOURCES; i++)
        CHECK(MwTriWin(i, 1, &w[i]), "window of target %u", i);
    CHECK(w[MW_TRI_PANEL].Esmart == 1 && w[MW_TRI_PANEL].Vp == 1 && w[MW_TRI_PANEL].Mst == 0x1A14 &&
              w[MW_TRI_PANEL].Vir == 0x1A1C && w[MW_TRI_PANEL].CfgDone == 0x00028002u,
          "the panel: Esmart1 on VP1, where the firmware lit it");
    CHECK(w[MW_TRI_HDMI].Esmart == 0 && w[MW_TRI_HDMI].Vp == 0 && w[MW_TRI_HDMI].Mst == 0x1814 &&
              w[MW_TRI_HDMI].CfgDone == 0x00018001u, "HDMI: Esmart0 on VP0");
    CHECK(w[MW_TRI_DP].Esmart == 2 && w[MW_TRI_DP].Vp == 2 && w[MW_TRI_DP].Mst == 0x1C14 && w[MW_TRI_DP].Vir == 0x1C1C &&
              w[MW_TRI_DP].CfgDone == 0x00048004u, "DP: Esmart2 on VP2, CFG_DONE 0x%08x", w[MW_TRI_DP].CfgDone);
    for (unsigned i = 0; i < MW_TRI_SOURCES; i++) {
        CHECK(MwEsmartLayerId(w[i].Esmart, w[i].Vp) == 2, "target %u: layer id 2 on its port", i);
        for (unsigned j = i + 1; j < MW_TRI_SOURCES; j++)
            CHECK(w[i].Esmart != w[j].Esmart && w[i].Vp != w[j].Vp && w[i].Mst != w[j].Mst &&
                      w[i].CfgDone != w[j].CfgDone, "targets %u and %u share nothing", i, j);
    }
    CHECK(!MwTriWin(3, 1, &x), "no fourth target");
    CHECK(!MwTriWin(MW_TRI_DP, 0, &x) && !MwTriWin(MW_TRI_DP, 2, &x) && !MwTriWin(MW_TRI_PANEL, 2, &x),
          "only with the panel at home on VP1: on VP0 it has HDMI's port, on VP2 DP's");

    /* Esmart2 on VP2 as the vendor kernel left it on the TaishanPi 3M:
     * port select 2, AXI bus 1 with read IDs 0x0a and 0x0b; the overlay
     * with the one layer. */
    n = MwEsmartWrites(2, 2, 1920, 1080, 7680, 0x51000000u, e);
    CHECK(n == MW_ESMART_WRITES, "Esmart2 writes %u", n);
    CHECK(find(e, n, 0x1CF4, &f) == 2 && f, "Esmart2 PORT_SEL 2");
    CHECK(find(e, n, 0x1C08, &f) == 0x00010002u && f, "Esmart2 AXI_CTRL: bus 1");
    CHECK(find(e, n, 0x1C04, &f) == 0x0000b0a0u && f, "Esmart2 CTRL1: read IDs 0x0a, 0x0b");
    CHECK(find(e, n, 0x1C14, &f) == 0x51000000u && f && find(e, n, 0x1C1C, &f) == 1920 && f, "address and stride in words");
    {
        MW_REGW o[MW_OVL_WRITES];
        unsigned m = MwOvlWrites(2, MwEsmartLayerId(2, 2), o);
        CHECK(m == MW_OVL_WRITES && find(o, m, 0x804, &f) == 0xFFF2u && f, "OVL_LAYER_SEL(2) 0xfff2");
    }

    /* VP2's clock for 1920x1080 at 60 Hz: GPLL / 8 on dclk_vp2_src. */
    CHECK(MwDclkDiv(1188000, 148500) == 8, "GPLL / 8");
    n = MwDclkWrites(2, MW_DCLK_GPLL, 8, k);
    CHECK(n == 5, "five writes, got %u", n);
    CHECK(k[0].Off == 0x8F8 && k[0].Val == 0x00020002u, "gate DCLK_VP2 (GATE_CON62 bit 1)");
    CHECK(k[1].Off == 0x54C && k[1].Val == 0x20000000u, "CLKSEL_CON147 bit 13 = 0: DCLK_VP2 on dclk_vp2_src");
    CHECK(k[2].Off == 0x54C && k[2].Val == 0x07FF0007u, "CLKSEL_CON147 [10:0]: GPLL / 8, 0x%08x", k[2].Val);
    CHECK(k[3].Off == 0x8F4 && k[3].Val == 0x10000000u, "ungate dclk_vp2_src (GATE_CON61 bit 12)");
    CHECK(k[4].Off == 0x8F8 && k[4].Val == 0x00020000u, "ungate DCLK_VP2");
    for (unsigned i = 0; i < n; i++)
        CHECK(k[i].Off != 0x544 && k[i].Off != 0x548 &&
                  !(k[i].Off == 0x54C && (k[i].Val >> 16 & (1u << 11 | 1u << 12)) != 0) &&
                  !(k[i].Off == 0x8F4 && (k[i].Val >> 16 & ~(1u << 12)) != 0),
              "write %u leaves VP0's and VP1's clocks alone", i);

    /* Which source a primary is for. */
    CHECK(MwSrcSourceOf(800, 1280, s, 3, MW_DUAL_NONE) == 0, "the panel's size: source 0");
    CHECK(MwSrcSourceOf(1920, 1080, s, 3, MW_DUAL_NONE) == 1, "two monitors of one size, never flipped: the lower");
    CHECK(MwSrcSourceOf(1920, 1080, s, 3, 2) == 2 && MwSrcSourceOf(1920, 1080, s, 3, 1) == 1,
          "the one it was last flipped on");
    CHECK(MwSrcSourceOf(1920, 1080, s, 3, 0) == 1, "a hint of another size does not count");
    CHECK(MwSrcSourceOf(1280, 720, s, 3, 2) == 0, "unknown size: source 0");
    s[2].Active = 0;
    CHECK(MwSrcSourceOf(1920, 1080, s, 3, 2) == 1, "the hinted source is off");
    s[1] = (MW_DUAL_SRCSIZE){ 1, 2560, 1440 };
    s[2] = (MW_DUAL_SRCSIZE){ 1, 1920, 1080 };
    CHECK(MwSrcSourceOf(1920, 1080, s, 3, MW_DUAL_NONE) == 2 && MwSrcSourceOf(2560, 1440, s, 3, MW_DUAL_NONE) == 1,
          "three sizes: by size alone");
    /* With two sources and no hint it is MwDualSourceOf. */
    for (unsigned c = 0; c < 16; c++) {
        MW_DUAL_SRCSIZE d[2] = { { c & 1, c & 4 ? 800 : 1920, c & 4 ? 1280 : 1080 },
                                 { (c >> 1) & 1, c & 8 ? 800 : 1920, c & 8 ? 1280 : 1080 } };
        CHECK(MwSrcSourceOf(1920, 1080, d, 2, MW_DUAL_NONE) == MwDualSourceOf(1920, 1080, d) &&
                  MwSrcSourceOf(800, 1280, d, 2, MW_DUAL_NONE) == MwDualSourceOf(800, 1280, d), "case %u as MwDualSourceOf", c);
    }
}

int main(void)
{
    test_panel_home();
    test_vp2_against_vendor();
    test_vita_vp1();
    test_clock();
    test_topology();
    test_steps();
    test_windows();
    test_source_of();
    test_triple();
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
