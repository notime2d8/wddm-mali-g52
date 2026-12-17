# maliwddm's panel rotation policy (drivers/maliwddm/panelrot_calc.h) on the host. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra

panelrot-host: test.c ../../drivers/maliwddm/panelrot_calc.h
	$(CC) $(CFLAGS) -o $@ test.c

run: panelrot-host
	./panelrot-host

clean:
	rm -f panelrot-host
