CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wno-unused-parameter

dashboard-api: dashboard-api.c
	$(CC) $(CFLAGS) -o $@ dashboard-api.c

clean:
	rm -f dashboard-api

.PHONY: clean
