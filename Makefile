#---------------------------------------------------------------------------------
# WiiUStation - standalone PlayStation emulator for the Wii U (Aroma)
# PCSX-ReARMed core (vendor/pcsx_rearmed, static libretro build) + our frontend.
#
#   git submodule update --init --recursive
#   make            -> WiiUStation.rpx + WiiUStation.wuhb
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)

APP_NAME	:= WiiUStation
APP_SHORTNAME	:= WiiUStation
APP_AUTHOR	:= WiiUStation (PCSX-ReARMed core)
APP_ICON	:= $(TOPDIR)/meta/icon.png
APP_TV_SPLASH	:= $(TOPDIR)/meta/splash_tv.png
APP_DRC_SPLASH	:= $(TOPDIR)/meta/splash_drc.png
APP_CONTENT	:= $(TOPDIR)/content

include $(DEVKITPRO)/wut/share/wut_rules

TARGET		:=	WiiUStation
BUILD		:=	build
RC_DIR		:=	vendor/rcheevos
SOURCES		:=	source source/libfat $(RC_DIR)/src/api $(RC_DIR)/src/client $(RC_DIR)/src/hash $(RC_DIR)/src/runtime $(RC_DIR)/src/util
CORE_DIR	:=	$(TOPDIR)/vendor/pcsx_rearmed
CORE_LIB	:=	$(CORE_DIR)/pcsx_rearmed_libretro_wiiu.a
CORE_PATCHES	:=	$(sort $(wildcard $(TOPDIR)/patches/*.patch))

# Core build options:
#  - Lightrec dynarec (default for platform=wiiu), code buffer = codegen area
#  - gpulib + P.E.Op.S. soft renderer (big-endian safe; the official Wii/Wii U
#    builds use it too), optional threaded GPU and SPU (cores 2 and 0)
CORE_FLAGS	:=	platform=wiiu USE_ASYNC_GPU=1 USE_ASYNC_SPU=1 USE_ASYNC_CDROM=1 BUILTIN_GPU=both
CORE_CC		:=	$(DEVKITPPC)/bin/powerpc-eabi-gcc -DWIIU -I$(DEVKITPRO)/wut/include \
			-Wno-error=int-conversion -Wno-error=incompatible-pointer-types \
			-Wno-error=implicit-function-declaration
CORE_CXX	:=	$(DEVKITPPC)/bin/powerpc-eabi-g++ -DWIIU -I$(DEVKITPRO)/wut/include -fno-exceptions -fno-rtti

# version shown in the app and compared with GitHub releases: the git tag
# (v1.2.0), or tag-commits-hash between releases
APP_VERSION	?=	$(shell git describe --tags --always 2>/dev/null || echo dev)
# DEV=1: a development build with the "Dev" section in Settings (log and diagnostics
# options, see source/devtools). Never used for releases: without it none of that code is compiled.
DEV		?=	0
ifeq ($(DEV),1)
# once: the build dir's make reads this file again with APP_VERSION exported
ifeq ($(filter %-dev,$(APP_VERSION)),)
APP_VERSION	:=	$(APP_VERSION)-dev
endif
endif
export APP_VERSION

CFLAGS		:=	-std=gnu11 -O2 -Wall -Wno-unused -ffunction-sections -fdata-sections \
			$(MACHDEP) -D__WIIU__ $(INCLUDE) -DAPP_VERSION=\"$(APP_VERSION)\" \
			-DRC_NO_THREADS=1 -DRC_CLIENT_SUPPORTS_HASH=1 -DRC_HASH_NO_ENCRYPTED -DRC_HASH_NO_ZIP -DRC_HASH_NO_ROM
ifeq ($(DEV),1)
CFLAGS		+=	-DWIIU_DEV=1
endif
CXXFLAGS	:=	$(CFLAGS)
LDFLAGS		=	$(ARCH) $(RPXSPECS) $(MACHDEP) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map)

LIBS		:=	$(CORE_LIB) -lSDL2_image -lwebpdemux -lwebp -lsharpyuv -ljpeg \
			-lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lSDL2_ttf -lfreetype -lharfbuzz -lfreetype -lpng -lbz2 \
			-lbrotlidec -lbrotlicommon -lz -lSDL2 -lmocha -lwut -lm
LIBDIRS		:=	$(PORTLIBS) $(WUT_ROOT) $(WUT_ROOT)/usr

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------
export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)
CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export OFILES	:=	$(CFILES:.c=.o)
export LD	:=	$(CC)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(PORTLIBS_PATH)/wiiu/include/SDL2 \
			-I$(CURDIR)/source -I$(CURDIR)/source/libfat -I$(CURDIR)/vendor/rcheevos/include -I$(CURDIR)/vendor/rcheevos/src -I$(CORE_DIR)/deps/libretro-common/include -I$(CORE_DIR)/deps/libchdr/include
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: all clean core $(BUILD)

all: core $(BUILD)

# Apply our patches to the core once (stamp in the build dir), then build it.
core:
	@[ -f $(CORE_DIR)/Makefile.libretro ] || { echo "vendor/pcsx_rearmed missing: run git submodule update --init --recursive"; exit 1; }
	@for p in $(CORE_PATCHES); do \
		if git -C $(CORE_DIR) apply --reverse --check $$p 2>/dev/null; then :; \
		else echo "applying $$(basename $$p)"; git -C $(CORE_DIR) apply $$p || exit 1; fi; \
	done
	@$(MAKE) --no-print-directory -C $(CORE_DIR) -f Makefile.libretro $(CORE_FLAGS) CC="$(CORE_CC)" CXX="$(CORE_CXX)"

$(BUILD): core
	@[ -d $@ ] || mkdir -p $@
	@# the version is a -D in the compile line, which make does not notice: when it
	@# changes, the file that shows it is built again
	@echo "$(APP_VERSION)" | cmp -s - $@/appver.txt || { echo "$(APP_VERSION)" > $@/appver.txt; touch $(TOPDIR)/source/update.c; }
	@# -DWIIU_DEV is a -D too, and it changes the settings struct every file shares: when DEV changes,
	@# every file of the app is built again (the core does not use it)
	@echo "$(DEV)" | cmp -s - $@/dev.txt || { rm -f $@/*.o $@/*.d $(TOPDIR)/$(TARGET).elf; echo "$(DEV)" > $@/dev.txt; }
	@# the version also goes inside the .wuhb as a plain text file (a tool can read it from the SD card)
	@printf 'WIIUSTATION-VERSION:%s:END\n' "$(APP_VERSION)" | cmp -s - $(TOPDIR)/content/version.txt || { printf 'WIIUSTATION-VERSION:%s:END\n' "$(APP_VERSION)" > $(TOPDIR)/content/version.txt; rm -f $(TOPDIR)/$(notdir $(TARGET)).wuhb; }
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).rpx $(TARGET).wuhb $(TARGET).elf
	@$(MAKE) --no-print-directory -C $(CORE_DIR) -f Makefile.libretro platform=wiiu clean

#---------------------------------------------------------------------------------
else
DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).wuhb
$(OUTPUT).wuhb	:	$(OUTPUT).rpx
$(OUTPUT).rpx	:	$(OUTPUT).elf
$(OUTPUT).elf	:	$(OFILES) $(CORE_LIB)

-include $(DEPENDS)
#---------------------------------------------------------------------------------
endif
