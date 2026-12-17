/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DisplayPort over USB-C (UsbcDp, docs/USBC-DP.md), the arithmetic: no
 * register is touched here. The DW DP controller (DP0 at 0x27E40000), the
 * DP half of the USBDP combo PHY and VOP2 VP1, as dp.c programs them:
 * AUX commands, the sink's capabilities, the link rate, the training
 * adjustments, the PHY's drive levels, the video stream registers, and
 * VP1's pixel clock from VPLL.
 *
 * The firmware (edk2-rk3576 docs/usbc-dp.md) has already entered
 * DisplayPort Alt Mode with the partner, muxed two DP lanes next to USB3,
 * released the PHY's DP init reset, powered PD_VO1 with the controller's
 * clocks, and forced the controller's HPD input high. What is left is the
 * part Linux does in dw-dp.c and in phy-rockchip-usbdp.c's DP ops.
 *
 * Every number is from mainline Linux (linux-next 20260914):
 *
 *   drivers/gpu/drm/bridge/synopsys/dw-dp.c
 *       registers and fields, dw_dp_aux_transfer, dw_dp_link_configure,
 *       dw_dp_link_train_set_pattern, dw_dp_link_get_adjustments,
 *       dw_dp_link_clock_recovery / _channel_equalization, dw_dp_video_enable
 *       (TU, init threshold for dual pixel, HBLANK interval), the timing
 *       limits of dw_dp_bridge_atomic_check (hfp even, hsync >= 9,
 *       hbp >= 16)
 *   drivers/gpu/drm/rockchip/dw_dp-rockchip.c
 *       rk3576: max link rate 8.1 Gb/s, DW_DP_MP_DUAL_PIXEL
 *   drivers/phy/rockchip/phy-rockchip-usbdp.c
 *       CMN_DP_LINK (0x28C) TX_LINK_BW, CMN_SSC_EN (0x2D0), CMN_DP_RSTN
 *       (0x38C) CMN_RSTN, ROPLL lock (0x354), TRSV_ANA_TX_CLK (0x854 +
 *       0x800 n), the drive tables rk3576 uses (rbr_hbr_typec, hbr2, hbr3)
 *       at 0x810..0x81C + 0x800 n
 *   drivers/gpu/drm/rockchip/rockchip_vop2_reg.c, rockchip_drm_vop2.h
 *       RK3576_DP0_IF_CTRL 0x18C (EN, DCLK_OUT_EN, MUX, PIN_POL,
 *       PCLK_DIV), VP1 one pixel per clock
 *   drivers/clk/rockchip/clk-rk3576.c, clk-pll.c
 *       VPLL at PLL_CON(88) (CRU 0x160), mode MODE_CON0 [5:4], the
 *       pll_rk3588 layout (m [9:0], p [5:0], s [8:6], PWRDOWN, lock in
 *       CON6 bit 15), dclk_vp1_src CLKSEL_CON146 (parent [10:8], 2 = VPLL)
 *   include/drm/display/drm_dp.h
 *       DPCD addresses and bits
 *
 * The link is always two lanes: the PHY's two DP-muxed pads next to USB3
 * (pin assignment D), or the first two of C/E's four, on the same pins.
 * That carries everything VP1 can drive (2560x1600 at 60 Hz, reduced
 * blanking, is 268.5 MHz: 6.44 Gb/s of 8.64 at HBR2).
 *
 * Plain C with no WDK header, so that tests/dp-host can build it.
 */
#pragma once
#include "dual_calc.h"

/* ---- where things are ---- */

#define MW_DP_PA                0x27E40000u     /* DW DP, stream 0 at the base */
#define MW_DP_SIZE              0x1000u
#define MW_UDPHY_PMA_PA         0x2B018000u     /* USBDP PHY 0x2B010000 + 0x8000 */
#define MW_UDPHY_PMA_SIZE       0x3000u
#define MW_VO1_GRF_PA           0x26036000u

/* DW DP controller */
#define MW_DP_CCTL              0x200u
#define MW_DP_CCTL_SCRAMBLE_DIS (1u << 0)
#define MW_DP_CCTL_ENH_FRAME    (1u << 1)
#define MW_DP_CCTL_FAST_LT      (1u << 2)       /* DEFAULT_FAST_LINK_TRAIN_EN, reset 1 */
#define MW_DP_CCTL_FORCE_HPD    (1u << 4)
#define MW_DP_SOFT_RESET        0x204u
#define MW_DP_VSAMPLE_CTRL      0x300u
#define MW_DP_VIDEO_STREAM_EN   (1u << 5)
#define MW_DP_VINPUT_POL        0x30Cu
#define MW_DP_VIDEO_CONFIG1     0x310u
#define MW_DP_VIDEO_CONFIG2     0x314u
#define MW_DP_VIDEO_CONFIG3     0x318u
#define MW_DP_VIDEO_CONFIG4     0x31Cu
#define MW_DP_VIDEO_CONFIG5     0x320u
#define MW_DP_VIDEO_MSA1        0x324u
#define MW_DP_VIDEO_MSA2        0x328u
#define MW_DP_VIDEO_MSA3        0x32Cu
#define MW_DP_HBLANK_INTERVAL   0x330u
#define MW_DP_PHYIF_CTRL        0xA00u
#define MW_DP_AUX_CMD           0xB00u
#define MW_DP_AUX_STATUS        0xB04u
#define MW_DP_AUX_DATA0         0xB08u
#define MW_DP_GEN_INT           0xD00u
#define MW_DP_GEN_INT_AUX_REPLY (1u << 1)
#define MW_DP_GEN_INT_AUX_INVAL (1u << 3)
#define MW_DP_GEN_INT_VFIFO_OVF (1u << 6)
#define MW_DP_GEN_INT_EN        0xD04u
#define MW_DP_HPD_STATUS        0xD08u

/* PHYIF_CTRL fields */
#define MW_DP_PHYIF_TPS(x)      ((mwh_u32)(x) & 0xFu)
#define MW_DP_PHYIF_LANES(n)    ((mwh_u32)((n) / 2) << 6)   /* PHY_LANES = lanes / 2 */
#define MW_DP_PHYIF_XMIT(n)     ((mwh_u32)((1u << (n)) - 1) << 8)
#define MW_DP_PHYIF_PD(x)       ((mwh_u32)(x) << 17)        /* PHY_POWERDOWN: 0 P0, 3 P3 */
#define MW_DP_PHYIF_PD_MASK     (0xFu << 17)

/* USBDP PHY PMA (offsets from MW_UDPHY_PMA_PA) */
#define MW_UDPHY_LANE_MUX_EN    0x288u          /* [7:4] pad n is DP, [3:0] DP lane enable */
#define MW_UDPHY_DP_LINK        0x28Cu          /* [6:5] TX_LINK_BW */
#define MW_UDPHY_SSC_EN         0x2D0u          /* bit 1 ROPLL SSC */
#define MW_UDPHY_ROPLL_DONE     0x354u          /* bit 1 lock, bit 0 AFC */
#define MW_UDPHY_DP_RSTN        0x38Cu          /* bit 3 DP_INIT_RSTN, bit 2 DP_CMN_RSTN */
#define MW_UDPHY_DP_INIT_RSTN   (1u << 3)
#define MW_UDPHY_DP_CMN_RSTN    (1u << 2)
#define MW_UDPHY_TX_CLK(pad)    (0x854u + (mwh_u32)(pad) * 0x800u)
#define MW_UDPHY_TX_DRV(pad, i) (0x810u + (mwh_u32)(pad) * 0x800u + (mwh_u32)(i) * 4u)

