# SveSop/nvidia-libs v1.0.5 integration for io.github.zhujingxi.BambuScan
#
# In the Flatpak build (flatpak/io.github.zhujingxi.BambuScan.yml), Flatpak's own
# archive source downloads and verifies nvidia-libs-v1.0.5-fakedll.tar.xz
# into /app/lib/nvidia-libs. This Makefile provides standalone staging,
# SHA-256 verification, and prefix installation for local testing.

PREFIX ?= /app
NVLIBS_PREFIX ?= $(PREFIX)/lib/nvidia-libs
STAGE_DIR ?= /tmp/bambuscan-nvlibs-stage

NVIDIA_LIBS_VERSION ?= v1.0.5
NVIDIA_LIBS_FAKEDLL_URL ?= https://github.com/SveSop/nvidia-libs/releases/download/$(NVIDIA_LIBS_VERSION)/nvidia-libs-$(NVIDIA_LIBS_VERSION)-fakedll.tar.xz
NVIDIA_LIBS_FAKEDLL_SHA256 ?= f1c4da7fe5162fca5e8c95db788da0767e77ca67374f5c2ebae9929c41ae62b2

TARBALL := $(STAGE_DIR)/nvidia-libs-$(NVIDIA_LIBS_VERSION)-fakedll.tar.xz
UNPACK_DIR := $(STAGE_DIR)/unpacked

.PHONY: all fetch verify-sha256 extract install install-env clean

all:
	@echo "nvidia-libs $(NVIDIA_LIBS_VERSION) bridge config ready (STAGE_DIR=$(STAGE_DIR))."
	@echo "Run 'make fetch extract' to stage binaries or 'make DESTDIR=... install-env' to install env."

$(STAGE_DIR):
	mkdir -p $(STAGE_DIR)

$(TARBALL): | $(STAGE_DIR)
	curl -fL -o $@ "$(NVIDIA_LIBS_FAKEDLL_URL)"

fetch: $(TARBALL)

verify-sha256: $(TARBALL)
	echo "$(NVIDIA_LIBS_FAKEDLL_SHA256)  $(TARBALL)" | sha256sum -c -

extract: verify-sha256
	rm -rf $(UNPACK_DIR)
	mkdir -p $(UNPACK_DIR)
	tar -xJf $(TARBALL) --strip-components=1 -C $(UNPACK_DIR)

install-env:
	install -d $(DESTDIR)$(NVLIBS_PREFIX)
	install -m 0644 nvidia-libs.env $(DESTDIR)$(NVLIBS_PREFIX)/nvidia-libs.env

install: extract install-env
	install -d $(DESTDIR)$(NVLIBS_PREFIX)/lib/wine \
		$(DESTDIR)$(NVLIBS_PREFIX)/bin \
		$(DESTDIR)$(NVLIBS_PREFIX)/layer
	cp -a $(UNPACK_DIR)/lib/wine/. $(DESTDIR)$(NVLIBS_PREFIX)/lib/wine/
	cp -a $(UNPACK_DIR)/bin/. $(DESTDIR)$(NVLIBS_PREFIX)/bin/
	cp -a $(UNPACK_DIR)/layer/. $(DESTDIR)$(NVLIBS_PREFIX)/layer/
	install -m 0644 $(UNPACK_DIR)/version $(DESTDIR)$(NVLIBS_PREFIX)/version
	install -m 0644 $(UNPACK_DIR)/README.md $(DESTDIR)$(NVLIBS_PREFIX)/README.md

clean:
	rm -rf $(STAGE_DIR)
