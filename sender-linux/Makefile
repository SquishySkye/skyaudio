# Baut den PipeWire-Sender in den Plugin-Ordner, von wo ihn der Noctalia-Dienst startet.
OUT := ../plugin/skyaudio/bin/skyaudio-send
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-missing-field-initializers
PW_CFLAGS := $(shell pkg-config --cflags libpipewire-0.3)
PW_LIBS := $(shell pkg-config --libs libpipewire-0.3)
# OpenSSL für AES-256-GCM (Audio-Verschlüsselung); auf Arch Teil von openssl, immer installiert.

$(OUT): skyaudio-send.c
	mkdir -p $(dir $(OUT))
	$(CC) $(CFLAGS) $(PW_CFLAGS) $< -o $@ $(PW_LIBS) -lcrypto -lm -lpthread

clean:
	rm -f $(OUT)

.PHONY: clean
