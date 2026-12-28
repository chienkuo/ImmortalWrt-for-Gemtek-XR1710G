# SPDX-License-Identifier: GPL-2.0-only OR MIT
#
# Dual-entry Makefile:
#   TOPDIR unset  -> standalone firmware build (firmware.mk)
#   TOPDIR set    -> OpenWrt package airoha-npu-firmware
#
# Standalone usage:
#   make SOC=AN7552 WIFI=NOWIFI
#   make SOC=AN7583 WIFI=MT7992
#   make SOC=AN7581 WIFI=NOWIFI
#   make test

ifeq ($(TOPDIR),)
include firmware.mk
else
include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-npu-firmware
PKG_VERSION:=1.0.0
PKG_RELEASE:=11
PKG_LICENSE:=GPL-2.0-only OR MIT
PKG_MAINTAINER:=Airoha Open SoC Clean-Room Project
PKG_BUILD_DEPENDS:=airoha-soc-specs

include $(INCLUDE_DIR)/package.mk

AIROHA_FIRMWARE_CROSS ?= riscv64-unknown-elf-

ifeq ($(CONFIG_TARGET_airoha_an7583),y)
AIROHA_FIRMWARE_SOC:=AN7583
AIROHA_FIRMWARE_WIFI:=MT7992
else ifeq ($(CONFIG_TARGET_airoha_an7581_DEVICE_gemtek_xr1710g-ubi),y)
AIROHA_FIRMWARE_SOC:=AN7581
AIROHA_FIRMWARE_WIFI:=MT7996
else ifeq ($(CONFIG_TARGET_DEVICE_airoha_an7581_DEVICE_gemtek_xr1710g),y)
AIROHA_FIRMWARE_SOC:=AN7581
AIROHA_FIRMWARE_WIFI:=MT7996
else
AIROHA_FIRMWARE_SOC:=AN7581
AIROHA_FIRMWARE_WIFI:=NOWIFI
endif

define Package/airoha-npu-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Airoha OpenNPU clean-room RV32 microkernel
  DEPENDS:=@TARGET_airoha
  PKGARCH:=all
endef

define Package/airoha-npu-firmware/description
  Clean-room OpenNPU RV32IMAC microkernel and initialized shared table for
  Airoha AN7581/AN7583/AN7552. Installs npu_rv32.bin and npu_data.bin for
  kmod-airoha-npu. The firmware is built from source in this feed.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
	$(MAKE) -C $(CURDIR) TOPDIR= \
		SOC=$(AIROHA_FIRMWARE_SOC) \
		WIFI=$(AIROHA_FIRMWARE_WIFI) \
		CROSS_COMPILE=$(AIROHA_FIRMWARE_CROSS)
endef

define Package/airoha-npu-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/airoha
	$(INSTALL_DATA) $(CURDIR)/build/$(AIROHA_FIRMWARE_SOC)_$(AIROHA_FIRMWARE_WIFI)/npu_rv32.bin \
		$(1)/lib/firmware/airoha/npu_rv32.bin
	$(INSTALL_DATA) $(CURDIR)/build/$(AIROHA_FIRMWARE_SOC)_$(AIROHA_FIRMWARE_WIFI)/npu_data.bin \
		$(1)/lib/firmware/airoha/npu_data.bin
endef

$(eval $(call BuildPackage,airoha-npu-firmware))
endif
