CC ?= gcc
CFLAGS ?= -Os -Wall -Wextra -ffunction-sections -fdata-sections \
          -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident
LDFLAGS ?= -Wl,--gc-sections -s
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
UNITDIR ?= /etc/systemd/system

ifeq ($(MUSL),1)
CC = musl-gcc
override CFLAGS += -idirafter /usr/include
override LDFLAGS += -static
endif

all: unlatch

unlatch: unlatch.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

install: unlatch
	install -m 755 unlatch $(DESTDIR)$(BINDIR)/unlatch
	install -m 644 unlatch.service $(DESTDIR)$(UNITDIR)/unlatch.service
	-systemctl daemon-reload
	-systemctl enable --now unlatch.service
	-systemctl try-restart unlatch.service

uninstall:
	-systemctl disable --now unlatch.service
	rm -f $(DESTDIR)$(BINDIR)/unlatch $(DESTDIR)$(UNITDIR)/unlatch.service
	-systemctl daemon-reload

clean:
	rm -f unlatch

.PHONY: all install uninstall clean
