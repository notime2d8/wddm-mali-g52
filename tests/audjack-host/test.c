// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/audjack_calc.h (HdmiAudioJack) against the CsAudio
 * callback protocol of woa-rk3576's csaudiork3x (Utilities/hw.h CSAUDIOARG,
 * csaudioapi.cpp) and es8323 (es8388_jack.c ES_CSAUDIO_ARG):
 *
 *  - the message is 24 bytes, its fields where hw.h has them; built with
 *    WOA=<checkout>, the layout is compared with hw.h's own definition;
 *  - a jack message is { Hdmi 5, JackState 4, connected 0/1 };
 *  - csaudiork3x's announcement { DSP 0, Register 0 } is recognised, and
 *    nothing else is (es8323's headphone jack, a short message);
 *  - HDMI audio is reported only with a monitor, an HDMI sink with basic
 *    audio, HdmiAudio on, and on a DSI boot only with the driver's mode sets.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/audjack_calc.h"

#ifdef WOA_HW_H
typedef unsigned int UINT32;
typedef unsigned short UINT16;
typedef int BOOL;
#include "csaudio_hw_types.h"
#endif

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

static void test_layout(void)
{
    CHECK(sizeof(MW_CSAUDIO_ARG) == 24, "24 bytes, got %zu", sizeof(MW_CSAUDIO_ARG));
    CHECK(offsetof(MW_CSAUDIO_ARG, EndpointType) == 4, "endpointType at 4");
    CHECK(offsetof(MW_CSAUDIO_ARG, EndpointRequest) == 8, "endpointRequest at 8");
    CHECK(offsetof(MW_CSAUDIO_ARG, U.JackState.Connected) == 12, "jackState.connected at 12");
    CHECK(offsetof(MW_CSAUDIO_ARG, U.FormatOverride.Force32BitOutputContainer) == 20, "force32 at 20");
#ifdef WOA_HW_H
    CHECK(sizeof(CsAudioArg) == sizeof(MW_CSAUDIO_ARG), "hw.h CsAudioArg %zu bytes", sizeof(CsAudioArg));
    CHECK(offsetof(CsAudioArg, endpointType) == offsetof(MW_CSAUDIO_ARG, EndpointType), "hw.h endpointType");
    CHECK(offsetof(CsAudioArg, endpointRequest) == offsetof(MW_CSAUDIO_ARG, EndpointRequest), "hw.h endpointRequest");
    CHECK(offsetof(CsAudioArg, jackState.connected) == offsetof(MW_CSAUDIO_ARG, U.JackState.Connected),
          "hw.h jackState.connected");
    CHECK(CSAudioEndpointTypeDSP == MW_CSAUDIO_EP_DSP && CSAudioEndpointTypeHeadphone == MW_CSAUDIO_EP_HEADPHONE,
          "hw.h DSP and Headphone numbers");
    CHECK(CSAudioEndpointRegister == MW_CSAUDIO_REQ_REGISTER && CSAudioEndpointJackState == MW_CSAUDIO_REQ_JACK_STATE,
          "hw.h Register and JackState numbers");
#ifdef HAVE_CSAUDIO_HDMI
    CHECK(CSAudioEndpointTypeHdmi == MW_CSAUDIO_EP_HDMI, "hw.h Hdmi number");
#endif
    printf("layout checked against csaudiork3x hw.h\n");
#endif
}

static void test_messages(void)
{
    MW_CSAUDIO_ARG a;

    memset(&a, 0xA5, sizeof(a));
    MwCsAudioJackArg(1, &a);
    CHECK(a.ArgSz == 24 && a.EndpointType == 5 && a.EndpointRequest == 4 && a.U.JackState.Connected == 1,
          "plugged message");
    CHECK(a.U.FormatOverride.Force32BitOutputContainer == 0 && a.U.FormatOverride.ValidBitsPerSample == 0,
          "the rest of the union zeroed");
    MwCsAudioJackArg(7, &a);
    CHECK(a.U.JackState.Connected == 1, "any true is 1");
    MwCsAudioJackArg(0, &a);
    CHECK(a.U.JackState.Connected == 0, "unplugged message");
    CHECK(!MwCsAudioIsRegister(&a), "our own jack message is not an announcement");

    /* The DisplayPort endpoint: the same message for type 6. */
    MwCsAudioJackArgFor(MW_CSAUDIO_EP_DP, 1, &a);
    CHECK(a.ArgSz == 24 && a.EndpointType == 6 && a.EndpointRequest == 4 && a.U.JackState.Connected == 1,
          "DisplayPort plugged message");
    CHECK(MwAudJackDpWanted(1, 1, 1, 1) && !MwAudJackDpWanted(0, 1, 1, 1) && !MwAudJackDpWanted(1, 0, 1, 1) &&
          !MwAudJackDpWanted(1, 1, 0, 1) && !MwAudJackDpWanted(1, 1, 1, 0), "DisplayPort audio: on, there, live, set up");

    memset(&a, 0, sizeof(a));
    a.ArgSz = 24;
    CHECK(MwCsAudioIsRegister(&a), "csaudiork3x's { DSP, Register }");
    a.ArgSz = 12;
    CHECK(MwCsAudioIsRegister(&a), "as short as es8323 accepts");
    a.ArgSz = 8;
    CHECK(!MwCsAudioIsRegister(&a), "too short for the request");
    a.ArgSz = 24;
    a.EndpointType = MW_CSAUDIO_EP_HEADPHONE;
    a.EndpointRequest = MW_CSAUDIO_REQ_JACK_STATE;
    CHECK(!MwCsAudioIsRegister(&a), "es8323's headphone jack");
    a.EndpointType = MW_CSAUDIO_EP_HEADPHONE;
    a.EndpointRequest = MW_CSAUDIO_REQ_REGISTER;
    CHECK(!MwCsAudioIsRegister(&a), "a codec's own Register");
    CHECK(!MwCsAudioIsRegister(NULL), "no argument");
}

static void test_wanted(void)
{
    unsigned yes = 0;
    for (unsigned m = 0; m < 64; m++) {
        int c = m & 1, hdmi = (m >> 1) & 1, ba = (m >> 2) & 1, set = (m >> 3) & 1, dsi = (m >> 4) & 1, sw = (m >> 5) & 1;
        int want = MwAudJackWanted(c, hdmi, ba, set, dsi, sw);
        int expect = c && hdmi && ba && set && (!dsi || sw);
        CHECK(want == expect, "case %u: %d", m, want);
        yes += want;
    }
    CHECK(yes == 3, "three of 64 cases carry audio, got %u", yes);
    CHECK(MwAudJackWanted(1, 1, 1, 1, 0, 0), "HDMI boot below level 3: the firmware's preset");
    CHECK(!MwAudJackWanted(1, 0, 1, 1, 0, 1), "DVI sink");
    CHECK(!MwAudJackWanted(1, 1, 0, 1, 0, 1), "HDMI sink without audio");
    CHECK(!MwAudJackWanted(0, 1, 1, 1, 0, 1), "no monitor");
    CHECK(!MwAudJackWanted(1, 1, 1, 1, 1, 0), "DSI boot without mode sets");
    CHECK(MwAudJackWanted(1, 1, 1, 1, 1, 1), "DSI boot at level 3");
}

int main(void)
{
    test_layout();
    test_messages();
    test_wanted();
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
