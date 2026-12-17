// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/vp0share_calc.h (UsbcDpHdmi, docs/HDMI-HPD.md "HDMI
 * next to USB-C DisplayPort"): when HDMI is offered next to the panel and
 * DisplayPort, who has VP0 in every plug order, what Windows is told, what
 * a commit does to the hardware, and the windows each target uses.
 *
 * The plug orders are run through a model of hpd.c: HdxUpdate (the poll
 * thread: indications, the one going first) and DpDualCommit's hand-over
 * (Windows commits a path for each output it was told is connected). The
 * model checks that Windows is never told of HDMI and DisplayPort at
 * once, that each commit finds VP0 free or hands it over, and that the
 * output Windows shows is the one VP0 drives.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/vp0share_calc.h"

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

static void test_why(void)
{
    /* The Vita Pro today: UsbcDp on, panel at home on VP1, DisplayPort
     * next to it. */
    CHECK(MwVp0ShareWhy(MW_VSH_SET_DEFAULT, 1, 1) == 0, "the Vita Pro's panel boot");
    CHECK(MwVp0ShareWhy(MW_VSH_SET_HDMI, 1, 2) == 0, "panel at home on VP2");
    CHECK(MwVp0ShareWhy(MW_VSH_SET_OFF, 1, 1) == 1, "setting 0");
    CHECK(MwVp0ShareWhy(MW_VSH_SET_DEFAULT, 0, 1) == 2, "no DisplayPort next to the panel");
    CHECK(MwVp0ShareWhy(MW_VSH_SET_DEFAULT, 1, 0) == 3, "panel on VP0: DisplayPort on VP1");
    CHECK(MwVp0ShareSetting(0) == 0 && MwVp0ShareSetting(1) == 1 && MwVp0ShareSetting(3) == 3, "settings kept");
    CHECK(MwVp0ShareSetting(4) == MW_VSH_SET_DEFAULT && MwVp0ShareSetting(0xFFFFFFFFu) == MW_VSH_SET_DEFAULT,
          "unknown values are the default");
    CHECK(MW_VSH_SET_DEFAULT == MW_VSH_SET_FIRST, "default: the first plugged keeps VP0");
    /* DisplayPort's hot-plug wait with HDMI at power-on. */
    CHECK(MwVp0ShareWaitHdmi(1, MW_VSH_SET_DEFAULT, 1) == 0, "HDMI there does not stop DP's wait");
    CHECK(MwVp0ShareWaitHdmi(1, MW_VSH_SET_OFF, 1) == 1, "setting 0: as before");
    CHECK(MwVp0ShareWaitHdmi(1, MW_VSH_SET_DEFAULT, 0) == 1, "panel on VP0: as before");
    CHECK(MwVp0ShareWaitHdmi(0, MW_VSH_SET_OFF, 0) == 0, "no HDMI");
    CHECK(MwDpWaitOk(1, 1, MwVp0ShareWaitHdmi(1, MW_VSH_SET_DEFAULT, 1)) == 1, "MwDpWaitOk then waits");
}

static void test_share(void)
{
    MW_VSH_STATE s;
    static const unsigned owners[] = { MW_VSH_NONE, MW_VSH_OWN_HDMI, MW_VSH_OWN_DP };

    /* Every owner, presence and setting: never both reported, the owner
     * is reported exactly when it is there, held is there-but-not-owner. */
    for (unsigned set = 1; set <= 3; set++)
        for (unsigned o = 0; o < 3; o++)
            for (int h = 0; h < 2; h++)
                for (int d = 0; d < 2; d++) {
                    MwVp0Share(owners[o], h, d, set, &s);
                    CHECK(!(s.ReportHdmi && s.ReportDp), "both reported: set %u cur %u h %d d %d", set, o, h, d);
                    CHECK(s.ReportHdmi == (h && s.Owner == MW_VSH_OWN_HDMI), "HDMI report");
                    CHECK(s.ReportDp == (d && s.Owner == MW_VSH_OWN_DP), "DP report");
                    CHECK(s.Held == ((h && !s.ReportHdmi ? 1u : 0) | (d && !s.ReportDp ? 2u : 0)), "held");
                    CHECK((h || d) == (s.Owner != MW_VSH_NONE), "an owner whenever something is there");
                    CHECK(!(h || d) || s.ReportHdmi || s.ReportDp, "something there is shown");
                }
    /* First plugged keeps it. */
    MwVp0Share(MW_VSH_OWN_HDMI, 1, 1, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_OWN_HDMI && s.Held == 2, "HDMI first, DP waits");
    MwVp0Share(MW_VSH_OWN_DP, 1, 1, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_OWN_DP && s.Held == 1, "DP first, HDMI waits");
    MwVp0Share(MW_VSH_NONE, 1, 1, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_OWN_DP, "both at start: DisplayPort, as before");
    /* The preferences take it over. */
    MwVp0Share(MW_VSH_OWN_DP, 1, 1, MW_VSH_SET_HDMI, &s);
    CHECK(s.Owner == MW_VSH_OWN_HDMI && s.ReportHdmi && !s.ReportDp, "HDMI preferred");
    MwVp0Share(MW_VSH_OWN_HDMI, 1, 1, MW_VSH_SET_DP, &s);
    CHECK(s.Owner == MW_VSH_OWN_DP && s.ReportDp && !s.ReportHdmi, "DP preferred");
    /* The owner goes, the other takes it. */
    MwVp0Share(MW_VSH_OWN_HDMI, 0, 1, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_OWN_DP && s.ReportDp && s.Held == 0, "HDMI out, DP on");
    MwVp0Share(MW_VSH_OWN_DP, 1, 0, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_OWN_HDMI && s.ReportHdmi && s.Held == 0, "DP out, HDMI on");
    MwVp0Share(MW_VSH_OWN_DP, 0, 0, MW_VSH_SET_FIRST, &s);
    CHECK(s.Owner == MW_VSH_NONE && !s.ReportHdmi && !s.ReportDp && s.Held == 0, "nothing there");
}

