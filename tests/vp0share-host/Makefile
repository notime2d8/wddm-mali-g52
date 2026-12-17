# maliwddm's HDMI next to USB-C DisplayPort decisions (drivers/maliwddm/vp0share_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

vp0share-host: test.c ../../drivers/maliwddm/vp0share_calc.h ../../drivers/maliwddm/dp_calc.h ../../drivers/maliwddm/dual_calc.h ../../drivers/maliwddm/hdmi_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: vp0share-host
	./vp0share-host

clean:
	rm -f vp0share-host
