// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/dp_calc.h (UsbcDp, docs/USBC-DP.md) against mainline
 * Linux's numbers, worked out by hand from the sources dp_calc.h names:
 *
 *  - AUX_CMD for a 16-byte DPCD read at 0 (dw_dp_aux_transfer), an I2C
 *    address-only stop, an EDID offset write with MOT.
 *  - VPLL settings for the common DP modes, each exact, VCO in range, the
 *    divider even (the vendor's rule), and the CRU writes for one of them.
 *  - TU and init threshold for 1080p60 and 1440p60 on two lanes
 *    (dw_dp_video_enable's dual-pixel branch), the HBLANK interval.
 *  - The drive tables rk3576 uses, picked by rate (RBR/HBR share one).
 *  - The lanes the firmware sets for each plug orientation (UsbHcd.c
 *    Rk3576UsbDpDpEnable): normal pads 2 and 3, flipped 0 and 1.
 *  - Training: CR/EQ status, the request clamp of
 *    dw_dp_link_get_adjustments, the lane-set byte.
 *  - DP0_IF_CTRL for 1080p60 on VP1 (rk3576_set_intf_mux), staged without EN.
 *  - The mode filter: VP1's limits, the controller's porch limits, what
 *    two lanes carry.
 *  - TripleDisplay, DP on VP2 (vendor 6.1 kernel's rk3576_vop_video_ports
 *    and clk-rk3576.c): the port's 1920x1080 and 150 MHz in the mode
 *    filter, DP0_IF_CTRL with MUX 2, P888 output, the divider clock, the
 *    line buffer mode word, and when three displays are reported.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/dp_calc.h"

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

static MW_TIMING mode(mwh_u32 clk, unsigned hd, unsigned hss, unsigned hse, unsigned ht,
                      unsigned vd, unsigned vss, unsigned vse, unsigned vt, int ph, int pv)
{
    MW_TIMING t;
    memset(&t, 0, sizeof(t));
    t.Clock = clk;
    t.HDisplay = (mwh_u16)hd; t.HSyncStart = (mwh_u16)hss; t.HSyncEnd = (mwh_u16)hse; t.HTotal = (mwh_u16)ht;
    t.VDisplay = (mwh_u16)vd; t.VSyncStart = (mwh_u16)vss; t.VSyncEnd = (mwh_u16)vse; t.VTotal = (mwh_u16)vt;
    t.PHSync = (mwh_u8)ph; t.PVSync = (mwh_u8)pv;
    return t;
}

static void test_aux(void)
{
    CHECK(MwAuxCmd(MW_AUX_NATIVE_READ, 0x000, 16) == 0x9000000Fu, "native read 16 at 0: 0x%08x",
          MwAuxCmd(MW_AUX_NATIVE_READ, 0, 16));
    CHECK(MwAuxCmd(MW_AUX_NATIVE_WRITE, 0x100, 2) == 0x80010001u, "native write 2 at 0x100");
    CHECK(MwAuxCmd(MW_AUX_I2C_READ, 0x50, 0) == 0x10005010u, "I2C address-only read: 0x%08x",
          MwAuxCmd(MW_AUX_I2C_READ, 0x50, 0));
    CHECK(MwAuxCmd(MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x50, 1) == 0x40005000u, "EDID offset write with MOT");
    CHECK(MW_AUX_BYTES(17u << 19) == 17 && MW_AUX_REPLY(0x20) == 2 && MW_AUX_TIMEOUT(1u << 17), "status fields");
}

static void test_vpll(void)
{
    static const mwh_u32 clk[] = { 148500, 241500, 154000, 268500, 108000, 74250, 138500, 297000 };
    for (unsigned i = 0; i < sizeof(clk) / sizeof(clk[0]); i++) {
        MW_VPLL v;
        unsigned long long vco;
        int ok = MwVpllFor(clk[i], &v);
        CHECK(ok, "VPLL for %u kHz", clk[i]);
        if (!ok)
            continue;
        vco = 24000ull * v.M / v.P;
        CHECK(24000ull * v.M % v.P == 0, "%u: integer VCO", clk[i]);
        CHECK(vco >= 2250000 && vco <= 4500000, "%u: VCO %llu in range", clk[i], vco);
        CHECK((vco >> v.S) == v.Khz, "%u: Fout", clk[i]);
        CHECK(v.Khz == clk[i] * v.Div, "%u: exact, div %u", clk[i], v.Div);
        CHECK(v.Div % 2 == 0 && v.Div <= 16, "%u: even divider", clk[i]);
        CHECK(v.M >= 64 && v.M <= 1023 && v.P >= 1 && v.P <= 63 && v.S <= 6, "%u: field ranges", clk[i]);
    }
    {
        MW_VPLL v;
        MW_REGW w[MW_VPLL_WRITES];
        unsigned n;
        MwVpllFor(148500, &v);
        CHECK(v.Khz == 594000 && v.Div == 4 && v.M == 99 && v.P == 1 && v.S == 2,
              "1080p60: VPLL 594 MHz / 4 (the vendor's rate), m %u p %u s %u", v.M, v.P, v.S);
        n = MwVpllWrites(&v, w);
        CHECK(n == 6, "six writes");
        CHECK(w[0].Off == 0x280 && w[0].Val == 0x00300000u, "VPLL to slow mode first");
        CHECK(w[2].Off == 0x160 && w[2].Val == (0x03FF0000u | 99), "m");
        CHECK(w[3].Off == 0x164 && w[3].Val == (0x01FF0000u | 2u << 6 | 1), "p and s");
        CHECK(w[5].Off == 0x164 && w[5].Val == 0x20000000u, "power up");
        CHECK(MwVpllNormal().Val == 0x00300010u, "normal mode");
    }
    {
        MW_REGW w[MW_DCLK_WRITES];
        unsigned n = MwDclkWrites(1, MW_DCLK_VPLL, 4, w);
        CHECK(n == 5, "VP1's dclk: five writes (gates in two registers)");
        CHECK(w[2].Off == 0x548 && w[2].Val == (0x07FF0000u | 2u << 8 | 3), "CLKSEL_CON146: VPLL / 4");
    }
}

static void test_video(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_DP_VIDEO v;

    t.Vic = 16;
    /* HBR, 2 lanes: ts = 445500 * 64 / 540 = 52800 -> 52.8 bytes per TU. */
    MwDpVideo(&t, 270000, 2, &v);
    CHECK(v.AvgTu == 52 && v.AvgTuFrac == 8, "1080p60 HBR x2: TU %u.%u", v.AvgTu, v.AvgTuFrac);
    /* t1 = 333 * 2, t2 = 67500 * 1000 / 148500 = 454, t3 = 53: 666 * 454 * 53 / 1e6 = 16 -> 40 */
    CHECK(v.InitThr == 40, "1080p60 HBR x2: init threshold %u", v.InitThr);
    CHECK(v.Vsample == 0x00210000u, "dual pixel, RGB 8 bit: 0x%08x", v.Vsample);
    CHECK(v.Pol == 3, "both syncs positive");
    CHECK(v.Cfg1 == (1920u << 16 | 280u << 2), "CONFIG1 0x%08x", v.Cfg1);
    CHECK(v.Cfg2 == (45u << 16 | 1080), "CONFIG2");
    CHECK(v.Cfg3 == (44u << 16 | 88), "CONFIG3: hsync 44, hfp 88");
    CHECK(v.Cfg4 == (5u << 16 | 4), "CONFIG4: vsync 5, vfp 4");
    CHECK(v.Msa1 == (41u << 16 | 192), "MSA1: vstart 41, hstart 192");
    CHECK(v.Msa2 == 0x20000000u, "MISC0 RGB 8 bpc");
    CHECK(v.Hblank == (0x10000u | (280u * 67500 / 148500)), "HBLANK interval 0x%08x", v.Hblank);

    /* 2560x1440@60 CVT-RB, HBR2 x2: 241500*3 = 724500; *64 / 1080 = 42933 */
    t = mode(241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 1, 0);
    MwDpVideo(&t, 540000, 2, &v);
    CHECK(v.AvgTu == 42 && v.AvgTuFrac == 9, "1440p60 HBR2 x2: TU %u.%u", v.AvgTu, v.AvgTuFrac);
    CHECK(v.Pol == 2, "hsync positive, vsync negative");
}

static void test_drive(void)
{
    mwh_u8 d[4];
    MwUdphyDrive(0, 0, 0, d);
    CHECK(d[0] == 0x20 && d[1] == 0x10 && d[2] == 0x42 && d[3] == 0xe5, "RBR vs0 pe0");
    MwUdphyDrive(1, 2, 0, d);
    CHECK(d[0] == 0x27 && d[3] == 0x67, "HBR vs2 pe0: the typec entry");
    MwUdphyDrive(2, 0, 3, d);
    CHECK(d[0] == 0x2a && d[1] == 0x19, "HBR2 vs0 pe3");
    MwUdphyDrive(3, 3, 3, d);
    CHECK(d[0] == 0x28 && d[1] == 0x10, "HBR3 vs3: pre-emphasis clamped to 0");
    CHECK(MwUdphyTxClkInv(1) && !MwUdphyTxClkInv(2), "TXCLK_INV at RBR/HBR only");
    CHECK(MwUdphyBw(162000) == 0 && MwUdphyBw(540000) == 2, "PHY bw codes");
}

static void test_lanes(void)
{
    mwh_u8 p[2];
    /* normal: mux 0xC0 | enables 0x0C, GRF lane 0 on pad 2, lane 1 on pad 3 */
    CHECK(MwDpLanePads(0xCC, 0x0C40, p) == 2 && p[0] == 2 && p[1] == 3, "normal: pads %u %u", p[0], p[1]);
    /* flipped: mux 0x30 | 0x03, lane 0 on pad 0, lane 1 on pad 1, AUX inverted */
    CHECK(MwDpLanePads(0x33, 0x0F04, p) == 2 && p[0] == 0 && p[1] == 1, "flipped: pads %u %u", p[0], p[1]);
    CHECK(MwDpLanePads(0xC0, 0x0040, p) == 0, "USB only (no enables): no DP lanes");
}

static void test_train(void)
{
    mwh_u8 s[6] = { 0x11, 0, 0, 0, 0, 0 };
    MW_DP_TRAIN t;
    memset(&t, 0, sizeof(t));
    CHECK(MwDpCrOk(s, 2) && !MwDpEqOk(s, 2), "CR on both lanes, no EQ");
    s[0] = 0x77; s[2] = 1;
    CHECK(MwDpEqOk(s, 2), "EQ, symbol lock, interlane align");
    s[2] = 0;
    CHECK(!MwDpEqOk(s, 2), "no interlane align: not done");
    /* lane 0 asks vs 3 pe 2 (impossible: clamp vs to 1), lane 1 vs 1 pe 1 */
    s[4] = (mwh_u8)(0x3 | 2 << 2 | (1 | 1 << 2) << 4);
    CHECK(MwDpAdjust(s, 2, &t) == 1, "changed");
    CHECK(t.Vs[0] == 1 && t.Pe[0] == 2 && t.Vs[1] == 1 && t.Pe[1] == 1, "clamped %u/%u %u/%u",
          t.Vs[0], t.Pe[0], t.Vs[1], t.Pe[1]);
    CHECK(MwDpAdjust(s, 2, &t) == 0, "same request: not changed");
    CHECK(MwDpLaneSet(&t, 0) == (1 | 2 << 3), "lane set byte 0x%02x", MwDpLaneSet(&t, 0));
    s[4] = 0x03 | (3u << 2);
    MwDpAdjust(s, 1, &t);
    CHECK(t.Pe[0] == 3 && t.PeMax[0] && t.Vs[0] == 0, "pe 3: max reached, vs 0");
    CHECK(MwDpPatternDpcd(1) == 0x21 && MwDpPatternDpcd(3) == 0x23 && MwDpPatternDpcd(4) == 0x07 &&
          MwDpPatternDpcd(0) == 0, "TRAINING_PATTERN_SET values");
}

static void test_caps_and_modes(void)
{
    mwh_u8 d[16] = { 0x12, 0x14, 0xC4, 0x81, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    MW_DP_CAPS c;
    MW_TIMING t;

    MwDpCaps(d, &c);
    CHECK(c.MaxRate == 540000 && c.MaxLanes == 4 && c.Enhanced && c.Tps3 && c.Tps4 && c.Ssc && c.Coding8b10b,
          "DPCD 1.2 HBR2 x4 caps");
    CHECK(MwDpStartRate(&c) == 540000 && MwDpEqPattern(&c) == 4, "start HBR2, TPS4");
    d[1] = 0x1E;
    MwDpCaps(d, &c);
    CHECK(MwDpStartRate(&c) == 540000, "HBR3 sink: still HBR2 here");
    CHECK(MwDpLowerRate(540000) == 270000 && MwDpLowerRate(162000) == 0, "downgrade");
    CHECK(MwDpCrDelayUs(&c) == 100 && MwDpEqDelayUs(&c) == 400, "no AUX read interval: 100/400 us");

    t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(MwDpTimingOk(&t, 270000, 2560 * 1600), "1080p60 on HBR x2");
    CHECK(!MwDpTimingOk(&t, 162000, 2560 * 1600), "1080p60 does not fit RBR x2");
    t = mode(268500, 2560, 2608, 2640, 2720, 1600, 1603, 1609, 1646, 1, 0);
    CHECK(MwDpTimingOk(&t, 540000, 2560 * 1600), "2560x1600@60 RB on HBR2 x2");
    t = mode(297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1, 1);
    CHECK(!MwDpTimingOk(&t, 540000, 4096 * 2304), "4K30: wider than VP1");
    t = mode(148500, 1920, 2009, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(!MwDpTimingOk(&t, 270000, 2560 * 1600), "odd front porch refused");
    {
        MW_TIMING m[16];
        mwh_u32 n = MwDpModes(NULL, 0, 270000, 2560 * 1600, m, 16);
        CHECK(n == 2 && m[0].HDisplay == 1920 && m[1].HDisplay == 1280, "no EDID: the safe pair, %u", n);
    }
}

static void test_vop(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_VP_REGS r;
    MW_DUAL_WIN w;

    MwVpRegsPort(&t, 0, 1, &r);
    CHECK(r.IfCtrl == 0x80100037u, "DP0_IF_CTRL on VP1: 0x%08x", r.IfCtrl);
    CHECK(MwDp0IfStaged(r.IfCtrl) == 0x80100036u, "staged without EN");
    CHECK(r.ClkCtrl == 0 && r.DspCtrl == MW_VP_OUT_MODE_AAAA, "VP1: one pixel a clock, AAAA");
    CHECK(MwCfgDone(1) == 0x00028002u, "CFG_DONE VP1");
    CHECK(MwEsmartLayerId(MW_DP_ESMART, 1) == 2, "Esmart1 is layer 2 on VP1");
    CHECK(MwDpDualWin(MW_DPX_DP, &w) && w.Vp == 1 && w.Esmart == 1 && w.Mst == 0x1A14, "DP's window");
    CHECK(MwDpDualWin(MW_DPX_HDMI, &w) && w.Vp == 0 && w.Esmart == 0 && w.Mst == 0x1814, "HDMI's window");
    {
        MW_REGW o[MW_OVL_WRITES];
        unsigned n = MwOvlWrites(1, 2, o);
        CHECK(o[0].Off == 0x700 && o[1].Off == 0x704 && o[1].Val == 0xFFF2 && o[n - 1].Off == 0x770 &&
              o[n - 1].Val == 0x10000000u, "VP1 overlay");
    }
}

/* DP on VP0 from a GPLL or CPLL divider, as Android has it on the Vita Pro
 * (register dumps of December 1, 2026): dclk_vp0 =
 * dclk_vp0_src = GPLL 1188 MHz / 8 = 148.5 MHz, DP0_IF_CTRL 0x00000033,
 * VP0_DSP_CTRL 0xf, VP0_CLK_CTRL 1, VP0 PRE_SCAN 0x03d3002c, timing words
 * 0x0898002c 0x00c00840 0x04650005 0x00290461; the controller's
 * VIDEO_CONFIG1..4 0x07800460 0x002d0438 0x002c0058 0x00050004, MSA1
 * 0x002900c0, polarity 3. */
static void test_vp0(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_DP_DCLK c;
    MW_VP_REGS r;
    MW_DP_VIDEO v;
    MW_DUAL_WIN w;
    MW_REGW k[MW_DCLK_WRITES];
    unsigned n;

    CHECK(MwDpDclkFor(148500, 1188000, 1000000, 5000, &c) && c.Parent == MW_DCLK_GPLL && c.Div == 8 &&
          c.Khz == 148500 && c.Ppm == 0, "1080p60: GPLL / 8, exact (Android)");
    CHECK(MwDpDclkFor(74250, 1188000, 1000000, 5000, &c) && c.Parent == MW_DCLK_GPLL && c.Div == 16 && c.Ppm == 0,
          "720p60: GPLL / 16");
    CHECK(MwDpDclkFor(297000, 1188000, 1000000, 5000, &c) && c.Div == 4 && c.Ppm == 0, "4K30: GPLL / 4");
    CHECK(MwDpDclkFor(108000, 1188000, 1000000, 5000, &c) && c.Parent == MW_DCLK_GPLL && c.Div == 11 && c.Ppm == 0,
          "1600x900: GPLL / 11");
    CHECK(MwDpDclkFor(40000, 1188000, 1000000, 5000, &c) && c.Parent == MW_DCLK_CPLL && c.Div == 25 && c.Ppm == 0,
          "800x600: CPLL / 25");
    CHECK(MwDpDclkFor(25175, 1188000, 1000000, 5000, &c) && c.Ppm <= 5000 && c.Khz >= 25050 && c.Khz <= 25300,
          "640x480: within 0.5%% (%u kHz, %u ppm)", c.Khz, c.Ppm);
    CHECK(!MwDpDclkFor(241500, 1188000, 1000000, 5000, &c), "1440p60 reduced blanking: no divider within 0.5%%");
    CHECK(MwDpDclkFor(241500, 1188000, 1000000, 20000, &c) && c.Parent == MW_DCLK_GPLL && c.Div == 5 &&
          c.Khz == 237600, "the same at 2%%: GPLL / 5 = 237.6 MHz");
    CHECK(!MwDpDclkFor(148500, 0, 0, 5000, &c), "no PLL rate known: nothing");
    CHECK(!MwDpDclkFor(148500, 0, 1000000, 20000, &c), "GPLL unknown: CPLL / 7 is 3.8%% off, refused at 2%%");
    CHECK(MwDpDclkFor(148500, 0, 1000000, 50000, &c) && c.Parent == MW_DCLK_CPLL && c.Div == 7 && c.Khz == 142857,
          "and taken at 5%%");
    CHECK(!MwDpDclkFor(0, 1188000, 1000000, 5000, &c), "no clock");

    /* The CRU writes for it: gate, DCLK_VP0 on its source (not the HDMI
     * PHY's clock), dclk_vp0_src = GPLL / 8, ungate. */
    n = MwDclkWrites(0, MW_DCLK_GPLL, 8, k);
    CHECK(n == 4, "VP0: four writes, got %u", n);
    CHECK(k[0].Off == 0x8F4 && k[0].Val == 0x20002000u, "gate DCLK_VP0");
    CHECK(k[1].Off == 0x54C && k[1].Val == 0x08000000u, "CLKSEL_CON147 bit 11 = 0");
    CHECK(k[2].Off == 0x544 && k[2].Val == (0x7FFu << 16 | 7), "CLKSEL_CON145 GPLL / 8: 0x%08x", k[2].Val);
    CHECK(k[3].Off == 0x8F4 && k[3].Val == ((1u << 10 | 1u << 13) << 16), "ungate source and DCLK_VP0");

    /* VP0 and DP0_IF_CTRL against Android's registers. */
    MwVpRegsPort(&t, 0, 0, &r);
    CHECK((r.IfCtrl & 0x7FFFFFFFu) == 0x00000033u, "DP0_IF_CTRL on VP0: 0x%08x (Android 0x33)", r.IfCtrl);
    CHECK(MwDp0IfStaged(r.IfCtrl) == (r.IfCtrl & ~1u), "staged without EN");
    CHECK(r.DspCtrl == 0xF && r.ClkCtrl == 1, "VP0_DSP_CTRL 0xf, VP0_CLK_CTRL 1");
    CHECK(r.PreScan == 0x03d3002cu, "VP0 PRE_SCAN 0x%08x", r.PreScan);
    CHECK(r.HTotalHsEnd == 0x0898002cu && r.HActStEnd == 0x00c00840u && r.VTotalVsEnd == 0x04650005u &&
          r.VActStEnd == 0x00290461u, "VP0 timing as Android's");
    CHECK(r.PostHAct == 0x00c00840u && r.PostVAct == 0x00290461u && r.PostSclFactor == 0x10001000u, "VP0 post as Android's");

    /* The controller's timing words do not depend on lanes or depth. */
    MwDpVideo(&t, 270000, 2, &v);
    CHECK(v.Pol == 3 && v.Cfg1 == 0x07800460u && v.Cfg2 == 0x002d0438u && v.Cfg3 == 0x002c0058u &&
          v.Cfg4 == 0x00050004u && v.Msa1 == 0x002900c0u, "VIDEO_CONFIG1..4 and MSA1 as Android's");
    CHECK((v.Vsample >> 21 & 3) == 1, "dual pixel mode, as Android on VP0");

    /* The mode filter on VP0. */
    CHECK(MwDpTimingOkVp0(&t, 270000, 2560 * 1600, 1188000, 1000000, 5000), "1080p60 on two lanes of HBR");
    CHECK(!MwDpTimingOkVp0(&t, 162000, 2560 * 1600, 1188000, 1000000, 5000), "not on two lanes of RBR");
    CHECK(!MwDpTimingOkVp0(&t, 270000, 1280 * 720, 1188000, 1000000, 5000), "not past the framebuffer");
    {
        MW_TIMING q = mode(241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 1, 0);
        CHECK(!MwDpTimingOkVp0(&q, 540000, 2560 * 1600, 1188000, 1000000, 5000), "1440p60: no clock at 0.5%%");
        CHECK(MwDpTimingOkVp0(&q, 540000, 2560 * 1600, 1188000, 1000000, 20000), "1440p60 at 2%% on HBR2");
    }
    {
        MW_TIMING u = mode(297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1, 1);
        CHECK(MwDpTimingOkVp0(&u, 540000, 3840 * 2160, 1188000, 1000000, 5000), "4K30 fits VP0 and two lanes of HBR2");
        CHECK(!MwDpTimingOk(&u, 540000, 3840 * 2160), "and never fitted VP1");
        /* What DpMaxPixels changes: the default reserve (VP1's 2560x1600) keeps it out. */
        CHECK(!MwDpTimingOkVp0(&u, 540000, 2560 * 1600, 1188000, 1000000, 5000), "4K30 needs DpMaxPixels 3840x2160");
        CHECK(!MwDpTimingOkVp0(&u, 270000, 3840 * 2160, 1188000, 1000000, 5000), "and HBR2: two HBR lanes are 4.32 Gbit/s");
    }

    /* The windows: the panel at home through Esmart1, DP through Esmart0. */
    CHECK(MwDpDualWinVp(MW_DPX_DP, 0, 1, &w) && w.Vp == 0 && w.Esmart == 0 && w.Mst == 0x1814 &&
          w.CfgDone == 0x00018001u, "DP on VP0: Esmart0");
    CHECK(MwDpDualWinVp(MW_DPX_HDMI, 0, 1, &w) && w.Vp == 1 && w.Esmart == 1 && w.Mst == 0x1A14 &&
          w.CfgDone == 0x00028002u, "target 0, the panel at home on VP1: Esmart1");
    CHECK(!MwDpDualWinVp(MW_DPX_HDMI, 0, 0, &w), "DP on VP0 next to something else on VP0: refused");
    CHECK(MwDpDualWinVp(MW_DPX_DP, 1, 0, &w) && w.Vp == 1 && w.Esmart == 1, "DP on VP1: as MwDpDualWin");
    CHECK(MwDpDualWinVp(MW_DPX_HDMI, 1, 0, &w) && w.Vp == 0 && w.Esmart == 0, "and HDMI on VP0");
    CHECK(MW_VP_BASE(0) == 0xC00 && MW_VP_INT_CLR(0) == 0x0A4 && MW_VP_INT_RAW(0) == 0x0AC && MW_VP_LINE_FLAG(0) == 0x070,
          "VP0's registers");
    CHECK(MW_VP_BASE(1) == MW_VP1_BASE && MW_VP_INT_CLR(1) == MW_VOP_VP1_INT_CLR && MW_VP_INT_RAW(1) == MW_VOP_VP1_INT_RAW &&
          MW_VP_LINE_FLAG(1) == MW_VOP_LINE_FLAG1, "VP1's as dp.c had them");
}

/* DpAudio: the controller's audio registers and when they are written. */
static void test_audio(void)
{
    /* Android on the Vita left 0x12001201 after a 16-bit stream closed. */
    CHECK(MwDpAudConfig(0x12001201u, 1) == 0x12001303u, "AUD_CONFIG1: SPDIF, lane 0, 24 bits, 2 channels");
    CHECK(MwDpAudConfig(0x12001303u, 0) == 0x12001301u, "off: the data lane only");
    CHECK(MwDpAudConfig(0x12000000u | MW_DP_AUD_MUTE | MW_DP_AUD_HBR, 1) == 0x12001303u, "mute and HBR cleared");
    CHECK(MW_DP_AUDI_HEADER == 0x481B8400u && MW_DP_AUDI_DATA0 == 1u, "the InfoFrame as Android's bank 0");
    CHECK((MW_DP_SDP_AUD_STREAM | MW_DP_SDP_AUD_TIMESTAMP | MW_DP_SDP_BANK0_EN) == 7u && MW_DP_SDP_AUD_STREAM == 2u,
          "SDP controls as Android's 0x500 = 7, 0x504 = 2");
    CHECK(MW_CRU_CLKSEL160 == 0x300 + 160 * 4 && MW_CRU_GATE67 == 0x800 + 67 * 4, "CRU offsets");
    CHECK(MwDpAudClocked(0x00000200u, 0), "the firmware's clock: clk_audio_frac_1 / 1, gates open");
    CHECK(!MwDpAudClocked(0x00000001u, 0), "reset value: the oscillator / 2");
    CHECK(!MwDpAudClocked(0x00000100u, 0), "the 256 fs clock of the first firmware: silent");
    CHECK(!MwDpAudClocked(0x00000200u, 1u << 11) && !MwDpAudClocked(0x00000200u, 1u << 14), "a gate closed");
    CHECK(MwDpAudClocked(0x00000200u, 0xFFFFu & ~MW_SPDIF3_GATES), "other gates do not matter");
    CHECK(MwDpAudWanted(0, 1, 1) == 0 && MwDpAudWanted(1, 0, 1) == 1 && MwDpAudWanted(1, 1, 0) == 2 &&
          MwDpAudWanted(1, 1, 1) == 3 && MwDpAudWanted(2, 1, 0) == 3 && MwDpAudWanted(2, 0, 0) == 1,
          "DpAudio: setting, clock, EDID");
}

/* DP on VP2 with TripleDisplay. 1920x1080 at 60 Hz is the largest mode:
 * dclk_vp2 = GPLL 1188 MHz / 8 = 148.5 MHz under the port's 150 MHz. */
static void test_vp2(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_TIMING u;
    MW_VP_REGS r, r1;
    MW_DP_VIDEO v;

    CHECK(MW_DP_TRI_VP == 2 && MW_VP2_MAX_W == 1920 && MW_VP2_MAX_H == 1080 && MW_VP2_MAX_KHZ == 150000, "VP2's limits");
    CHECK(MwDpEsmartOf(0) == 0 && MwDpEsmartOf(1) == 1 && MwDpEsmartOf(2) == 2, "Esmart0, 1, 2 for VP0, 1, 2");
    CHECK(MwEsmartLayerId(MwDpEsmartOf(2), 2) == 2 && MwEsmartLayerId(1, 2) != 0xF && MwEsmartLayerId(2, 1) == 0xF,
          "Esmart2 is layer 2 on VP2 and cannot feed VP1");
    CHECK(MwDpClockIsDivider(0) && !MwDpClockIsDivider(1) && MwDpClockIsDivider(2), "VPLL only for VP1");

    /* The mode filter. */
    CHECK(MwDpTimingOkVp2(&t, 270000, 2560 * 1600, 1188000, 1000000, 5000), "1080p60 at HBR");
    CHECK(MwDpTimingOkVp2(&t, 162000, 2560 * 1600, 1188000, 1000000, 5000) ==
              MwDpLinkCarries(148500, 162000, MW_DP_LANES), "1080p60 at RBR: the link decides");
    u = mode(74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, 1, 1);
    CHECK(MwDpTimingOkVp2(&u, 162000, 2560 * 1600, 1188000, 1000000, 5000), "720p60 at RBR");
    u = mode(40000, 800, 840, 968, 1056, 600, 601, 605, 628, 1, 1);
    CHECK(MwDpTimingOkVp2(&u, 162000, 2560 * 1600, 1188000, 1000000, 5000), "800x600: CPLL / 25");
    u = mode(154000, 1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, 1, 0);
    CHECK(!MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 50000), "1920x1200: over 1080 lines and 150 MHz");
    CHECK(MwDpTimingOkVp0(&u, 270000, 2560 * 1600, 1188000, 1000000, 50000), "which VP0 takes");
    u = mode(241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 1, 0);
    CHECK(!MwDpTimingOkVp2(&u, 540000, 2560 * 1600, 1188000, 1000000, 50000), "1440p60: too wide, too fast");
    u = mode(150500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(!MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 50000), "150.5 MHz: over the port's clock");
    /* 1080 lines at 149.5 MHz with GPLL unknown: the nearest divider is
     * CPLL / 7 = 142.857 MHz, inside 5%; with a loose tolerance a divider
     * above the port's clock must not be taken. */
    u = mode(149500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    {
        MW_DP_DCLK c;
        int ok = MwDpDclkFor(149500, 1188000, 1000000, 50000, &c);
        CHECK(ok && c.Khz <= MW_VP2_MAX_KHZ ? MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 50000)
                                             : !MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 50000),
              "149.5 MHz: taken only with a divider clock of 150 MHz or less (%u kHz)", c.Khz);
    }
    u = mode(146250, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, 0, 1);
    {
        MW_DP_DCLK c;
        int ok = MwDpDclkFor(146250, 1188000, 1000000, 20000, &c);
        CHECK(ok && c.Khz == 148500, "1680x1050: GPLL / 8 at 2%% (%u kHz)", c.Khz);
        CHECK(MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 20000), "and taken: 148.5 MHz is within the port's");
    }
    u = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(!MwDpTimingOkVp2(&u, 270000, 1280 * 720, 1188000, 1000000, 5000), "no framebuffer for it");
    CHECK(!MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 0, 0, 5000), "no PLL rate known");
    u.HSyncStart = 2009;
    u.HSyncEnd = 2053;
    CHECK(!MwDpTimingOkVp2(&u, 270000, 2560 * 1600, 1188000, 1000000, 5000), "odd front porch, as on the other ports");

    /* The port's registers: DP0 on VP2, P888, one pixel a clock. */
    MwDpVpRegs(&t, 2, &r);
    CHECK(r.IfCtrl == 0x8010003Bu, "DP0_IF_CTRL on VP2: 0x%08x", r.IfCtrl);
    CHECK(MwDp0IfStaged(r.IfCtrl) == 0x8010003Au, "staged without EN");
    CHECK((r.IfCtrl >> 2 & 3) == 2 && (r.IfCtrl & 1u << 20) != 0, "MUX 2, pixel clock divider as on VP1");
    CHECK(r.DspCtrl == MW_VP_OUT_MODE_P888 && r.DspCtrl == 0 && r.ClkCtrl == 0, "VP2: P888, VP2_CLK_CTRL 0");
    MwVpRegsPort(&t, 0, 1, &r1);
    CHECK(r.HTotalHsEnd == r1.HTotalHsEnd && r.HActStEnd == r1.HActStEnd && r.VTotalVsEnd == r1.VTotalVsEnd &&
              r.VActStEnd == r1.VActStEnd && r.PostHAct == r1.PostHAct && r.PostVAct == r1.PostVAct &&
              r.PreScan == r1.PreScan, "the timing words as VP1's for the mode");
    CHECK(r.HTotalHsEnd == 0x0898002cu && r.HActStEnd == 0x00c00840u && r.VTotalVsEnd == 0x04650005u,
          "and as Android's VP0 words for 1080p60");
    MwDpVpRegs(&t, 1, &r1);
    CHECK(r1.DspCtrl == MW_VP_OUT_MODE_AAAA && r1.IfCtrl == 0x80100037u, "VP1 unchanged: AAAA, 0x80100037");
    MwDpVpRegs(&t, 0, &r1);
    CHECK(r1.DspCtrl == 0xF && r1.ClkCtrl == 1 && (r1.IfCtrl & 0x7FFFFFFFu) == 0x33u, "VP0 unchanged");
    CHECK(MW_VP_BASE(2) == 0xE00 && MwCfgDone(2) == 0x00048004u, "VP2 at 0xe00, CFG_DONE");

    /* The controller's stream for it is the mode's, whatever the port. */
    MwDpVideo(&t, 270000, MW_DP_LANES, &v);
    CHECK(v.Cfg1 == (1920u << 16 | 280u << 2) && v.AvgTu == 52, "stream as on VP0 and VP1");

    /* The Esmart line buffer mode: field [7:6] = 3 with its write mask. */
    CHECK(MW_VOP_SYS_PD_CTRL == 0x034 && MW_ESMART_LB_MODE(MW_ESMART_LB_4K4K2K2K) == 0x00C000C0u,
          "SYS_PD_CTRL 0x%08x (Android reads 0x00c000c0)", MW_ESMART_LB_MODE(MW_ESMART_LB_4K4K2K2K));
    CHECK(MW_ESMART_LB_MODE(2) == 0x00C00080u, "4K_4K_4K would be 2");

    /* When three displays are reported. */
    CHECK(MwTriWhy(1, 1, 1, 1, 1, 1) == 0, "all there");
    CHECK(MwTriWhy(0, 1, 1, 1, 1, 1) == 1, "the setting is off");
    CHECK(MwTriWhy(1, 0, 1, 1, 1, 1) == 2, "UsbcDp is off");
    CHECK(MwTriWhy(1, 1, 0, 1, 1, 1) == 3, "not a panel boot");
    CHECK(MwTriWhy(1, 1, 1, 0, 1, 1) == 4 && MwTriWhy(1, 1, 1, 2, 1, 1) == 4, "the panel on VP0 or VP2");
    CHECK(MwTriWhy(1, 1, 1, 1, 0, 1) == 5, "no framebuffer for DP");
    CHECK(MwTriWhy(1, 1, 1, 1, 1, 0) == 6, "nothing on HDMI at start");
    CHECK(MwTriWhy(0, 0, 0, 0, 0, 0) == 1, "the setting first");
}

