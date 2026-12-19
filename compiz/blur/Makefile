CFLAGS ?= -O2 -g0 -Wall -Wno-unused-variable -Wno-unused-but-set-variable -Wno-deprecated-declarations
libblur.so: blur.c
	$(CC) $(CFLAGS) -std=gnu99 -shared -fPIC -I. -o $@ blur.c $(shell pkg-config --cflags --libs compiz libdecoration) -lGLU -lGL -lm
install: libblur.so
	install -Dm644 libblur.so $(HOME)/.compiz/plugins/libblur.so.new
	mv $(HOME)/.compiz/plugins/libblur.so.new $(HOME)/.compiz/plugins/libblur.so
uninstall:
	rm -f $(HOME)/.compiz/plugins/libblur.so
clean:
	rm -f libblur.so
