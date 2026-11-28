PREFIX ?= /app
BINDIR ?= $(PREFIX)/bin
WIN64_LIBDIR ?= $(PREFIX)/lib/bambuscan/win64

CC ?= gcc
MINGW_CC ?= x86_64-w64-mingw32-gcc

PKG_CONFIG ?= pkg-config
DBUS_CFLAGS := $(shell $(PKG_CONFIG) --cflags dbus-1)
DBUS_LIBS := $(shell $(PKG_CONFIG) --libs dbus-1)

OUT_DIR ?= build

DAEMON_BIN := $(OUT_DIR)/bambuscan-wifi-bridge
DLL_BIN := $(OUT_DIR)/wlanapi.dll

.PHONY: all clean install

all: $(DAEMON_BIN) $(DLL_BIN)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(DAEMON_BIN): wifi_bridge_daemon.c | $(OUT_DIR)
	$(CC) -O2 -Wall -Wextra $(DBUS_CFLAGS) $< -o $@ $(DBUS_LIBS) -lpthread

$(DLL_BIN): wlanapi_pe.c wlanapi.def | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall -Wextra -shared -Wl,--kill-at wlanapi_pe.c wlanapi.def -o $@ -lws2_32 -liphlpapi -ladvapi32 -lole32 -luuid

install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(WIN64_LIBDIR)
	install -m 0755 $(DAEMON_BIN) $(DESTDIR)$(BINDIR)/bambuscan-wifi-bridge
	install -m 0755 $(DLL_BIN) $(DESTDIR)$(WIN64_LIBDIR)/wlanapi.dll

clean:
	rm -rf $(OUT_DIR)
