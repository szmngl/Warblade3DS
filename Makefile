# Builds warblade.3dsx with devkitARM (used by .github/workflows/build.yml).
DEVKITPRO ?= /opt/devkitpro
DEVKITARM ?= $(DEVKITPRO)/devkitARM

CC       := $(DEVKITARM)/bin/arm-none-eabi-gcc
NM       := $(DEVKITARM)/bin/arm-none-eabi-nm
MAKE3DSX := $(DEVKITPRO)/tools/bin/3dsxtool
SMDHTOOL := $(DEVKITPRO)/tools/bin/smdhtool
ARCH     := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS   := $(ARCH) -O2 -g -mword-relocations -ffunction-sections -fno-strict-aliasing -fwrapv -fno-aggressive-loop-optimizations -fno-delete-null-pointer-checks \
            -fsigned-char -std=gnu17 -D__3DS__ -Wall -Wno-unused -Wno-unknown-pragmas \
            -Wno-misleading-indentation -Wno-parentheses -Wno-pointer-sign -Wno-char-subscripts \
            -Wno-maybe-uninitialized -Wno-format-overflow -Wno-stringop-truncation \
            -I$(DEVKITPRO)/libctru/include -I$(DEVKITPRO)/portlibs/3ds/include -Igame/include -Iport/include -Iport
GAMEFLAGS := -include port/compat.h
LDFLAGS  := -specs=3dsx.specs $(ARCH) -g -Wl,-Map,warblade.map -L$(DEVKITPRO)/libctru/lib -L$(DEVKITPRO)/portlibs/3ds/lib
LIBS     := -lcitro2d -lcitro3d -lz -lctru -lm

GAME_SRC := $(shell find game/src -name '*.c')
PORT_SRC := $(wildcard port/*.c)
GAME_OBJ := $(patsubst %.c,build/%.o,$(GAME_SRC))
PORT_OBJ := $(patsubst %.c,build/%.o,$(PORT_SRC))
# libxmp (MIT, port/libxmp/COPYING): plays the game's tracker music (.mus). As WarbladeSR builds
# it: every format loader, no archive depackers, no ProWizard.
XMP_SRC  := $(wildcard port/libxmp/src/*.c port/libxmp/src/loaders/*.c)
XMP_OBJ  := $(patsubst %.c,build/%.o,$(XMP_SRC))
XMPFLAGS := $(ARCH) -O2 -g -mword-relocations -ffunction-sections -fno-strict-aliasing -std=gnu17 -D__3DS__ -w \
            -DLIBXMP_STATIC -DLIBXMP_NO_DEPACKERS -DLIBXMP_NO_PROWIZARD -DHAVE_POWF \
            -Iport/libxmp/include -Iport/libxmp/src
HEADERS  := $(wildcard game/include/*.h port/*.h port/*.inc port/include/*.h)

all: warblade.3dsx

build/game/%.o: game/%.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(GAMEFLAGS) -c $< -o $@

# The game's globals in the order of the original exe (as globals.c lists them): some game code
# reads or writes past the end of one table into the next (the explosion pictures, the pan
# table, the Memory Station weights), as the original did. GCC otherwise reverses the order,
# and those accesses land on unrelated globals (the Deja vu crash, sound volumes at boot).
build/game/src/data/globals.o: GAMEFLAGS += -fno-toplevel-reorder -fno-common

build/port/libxmp/%.o: port/libxmp/%.c
	@mkdir -p $(dir $@)
	$(CC) $(XMPFLAGS) -c $< -o $@

build/port/%.o: port/%.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

warblade.elf: $(GAME_OBJ) $(PORT_OBJ) $(XMP_OBJ)
	$(CC) $(LDFLAGS) $^ $(LIBS) -o $@
	$(NM) -n $@ > warblade.syms

# Artwork: gamedata/meta (your own, from the game) if present, else meta (generic).
META     := $(if $(wildcard gamedata/meta/banner.png),gamedata/meta,meta)

warblade.smdh: $(META)/icon.png
	$(SMDHTOOL) --create "Warblade" "Warblade for 3DS" "Edgar M. Vigdal" $< $@

warblade.3dsx: warblade.elf warblade.smdh
	$(MAKE3DSX) $< $@ --smdh=warblade.smdh

# ---- .cia (needs makerom and bannertool in PATH; the GitHub workflow fetches them) ----
# warblade.cia: with gamedata/data inside (your own game files) if present.
# warblade-barebones.cia: no game files and generic artwork; reads everything from the SD.
CIA_FLAGS = -f cia -target t -exefslogo -logo meta/logo.bcma.lz -rsf meta/app.rsf \
	-DAPP_TITLE="Warblade" -DAPP_PRODUCT_CODE="CTR-H-WBLD" -DAPP_UNIQUE_ID=0xF7B1D \
	-DAPP_CATEGORY=Application -DAPP_USE_ON_SD=true -DAPP_ENCRYPTED=false \
	-DAPP_MEMORY_TYPE=Application -DAPP_SYSTEM_MODE=64MB -DAPP_SYSTEM_MODE_EXT=124MB \
	-DAPP_CPU_SPEED=804MHz -DAPP_ENABLE_L2_CACHE=true -DAPP_VERSION_MAJOR=1

cia: warblade.cia warblade-barebones.cia

build/full/romfs build/bare/romfs:
	rm -rf $@ && mkdir -p $@
	if [ "$@" = build/full/romfs ] && [ -d gamedata/data ]; then cp -r gamedata/data $@/data; \
	else echo "Put your Warblade data folder in sdmc:/3ds/warblade/data/" > $@/readme.txt; fi

build/%/banner.bnr build/%/icon.icn: | build/%/romfs
	m=$(if $(filter full,$*),$(META),meta); \
	bannertool makebanner -i $$m/banner.png -a $$m/banner.wav -o build/$*/banner.bnr && \
	bannertool makesmdh -s "Warblade" -l "Warblade for 3DS" -p "Edgar M. Vigdal" \
		-i $$m/icon.png -o build/$*/icon.icn

warblade.cia: warblade.elf build/full/banner.bnr build/full/icon.icn build/full/romfs
	makerom $(CIA_FLAGS) -elf warblade.elf -icon build/full/icon.icn -banner build/full/banner.bnr \
		-DAPP_ROMFS=build/full/romfs -o $@

warblade-barebones.cia: warblade.elf build/bare/banner.bnr build/bare/icon.icn build/bare/romfs
	makerom $(CIA_FLAGS) -elf warblade.elf -icon build/bare/icon.icn -banner build/bare/banner.bnr \
		-DAPP_ROMFS=build/bare/romfs -o $@

clean:
	rm -rf build warblade.elf warblade.3dsx warblade.smdh warblade.map warblade.syms *.cia

.PHONY: all clean cia build/full/romfs build/bare/romfs
