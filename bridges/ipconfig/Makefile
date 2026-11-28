PREFIX ?= /app
WIN64_LIBDIR ?= $(PREFIX)/lib/bambuscan/win64

MINGW_CC ?= x86_64-w64-mingw32-gcc
OUT_DIR ?= build
BIN := $(OUT_DIR)/ipconfig.exe

.PHONY: all clean install

all: $(BIN)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(BIN): ipconfig.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall -Wextra $< -o $@ -lshell32

install: all
	install -d $(DESTDIR)$(WIN64_LIBDIR)
	install -m 0755 $(BIN) $(DESTDIR)$(WIN64_LIBDIR)/ipconfig.exe

clean:
	rm -rf $(OUT_DIR)