/* VO1 GRF */
#define MW_VO1_GRF_SOC_CON0     0x000u
#define MW_VO1_HPD_SEL          (1u << 10)
#define MW_VO1_HPD_CFG          (1u << 11)

/* VOP2 */
#define MW_VOP_DP0_IF_CTRL      0x18Cu
#define MW_VOP_HDMI0_IF_CTRL    0x184u
#define MW_VP1_BASE             0xD00u
#define MW_VOP_LINE_FLAG1       0x074u
#define MW_VOP_VP1_INT_CLR      0x0B4u
#define MW_VOP_VP1_INT_RAW      0x0BCu
#define MW_DP_ESMART            1u              /* Esmart1: AXI bus 0, on VP1 as layer 2 */

/* VP1's limits (mainline rk3576 vp1 max_output, the vendor's 300 MHz dclk_max) */
#define MW_VP1_MAX_W            2560u
#define MW_VP1_MAX_H            1600u
#define MW_VP1_MAX_KHZ          300000u
#define MW_DP_MIN_KHZ           25000u
#define MW_DP_LANES             2u

/* ---- AUX (dw_dp_aux_transfer) ----
 *
 * AUX_CMD: type [31:28] (DP_AUX_* request: 8 native write, 9 native read,
 * 0 I2C write, 1 I2C read, 4 = MOT), address [27:8], I2C_ADDR_ONLY (bit 4)
 * for a zero-length transfer, else LEN_REQ [3:0] = bytes - 1. At most 16
 * bytes. AUX_STATUS: reply [7:4] (0 ACK, 1 NACK, 2 DEFER, 4 I2C NACK, 8 I2C
 * DEFER), timeout bit 17, bytes read [23:19] counting the reply byte. */
#define MW_AUX_NATIVE_WRITE     0x8u
#define MW_AUX_NATIVE_READ      0x9u
#define MW_AUX_I2C_WRITE        0x0u
#define MW_AUX_I2C_READ         0x1u
#define MW_AUX_I2C_MOT          0x4u

MW_HC_INLINE mwh_u32 MwAuxCmd(mwh_u32 Type, mwh_u32 Addr, mwh_u32 Len)
{
    mwh_u32 v = (Type & 0xF) << 28 | (Addr & 0xFFFFF) << 8;
    return Len == 0 ? (v | (1u << 4)) : (v | ((Len - 1) & 0xF));
}

#define MW_AUX_REPLY(st)        (((st) >> 4) & 0xFu)
#define MW_AUX_TIMEOUT(st)      (((st) >> 17) & 1u)
#define MW_AUX_BYTES(st)        (((st) >> 19) & 0x1Fu)

/* ---- the sink's receiver capabilities (DPCD 0x000..0x00F) ---- */

#define MW_DPCD_REV             0x000u
#define MW_DPCD_LINK_BW_SET     0x100u
#define MW_DPCD_LANE_COUNT_SET  0x101u
#define MW_DPCD_TRAINING_PAT    0x102u
#define MW_DPCD_LANE0_SET       0x103u
#define MW_DPCD_DOWNSPREAD      0x107u
#define MW_DPCD_CODING_SET      0x108u
#define MW_DPCD_SINK_COUNT      0x200u
#define MW_DPCD_LANE01_STATUS   0x202u          /* six bytes: 0x202..0x207 */
#define MW_DPCD_SET_POWER       0x600u
#define MW_DPCD_EXT_CAPS        0x2200u

typedef struct _MW_DP_CAPS {
    mwh_u32 Rev;
    mwh_u32 MaxRate;            /* kHz of the link symbol clock: 162000 .. 810000 */
    mwh_u32 MaxLanes;
    int Enhanced, Tps3, Tps4, Ssc, Coding8b10b;
    mwh_u32 AuxRdInterval;      /* DPCD 0x00E [6:0] */
    int Ext;                    /* 0x00E bit 7: the real caps are at 0x2200 */
} MW_DP_CAPS;

MW_HC_INLINE mwh_u32 MwDpRateOfBw(mwh_u32 Bw)
{
    switch (Bw) {
    case 0x06: return 162000;
    case 0x0A: return 270000;
    case 0x14: return 540000;
    case 0x1E: return 810000;
    default:   return 0;
    }
}

MW_HC_INLINE mwh_u32 MwDpBwOfRate(mwh_u32 Rate)
{
    return Rate == 162000 ? 0x06 : Rate == 270000 ? 0x0A : Rate == 540000 ? 0x14 : Rate == 810000 ? 0x1E : 0;
}

/* The PHY's TX_LINK_BW and drive table index: 0 RBR, 1 HBR, 2 HBR2, 3 HBR3. */
MW_HC_INLINE mwh_u32 MwUdphyBw(mwh_u32 Rate)
{
    return Rate == 162000 ? 0 : Rate == 270000 ? 1 : Rate == 540000 ? 2 : 3;
}

/* The rate this port uses at most: HBR2. Two lanes of HBR2 carry more than
 * VP1 can make; HBR3 needs TPS4 and a cable for it and buys nothing here. */
#define MW_DP_MAX_RATE          540000u

MW_HC_INLINE void MwDpCaps(const mwh_u8 *D, MW_DP_CAPS *C)
{
    mwh_u32 r = MwDpRateOfBw(D[1]);

    C->Rev = D[0];
    /* A sink that reports nothing we know: RBR, which every sink takes. */
    C->MaxRate = r == 0 ? 162000 : r;
    C->MaxLanes = D[2] & 0x1F;
    C->Enhanced = (D[2] >> 7) & 1;
    C->Tps3 = (D[2] >> 6) & 1;
    C->Tps4 = (D[3] >> 7) & 1;
    C->Ssc = D[3] & 1;
    C->Coding8b10b = D[6] & 1;
    C->AuxRdInterval = D[0x0E] & 0x7F;
    C->Ext = (D[0x0E] >> 7) & 1;
}

/* The first rate to train at: the sink's best, at most HBR2. */
MW_HC_INLINE mwh_u32 MwDpStartRate(const MW_DP_CAPS *C)
{
    return C->MaxRate < MW_DP_MAX_RATE ? C->MaxRate : MW_DP_MAX_RATE;
}

/* The next rate down after a failed training (dw_dp_link_downgrade), 0
 * after RBR. */
MW_HC_INLINE mwh_u32 MwDpLowerRate(mwh_u32 Rate)
{
    return Rate > 540000 ? 540000 : Rate > 270000 ? 270000 : Rate > 162000 ? 162000 : 0;
}

/* How long to wait between writing a training set and reading the status
 * (drm_dp_link_train_clock_recovery_delay / _channel_eq_delay), in us:
 * 100 / 400 when the sink gives no interval or is DP 1.4, else 4 ms each. */
MW_HC_INLINE mwh_u32 MwDpCrDelayUs(const MW_DP_CAPS *C)
{
    return (C->AuxRdInterval == 0 || C->Rev >= 0x14) ? 100u : C->AuxRdInterval * 4000u;
}

MW_HC_INLINE mwh_u32 MwDpEqDelayUs(const MW_DP_CAPS *C)
{
    return C->AuxRdInterval == 0 ? 400u : C->AuxRdInterval * 4000u;
}

