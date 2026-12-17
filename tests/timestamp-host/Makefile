CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
CPPFLAGS += -I../../include -I../../drivers/maliwddm

test: test.c ../../include/maliwddm_abi.h ../../drivers/maliwddm/timestamp.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

check: test
	./test

run: check

clean:
	rm -f test

.PHONY: check run clean