static void test_check_and_handover(void)
{
    mwh_u8 m[3];

    m[0] = MW_VSH_PANEL; m[1] = MW_VSH_HDMI;
    CHECK(MwVp0ShareCheck(m, 2) == 0, "panel + HDMI");
    m[1] = MW_VSH_DP;
    CHECK(MwVp0ShareCheck(m, 2) == 0, "panel + DP");
    m[0] = MW_VSH_HDMI; m[1] = MW_VSH_DP;
    CHECK(MwVp0ShareCheck(m, 2) == MW_VSH_BOTH, "HDMI + DP refused");
    m[0] = MW_VSH_DP; m[1] = MW_VSH_HDMI;
    CHECK(MwVp0ShareCheck(m, 2) == MW_VSH_BOTH, "DP + HDMI refused");
    m[0] = MW_DUAL_NONE; m[1] = MW_VSH_HDMI;
    CHECK(MwVp0ShareCheck(m, 2) == 0, "HDMI alone on source 1");
    m[0] = MW_DUAL_NONE; m[1] = MW_DUAL_NONE;
    CHECK(MwVp0ShareCheck(m, 2) == 0, "nothing");
    CHECK(MW_VSH_BOTH > MW_DUAL_ROTATED, "reason 6 after MwSrcCheck's");

    CHECK(MwVp0Handover(1, 1, 0, 0) == MW_VSH_REFUSE, "both: refused");
    CHECK(MwVp0Handover(1, 0, 1, 0) == MW_VSH_PARK_DP, "HDMI while DP runs: DP parked");
    CHECK(MwVp0Handover(1, 0, 0, 1) == 0, "HDMI again: nothing");
    CHECK(MwVp0Handover(0, 1, 0, 1) == MW_VSH_DROP_HDMI, "DP while VP0 drives HDMI: HDMI forgotten");
    CHECK(MwVp0Handover(0, 1, 1, 0) == 0, "DP again: nothing");
    CHECK(MwVp0Handover(0, 0, 1, 0) == 0, "neither: DisplayPort's own park, as before");
    CHECK(MwVp0Handover(0, 0, 0, 1) == 0, "neither: HDMI shown black, as before");
}

static void test_windows(void)
{
    MW_DUAL_WIN w;

    CHECK(MwVp0ShareWin(MW_VSH_PANEL, 1, &w) && w.Esmart == 1 && w.Vp == 1 && w.CfgDone == 0x00028002u,
          "panel: Esmart1 on VP1, CFG_DONE 0x%08x", w.CfgDone);
    CHECK(MwVp0ShareWin(MW_VSH_PANEL, 2, &w) && w.Esmart == 1 && w.Vp == 2, "panel at home on VP2");
    CHECK(!MwVp0ShareWin(MW_VSH_PANEL, 0, &w), "panel on VP0: not this arrangement");
    CHECK(MwVp0ShareWin(MW_VSH_HDMI, 1, &w) && w.Esmart == 0 && w.Vp == 0 && w.CfgDone == 0x00018001u,
          "HDMI: Esmart0 on VP0");
    CHECK(w.Mst == MW_ESMART_BASE(0) + MW_ESMART_YRGB_MST, "HDMI's window register");
    CHECK(MwVp0ShareWin(MW_VSH_DP, 1, &w) && w.Esmart == 0 && w.Vp == 0, "DP: Esmart0 on VP0");
    CHECK(!MwVp0ShareWin(3, 1, &w), "no target 3");
    /* The same windows the two-target arrangement has had since 7.11.44
     * for the panel and DisplayPort (DP keeps child 1). */
    {
        MW_DUAL_WIN a, b;
        CHECK(MwDpDualWinVp(MW_DPX_HDMI, 0, 1, &a) && MwVp0ShareWin(MW_VSH_PANEL, 1, &b) && a.Mst == b.Mst &&
                  a.CfgDone == b.CfgDone, "panel as before");
        CHECK(MwDpDualWinVp(MW_DPX_DP, 0, 1, &a) && MwVp0ShareWin(MW_VSH_DP, 1, &b) && a.Mst == b.Mst &&
                  a.CfgDone == b.CfgDone, "DisplayPort as before");
    }
    CHECK(MW_VSH_DP == 1 && MW_VSH_HDMI == 2 && MW_VSH_CHILDREN == 3, "child ids");
}