/* ---- training (dw-dp.c, drm_dp_helper.c) ---- */

/* DPCD 0x202..0x207: lane n's status nibble in byte n / 2 (CR_DONE bit 0,
 * CHANNEL_EQ bit 1, SYMBOL_LOCKED bit 2), INTERLANE_ALIGN_DONE in 0x204
 * bit 0, lane n's adjust request in 0x206 + n / 2 (voltage [1:0], pre
 * [3:2], the high nibble for the odd lane). */
MW_HC_INLINE mwh_u32 MwDpLaneStatus(const mwh_u8 *S, unsigned Lane)
{
    return (S[Lane / 2] >> (4 * (Lane & 1))) & 0xF;
}

MW_HC_INLINE int MwDpCrOk(const mwh_u8 *S, unsigned Lanes)
{
    for (unsigned i = 0; i < Lanes; i++)
        if (!(MwDpLaneStatus(S, i) & 1))
            return 0;
    return 1;
}

MW_HC_INLINE int MwDpEqOk(const mwh_u8 *S, unsigned Lanes)
{
    if (!(S[2] & 1))
        return 0;
    for (unsigned i = 0; i < Lanes; i++)
        if ((MwDpLaneStatus(S, i) & 7) != 7)
            return 0;
    return 1;
}

typedef struct _MW_DP_TRAIN {
    mwh_u8 Vs[4], Pe[4];
    mwh_u8 VsMax[4], PeMax[4];
} MW_DP_TRAIN;

/* dw_dp_link_get_adjustments: take the sink's request, with pre-emphasis
 * at most 3 and swing at most 3 - pre-emphasis. 1 if it differs from what
 * was there. Unlike dw-dp.c the comparison is after the clamp, so a sink
 * that keeps asking for a combination the PHY cannot drive counts as the
 * same request (and the five-tries rule ends clock recovery) instead of a
 * new one every time. */
MW_HC_INLINE int MwDpAdjust(const mwh_u8 *S, unsigned Lanes, MW_DP_TRAIN *T)
{
    int changed = 0;

    for (unsigned i = 0; i < Lanes; i++) {
        mwh_u32 adj = (S[4 + i / 2] >> (4 * (i & 1))) & 0xF;
        mwh_u32 v = adj & 3, p = (adj >> 2) & 3;
        mwh_u32 vmax = 3 - p;

        if (v > vmax)
            v = vmax;
        if (v != T->Vs[i] || p != T->Pe[i])
            changed = 1;
        T->Pe[i] = (mwh_u8)p;
        T->PeMax[i] = p >= 3;
        T->Vs[i] = (mwh_u8)v;
        T->VsMax[i] = v >= 3;
    }
    return changed;
}

/* TRAINING_LANEn_SET: swing [1:0], MAX_SWING_REACHED bit 2, pre-emphasis
 * [4:3], MAX_PRE_EMPHASIS_REACHED bit 5. */
MW_HC_INLINE mwh_u8 MwDpLaneSet(const MW_DP_TRAIN *T, unsigned Lane)
{
    return (mwh_u8)(T->Vs[Lane] | (T->VsMax[Lane] ? 4u : 0) | (mwh_u32)T->Pe[Lane] << 3 | (T->PeMax[Lane] ? 0x20u : 0));
}

/* The channel equalisation pattern: TPS4 if the sink has it, else TPS3,
 * else TPS2; as DPCD 0x102's value and the controller's TPS_SEL. TPS1 to
 * TPS3 go with scrambling off (bit 5 in 0x102, SCRAMBLE_DIS in CCTL). */
MW_HC_INLINE mwh_u32 MwDpEqPattern(const MW_DP_CAPS *C)
{
    return C->Tps4 ? 4u : C->Tps3 ? 3u : 2u;
}

MW_HC_INLINE mwh_u8 MwDpPatternDpcd(mwh_u32 Tps)
{
    if (Tps == 0)
        return 0;
    if (Tps == 4)
        return 0x07;
    return (mwh_u8)(Tps | 0x20);
}

/* ---- the PHY's drive levels (rk3576: dp_tx_ctrl_cfg{,_typec} the same) ---- */

MW_HC_INLINE void MwUdphyDrive(mwh_u32 Bw, mwh_u32 Vs, mwh_u32 Pe, mwh_u8 Out[4])
{
    static const mwh_u8 rbr_hbr[4][4][4] = {
        { { 0x20, 0x10, 0x42, 0xe5 }, { 0x26, 0x14, 0x42, 0xe5 }, { 0x29, 0x18, 0x42, 0xe5 }, { 0x2b, 0x1c, 0x43, 0xe7 } },
        { { 0x23, 0x10, 0x42, 0xe7 }, { 0x2a, 0x17, 0x43, 0xe7 }, { 0x2b, 0x1a, 0x43, 0xe7 } },
        { { 0x27, 0x10, 0x43, 0x67 }, { 0x2b, 0x17, 0x43, 0xe7 } },
        { { 0x29, 0x10, 0x43, 0xe7 } },
    };
    static const mwh_u8 hbr2[4][4][4] = {
        { { 0x21, 0x10, 0x42, 0xe5 }, { 0x26, 0x14, 0x42, 0xe5 }, { 0x26, 0x16, 0x43, 0xe5 }, { 0x2a, 0x19, 0x43, 0xe7 } },
        { { 0x24, 0x10, 0x42, 0xe7 }, { 0x2a, 0x17, 0x43, 0xe7 }, { 0x2b, 0x1a, 0x43, 0xe7 } },
        { { 0x28, 0x10, 0x42, 0xe7 }, { 0x2b, 0x17, 0x43, 0xe7 } },
        { { 0x28, 0x10, 0x43, 0xe7 } },
    };
    static const mwh_u8 hbr3[4][4][4] = {
        { { 0x21, 0x10, 0x42, 0xe5 }, { 0x26, 0x14, 0x42, 0xe5 }, { 0x26, 0x16, 0x43, 0xe5 }, { 0x29, 0x18, 0x43, 0xe7 } },
        { { 0x24, 0x10, 0x42, 0xe7 }, { 0x2a, 0x18, 0x43, 0xe7 }, { 0x2b, 0x1b, 0x43, 0xe7 } },
        { { 0x27, 0x10, 0x42, 0xe7 }, { 0x2b, 0x18, 0x43, 0xe7 } },
        { { 0x28, 0x10, 0x43, 0xe7 } },
    };
    const mwh_u8 (*t)[4][4] = Bw <= 1 ? rbr_hbr : Bw == 2 ? hbr2 : hbr3;

    if (Vs > 3)
        Vs = 3;
    if (Pe > 3 - Vs)
        Pe = 3 - Vs;
    for (unsigned i = 0; i < 4; i++)
        Out[i] = t[Vs][Pe][i];
}

/* TRSV_ANA_TX_CLK bit 1 (LN_ANA_TX_SER_TXCLK_INV): the pad's lane_mux_sel
 * (1 on a DP pad) at RBR and HBR, 0 at HBR2 and HBR3. */
MW_HC_INLINE int MwUdphyTxClkInv(mwh_u32 Bw)
{
    return Bw <= 1;
}

/* Which PHY pad carries DP lane 0 and 1: the pads whose enable bit the
 * firmware set in LANE_MUX_EN [3:0], and VO1_GRF_SOC_CON0 [7:0], two bits a
 * pad, saying which DP lane drives it. Returns the number of lanes found
 * (2 when the firmware did its part), the pads in Pad[]. */
