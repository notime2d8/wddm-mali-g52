# maliwddm's two job slots (drivers/maliwddm/slots_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
CPPFLAGS += -I../../include -I../../drivers/maliwddm

slots-host: test.c ../../drivers/maliwddm/slots_calc.h ../../include/maliwddm_abi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test.c

run: slots-host
	./slots-host

clean:
	rm -f slots-host
