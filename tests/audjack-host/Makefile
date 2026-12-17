# maliwddm's HDMI audio presence (drivers/maliwddm/audjack_calc.h) on the host. `make run`.
# WOA=<woa-rk3576 checkout> also checks the layout against csaudiork3x's own hw.h.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
WOA ?=

audjack-host: test.c ../../drivers/maliwddm/audjack_calc.h ../../drivers/maliwddm/hdmi_calc.h
ifneq ($(WOA),)
	sed -n '/^typedef enum {/,/^} CsAudioArg, \* PCsAudioArg;/p' $(WOA)/drivers/audio/csaudiork3x/Source/Utilities/hw.h > csaudio_hw_types.h
	$(CC) $(CFLAGS) -DWOA_HW_H -o $@ test.c
else
	$(CC) $(CFLAGS) -o $@ test.c
endif

run: audjack-host
	./audjack-host

clean:
	rm -f audjack-host csaudio_hw_types.h