MW_HC_INLINE unsigned MwDpLanePads(mwh_u32 MuxEn, mwh_u32 Grf, mwh_u8 Pad[2])
{
    unsigned n = 0;

    Pad[0] = Pad[1] = 0xFF;
    for (unsigned pad = 0; pad < 4; pad++) {
        mwh_u32 lane;
        if (!(MuxEn & (1u << pad)) || !(MuxEn & (1u << (pad + 4))))
            continue;
        lane = (Grf >> (2 * pad)) & 3;
        if (lane < 2 && Pad[lane] == 0xFF) {
            Pad[lane] = (mwh_u8)pad;
            n++;
        }
    }
    return n;
}

/* ---- a mode the link and VP1 can carry ---- */

/* Bytes of pixel data per link symbol clock: 3 a pixel (RGB 8 bpc), Lanes
 * bytes a symbol clock; at most 62 of every 64-byte transfer unit, the
 * margin dw_dp_video_enable's TU arithmetic needs. */
MW_HC_INLINE int MwDpLinkCarries(mwh_u32 ClockKhz, mwh_u32 Rate, mwh_u32 Lanes)
{
    return (unsigned long long)ClockKhz * 3u * 64u <= (unsigned long long)Rate * Lanes * 62u;
}

/* ---- VP1's pixel clock: VPLL / Div ----
 *
 * pll_rk3588: Fout = 24 MHz * m / p >> s, VCO = 24 MHz * m / p in 2.25 to
 * 4.5 GHz (clk-pll.c), m 64..1023, p 1..63, s 0..6. The vendor kernel
 * (rockchip_drm_clk.c) programs VPLL to an even multiple of the pixel
 * clock and divides it down with dclk_vp1_src; this does the same, the
 * divider even from 2 to 16 with VPLL between 500 MHz and 1.6 GHz, the
 * first exact setting found. dclk_vp0 (HDMI, the HDPTX PLL) and dclk_vp2
 * (CPLL / 15) do not use VPLL. */
typedef struct _MW_VPLL {
    mwh_u32 M, P, S, Div;
    mwh_u32 Khz;                /* VPLL's rate */
} MW_VPLL;

MW_HC_INLINE int MwVpllFor(mwh_u32 PixelKhz, MW_VPLL *V)
{
    if (PixelKhz == 0)
        return 0;
    for (mwh_u32 div = 2; div <= 16; div += 2) {
        mwh_u32 f = PixelKhz * div;
        if (f < 500000 || f > 1600000)
            continue;
        for (mwh_u32 s = 0; s <= 6; s++) {
            unsigned long long vco = (unsigned long long)f << s;
            if (vco < 2250000 || vco > 4500000)
                continue;
            for (mwh_u32 p = 1; p <= 8; p++) {
                unsigned long long mp = vco * p;
                if (mp % 24000 != 0)
                    continue;
                if (mp / 24000 < 64 || mp / 24000 > 1023)
                    continue;
                V->M = (mwh_u32)(mp / 24000);
                V->P = p;
                V->S = s;
                V->Div = div;
                V->Khz = f;
                return 1;
            }
        }
    }
    return 0;
}

/* VPLL's register writes, hiword masked, in clk-pll.c's order with the
 * mode switched to slow around them (rockchip_rk3588_pll_set_params):
 * slow, power down, m, p and s, k 0, power up; then the caller waits for
 * CON6 bit 15 and writes MwVpllNormal. */
#define MW_CRU_VPLL_CON(n)      (0x160u + (mwh_u32)(n) * 4u)
#define MW_CRU_MODE_CON0        0x280u
#define MW_VPLL_WRITES          6u
#define MW_VPLL_LOCK            (1u << 15)

MW_HC_INLINE unsigned MwVpllWrites(const MW_VPLL *V, MW_REGW *Out)
{
    unsigned n = 0;

    Out[n].Off = MW_CRU_MODE_CON0;   Out[n++].Val = 0x3u << 20;                          /* [5:4] = 0: slow */
    Out[n].Off = MW_CRU_VPLL_CON(1); Out[n++].Val = 1u << 29 | 1u << 13;                 /* PWRDOWN */
    Out[n].Off = MW_CRU_VPLL_CON(0); Out[n++].Val = 0x3FFu << 16 | (V->M & 0x3FF);
    Out[n].Off = MW_CRU_VPLL_CON(1); Out[n++].Val = 0x1FFu << 16 | (V->S & 7) << 6 | (V->P & 0x3F);
    Out[n].Off = MW_CRU_VPLL_CON(2); Out[n++].Val = 0xFFFFu << 16;                      /* k 0 */
    Out[n].Off = MW_CRU_VPLL_CON(1); Out[n++].Val = 1u << 29;                            /* power up */
    return n;
}

MW_HC_INLINE MW_REGW MwVpllNormal(void)
{
    MW_REGW w;
    w.Off = MW_CRU_MODE_CON0;
    w.Val = 0x3u << 20 | 1u << 4;
    return w;
}

/* A timing dp.c may program: progressive, within VP1, a clock VPLL can make
 * exactly, the controller's limits (dw_dp_bridge_atomic_check: front porch
 * even, sync at least 9, back porch at least 16), a width of whole 4-pixel
 * groups as on VP0, and what two lanes at Rate carry. */
MW_HC_INLINE int MwDpTimingOk(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 MaxPixels)
{
    MW_VPLL v;
    mwh_u32 hfp, hs, hbp;

    if (T->Clock < MW_DP_MIN_KHZ || T->Clock > MW_VP1_MAX_KHZ)
        return 0;
    if (T->HDisplay == 0 || T->VDisplay == 0 || T->HDisplay > MW_VP1_MAX_W || T->VDisplay > MW_VP1_MAX_H)
        return 0;
    if ((T->HDisplay & 3) != 0 || (mwh_u32)T->HDisplay * T->VDisplay > MaxPixels)
        return 0;
    if (!(T->HSyncStart > T->HDisplay && T->HSyncEnd > T->HSyncStart && T->HTotal > T->HSyncEnd))
        return 0;
    if (!(T->VSyncStart > T->VDisplay && T->VSyncEnd > T->VSyncStart && T->VTotal > T->VSyncEnd))
        return 0;
    hfp = (mwh_u32)T->HSyncStart - T->HDisplay;
    hs = (mwh_u32)T->HSyncEnd - T->HSyncStart;
    hbp = (mwh_u32)T->HTotal - T->HSyncEnd;
    if ((hfp & 1) != 0 || hs < 9 || hbp < 16)
        return 0;
    if (!MwDpLinkCarries(T->Clock, Rate, MW_DP_LANES))
        return 0;
    return MwVpllFor(T->Clock, &v);
}

/* ---- DP on VP0: the pixel clock from a GPLL or CPLL divider ----
 *
 * With the panel on VP1 (and VPLL the panel's), DP goes where Android has
 * it on the Vita Pro (register and clock dumps of December 1, 2026):
 * VP0, dclk_vp0 on dclk_vp0_src,
 * dclk_vp0_src = GPLL 1188 MHz / 8 = 148.5 MHz for 1920x1080 at 60 Hz;
 * DP0_IF_CTRL 0x33 (EN, DCLK_OUT_EN, MUX 0, PIN_POL 3), VP0_DSP_CTRL 0xf,
 * VP0_CLK_CTRL 1, the controller in dual pixel mode. No PLL is retuned:
 * GPLL and CPLL are the system's and stay as they are, so a mode is
 * offered when one of their dividers (1 to 256, dclk_vp0_src's 8 bits)
 * lands within TolPpm of its clock. DisplayPort's stream clock is carried
 * in the MSA (Mvid/Nvid, measured by the controller), so the sink follows
 * the clock that is really sent; the refresh rate moves by the same
 * fraction. Exact from GPLL 1188 MHz: 594 (/2), 297 (/4), 148.5 (/8),
 * 108 (/11), 74.25 (/16), 54 (/22), 27 (/44); from CPLL 1000 MHz: 40
 * (/25), 25 (/40). */
