# SPDX-License-Identifier: ISC
# Builds CloudTune NX Home Menu NRO forwarder NSO, NPDM, ExeFS PFS0 and Control NACP.
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

OUTPUT_DIR ?= $(CURDIR)/../build/forwarder
APP_VERSION ?= 0.3.11
APP_TITLE ?= CloudTune NX
APP_AUTHOR ?= CloudTune NX contributors
APP_TITLEID ?= 014E434D00000000
TARGET_NRO ?= sdmc:/switch/CloudTune/CloudTune.nro

CC := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
ELF2NSO := $(DEVKITPRO)/tools/bin/elf2nso
NPDMTOOL := $(DEVKITPRO)/tools/bin/npdmtool
NACPTOOL := $(DEVKITPRO)/tools/bin/nacptool
BUILD_PFS0 := $(DEVKITPRO)/tools/bin/build_pfs0

ARCH := -march=armv8-a -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS := -g -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(ARCH) \
          -I$(DEVKITPRO)/libnx/include -D__SWITCH__ -DVERSION=\"v2.4.5-cloudtune\"
ASFLAGS := -g $(ARCH)
LDFLAGS := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-wrap,exit -Wl,--gc-sections \
           -L$(DEVKITPRO)/libnx/lib

STAGE := $(OUTPUT_DIR)/stage
EXEFS := $(STAGE)/exefs
CONTROL := $(STAGE)/control
ROMFS := $(STAGE)/romfs
OBJ := $(OUTPUT_DIR)/obj

.PHONY: all clean

all: $(OUTPUT_DIR)/exefs.nsp $(CONTROL)/control.nacp $(CONTROL)/icon_AmericanEnglish.dat \
     $(ROMFS)/nextNroPath $(ROMFS)/nextArgv

$(OBJ) $(EXEFS) $(CONTROL) $(ROMFS):
	@mkdir -p $@

$(OBJ)/main.o: source/main.c | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/trampoline.o: source/trampoline.s | $(OBJ)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUTPUT_DIR)/CloudTune-Forwarder.elf: $(OBJ)/main.o $(OBJ)/trampoline.o
	$(CC) $(LDFLAGS) -Wl,-Map,$(OUTPUT_DIR)/CloudTune-Forwarder.map $^ -lnx -o $@

$(EXEFS)/main: $(OUTPUT_DIR)/CloudTune-Forwarder.elf | $(EXEFS)
	$(ELF2NSO) $< $@

$(EXEFS)/main.npdm: forwarder.json | $(EXEFS)
	$(NPDMTOOL) $< $@

$(OUTPUT_DIR)/exefs.nsp: $(EXEFS)/main $(EXEFS)/main.npdm
	$(BUILD_PFS0) $(EXEFS) $@

$(CONTROL)/control.nacp: | $(CONTROL)
	$(NACPTOOL) --create "$(APP_TITLE)" "$(APP_AUTHOR)" "$(APP_VERSION)" $@ --titleid=$(APP_TITLEID)

$(CONTROL)/icon_AmericanEnglish.dat: ../resources/icon/icon.jpg | $(CONTROL)
	cp $< $@
	cp $< $(CONTROL)/icon_SimplifiedChinese.dat
	cp $< $(CONTROL)/icon_TraditionalChinese.dat
	cp $< $(CONTROL)/icon_Japanese.dat

$(ROMFS)/nextNroPath: | $(ROMFS)
	printf '%s' "$(TARGET_NRO)" > $@

$(ROMFS)/nextArgv: | $(ROMFS)
	printf '"%s"' "$(TARGET_NRO)" > $@

clean:
	rm -rf $(OUTPUT_DIR)
