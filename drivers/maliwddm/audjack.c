// SPDX-License-Identifier: GPL-2.0
/*
 * HdmiAudioJack: tell the woa-rk3576 audio driver whether HDMI can carry
 * audio now, so that Windows marks the HDMI endpoint unplugged without a
 * monitor (or with a DVI one, or one without audio) and active with one.
 * The protocol and the decision are in audjack_calc.h.
 *
 * The callback object \Callback\CsAudioCallbackAPI is opened, or created
 * when no audio driver has yet, at MwHpdStart; the state is sent from the
 * HPD poll thread at PASSIVE_LEVEL, only when it changes and again
 * whenever csaudiork3x announces itself (a driver restart, or one that
 * starts after this one). The callback registered here only notes the
 * announcement and wakes the poll thread: nothing calls back into the
 * object from inside a notification.
 *
 * Nothing here touches the hardware. HdmiAudioJack 0 opens nothing. The
 * audio driver reads the endpoint as plugged until it hears from here, as
 * before (csaudiork3x jack_connected()).
 *
 * Trace (Device Parameters\maliwddm): Aud_JackOpen (NTSTATUS of
 * ExCreateCallback), Aud_JackSent (the state sent last), Aud_JackSends,
 * Aud_JackAsks (announcements answered).
 */
#include "maliwddm.h"
#include "audjack_calc.h"

/* Argument2 of this driver's own notifications, so that its callback, and
 * csaudiork3x's and es8323's, know them for what they are. */
static int MwAudJackMarker;

static VOID AudJackCallback(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Context;
    const MW_CSAUDIO_ARG *arg = (const MW_CSAUDIO_ARG *)Argument1;

    if (A == NULL || arg == NULL || Argument2 == &MwAudJackMarker)
        return;
    if (!MwCsAudioIsRegister(arg))
        return;
    InterlockedExchange(&A->Hdmi.AudResend, 1);
    KeSetEvent(&A->Hdmi.Wake, IO_NO_INCREMENT, FALSE);
}

/* From MwHpdStart, before the poll thread. PASSIVE_LEVEL. */
void MwAudJackStart(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    H->AudSent = 0xFF;
    H->Dp.AudSent = 0xFF;
    H->AudResend = 0;
    H->AudCb = NULL;
    H->AudCbReg = NULL;
    if (!H->AudJackSetting)
        return;
    RtlInitUnicodeString(&name, MW_CSAUDIO_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_OPENIF | OBJ_CASE_INSENSITIVE | OBJ_PERMANENT,
                               NULL, NULL);
    st = ExCreateCallback(&H->AudCb, &oa, TRUE, TRUE);
    MwLog(A, L"Aud_JackOpen", (ULONG)st);
    if (!NT_SUCCESS(st)) {
        H->AudCb = NULL;
        return;
    }
    H->AudCbReg = ExRegisterCallback(H->AudCb, AudJackCallback, A);
}

/* From the poll thread, every poll, after the HPD state is updated, and
 * once from MwHpdStart. PASSIVE_LEVEL. */
void MwAudJackPoll(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_CSAUDIO_ARG arg;
    BOOLEAN again;
    UCHAR want;

    if (H->AudCb == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    want = (UCHAR)MwAudJackWanted(H->Connected, H->Sink.IsHdmi, H->Sink.BasicAudio, H->Audio, H->Dsi, H->Switch);
    again = InterlockedExchange(&H->AudResend, 0) != 0;
    if (again)
        MwLog(A, L"Aud_JackAsks", ++H->AudAsks);
    if (want != H->AudSent || again) {
        MwCsAudioJackArg(want, &arg);
        ExNotifyCallback(H->AudCb, &arg, &MwAudJackMarker);
        H->AudSent = want;
        MwLog(A, L"Aud_JackSent", want);
        MwLog(A, L"Aud_JackSends", ++H->AudSends);
    }

    /* The DisplayPort endpoint (Aud_DpJackSent, Aud_DpJackSends). With
     * DisplayPort off nothing is ever sent for it: that endpoint starts
     * unplugged. */
    want = (UCHAR)MwAudJackDpWanted(H->Dp.On, H->Dp.Connected, H->Dp.Live, H->Dp.AudioOn);
    if (!H->Dp.On || (want == H->Dp.AudSent && !again))
        return;
    MwCsAudioJackArgFor(MW_CSAUDIO_EP_DP, want, &arg);
    ExNotifyCallback(H->AudCb, &arg, &MwAudJackMarker);
    H->Dp.AudSent = want;
    MwLog(A, L"Aud_DpJackSent", want);
    MwLog(A, L"Aud_DpJackSends", ++H->Dp.AudSends);
}

/* From MwHpdStop, before DisplayPort is parked: the DisplayPort endpoint
 * unplugged, if it was ever reported plugged. PASSIVE_LEVEL, the poll
 * thread ended. */
void MwAudJackDpUnplug(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_CSAUDIO_ARG arg;

    if (H->AudCb == NULL || !H->Dp.On || H->Dp.AudSent == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    MwCsAudioJackArgFor(MW_CSAUDIO_EP_DP, 0, &arg);
    ExNotifyCallback(H->AudCb, &arg, &MwAudJackMarker);
    H->Dp.AudSent = 0;
    MwLog(A, L"Aud_DpJackSent", 0);
    MwLog(A, L"Aud_DpJackSends", ++H->Dp.AudSends);
}

/* From MwHpdStop, after the poll thread has ended. The audio driver is told
 * nothing more: an adapter that stops (Basic Display takes over, or the
 * guard) leaves the controller as it is, and the endpoint as last sent.
 * PASSIVE_LEVEL. */
void MwAudJackStop(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->AudCbReg != NULL) {
        ExUnregisterCallback(H->AudCbReg);
        H->AudCbReg = NULL;
    }
    if (H->AudCb != NULL) {
        ObDereferenceObject(H->AudCb);
        H->AudCb = NULL;
    }
}
