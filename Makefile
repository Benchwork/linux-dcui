# linux-dcui — small ESXi-style console. Links libc, libncurses, and libpam.
CC      ?= gcc
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share/linux-dcui

CFLAGS  := -std=c11 -Wall -Wextra -Os \
           -fno-stack-protector -fcf-protection=none \
           -fno-asynchronous-unwind-tables -fno-unwind-tables \
           -ffunction-sections -fdata-sections -flto $(CFLAGS)
LDFLAGS := -s -flto -no-pie -Wl,--gc-sections -Wl,-z,norelro \
           -Wl,-z,noseparate-code $(LDFLAGS)
LDLIBS  := -lncurses -lpam $(LDLIBS)

SRC := src/main.c src/metrics.c src/actions.c
OBJ := $(SRC:.c=.o)

.PHONY: all clean install

all: linux-dcui

linux-dcui: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS) $(LDLIBS)

src/main.o: src/main.c src/metrics.h src/actions.h
src/metrics.o: src/metrics.c src/metrics.h
src/actions.o: src/actions.c src/actions.h src/metrics.h

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJ) linux-dcui

install: linux-dcui
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 linux-dcui $(DESTDIR)$(BINDIR)/linux-dcui
	install -d $(DESTDIR)$(DATADIR)/getty@tty1.service.d
	install -m 644 getty@tty1.service.d/override.conf \
		$(DESTDIR)$(DATADIR)/getty@tty1.service.d/override.conf
	install -D -m 644 pam.d/linux-dcui $(DESTDIR)/etc/pam.d/linux-dcui
	@echo "Installed $(DESTDIR)$(BINDIR)/linux-dcui"
	@echo "Sample getty drop-in: $(DESTDIR)$(DATADIR)/getty@tty1.service.d/override.conf"
	@echo "See README.md before enabling it on tty1."
