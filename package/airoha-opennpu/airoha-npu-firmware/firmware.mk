# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# OpenNPU RV32IMAC multi-hart firmware.
# Usage:
#   make SOC=AN7552 WIFI=NOWIFI
#   make SOC=AN7583 WIFI=MT7992
#   make SOC=AN7581 WIFI=NOWIFI
# Outputs build/$(SOC)_$(WIFI)/npu_rv32.bin and npu_data.bin.
SOC  ?= AN7581
WIFI ?= NOWIFI

CROSS_COMPILE ?= riscv64-unknown-elf-
CC      := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy
OBJDUMP := $(CROSS_COMPILE)objdump
SIZE    := $(CROSS_COMPILE)size

BUILD_DIR := build/$(SOC)_$(WIFI)
SRC_S := src/boot.S
SRC_C := src/npu_util.c src/npu_core.c src/npu_sched.c src/npu_ppe_compat.c \
         src/app_notify.c src/app_dba.c \
         src/app_tunnel.c src/app_m2u.c src/app_sqm.c src/app_dpi.c \
         src/app_tr471.c src/app_tcn.c src/algo_tunnel.c src/algo_sqm.c src/algo_dba.c \
         src/algo_m2u.c src/algo_dpi.c src/algo_tr471.c src/algo_tcn.c
INCLUDES := -Iinclude -I../airoha-soc-specs/include

ifeq ($(WIFI),NOWIFI)
WFO_PLUGIN := stub
RV32_MAX_BYTES := 49152
SRC_C += src/app_wfo_stub.c
else
RV32_MAX_BYTES := 98304
WFO_DIR ?= $(firstword $(wildcard ../../airoha-758x-wfo ../airoha-758x-wfo))
INCLUDES := -I$(WFO_DIR)/include -I$(WFO_DIR)/firmware $(INCLUDES)
SRC_C += $(WFO_DIR)/firmware/airoha_wfo_app.c $(if $(wildcard $(WFO_DIR)/firmware/algo_wfo.c),$(WFO_DIR)/firmware/algo_wfo.c,src/algo_wfo.c)
ifeq ($(WIFI),MT7996)
WFO_BACKENDS := $(wildcard $(WFO_DIR)/firmware/backend_mt7996_*.c)
else
WFO_BACKENDS := $(filter-out $(WFO_DIR)/firmware/backend_mt7996_%.c,$(wildcard $(WFO_DIR)/firmware/backend_*.c))
endif
SRC_C += $(WFO_BACKENDS)
endif

CFLAGS := -march=rv32imac_zicsr_zifencei -mabi=ilp32 -mcmodel=medany \
          -Os -ffreestanding -fno-builtin -fno-stack-protector -fno-pic \
          -Wall -Wextra -Werror -std=c11 -Wno-unused-parameter \
          -DSOC_$(SOC) -DWIFI_$(WIFI) $(INCLUDES)

LDFLAGS := -nostdlib -Wl,-T,npu_an758x.ld -Wl,--gc-sections -Wl,--build-id=none

all: $(BUILD_DIR)/npu_rv32.bin $(BUILD_DIR)/npu_data.bin

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/npu_rv32.elf: $(SRC_C) $(SRC_S) $(wildcard include/*.h) $(wildcard ../airoha-soc-specs/include/*.h) $(if $(WFO_DIR),$(wildcard $(WFO_DIR)/include/*.h)) npu_an758x.ld | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SRC_S) $(SRC_C) $(LDFLAGS) -o $@ -lgcc

$(BUILD_DIR)/npu_rv32.bin: $(BUILD_DIR)/npu_rv32.elf
	$(OBJCOPY) -O binary -R .shared_dsram -R .shared_pool -R .npu_sram_work $< $@
	@sz=$$(stat -c%s $@); \
	if [ $$sz -ge $(RV32_MAX_BYTES) ]; then \
		echo "ERROR: $$sz bytes exceeds the $(RV32_MAX_BYTES)-byte npu_rv32.bin limit" >&2; \
		rm -f $@; exit 1; \
	fi; \
	echo "npu_rv32.bin: $$sz bytes (< $(RV32_MAX_BYTES) bytes)"
	@if [ "$(SOC)_$(WIFI)" = "AN7581_MT7996" ]; then \
		cp $@ $(BUILD_DIR)/en7581_MT7996_npu_rv32.bin; \
	fi

$(BUILD_DIR)/npu_data.bin: $(BUILD_DIR)/npu_rv32.elf
	$(OBJCOPY) -O binary -j .shared_dsram $< $@
	@sz=$$(stat -c%s $@); \
	if [ $$sz -ne 16384 ]; then \
		echo "ERROR: npu_data.bin is $$sz bytes, expected the 16 KiB shared table" >&2; \
		rm -f $@; exit 1; \
	fi; \
	echo "npu_data.bin: $$sz bytes (shared table at 0x1e900000)"
	@if [ "$(SOC)_$(WIFI)" = "AN7581_MT7996" ]; then \
		cp $@ $(BUILD_DIR)/en7581_MT7996_npu_data.bin; \
	fi

# Host-side algorithm tests (no cross toolchain needed).
test:
	$(MAKE) -C tests run

clean:
	rm -rf build

.PHONY: all clean test
