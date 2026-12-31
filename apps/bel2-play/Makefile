CC ?= cc
OPUS_PREFIX ?= $(shell brew --prefix opus 2>/dev/null || echo /opt/homebrew/opt/opus)
CFLAGS ?= -O2 -Wall -Wextra -I ../../reference -I $(OPUS_PREFIX)/include
OPUS_LIB := $(if $(wildcard $(OPUS_PREFIX)/lib/libopus.a),$(OPUS_PREFIX)/lib/libopus.a,-L$(OPUS_PREFIX)/lib -lopus)
PREFIX ?= $(HOME)/.local/bin

.PHONY: all install clean

all: bel2-play

bel2-play: bel2_play.c ../../reference/bel2.h
	$(CC) $(CFLAGS) bel2_play.c $(OPUS_LIB) -lm -o bel2-play

install: bel2-play
	mkdir -p $(PREFIX)
	cp bel2-play $(PREFIX)/bel2-play
	cp bel2_tui.py $(PREFIX)/bel2-tui
	chmod +x $(PREFIX)/bel2-play $(PREFIX)/bel2-tui

clean:
	rm -f bel2-play
