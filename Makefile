#---------------------------------------------------------------------------------
# s2xfer - Wi-Fi file transfer for Switch 2 (libounce)
#
#   make            -> s2xfer.nro   (needs DEVKITPRO, devkitA64, libounce)
#   make host       -> s2xfer-host  (local test server for macOS/Linux)
#   make clean
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(MAKECMDGOALS),host)
#---------------------------------------------------------------------------------
# host build
#---------------------------------------------------------------------------------
host:
	cc -O2 -Wall -Wextra -pthread -o s2xfer-host source/server.c source/platform.c source/crc32.c source/usb.c source/main_host.c
.PHONY: host

else
#---------------------------------------------------------------------------------
# Switch 2 build
#---------------------------------------------------------------------------------
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=/opt/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libounce/switch2_rules

TARGET		:=	s2xfer
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=	source

APP_TITLE	:=	s2xfer
APP_AUTHOR	:=	s2xfer
APP_VERSION	:=	1.0.0

ARCH	:=	$(SWITCH2_CPU) -mtp=soft -fPIE

CFLAGS	:=	-g -Wall -O2 -ffunction-sections $(ARCH) $(DEFINES)
CFLAGS	+=	$(INCLUDE) -D__SWITCH__
CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=$(LIBNX)/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS	:= -lnx
LIBDIRS	:= $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export LD	:=	$(CC)
export OFILES_SRC	:=	$(CFILES:.c=.o)
export OFILES 	:=	$(OFILES_SRC)
export HFILES_BIN	:=
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifeq ($(wildcard $(CURDIR)/icon.jpg),)
	export APP_ICON := $(LIBNX)/default_icon.jpg
else
	export APP_ICON := $(TOPDIR)/icon.jpg
endif
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf s2xfer-host

else
.PHONY:	all
DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).nro
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)

-include $(DEPENDS)
endif
endif
