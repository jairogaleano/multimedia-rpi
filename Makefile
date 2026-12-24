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
# Usuario/grupo para la unit: si se ejecuta con sudo, usa SUDO_USER (el
# usuario original); si no, el usuario que ejecuta make.
SERVICE_USER ?= $(if $(SUDO_USER),$(SUDO_USER),$(shell id -un))

all: $(TARGET)

$(TARGET): $(SRC) Makefile
	$(CC) $(CFLAGS) $(FT_CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

# Instala binario + configuracion (los sonidos se generan con gen_sounds.py).
install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/sounds
	install -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/$(TARGET)
	install -m 644 config.yaml $(DESTDIR)$(PREFIX)/config.yaml

# Instala la unit de systemd (requiere root). Genera multimedia.service a partir de
# multimedia.service.in sustituyendo @PREFIX@, @USER@ y @GROUP@ por los valores reales.
install-service: multimedia.service.in
	sed -e 's|@PREFIX@|$(PREFIX)|g' \
	    -e 's|@USER@|$(SERVICE_USER)|g' \
	    -e 's|@GROUP@|$(SERVICE_USER)|g' \
	    $< | install -m 644 /dev/stdin $(DESTDIR)$(UNITDIR)/multimedia.service
	systemctl daemon-reload

clean:
	rm -f $(TARGET)

.PHONY: all install install-service clean
