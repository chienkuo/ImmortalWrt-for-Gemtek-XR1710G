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
  AUTOLOAD:=$(call AutoLoad,90,airoha_npu_clean)
  # r45: AUTOLOAD restored, but deliberately AFTER 64-mt76.  Silicon-
  # proven twice (r44 sysupgrade): when the NPU/WFO stack is live while
  # mt7996e first probes, the MT7996 firmware download never completes
  # (serial: "NPU version: 0.1119" then "Timeout for initializing
  # firmware" loop, wfo_state_flags=0x21, no phy).  The card must be
  # initialised on the host path once; loading the clean-room driver
  # late (here) then brings up the full OpenNPU control plane (8 harts,
  # /proc/airoha_npu, airoha-soc-ctl, LuCI page) without touching the
  # running WLAN.  mt76 only resolves npu_get() at probe time, so WFO
  # dataplane attach needs a reprobe, and manual reprobe zombies the
  # mt7996 MCU ("Message 00120012 timeout") -- dataplane offload stays
  # a separate work item (see docs/crysister-wfo-issue.md Blocker2).
  # DO NOT load this while the mainline airoha_npu driver owns the
  # cluster on a DTB with &npu status=okay (r36 boot panic).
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
