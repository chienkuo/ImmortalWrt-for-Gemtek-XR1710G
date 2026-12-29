# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-npu-kmod
PKG_VERSION:=1.0.0
PKG_RELEASE:=7

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/airoha-npu
  SUBMENU:=Airoha SoC
  TITLE:=Airoha OpenNPU multi-hart host driver
  DEPENDS:=@TARGET_airoha +airoha-npu-firmware
  MAINTAINER:=Airoha Open SoC Clean-Room Project
  FILES:=$(PKG_BUILD_DIR)/airoha_npu_clean.ko
  # No AUTOLOAD since r36: with the r35 DTB the built-in mainline
  # airoha_npu driver owns npu@1e900000 with the official firmware; an
  # auto-loaded clean-room driver races it for the same SRAM and panics
  # the kernel at boot (serial-proven: paging request @ NPU SRAM, then
  # CRED corruption).  Load manually (modprobe airoha_npu_clean) only
  # on a clean-room DTB (npu disabled + delete-property restored).
endef

define KernelPackage/airoha-npu/description
 Clean-room AN7581/AN7583/AN7552 OpenNPU host driver: firmware load,
 multi-hart boot, coherent mailbox pool, MBQ0..8 servicing, watchdog,
 single-hart hot restart, NOWIFI clock gating and the airoha_npu
 Generic Netlink family.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/include/airoha-soc $(PKG_BUILD_DIR)/include/kshim
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) ../../airoha-soc-specs/include/*.h $(PKG_BUILD_DIR)/include/airoha-soc/
	$(CP) ../include/kshim/*.h $(PKG_BUILD_DIR)/include/kshim/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" \
		EXTRA_CFLAGS="-I$(PKG_BUILD_DIR)/include/airoha-soc -I$(PKG_BUILD_DIR)/include/kshim" \
		modules
endef

$(eval $(call KernelPackage,airoha-npu))
