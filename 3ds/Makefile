#---------------------------------------------------------------------------------
# SPELUNKR for New 3DS
#   make        -> spelunkr3ds.3dsx (Homebrew Launcher)
#   make cia    -> spelunkr3ds.cia  (needs makerom + bannertool on PATH)
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

TARGET      := spelunkr3ds
BUILD       := build
SOURCES     := source source/core source/third_party/quickjs source/third_party/faad2/libfaad
INCLUDES    := source source/core source/third_party/quickjs source/third_party/faad2/include source/third_party/faad2/libfaad
ROMFS       := romfs
# Files in the third-party trees that are tools/tests, not library code
EXCLUDE_C   := qjs.c qjsc.c run-test262.c api-test.c ctest.c fuzz.c lre-test.c unicode_gen.c qjs-wasi-reactor.c quickjs-libc.c

APP_TITLE       := SPELUNKR for 3DS (unofficial)
APP_DESCRIPTION := Unofficial fan app - watch at spelunkr.tv
APP_AUTHOR      := The Logical Shaman
APP_PRODUCT_CODE := CTR-H-SPLK
APP_UNIQUE_ID    := 0xF5E1A

ARCH     := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS   := -g -Wall -O2 -mword-relocations -ffunction-sections $(ARCH)
CFLAGS   += $(INCLUDE) -D__3DS__ -include $(TOPDIR)/source/compat/newlib_compat.h \
            -DHAVE_STDINT_H -DHAVE_STRING_H -DHAVE_INTTYPES_H -DHAVE_MEMCPY -DPACKAGE_VERSION=\"2.11.4\"
CFLAGS   += -Wno-unused-function -Wno-unused-variable -Wno-sign-compare
# Build stamp shown in the app and the log, so it's always clear which build is running
BUILD_ID := $(shell git rev-parse --short HEAD 2>/dev/null || echo dev)
CFLAGS   += -DBUILD_ID=\"$(BUILD_ID)\"
# Release number (3ds/VERSION); a release is tagged v<this>.
APP_VERSION := $(shell cat $(TOPDIR)/VERSION 2>/dev/null || echo dev)
CFLAGS   += -DAPP_VERSION=\"$(APP_VERSION)\"
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := -lcitro2d -lcitro3d -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lctru -lm
LIBDIRS  := $(PORTLIBS) $(CTRULIB)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES          := $(filter-out $(EXCLUDE_C),$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c))))
export LD       := $(CC)
export OFILES   := $(CFILES:.c=.o)
export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                   $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON := $(TOPDIR)/cia/icon.png
export _3DSXFLAGS += --smdh=$(CURDIR)/$(TARGET).smdh
export _3DSXFLAGS += --romfs=$(CURDIR)/$(ROMFS)

.PHONY: all clean cia

all: $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

$(BUILD):
	@mkdir -p $@

# The CIA's title version is 3ds/VERSION (X.Y.Z -> major X, minor Y, micro Z; micro
# 0-15). It must never go down: the system installer won't put an older title version
# over a newer one, so numbering test builds by CI run (1.5.5) blocked updating to a
# release built in the public repo (v1.0.0 = 1.0.2). Bump VERSION to refresh the
# HOME Menu banner of an installed build.
VER_PARTS := $(shell echo "$(APP_VERSION)" | awk -F. '/^[0-9]+\.[0-9]+\.[0-9]+$$/ { print $$1, $$2, $$3; next } { print 0, 0, 0 }')
VER_MAJOR := $(word 1,$(VER_PARTS))
VER_MINOR := $(word 2,$(VER_PARTS))
VER_MICRO := $(word 3,$(VER_PARTS))


cia: all
	bannertool makebanner -i cia/banner.png -a cia/audio.wav -o $(BUILD)/banner.bnr
	bannertool makesmdh -s "$(APP_TITLE)" -l "$(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i cia/icon.png -o $(BUILD)/icon.icn
	makerom -f cia -o $(TARGET).cia -elf $(TARGET).elf -rsf cia/cia.rsf -DAPP_ROMFS=$(ROMFS) \
		-icon $(BUILD)/icon.icn -banner $(BUILD)/banner.bnr -exefslogo -target t \
		-DAPP_TITLE="$(APP_TITLE)" -DAPP_PRODUCT_CODE="$(APP_PRODUCT_CODE)" -DAPP_UNIQUE_ID="$(APP_UNIQUE_ID)" \
		-major $(VER_MAJOR) -minor $(VER_MINOR) -micro $(VER_MICRO)

clean:
	@rm -fr $(BUILD) $(TARGET).3dsx $(TARGET).smdh $(TARGET).elf $(TARGET).cia

else

DEPENDS := $(OFILES:.o=.d)

$(OUTPUT).3dsx : $(OUTPUT).elf $(OUTPUT).smdh
$(OUTPUT).elf  : $(OFILES)

-include $(DEPENDS)

endif