typedef struct _MW_DP_DCLK {
    mwh_u32 Parent;             /* MW_DCLK_GPLL or MW_DCLK_CPLL */
    mwh_u32 Div;
    mwh_u32 Khz;                /* the clock that results */
    mwh_u32 Ppm;                /* how far from the mode's, parts per million */
} MW_DP_DCLK;

MW_HC_INLINE int MwDpDclkFor(mwh_u32 PixelKhz, mwh_u32 GpllKhz, mwh_u32 CpllKhz, mwh_u32 TolPpm, MW_DP_DCLK *C)
{
    const mwh_u32 rate[2] = { GpllKhz, CpllKhz };
    const mwh_u32 parent[2] = { MW_DCLK_GPLL, MW_DCLK_CPLL };
    mwh_u32 best = 0xFFFFFFFFu;

    if (PixelKhz == 0)
        return 0;
    for (unsigned i = 0; i < 2; i++) {
        mwh_u32 d0;
        if (rate[i] == 0)
            continue;
        d0 = rate[i] / PixelKhz;
        for (mwh_u32 d = d0; d <= d0 + 1; d++) {
            mwh_u32 khz, diff;
            unsigned long long ppm;
            if (d < 1 || d > 256)
                continue;
            khz = (rate[i] + d / 2) / d;
            diff = khz > PixelKhz ? khz - PixelKhz : PixelKhz - khz;
            ppm = (unsigned long long)diff * 1000000ull / PixelKhz;
            if (ppm < best) {
                best = (mwh_u32)ppm;
                C->Parent = parent[i];
                C->Div = d;
                C->Khz = khz;
                C->Ppm = (mwh_u32)ppm;
            }
        }
    }
    return best != 0xFFFFFFFFu && best <= TolPpm;
}

/* VP0's limits for DP: the port's 4096 x 2304 (hdmi_calc.h) and, for the
 * clock, the firmware's and the vendor 6.1 kernel's 600 MHz. The link and
 * the framebuffer (MaxPixels) decide long before that. */
#define MW_DP_VP0_MAX_KHZ       600000u

/* ---- DP on VP2 (TripleDisplay): the port nothing else uses ----
 *
 * With the panel at home on VP1 and HDMI on VP0, DisplayPort goes on VP2,
 * the port the vendor kernel's device tree gives it on this handheld
 * (rk3576-rg-vita-pro.dts: dsi_in_vp1, hdmi_in_vp0, dp0_in_vp2; Android
 * itself never used VP2). From the vendor kernel 6.1.172:
 *
 *   port        rk3576_vop_video_ports[2]: dclk_max 150 MHz, one pixel per
 *               clock (pixel_rate 1), no VOP_FEATURE_OUTPUT_10BIT, so
 *               vop2_crtc_setup_output_mode turns the DP encoder's AAAA
 *               into P888. Its max_output is 1920 x 1920; mainline's
 *               (linux 7.4-rc6 rockchip_vop2_reg.c) is 1920 x 1080, the
 *               size used here.
 *   interface   dp0_mux is DP0_IF_CTRL [3:2] = the port's id
 *               (rk3576_vop2 if config: VOP_CTRL_SET(dp0_mux, vp id)), and
 *               dp0_pixclk_div (bit 20) is 1 on a one-pixel port
 *               (rk3576_calc_cru_cfg), as on VP1.
 *   window      Esmart2: possible_vp_mask VP0 | VP2, layer_sel_id 2 on
 *               VP2, AXI bus 1 with read IDs 0x0a and 0x0b
 *               (rk3576_vop_win_data; dual_calc.h MwEsmartWrites,
 *               MwEsmartLayerId). OVL_LAYER_SEL(2) 0xfff2 and AXI_CTRL
 *               0x00010002 are what that kernel left on the TaishanPi 3M
 *               with its panel on VP2 through Esmart2 (tests/dual-host).
 *   line buffer SYS_PD_CTRL (0x034) [7:6] is the Esmart line buffer mode
 *               (rk3576_vop_ctrl esmart_lb_mode, a mask-written field):
 *               3 is VOP3_ESMART_4K_4K_2K_2K_MODE, the vendor default for
 *               this chip, all four Esmart windows with Esmart2 and
 *               Esmart3 half as wide as their 4096 (2048: 1920 fits); 2 is
 *               4K_4K_4K, without Esmart3. Android on the Vita reads
 *               0x00c000c0 there. The firmware writes 0 to the register
 *               (Vop2Dxe.c) and the driver has never read it under
 *               Windows, so dp.c writes Android's value, mask and field,
 *               before Esmart2 is first enabled.
 *   clock       dclk_vp2_src is CLKSEL_CON147 [10:8] parent, [7:0]
 *               divider - 1, gate GATE_CON61 bit 12; DCLK_VP2 is CON147
 *               bit 13 (0: dclk_vp2_src), gate GATE_CON62 bit 1
 *               (clk-rk3576.c; dual_calc.h MwDclkWrites). VPLL is the
 *               panel's, so the clock is a GPLL or CPLL divider as on VP0
 *               (MwDpDclkFor): GPLL 1188 MHz / 8 = 148.5 MHz for
 *               1920x1080 at 60 Hz, inside the port's 150 MHz. */
#define MW_VP2_MAX_W            1920u
#define MW_VP2_MAX_H            1080u
#define MW_VP2_MAX_KHZ          150000u
#define MW_DP_TRI_VP            2u
#define MW_VOP_SYS_PD_CTRL      0x034u
#define MW_ESMART_LB_MODE(m)    (0x3u << 22 | ((mwh_u32)(m) & 3u) << 6)
#define MW_ESMART_LB_4K4K2K2K   3u

/* The Esmart window DP is shown through on its port: Esmart0 on VP0,
 * Esmart1 on VP1, Esmart2 on VP2. */
MW_HC_INLINE unsigned MwDpEsmartOf(unsigned Vp)
{
    return Vp == 0 ? 0u : Vp == MW_DP_TRI_VP ? 2u : MW_DP_ESMART;
}

/* Is DP's clock on this port a GPLL or CPLL divider (VP0, VP2) and not
 * VPLL (VP1)? */
MW_HC_INLINE int MwDpClockIsDivider(unsigned Vp)
{
    return Vp != 1;
}

/* A timing for DP on a port clocked by a GPLL or CPLL divider (VP0 or
 * VP2): the controller's limits as MwDpTimingOk has them, the port's size
 * and clock limits, a divider's clock within TolPpm that is itself within
 * the port's limit, and a link that carries the clock that is sent, which
 * may be the higher. */
