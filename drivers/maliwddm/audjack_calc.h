/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HDMI audio presence for the woa-rk3576 audio driver (HdmiAudioJack,
 * audjack.c), the part with no WDK header so that tests/hdmi-host can
 * check it.
 *
 * HDMI audio on the RK3576 is SAI6 feeding the DW-HDMI-QP controller
 * (Linux rk3576.dtsi hdmi_sound). woa-rk3576's rk3xi2sbus and csaudiork3x
 * run SAI6 as the "hdmi" topology: one fixed-format render endpoint. This
 * driver owns the controller: it reads the EDID, sets the modes and writes
 * the audio packet setup after each mode set (hdmi.c AudioSetup). The
 * audio driver cannot see any of that, so Windows showed the HDMI endpoint
 * with or without a monitor (docs/HDMI-HPD.md, Known issues).
 *
 * The two drivers already share a kernel callback object,
 * \Callback\CsAudioCallbackAPI: csaudiork3x creates it and announces itself
 * there with { DSP, Register }; the es8323 codec driver answers with the
 * headphone jack as { Headphone, JackState, connected }. This driver
 * speaks the same protocol for a new endpoint type, appended to the enum
 * as es8323 appended JackState: { Hdmi (5), JackState, connected }.
 * csaudiork3x with the matching change (woa-rk3576 patch
 * 0001-csaudiork3x-hdmi-jack-presence.patch) marks its HDMI endpoint
 * unplugged or active; an older csaudiork3x and es8323 ignore it.
 *
 * The layout is hw.h's CSAUDIOARG and es8388_jack.c's ES_CSAUDIO_ARG:
 * three 32-bit words, then a 12-byte union, 24 bytes in all.
 */
#pragma once
#include "hdmi_calc.h"

#define MW_CSAUDIO_CALLBACK_NAME    L"\\CallBack\\CsAudioCallbackAPI"

/* CSAudioEndpointType (csaudiork3x hw.h), with Hdmi appended. */
#define MW_CSAUDIO_EP_DSP           0u
#define MW_CSAUDIO_EP_HEADPHONE     2u
#define MW_CSAUDIO_EP_HDMI          5u
#define MW_CSAUDIO_EP_DP            6u      /* appended after Hdmi: the "dp" topology's endpoint */

/* CSAudioEndpointRequest. */
#define MW_CSAUDIO_REQ_REGISTER     0u
#define MW_CSAUDIO_REQ_JACK_STATE   4u

typedef struct _MW_CSAUDIO_ARG {
    mwh_u32 ArgSz;
    mwh_u32 EndpointType;
    mwh_u32 EndpointRequest;
    union {
        struct {
            mwh_u16 Channels, Frequency, BitsPerSample, ValidBitsPerSample;
            mwh_u32 Force32BitOutputContainer;
        } FormatOverride;
        struct {
            mwh_u32 Connected;
        } JackState;
    } U;
} MW_CSAUDIO_ARG;

typedef char MwCsAudioArgSize[sizeof(MW_CSAUDIO_ARG) == 24 ? 1 : -1];

/* What is sent: the endpoint of Type (HDMI or DP) plugged (1) or not (0). */
MW_HC_INLINE void MwCsAudioJackArgFor(mwh_u32 Type, int Connected, MW_CSAUDIO_ARG *Out)
{
    unsigned char *p = (unsigned char *)Out;
    for (unsigned i = 0; i < sizeof(*Out); i++)
        p[i] = 0;
    Out->ArgSz = (mwh_u32)sizeof(*Out);
    Out->EndpointType = Type;
    Out->EndpointRequest = MW_CSAUDIO_REQ_JACK_STATE;
    Out->U.JackState.Connected = Connected ? 1u : 0u;
}

MW_HC_INLINE void MwCsAudioJackArg(int Connected, MW_CSAUDIO_ARG *Out)
{
    MwCsAudioJackArgFor(MW_CSAUDIO_EP_HDMI, Connected, Out);
}

/* Can DisplayPort carry audio now: the DP child there and reported, its
 * link running, and the controller set up for audio (dp.c DpAudioSetup:
 * the DpAudio setting, the firmware's spdif_tx3 clock, the sink's EDID).
 * The audio driver's DisplayPort endpoint (csaudiork3x 1.0.1.5, the "dp"
 * topology on spdif_tx3) starts unplugged and follows this. */
MW_HC_INLINE int MwAudJackDpWanted(int On, int Connected, int Live, int AudioOn)
{
    return On && Connected && Live && AudioOn;
}

/* Is this csaudiork3x announcing itself (the state is to be sent again)?
 * Size checked as es8323 checks it: up to and including the request. */
MW_HC_INLINE int MwCsAudioIsRegister(const MW_CSAUDIO_ARG *A)
{
    return A != 0 && A->ArgSz >= 3 * sizeof(mwh_u32) && A->EndpointType == MW_CSAUDIO_EP_DSP &&
           A->EndpointRequest == MW_CSAUDIO_REQ_REGISTER;
}

/* Can HDMI carry audio now. A monitor there (debounced HPD), an HDMI sink
 * (VSDB) with basic audio (CTA-861 byte 3 bit 6): the two things hdmi.c
 * checks before AudioSetup, and the firmware before its preset. HdmiAudio
 * 0 never sets audio up. On a DSI boot HDMI has a picture, and audio, only
 * with the driver's own mode sets (Switch); otherwise nothing drives TMDS. */
MW_HC_INLINE int MwAudJackWanted(int Connected, int SinkIsHdmi, int BasicAudio, int AudioSetting, int Dsi,
                                 int Switch)
{
    if (!Connected || !SinkIsHdmi || !BasicAudio || !AudioSetting)
        return 0;
    if (Dsi && !Switch)
        return 0;
    return 1;
}
