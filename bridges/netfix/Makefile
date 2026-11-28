PREFIX ?= /app
LIBDIR ?= $(PREFIX)/lib/bambuscan

CC ?= gcc
OUT_DIR ?= build
SO_BIN := $(OUT_DIR)/libbambuscan_netfix.so

.PHONY: all clean install

all: $(SO_BIN)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(SO_BIN): libbambuscan_netfix.c | $(OUT_DIR)
	$(CC) -O2 -Wall -Wextra -fPIC -shared $< -o $@ -ldl -lpthread

install: all
	install -d $(DESTDIR)$(LIBDIR)
	install -m 0755 $(SO_BIN) $(DESTDIR)$(LIBDIR)/libbambuscan_netfix.so

clean:
	rm -rf $(OUT_DIR)