MW_HC_INLINE int MwDpTimingOkDiv(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 MaxPixels, mwh_u32 GpllKhz,
                                 mwh_u32 CpllKhz, mwh_u32 TolPpm, mwh_u32 MaxW, mwh_u32 MaxH, mwh_u32 MaxKhz)
{
    MW_DP_DCLK c;
    mwh_u32 hfp, hs, hbp;

    if (T->Clock < MW_DP_MIN_KHZ || T->Clock > MaxKhz)
        return 0;
    if (T->HDisplay == 0 || T->VDisplay == 0 || T->HDisplay > MaxW || T->VDisplay > MaxH)
        return 0;
    if ((T->HDisplay & 3) != 0 || (mwh_u32)T->HDisplay * T->VDisplay > MaxPixels)
        return 0;
    if (!(T->HSyncStart > T->HDisplay && T->HSyncEnd > T->HSyncStart && T->HTotal > T->HSyncEnd))
        return 0;
    if (!(T->VSyncStart > T->VDisplay && T->VSyncEnd > T->VSyncStart && T->VTotal > T->VSyncEnd))
        return 0;
    hfp = (mwh_u32)T->HSyncStart - T->HDisplay;
    hs = (mwh_u32)T->HSyncEnd - T->HSyncStart;
    hbp = (mwh_u32)T->HTotal - T->HSyncEnd;
    if ((hfp & 1) != 0 || hs < 9 || hbp < 16)
        return 0;
    if (!MwDpDclkFor(T->Clock, GpllKhz, CpllKhz, TolPpm, &c) || c.Khz > MaxKhz)
        return 0;
    return MwDpLinkCarries(c.Khz > T->Clock ? c.Khz : T->Clock, Rate, MW_DP_LANES);
}

/* MwDpTimingOk for DP on VP0: the same controller limits, VP0's size, and
 * a clock a GPLL or CPLL divider makes within TolPpm. Two lanes carry at
 * most 348.75 MHz, so the port's 600 MHz never decides. */
MW_HC_INLINE int MwDpTimingOkVp0(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 MaxPixels, mwh_u32 GpllKhz,
                                 mwh_u32 CpllKhz, mwh_u32 TolPpm)
{
    return MwDpTimingOkDiv(T, Rate, MaxPixels, GpllKhz, CpllKhz, TolPpm, MW_VP0_MAX_W, MW_VP0_MAX_H,
                           MW_DP_VP0_MAX_KHZ);
}

/* And on VP2: 1920 x 1080 and 150 MHz at most. */
MW_HC_INLINE int MwDpTimingOkVp2(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 MaxPixels, mwh_u32 GpllKhz,
                                 mwh_u32 CpllKhz, mwh_u32 TolPpm)
{
    return MwDpTimingOkDiv(T, Rate, MaxPixels, GpllKhz, CpllKhz, TolPpm, MW_VP2_MAX_W, MW_VP2_MAX_H,
                           MW_VP2_MAX_KHZ);
}

/* The EDID's modes for DP on VP0, or on VP2 (Vp). */
MW_HC_INLINE mwh_u32 MwDpModesDiv(const mwh_u8 *E, mwh_u32 Len, unsigned Vp, mwh_u32 Rate, mwh_u32 MaxPixels,
                                  mwh_u32 GpllKhz, mwh_u32 CpllKhz, mwh_u32 TolPpm, MW_TIMING *Out, mwh_u32 Max)
{
    MW_TIMING all[48];
    mwh_u32 n = MwHdmiModes(E, Len, MaxPixels, all, 48), k = 0;

    for (mwh_u32 i = 0; i < n && k < Max; i++)
        if (Vp == MW_DP_TRI_VP ? MwDpTimingOkVp2(&all[i], Rate, MaxPixels, GpllKhz, CpllKhz, TolPpm)
                               : MwDpTimingOkVp0(&all[i], Rate, MaxPixels, GpllKhz, CpllKhz, TolPpm))
            Out[k++] = all[i];
    return k;
}

MW_HC_INLINE mwh_u32 MwDpModesVp0(const mwh_u8 *E, mwh_u32 Len, mwh_u32 Rate, mwh_u32 MaxPixels, mwh_u32 GpllKhz,
                                  mwh_u32 CpllKhz, mwh_u32 TolPpm, MW_TIMING *Out, mwh_u32 Max)
{
    return MwDpModesDiv(E, Len, 0, Rate, MaxPixels, GpllKhz, CpllKhz, TolPpm, Out, Max);
}

/* TripleDisplay (hpd.c MwHpdStart): are the panel, HDMI and DisplayPort
 * reported as three targets with three sources? What hpd.c logs as
 * Tri_Why: 0 yes; 1 the setting is off; 2 UsbcDp is off; 3 not a panel
 * boot with the driver's own mode sets and a panel it knows; 4 the panel
 * is not at home on VP1; 5 no framebuffer for DP; 6 no monitor on HDMI at
 * start (the panel and DisplayPort are then two displays as without the
 * setting, DisplayPort on VP0). hpd.c adds 7: the firmware's alt mode or
 * the DP sink is not there. */
MW_HC_INLINE unsigned MwTriWhy(int Setting, int UsbcDp, int PanelBoot, unsigned PanelHome, int DpFb, int HdmiThere)
{
    if (!Setting)
        return 1;
    if (!UsbcDp)
        return 2;
    if (!PanelBoot)
        return 3;
    if (PanelHome != 1)
        return 4;
    if (!DpFb)
        return 5;
    if (!HdmiThere)
        return 6;
    return 0;
}

/* The EDID's modes (hdmi_calc.h MwHdmiModes: the same sources, the same
 * order) that MwDpTimingOk takes at Rate. */
MW_HC_INLINE mwh_u32 MwDpModes(const mwh_u8 *E, mwh_u32 Len, mwh_u32 Rate, mwh_u32 MaxPixels,
                               MW_TIMING *Out, mwh_u32 Max)
{
    MW_TIMING all[48];
    mwh_u32 n = MwHdmiModes(E, Len, MaxPixels, all, 48), k = 0;

    for (mwh_u32 i = 0; i < n && k < Max; i++)
        if (MwDpTimingOk(&all[i], Rate, MaxPixels))
            Out[k++] = all[i];
    return k;
}

/* ---- the video stream (dw_dp_video_enable, RGB 8 bpc, dual pixel) ---- */

typedef struct _MW_DP_VIDEO {
    mwh_u32 Vsample;            /* PIXEL_MODE 1 (dual) | VIDEO_MAPPING 1 (RGB 8 bit), stream off */
    mwh_u32 Pol, Cfg1, Cfg2, Cfg3, Cfg4, Cfg5, Msa1, Msa2, Msa3, Hblank;
    mwh_u32 AvgTu, AvgTuFrac, InitThr;
} MW_DP_VIDEO;