/* The EDID's modes on VP2: of a 2560x1440 monitor's, those VP2 takes. */
static void test_vp2_modes(const mwh_u8 *e, mwh_u32 len)
{
    MW_TIMING m0[48], m2[48];
    mwh_u32 n0 = MwDpModesVp0(e, len, 540000, 2560 * 1600, 1188000, 1000000, 5000, m0, 48);
    mwh_u32 n2 = MwDpModesDiv(e, len, 2, 540000, 2560 * 1600, 1188000, 1000000, 5000, m2, 48);
    mwh_u32 in0 = 0;

    CHECK(n2 > 0 && n2 <= n0, "VP2's modes are among VP0's (%u of %u)", n2, n0);
    CHECK(MwDpModesDiv(e, len, 0, 540000, 2560 * 1600, 1188000, 1000000, 5000, m0, 48) == n0, "port 0 is MwDpModesVp0");
    for (mwh_u32 i = 0; i < n2; i++) {
        CHECK(m2[i].HDisplay <= 1920 && m2[i].VDisplay <= 1080 && m2[i].Clock <= 150000, "mode %u: %ux%u %u kHz", i,
              m2[i].HDisplay, m2[i].VDisplay, m2[i].Clock);
        for (mwh_u32 j = 0; j < n0; j++)
            if (memcmp(&m2[i], &m0[j], sizeof(m0[j])) == 0) {
                in0++;
                break;
            }
    }
    CHECK(in0 == n2, "each of them is one VP0 takes too");
}

