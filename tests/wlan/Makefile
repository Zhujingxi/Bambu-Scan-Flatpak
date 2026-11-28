MINGW_CC ?= x86_64-w64-mingw32-gcc
OUT_DIR ?= build

.PHONY: all clean

all: $(OUT_DIR)/wlan_test.exe $(OUT_DIR)/icmp_test.exe

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(OUT_DIR)/wlan_test.exe: wlan_test.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall -Wextra $< -o $@ -lwlanapi -liphlpapi -ladvapi32 -lws2_32 -lole32 -luuid

$(OUT_DIR)/icmp_test.exe: icmp_test.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall -Wextra $< -o $@ -liphlpapi -lws2_32

clean:
	rm -rf $(OUT_DIR)
