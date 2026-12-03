# Podcasts for Miyoo Mini Plus. See README.md.
SRC  = src/main.c src/util.c src/store.c src/feed.c src/net.c src/gpodder.c src/player.c src/power.c third_party/cJSON.c
DEPS = $(SRC) src/app.h third_party/cJSON.h third_party/minimp3.h
WARN = -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-misleading-indentation

# ---- device (ARM) build ----
TC    ?= $(CURDIR)/toolchain/miyoomini-toolchain
CROSS ?= $(TC)/usr/bin/arm-linux-gnueabihf-
SYS    = $(TC)/arm-linux-gnueabihf/libc
LINK   = $(addprefix libs/,libSDL-1.2.so.0 libSDL_ttf-2.0.so.0 libfreetype.so.6 \
         libcurl.so.4 libssl.so.3 libcrypto.so.3 libz.so.1)
APP    = build/pkg/App/Podcasts

.PHONY: all device host run test package toolchain clean
all: package
device: build/podcasts
toolchain: ; ./scripts/get-toolchain.sh

build/podcasts: $(DEPS) Makefile
	@test -x $(CROSS)gcc || { echo "Toolchain not found: run 'make toolchain' (or set TC=...)"; exit 1; }
	@mkdir -p build
	$(CROSS)gcc -O3 -std=gnu11 $(WARN) -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -ffast-math \
	  -Isrc -Ithird_party -I$(SYS)/usr/include/SDL -I$(SYS)/usr/include -idirafter third_party/curl/include \
	  -D_REENTRANT $(SRC) -o $@ $(LINK) -Wl,-rpath-link,libs -lpthread -lm -ldl

package: build/podcasts
	rm -rf build/pkg build/Podcasts-*.zip
	mkdir -p $(APP)/lib
	cp build/podcasts assets/* README.md $(APP)/
	$(CROSS)strip $(APP)/podcasts
	cp libs/libcurl.so.4 libs/libssl.so.3 libs/libcrypto.so.3 $(APP)/lib/
	chmod +x $(APP)/podcasts $(APP)/launch.sh
	cd build/pkg && zip -qr ../Podcasts-MiyooMiniPlus.zip App
	cd build/pkg && zip -qr ../Podcasts-update.zip App -x App/Podcasts/config.ini
	@echo "Built build/Podcasts-MiyooMiniPlus.zip and build/Podcasts-update.zip"

# ---- desktop build, for development and tests ----
host: build/podcasts-host
build/podcasts-host: $(DEPS) test/hooks.inc Makefile
	@mkdir -p build
	gcc -g -O1 -std=gnu11 $(WARN) -fsanitize=address,undefined -DTEST_HOOKS -Isrc -Ithird_party \
	  $$(sdl-config --cflags) $(SRC) -o $@ $$(sdl-config --libs) -lSDL_ttf -lcurl -lpthread -lm

# Runs in build/run so your config and downloads stay out of the source tree
run: build/podcasts-host
	@mkdir -p build/run
	cp assets/font.ttf build/run/
	test -f build/run/config.ini || cp assets/config.ini build/run/
	cd build/run && ../podcasts-host

test: build/podcasts-host
	python3 test/run_tests.py

clean: ; rm -rf build
