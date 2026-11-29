CC      := gcc
CFLAGS  := -std=c11 -O2 -Wall -Wextra $(shell pkg-config --cflags freetype2 2>/dev/null || echo "-I/usr/include/freetype2")
LDFLAGS := $(shell pkg-config --libs freetype2 2>/dev/null || echo "-lfreetype") -lpthread -lm

TARGET  := multimedia
SRC     := multimedia.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
