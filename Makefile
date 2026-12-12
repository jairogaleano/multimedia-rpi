CC      := gcc

# Avisos + hardening (PIE, stack protector, FORTIFY, RELRO/BIND_NOW).
CFLAGS  := -std=c11 -O2 -Wall -Wextra -Wformat=2 -Wshadow \
           -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE
LDFLAGS := -pie -Wl,-z,relro,-z,now

# FreeType por pkg-config, con fallback por si no está instalado.
FT_CFLAGS := $(shell pkg-config --cflags freetype2 2>/dev/null || echo "-I/usr/include/freetype2")
FT_LIBS   := $(shell pkg-config --libs freetype2 2>/dev/null || echo "-lfreetype")
LDLIBS    := $(FT_LIBS) -lpthread -lm -lrt

TARGET  := multimedia
SRC     := multimedia.c
PREFIX  ?= /home/plex/Documentos/multimedia
UNITDIR ?= /etc/systemd/system

all: $(TARGET)

$(TARGET): $(SRC) Makefile
	$(CC) $(CFLAGS) $(FT_CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

# Instala binario + configuracion (los sonidos se generan con gen_sounds.py).
install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/sounds
	install -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/$(TARGET)
	install -m 644 config.yaml $(DESTDIR)$(PREFIX)/config.yaml
	install -m 644 cava_config $(DESTDIR)$(PREFIX)/cava_config

# Instala la unit de systemd (requiere root).
install-service:
	install -m 644 multimedia.service $(DESTDIR)$(UNITDIR)/multimedia.service
	systemctl daemon-reload

clean:
	rm -f $(TARGET)

.PHONY: all install install-service clean
