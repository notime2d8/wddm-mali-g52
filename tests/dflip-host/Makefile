# maliwddm's DirectFlip slot and copy decisions (drivers/maliwddm/dflip_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

dflip-host: test.c ../../drivers/maliwddm/dflip_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: dflip-host
	./dflip-host

clean:
	rm -f dflip-host
