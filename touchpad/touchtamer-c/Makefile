CC ?= cc
PKGS = gio-2.0 gio-unix-2.0 x11 xi xtst xext xrandr cairo cairo-xlib libpulse libpulse-mainloop-glib glib-2.0

CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -D_GNU_SOURCE
CFLAGS += $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm

SRC = touchtamer.c config.c gesture.c hud.c xctl.c level.c numpad.c numpanel.c
OBJ = $(SRC:.c=.o)
BIN = touchtamer

.PHONY: all clean

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

%.o: %.c touchtamer.h hud.h level.h xctl.h numpad.h numpanel.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJ) $(BIN)
