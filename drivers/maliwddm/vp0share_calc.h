/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HDMI next to USB-C DisplayPort on a panel boot (UsbcDpHdmi,
 * docs/HDMI-HPD.md "HDMI next to USB-C DisplayPort"): the decisions, with
 * no WDK header so that tests/vp0share-host can check them.
 *
 * The RG Vita Pro's firmware lights the panel on VP1 through Esmart1
 * (PanelHome 1). With UsbcDp on, a panel boot then reports the panel
 * (child 0) and DisplayPort (child 1, VP0 through Esmart0 with a GPLL or
 * CPLL divider for its clock), two sources (hpd.c MwHpdStart, Dp_Panel 1).
 * Until 7.11.47.2795 HDMI was no child at all then, and its HPD line was
 * not polled: a TV plugged in after start was ignored.
 *
 * HDMI and this DisplayPort both need VP0 and Esmart0:
 *
 *   - VP1 is the panel's, with VPLL as its clock.
 *   - VP2 (Esmart2) takes at most 1920x1080 and 150 MHz (dp_calc.h,
 *     TripleDisplay). DisplayPort's mode list is read from its EDID for
 *     the port it is on and handed to Windows; moving a connected monitor
 *     from VP0 to VP2 when HDMI arrives would shrink a list Windows
 *     already has, and HDMI on VP2 would need the HDMI PHY's pixel clock
 *     on DCLK_VP2, which no firmware or kernel this driver follows does.
 *   - The number of children is fixed at start (DxgkDdiQueryChildRelations).
 *
 * So both are children from the start (the panel 0, DisplayPort 1 as
 * before, HDMI 2) with two sources, and VP0 has one owner at a time:
 * whichever is there; when both are, the one that had it keeps it (the
 * first plugged), unless the setting prefers one. The other is reported
 * disconnected to Windows while it waits ("held"), and is reported
 * connected the moment the owner goes. The hand-over itself happens in
 * the commit that gives the new owner a path: DisplayPort is parked before
 * an HDMI mode set, and HDMI's timing forgotten before a DisplayPort mode
 * set (which takes HDMI0 off VP0 itself, dp.c).
 */
#pragma once
#include "dp_calc.h"

/* The children with UsbcDpHdmi: the panel and DisplayPort keep the ids
 * they had without it (Windows keeps a monitor's arrangement by target),
 * HDMI is the third. */
#define MW_VSH_PANEL            0u
#define MW_VSH_DP               MW_DPX_DP       /* 1 */
#define MW_VSH_HDMI             2u
#define MW_VSH_CHILDREN         3u

/* Who has VP0 (Hdx_Owner). */
#define MW_VSH_NONE             0u
#define MW_VSH_OWN_HDMI         1u
#define MW_VSH_OWN_DP           2u

/* The setting UsbcDpHdmi: 0 off (HDMI is no child next to DisplayPort, as
 * before); 1 the first plugged keeps VP0 (default); 2 HDMI takes VP0 from
 * DisplayPort when it is plugged; 3 DisplayPort takes it from HDMI. */
#define MW_VSH_SET_OFF          0u
#define MW_VSH_SET_FIRST        1u
#define MW_VSH_SET_HDMI         2u
#define MW_VSH_SET_DP           3u
#define MW_VSH_SET_DEFAULT      MW_VSH_SET_FIRST

/* Is HDMI offered next to DisplayPort on this start? What hpd.c logs as
 * Hdx_Why: 0 yes; 1 the setting is 0; 2 not the panel-and-DisplayPort
 * arrangement (Dp_Panel 0: an HDMI boot, HdmiExtend, TripleDisplay, UsbcDp
 * off or no DisplayPort, HdmiHpd below 3; HDMI is then what it always
 * was); 3 the panel is on VP0 (a firmware before PanelVp1), where
 * DisplayPort runs on VP1 from VPLL and HDMI would have to take VP0 from
 * the panel. */
MW_HC_INLINE unsigned MwVp0ShareWhy(unsigned Setting, int DpPanel, unsigned PanelHome)
{
    if (Setting == MW_VSH_SET_OFF)
        return 1;
    if (!DpPanel)
        return 2;
    if (PanelHome != 1 && PanelHome != 2)
        return 3;
    return 0;
}

/* The setting as read, anything unknown as the default. */
MW_HC_INLINE unsigned MwVp0ShareSetting(unsigned Raw)
{
    return Raw <= MW_VSH_SET_DP ? Raw : MW_VSH_SET_DEFAULT;
}