MW_HC_INLINE void MwDpVideo(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 Lanes, MW_DP_VIDEO *V)
{
    mwh_u32 hblank = (mwh_u32)T->HTotal - T->HDisplay;
    mwh_u32 vblank = (mwh_u32)T->VTotal - T->VDisplay;
    mwh_u32 peak = T->Clock * 24 / 8;
    mwh_u32 link = (Rate / 1000) * Lanes;
    mwh_u32 ts = peak * 64 / link;
    mwh_u32 avg = ts / 1000, frac = ts / 100 - avg * 10;
    mwh_u32 t1 = (1000 / 3) * Lanes;                    /* 8 bpc RGB, dual pixel */
    mwh_u32 t2 = (Rate / 4) * 1000 / T->Clock;
    mwh_u32 t3 = frac ? avg + 1 : avg;
    mwh_u32 thr = (mwh_u32)((unsigned long long)t1 * t2 * t3 / (1000 * 1000));
    mwh_u8 vic = T->Vic;

    if (thr <= 16 || avg < 10)
        thr = 40;
    V->Vsample = 1u << 21 | 1u << 16;
    V->Pol = (T->PHSync ? 2u : 0) | (T->PVSync ? 1u : 0);
    V->Cfg1 = (mwh_u32)T->HDisplay << 16 | (hblank & 0x3FFF) << 2;
    /* R_V_BLANK_IN_OSC for the CEA modes dw-dp.c lists (all interlaced or
     * odd-vblank ones, which MwDpTimingOk never passes; kept for the
     * record). */
    if (vic == 5 || vic == 6 || vic == 7 || vic == 10 || vic == 11 || vic == 20 || vic == 21 || vic == 22 ||
        vic == 39 || vic == 25 || vic == 26 || vic == 40 || vic == 44 || vic == 45 || vic == 46 ||
        vic == 50 || vic == 51 || vic == 54 || vic == 55 || vic == 58 || vic == 59)
        V->Cfg1 |= 1;
    V->Cfg2 = vblank << 16 | T->VDisplay;
    V->Cfg3 = ((mwh_u32)T->HSyncEnd - T->HSyncStart) << 16 | ((mwh_u32)T->HSyncStart - T->HDisplay);
    V->Cfg4 = ((mwh_u32)T->VSyncEnd - T->VSyncStart) << 16 | ((mwh_u32)T->VSyncStart - T->VDisplay);
    V->Cfg5 = ((thr >> 6) & 3) << 21 | (frac & 0xF) << 16 | (thr & 0x7F) << 7 | (avg & 0x7F);
    V->Msa1 = ((mwh_u32)T->VTotal - T->VSyncStart) << 16 | ((mwh_u32)T->HTotal - T->HSyncStart);
    V->Msa2 = 0x20u << 24;                              /* MISC0: RGB, 8 bpc (DP_MSA_MISC_8_BPC) */
    V->Msa3 = 0;
    V->Hblank = 1u << 16 | ((hblank * (Rate / 4) / T->Clock) & 0xFFFF);
    V->AvgTu = avg;
    V->AvgTuFrac = frac;
    V->InitThr = thr;
}

/* ---- VP1 and the DP0 interface ----
 *
 * hdmi_calc.h MwVpRegsPort(T, 0, 1, &r) has everything for VP1: AAAA
 * output (VP1 is 10-bit capable), CLK_CTRL 0 (one pixel per clock),
 * IF_CTRL EN | DCLK_OUT_EN | MUX 1 | PIN_POL | PCLK_DIV | CFG_DONE_IMD,
 * which is what rk3576_set_intf_mux writes for DP0 on VP1. The vendor
 * kernel enables the interface in two steps: clock out and mux with the
 * port, EN only once the DP encoder is up (rockchip_drm_vop2.c
 * vop2_crtc_atomic_enable, output_post_enable); dp.c does the same. */
MW_HC_INLINE mwh_u32 MwDp0IfStaged(mwh_u32 IfCtrl)
{
    return IfCtrl & ~MW_IF_EN;
}

/* The port's registers for DP: MwVpRegsPort's, with the output mode the
 * port has. VP0 and VP1 are 10-bit ports and take AAAA; VP2 is not and
 * takes P888 with no dither bit, as the vendor kernel's VP2_DSP_CTRL has
 * it for an RGB888 bus (0 in its TaishanPi 3M dump, tests/dual-host). On
 * VP2 DP0_IF_CTRL is 0x8010003b for a mode with both syncs positive: EN,
 * DCLK_OUT_EN, MUX 2, PIN_POL 3, PCLK_DIV, CFG_DONE_IMD. */
MW_HC_INLINE void MwDpVpRegs(const MW_TIMING *T, unsigned Vp, MW_VP_REGS *R)
{
    MwVpRegsPort(T, 0, Vp, R);
    if (Vp == MW_DP_TRI_VP)
        R->DspCtrl = MW_VP_OUT_MODE_P888;
}

/* What hpd.c shows each DP-extend target through: HDMI (target 0) Esmart0
 * on VP0 as always, DP (target 1) Esmart1 on VP1. */
#define MW_DPX_HDMI             0u
#define MW_DPX_DP               1u
#define MW_DPX_NOCHILD          0xFFFFFFFFu     /* a panel boot with DP: no HDMI child */

/* The same for either arrangement. DpVp 1 (an HDMI boot, or a panel boot
 * with the panel on VP0): as MwDpDualWin. DpVp 0 (a panel boot with the
 * panel at home on PanelHome, VP1 or VP2): target 0 is the panel through
 * Esmart1 on its port, DP has Esmart0 on VP0. */
MW_HC_INLINE int MwDpDualWinVp(unsigned Target, unsigned DpVp, unsigned PanelHome, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Target == MW_DPX_HDMI) {
        esmart = (PanelHome == 1 || PanelHome == 2) ? 1 : 0;
        vp = (PanelHome == 1 || PanelHome == 2) ? PanelHome : 0;
    } else if (Target == MW_DPX_DP) {
        esmart = DpVp == 0 ? 0 : MW_DP_ESMART;
        vp = DpVp == 0 ? 0 : 1;
    } else {
        return 0;
    }
    /* Two targets through one window is no arrangement at all. */
    if (Target == MW_DPX_HDMI && DpVp == 0 && esmart == 0)
        return 0;
    W->Esmart = esmart;
    W->Vp = vp;
    W->Mst = MW_ESMART_BASE(esmart) + MW_ESMART_YRGB_MST;
    W->Vir = MW_ESMART_BASE(esmart) + MW_ESMART_VIR;
    W->CfgDone = MwCfgDone(vp);
    return 1;
}