/* ---- the plug orders, through a model of hpd.c ---- */

typedef struct {
    unsigned Setting;
    /* the poll thread */
    int HdmiThere, DpThere, RepHdmi, RepDp;
    unsigned Owner, Indications, LastGone, LastCame;
    int BothTold;
    /* the hardware */
    int DpLive, Vp0Hdmi, Esmart0On;
    unsigned Parks, Drops;
} SIM;

/* hpd.c HdxUpdate: gone first, then came. */
static void sim_update(SIM *S)
{
    MW_VSH_STATE s;

    MwVp0Share(S->Owner, S->HdmiThere, S->DpThere, S->Setting, &s);
    S->Owner = s.Owner;
    if (S->RepHdmi && !s.ReportHdmi) { S->RepHdmi = 0; S->Indications++; S->LastGone = MW_VSH_HDMI; }
    if (S->RepDp && !s.ReportDp) { S->RepDp = 0; S->Indications++; S->LastGone = MW_VSH_DP; }
    if (S->RepHdmi && S->RepDp)
        S->BothTold = 1;
    if (!S->RepHdmi && s.ReportHdmi) { S->RepHdmi = 1; S->Indications++; S->LastCame = MW_VSH_HDMI; }
    if (S->RepHdmi && S->RepDp)
        S->BothTold = 1;
    if (!S->RepDp && s.ReportDp) { S->RepDp = 1; S->Indications++; S->LastCame = MW_VSH_DP; }
    if (S->RepHdmi && S->RepDp)
        S->BothTold = 1;
}

/* Windows extends to whatever it was told is connected, source 1 on it;
 * hpd.c DpDualCommit with the hand-over. Returns 0, or -1 refused. */
static int sim_commit(SIM *S)
{
    int hdmi = S->RepHdmi, dp = S->RepDp;
    unsigned act = MwVp0Handover(hdmi, dp, S->DpLive, S->Vp0Hdmi);

    if (act & MW_VSH_REFUSE)
        return -1;
    if (act & MW_VSH_PARK_DP) {
        S->DpLive = 0;
        S->Esmart0On = 0;
        S->Parks++;
    }
    if (act & MW_VSH_DROP_HDMI) {
        S->Vp0Hdmi = 0;
        S->Drops++;
    }
    if (hdmi) {
        /* ApplyHdmi: a mode set unless VP0 already drives HDMI; it may
         * only run with DisplayPort's stream off VP0. */
        CHECK(!S->DpLive, "HDMI mode set with DisplayPort live on VP0");
        if (!S->Vp0Hdmi)
            S->Esmart0On = 1;   /* MwHdmiVp0Statics again (Vp0Ready cleared at the park) */
        S->Vp0Hdmi = 1;
    }
    if (dp) {
        /* ApplyDp: takes VP0 (HDMI0 off it) and enables Esmart0. */
        CHECK(!S->Vp0Hdmi, "DisplayPort mode set while VP0 is HDMI's");
        S->DpLive = 1;
        S->Esmart0On = 1;
    } else if (S->DpLive) {
        S->DpLive = 0;          /* DpDualCommit's own park */
        S->Esmart0On = 0;
    }
    return 0;
}

static void sim_check(SIM *S, const char *what)
{
    CHECK(!S->BothTold, "%s: Windows told of HDMI and DP at once", what);
    CHECK(!(S->DpLive && S->Vp0Hdmi), "%s: VP0 driving both", what);
    if (S->RepHdmi)
        CHECK(S->Vp0Hdmi && S->Esmart0On && !S->DpLive, "%s: HDMI told but not driven", what);
    if (S->RepDp)
        CHECK(S->DpLive && S->Esmart0On && !S->Vp0Hdmi, "%s: DP told but not driven", what);
}

static void sim_step(SIM *S, int Hdmi, int Dp, const char *what)
{
    S->HdmiThere = Hdmi;
    S->DpThere = Dp;
    sim_update(S);
    CHECK(sim_commit(S) == 0, "%s: commit refused", what);
    sim_check(S, what);
}