/* What VP0's owner and Windows' view become, from who has VP0 now and who
 * is there (HDMI: debounced HPD; DisplayPort: two AUX readings in a row).
 * Held: bit 0 HDMI is there but waits, bit 1 DisplayPort is. */
typedef struct _MW_VSH_STATE {
    unsigned Owner;
    int ReportHdmi, ReportDp;
    unsigned Held;
} MW_VSH_STATE;

MW_HC_INLINE void MwVp0Share(unsigned Cur, int HdmiThere, int DpThere, unsigned Setting, MW_VSH_STATE *S)
{
    unsigned o;

    HdmiThere = HdmiThere != 0;
    DpThere = DpThere != 0;
    if (HdmiThere && DpThere) {
        if (Setting == MW_VSH_SET_HDMI)
            o = MW_VSH_OWN_HDMI;
        else if (Setting == MW_VSH_SET_DP)
            o = MW_VSH_OWN_DP;
        else if (Cur == MW_VSH_OWN_HDMI || Cur == MW_VSH_OWN_DP)
            o = Cur;                            /* the first plugged keeps it */
        else
            o = MW_VSH_OWN_DP;                  /* both at once (at start): DisplayPort, as before this setting */
    } else if (HdmiThere) {
        o = MW_VSH_OWN_HDMI;
    } else if (DpThere) {
        o = MW_VSH_OWN_DP;
    } else {
        o = MW_VSH_NONE;
    }
    S->Owner = o;
    S->ReportHdmi = HdmiThere && o == MW_VSH_OWN_HDMI;
    S->ReportDp = DpThere && o == MW_VSH_OWN_DP;
    S->Held = (HdmiThere && !S->ReportHdmi ? 1u : 0) | (DpThere && !S->ReportDp ? 2u : 0);
}

/* A topology (each source's target, MW_DUAL_NONE for none) that drives
 * HDMI and DisplayPort at once: VP0 cannot. What IsSupportedVidPn refuses
 * as Dual_IsSup reason 6. */
#define MW_VSH_BOTH             6u
MW_HC_INLINE unsigned MwVp0ShareCheck(const mwh_u8 *Map, unsigned Sources)
{
    int hdmi = 0, dp = 0;

    for (unsigned s = 0; s < Sources; s++) {
        if (Map[s] == MW_VSH_HDMI)
            hdmi = 1;
        if (Map[s] == MW_VSH_DP)
            dp = 1;
    }
    return hdmi && dp ? MW_VSH_BOTH : 0;
}

/* What a commit does to VP0 before its mode sets: HDMI with a path while
 * DisplayPort's link runs: DisplayPort parked (its port, window and
 * stream off), and VP0's overlay and Esmart0 written again by the HDMI
 * mode set (Esmart0 is off after the park). DisplayPort with a path while
 * VP0 still drives HDMI: HDMI's timing forgotten, since the DisplayPort
 * mode set takes HDMI0 off VP0; the next HDMI commit sets its mode in
 * full. Both: refused. Hdx_Handover logs the bits. */
#define MW_VSH_PARK_DP          1u
#define MW_VSH_DROP_HDMI        2u
#define MW_VSH_REFUSE           4u
MW_HC_INLINE unsigned MwVp0Handover(int HdmiPath, int DpPath, int DpLive, int Vp0Hdmi)
{
    if (HdmiPath && DpPath)
        return MW_VSH_REFUSE;
    if (HdmiPath && DpLive)
        return MW_VSH_PARK_DP;
    if (DpPath && Vp0Hdmi)
        return MW_VSH_DROP_HDMI;
    return 0;
}

/* The window each target is shown through: the panel Esmart1 on its home
 * port, HDMI and DisplayPort both Esmart0 on VP0 (never at once). FALSE
 * for any other target. */
MW_HC_INLINE int MwVp0ShareWin(unsigned Target, unsigned PanelHome, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Target == MW_VSH_PANEL) {
        if (PanelHome != 1 && PanelHome != 2)
            return 0;
        esmart = 1;
        vp = PanelHome;
    } else if (Target == MW_VSH_HDMI || Target == MW_VSH_DP) {
        esmart = 0;
        vp = 0;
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

/* With HDMI at power-on on a panel boot, may DisplayPort still be reported
 * with nothing behind it (UsbcDpHotPlug, dp_calc.h MwDpWaitOk)? Without
 * this setting no: DisplayPort would have taken HDMI's place for the
 * session. With it both are children, so HDMI there does not stop it. */
MW_HC_INLINE int MwVp0ShareWaitHdmi(int HdmiThere, unsigned Setting, unsigned PanelHome)
{
    return HdmiThere && MwVp0ShareWhy(Setting, 1, PanelHome) != 0;
}