MW_HC_INLINE int MwDpDualWin(unsigned Target, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Target == MW_DPX_HDMI) {
        esmart = 0;
        vp = 0;
    } else if (Target == MW_DPX_DP) {
        esmart = MW_DP_ESMART;
        vp = 1;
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

/* ---- audio (DpAudio, dp.c DpAudio*) ----
 *
 * DisplayPort audio on the RK3576 is the SoC's SPDIF transmitter spdif_tx3
 * feeding the controller's SPDIF input inside the chip (vendor rk3576.dtsi
 * spdif_tx3; the Vita's dp0_sound: cpu = spdif_tx3, codec = dp0). The
 * transmitter is the audio driver's (woa-rk3576 csaudiork3x, the "dp"
 * topology); the controller side is here, as the vendor kernel's dw-dp.c
 * dw_dp_audio_hw_params, _startup and _infoframe_send for 2 channels of
 * 24-bit L-PCM on SPDIF:
 *
 *   0x400 AUD_CONFIG1   [0] input 1 = SPDIF, [4:1] data lanes in use = 1,
 *                       [9:5] sample width = 24, [14:12] channels - 1 = 1
 *   0x500 SDP_VERTICAL_CTRL    [0] audio timestamp, [1] audio stream,
 *                              [2] the SDP of register bank 0
 *   0x504 SDP_HORIZONTAL_CTRL  [1] audio stream
 *   0x600 SDP register bank 0  the audio InfoFrame: header 00 84 1B 48,
 *                              then data bytes 0-3 = 01 00 00 00 (CC = 2
 *                              channels, the rest "refer to stream")
 *
 * Android on the Vita with DP sound set up (notes/display/android-dp):
 * 0x400 = 0x12001201 (after a 16-bit stream closed: lanes 0), 0x500 = 7,
 * 0x504 = 2, 0x600 = 0x481B8400, 0x604 = 1. Nothing else in the driver uses
 * an SDP register bank, so bank 0 is free.
 *
 * The firmware says whether the transmitter is clocked (edk2-rk3576
 * DwHdmiQpAudio.c, PcdDpAudioPreset): CRU CLKSEL_CON160 [10:8] = 2
 * (clk_audio_frac_1, 24.576 MHz) and [7:0] = 0 (divide by 1), with
 * GATE_CON67 bits 11 (hclk_spdif_tx3) and 14 (mclk_spdif_tx3) open. The
 * reset value selects the 24 MHz oscillator divided by 2. Without that
 * clock nothing here is written and the DisplayPort endpoint stays
 * unplugged. */

#define MW_DP_AUD_CONFIG1       0x400u
#define MW_DP_AUD_INF_SPDIF     (1u << 0)
#define MW_DP_AUD_DATA_IN_MASK  (0xFu << 1)
#define MW_DP_AUD_DATA_IN(n)    ((mwh_u32)(n) << 1)
#define MW_DP_AUD_WIDTH_MASK    (0x1Fu << 5)
#define MW_DP_AUD_WIDTH(n)      ((mwh_u32)(n) << 5)
#define MW_DP_AUD_HBR           (1u << 10)
#define MW_DP_AUD_CH_MASK       (7u << 12)
#define MW_DP_AUD_CH(n)         ((mwh_u32)((n) - 1) << 12)
#define MW_DP_AUD_MUTE          (1u << 15)
#define MW_DP_SDP_VERTICAL      0x500u
#define MW_DP_SDP_HORIZONTAL    0x504u
#define MW_DP_SDP_AUD_TIMESTAMP (1u << 0)
#define MW_DP_SDP_AUD_STREAM    (1u << 1)
#define MW_DP_SDP_BANK0_EN      (1u << 2)
#define MW_DP_SDP_BANK0         0x600u
#define MW_DP_SDP_BANK_WORDS    9u
#define MW_DP_AUDI_HEADER       0x481B8400u     /* HB0 0, HB1 0x84, HB2 0x1B, HB3 0x48 */
#define MW_DP_AUDI_DATA0        0x00000001u     /* DB0: CC = 1, 2 channels */

#define MW_CRU_CLKSEL160        0x580u          /* mclk_spdif_tx3: [10:8] source, [7:0] divider - 1 */
#define MW_CRU_GATE67           0x90Cu
#define MW_SPDIF3_GATES         ((1u << 11) | (1u << 14))

/* AUD_CONFIG1 for the stream: the bits other than the fields set here
 * (the timestamp version, the packet id) stay as they are. */
MW_HC_INLINE mwh_u32 MwDpAudConfig(mwh_u32 Old, int On)
{
    mwh_u32 v = Old & ~(MW_DP_AUD_INF_SPDIF | MW_DP_AUD_DATA_IN_MASK | MW_DP_AUD_WIDTH_MASK | MW_DP_AUD_HBR |
                        MW_DP_AUD_CH_MASK | MW_DP_AUD_MUTE);

    v |= MW_DP_AUD_INF_SPDIF | MW_DP_AUD_WIDTH(24) | MW_DP_AUD_CH(2);
    if (On)
        v |= MW_DP_AUD_DATA_IN(1);
    return v;
}

/* Did the firmware clock spdif_tx3 (see above)? Its mclk is
 * clk_audio_frac_1 / 1 = 24.576 MHz, 512 fs, as the vendor boards'
 * dp0_sound: the controller samples the SPDIF signal with it, and at the
 * first firmware's 256 fs (clk_audio_frac_0 / 1, 0x100) the sink stayed
 * silent, so that one does not count. */
MW_HC_INLINE int MwDpAudClocked(mwh_u32 Clksel160, mwh_u32 Gate67)
{
    return (Clksel160 & 0x7FFu) == 0x200u && (Gate67 & MW_SPDIF3_GATES) == 0;
}

/* Send audio on the link: DpAudio (0 never, 1 to a sink whose EDID
 * declares basic audio, 2 to any sink), the transmitter clocked.
 * Returns what dp.c logs as Dp_Audio: 0 the setting, 1 no clock from the
 * firmware, 2 the sink declares no audio, 3 on. */
MW_HC_INLINE int MwDpAudWanted(unsigned Setting, int Clocked, int BasicAudio)
{
    if (Setting == 0)
        return 0;
    if (!Clocked)
        return 1;
    if (Setting < 2 && !BasicAudio)
        return 2;
    return 3;
}

/* UsbcDpHotPlug: the firmware's DisplayPort hot-plug state, the
 * VitaProUsbCDpState variable (edk2-rk3576 VitaUsbPort.h VITA_USB_DP_STATE,
 * BatteryRuntimeDxe DpHotPlug.h), found only with its VitaProUsbcDpHotPlug
 * option on. The firmware enters the alt mode for a screen plugged in
 * after the start, either way up, sets the PHY, the lanes, AUX and the SBU
 * bias for it and then forces HPD high; at a detach it forces HPD low.
 * Generation moves at each. */
typedef struct {
    mwh_u32 Version;
    mwh_u32 Generation;
    mwh_u8 Ready;               /* lanes set for the screen there, HPD high */
    mwh_u8 Cc;                  /* 1 or 2: the side they are set for */
    mwh_u8 PinName;
    mwh_u8 Step;
    mwh_u8 LastEvent;           /* the firmware's last hot-plug trace entry, 0xD5..0xD9 */
    mwh_u8 LastReason;
    mwh_u16 Reserved;
    mwh_u32 Entries;
    mwh_u32 PhyRebuilds;
} MW_DP_FW_STATE;

#define MW_DP_FW_STATE_VERSION  1u
#define MW_DPFW_PARK            1u      /* the link runs on lanes set for another screen: park it */
#define MW_DPFW_GONE            2u      /* Windows was told of a screen: tell it that one is gone */
#define MW_DPFW_RESCAN          4u      /* HPD is high again: lanes, DPCD and EDID read again */

/* What a reading asks for, against the Generation last acted on. 0: the
 * same as before (or not the layout this driver knows). Any change parks
 * the link and forgets the sink, whatever happened in between: two moves
 * within one reading (a screen swapped inside a second) are one. */
MW_HC_INLINE unsigned MwDpFwAction(mwh_u32 LastGen, const MW_DP_FW_STATE *S, int Live, int Connected)
{
    unsigned a = 0;

    if (S->Version != MW_DP_FW_STATE_VERSION || S->Generation == LastGen)
        return 0;
    if (Live)
        a |= MW_DPFW_PARK;
    if (Connected)
        a |= MW_DPFW_GONE;
    if (S->Ready)
        a |= MW_DPFW_RESCAN;
    return a;
}

/* With hot-plug, a DP child is reported at start with nothing behind it
 * yet when the firmware had no screen to enter the mode with: on an HDMI
 * boot always (DP is the second child next to HDMI), on a panel boot only
 * with nothing on HDMI at start, since DP then takes HDMI's place as the
 * second display for the session. */
MW_HC_INLINE int MwDpWaitOk(int HotPlug, int PanelBoot, int HdmiThere)
{
    return HotPlug && (!PanelBoot || !HdmiThere);
}
