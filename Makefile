# Print X Printer App
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
PKGS    = pappl
CFLAGS  += $(shell pkg-config --cflags $(PKGS))
LIBS    = $(shell pkg-config --libs $(PKGS)) -lm
PREFIX  ?= /usr/local

all: printx-printer-app

printx-printer-app: printx-printer-app.o printx.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

%.o: %.c printx.h
	$(CC) $(CFLAGS) -c $<

test: printx.o tests/test-encode.c
	$(CC) $(CFLAGS) -I. -o tests/test-encode tests/test-encode.c printx.o -lm
	./tests/test-encode

install: printx-printer-app
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 printx-printer-app $(DESTDIR)$(PREFIX)/bin

clean:
	rm -f *.o printx-printer-app tests/test-encode

.PHONY: all test install clean