/* UsbcDpHotPlug: the firmware's state, as edk2-rk3576 VitaUsbPort.h lays
 * it out (24 bytes), and what a reading asks of the driver. */
static void test_hotplug(void)
{
    MW_DP_FW_STATE s;
    unsigned char raw[24] = { 1, 0, 0, 0, 7, 0, 0, 0, 1, 2, 'D', 8, 0xD6, 0x12, 0, 0, 3, 0, 0, 0, 2, 0, 0, 0 };

    CHECK(sizeof(MW_DP_FW_STATE) == 24, "state is 24 bytes (%u)", (unsigned)sizeof(MW_DP_FW_STATE));
    memcpy(&s, raw, sizeof(s));
    CHECK(s.Version == 1 && s.Generation == 7 && s.Ready == 1 && s.Cc == 2 && s.PinName == 'D' && s.Step == 8,
          "fields at the firmware's offsets");
    CHECK(s.LastEvent == 0xD6 && s.LastReason == 0x12 && s.Entries == 3 && s.PhyRebuilds == 2, "counters");

    /* Nothing new. */
    CHECK(MwDpFwAction(7, &s, 1, 1) == 0, "same generation: nothing");
    /* Plugged in after the start (nothing before): read the lanes again. */
    CHECK(MwDpFwAction(1, &s, 0, 0) == MW_DPFW_RESCAN, "new screen: rescan only");
    /* Flipped or swapped inside a second: the old link parked, Windows told,
     * the new lanes read. */
    CHECK(MwDpFwAction(5, &s, 1, 1) == (MW_DPFW_PARK | MW_DPFW_GONE | MW_DPFW_RESCAN), "swap: all three");
    /* Unplugged. */
    s.Ready = 0;
    CHECK(MwDpFwAction(6, &s, 1, 1) == (MW_DPFW_PARK | MW_DPFW_GONE), "unplug: park, gone");
    CHECK(MwDpFwAction(6, &s, 0, 0) == 0, "unplug with nothing running: nothing to undo");
    /* A layout this driver does not know is ignored. */
    s.Version = 2;
    CHECK(MwDpFwAction(1, &s, 1, 1) == 0, "unknown version: nothing");

    /* Waiting for a screen from the start. */
    CHECK(!MwDpWaitOk(0, 0, 0), "no hot-plug: never");
    CHECK(MwDpWaitOk(1, 0, 1), "HDMI boot: DP waits next to HDMI");
    CHECK(MwDpWaitOk(1, 1, 0), "panel boot, HDMI empty: DP waits");
    CHECK(!MwDpWaitOk(1, 1, 1), "panel boot with HDMI there: HDMI keeps the second display");
}

int main(void)
{
    test_hotplug();
    test_audio();
    test_vp0();
    test_aux();
    test_vpll();
    test_video();
    test_drive();
    test_lanes();
    test_train();
    test_caps_and_modes();
    test_vop();
    test_vp2();
    test_vp2_modes(NULL, 0);
    printf("dp-host: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