static void sim_init(SIM *S, unsigned Setting)
{
    memset(S, 0, sizeof(*S));
    S->Setting = Setting;
}

static void test_orders(void)
{
    SIM s;

    /* HDMI later, nothing on DisplayPort (the reported bug). */
    sim_init(&s, MW_VSH_SET_FIRST);
    sim_step(&s, 1, 0, "HDMI later");
    CHECK(s.RepHdmi && s.Owner == MW_VSH_OWN_HDMI, "HDMI shown");
    sim_step(&s, 0, 0, "HDMI out");
    CHECK(!s.RepHdmi && s.Owner == MW_VSH_NONE, "HDMI gone");
    CHECK(s.Vp0Hdmi, "VP0 keeps driving the unplugged output (shown black), as with the panel at home");
    sim_step(&s, 1, 0, "HDMI back");
    CHECK(s.RepHdmi, "HDMI shown again");

    /* DP later, nothing on HDMI: as before this setting. */
    sim_init(&s, MW_VSH_SET_FIRST);
    sim_step(&s, 0, 1, "DP later");
    CHECK(s.RepDp && !s.RepHdmi && s.Parks == 0 && s.Drops == 0, "DP shown, nothing handed over");

    /* HDMI, then DP: DP waits; HDMI out, DP takes VP0. */
    sim_init(&s, MW_VSH_SET_FIRST);
    sim_step(&s, 1, 0, "HDMI first");
    sim_step(&s, 1, 1, "then DP");
    CHECK(s.RepHdmi && !s.RepDp && s.Owner == MW_VSH_OWN_HDMI, "DP waits");
    sim_step(&s, 0, 1, "HDMI out with DP waiting");
    CHECK(s.RepDp && !s.RepHdmi && s.Drops == 1 && s.LastGone == MW_VSH_HDMI && s.LastCame == MW_VSH_DP,
          "DP takes VP0, HDMI told gone first");
    sim_step(&s, 1, 1, "HDMI back while DP shown");
    CHECK(s.RepDp && !s.RepHdmi, "HDMI waits now");
    sim_step(&s, 1, 0, "DP out with HDMI waiting");
    CHECK(s.RepHdmi && s.Parks == 1 && s.LastGone == MW_VSH_DP && s.LastCame == MW_VSH_HDMI,
          "HDMI takes VP0, DP parked first");

    /* DP, then HDMI: HDMI waits. */
    sim_init(&s, MW_VSH_SET_FIRST);
    sim_step(&s, 0, 1, "DP first");
    sim_step(&s, 1, 1, "then HDMI");
    CHECK(s.RepDp && !s.RepHdmi, "HDMI waits");
    sim_step(&s, 1, 0, "DP out");
    CHECK(s.RepHdmi && s.Parks == 1, "HDMI takes VP0");

    /* HdmiPrefer: HDMI takes VP0 from a shown DP. */
    sim_init(&s, MW_VSH_SET_HDMI);
    sim_step(&s, 0, 1, "DP first (HDMI preferred)");
    sim_step(&s, 1, 1, "HDMI plugged (HDMI preferred)");
    CHECK(s.RepHdmi && !s.RepDp && s.Parks == 1, "HDMI took over");
    sim_step(&s, 0, 1, "HDMI out (HDMI preferred)");
    CHECK(s.RepDp && s.Drops == 1, "DP back");

    /* DpPrefer: DP takes VP0 from a shown HDMI. */
    sim_init(&s, MW_VSH_SET_DP);
    sim_step(&s, 1, 0, "HDMI first (DP preferred)");
    sim_step(&s, 1, 1, "DP plugged (DP preferred)");
    CHECK(s.RepDp && !s.RepHdmi && s.Drops == 1, "DP took over");

    /* A swap faster than a commit: Windows' commit of the old output after
     * it was told the new one (stale paths) is still one output. */
    sim_init(&s, MW_VSH_SET_FIRST);
    sim_step(&s, 1, 0, "HDMI");
    s.HdmiThere = 0;
    s.DpThere = 1;
    sim_update(&s);
    CHECK(MwVp0Handover(1, 1, s.DpLive, s.Vp0Hdmi) == MW_VSH_REFUSE, "a VidPN with both is refused");
    CHECK(sim_commit(&s) == 0, "the next one is not");
    sim_check(&s, "after the swap");

    /* Everything out and in many times, each order. */
    for (unsigned set = 1; set <= 3; set++) {
        static const int seq[][2] = { { 1, 0 }, { 1, 1 }, { 0, 1 }, { 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 },
                                      { 0, 0 }, { 1, 1 }, { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
        sim_init(&s, set);
        for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
            sim_step(&s, seq[i][0], seq[i][1], "sequence");
    }
}

int main(void)
{
    test_why();
    test_share();
    test_check_and_handover();
    test_windows();
    test_orders();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
