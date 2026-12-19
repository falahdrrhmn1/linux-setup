PKGS = libxfce4panel-2.0 libxfconf-0 gtk+-3.0 libnm upower-glib libpulse-mainloop-glib libwnck-3.0 x11
CFLAGS ?= -O2 -g0 -Wall -Wno-deprecated-declarations
libsysmenu.so: sysmenu.c
	$(CC) $(CFLAGS) -shared -fPIC -o $@ $< $(shell pkg-config --cflags --libs $(PKGS)) -lm
clean:
	rm -f libsysmenu.so
