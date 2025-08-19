CC?=gcc
CFLAGS?=-O2 -g -Wall -Wextra -pthread

SRC_SERVER=$(wildcard src/server/*.c) $(wildcard src/common/*.c)
SRC_CLI_MULTI=src/client/cli_multi.c src/common/util.c
SRC_CLI_PERSIST=src/client/cli_persistent.c src/common/util.c

all: vblk-server vblk-cli-short vblk-cli-persist

vblk-server: $(SRC_SERVER)
	$(CC) $(CFLAGS) -o $@ $^

vblk-cli-short: $(SRC_CLI_MULTI)
	$(CC) $(CFLAGS) -o $@ $^

vblk-cli-persist: $(SRC_CLI_PERSIST)
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -f vblk-server vblk-cli-short vblk-cli-persist
	./scripts/clean_artifacts.sh

.PHONY: all clean
