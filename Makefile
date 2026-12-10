# Cross-compile dsi-mirror for the Raspberry Pi 5 (64-bit ReplayOS).
# On Debian/Ubuntu: sudo apt install gcc-aarch64-linux-gnu
# Building directly on a Pi with gcc also works: make CC=gcc STRIP=strip

CC      = aarch64-linux-gnu-gcc
STRIP   = aarch64-linux-gnu-strip
CFLAGS ?= -O2 -Wall -Wno-misleading-indentation

BIN = dsi-mirror-aarch64

all: $(BIN) $(BIN).sha256

$(BIN): src/dsi-mirror.c
	$(CC) $(CFLAGS) -o $@ $<
	$(STRIP) $@

$(BIN).sha256: $(BIN)
	sha256sum $(BIN) > $@

bin: $(BIN) $(BIN).sha256
	mkdir -p bin
	cp $(BIN) bin/$(BIN)
	cd bin && sha256sum $(BIN) > $(BIN).sha256

clean:
	rm -f $(BIN) $(BIN).sha256

.PHONY: all bin clean
