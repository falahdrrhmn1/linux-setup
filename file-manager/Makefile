CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
fm1-nemo: fm1-nemo.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs gio-unix-2.0)
clean:
	rm -f fm1-nemo
