# SPDX-License-Identifier: GPL-2.0-only
#
# Standalone OpenWrt / ImmortalWrt feed package for Airoha AN758x/AN7552 WFO.
# Companion repository: https://github.com/crysister/airoha-758x-wfo
#
# Host module: kmod-airoha-wfo (per-station CoDel/queue-limit site table,
# generic SRAM rings, mt76 hooks, and airoha_soc_bus WFO dataplane hook).
# Firmware plugin: compiled into airoha-npu-firmware when WIFI != NOWIFI
# (passing WFO_DIR pointing to this repository).

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=airoha-758x-wfo
PKG_VERSION:=1.0
PKG_RELEASE:=10
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/airoha-wfo
  SUBMENU:=Network Support
  TITLE:=Airoha OpenNPU Wi-Fi Offload (WFO) host & backend stub
  DEPENDS:=@(TARGET_airoha_an7581||TARGET_airoha_an7583||TARGET_airoha_an7552)
  FILES:=$(PKG_BUILD_DIR)/kernel/airoha-wfo.ko
  AUTOLOAD:=$(call AutoLoad,91,airoha-wfo)
  # r45: AUTOLOAD restored as a pair with 90-airoha-npu (must load
  # after it: WFO maps the shared SRAM the host driver sets up), and
  # for the same reason as there, after 64-mt76 -- never while the
  # MT7996 firmware download can still race the WFO bringup, and never
  # while mainline airoha_npu + official firmware own the cluster.
endef

define KernelPackage/airoha-wfo/description
 Clean-room host control plane and pluggable backend stub for Airoha OpenNPU
 Wi-Fi Offload (WFO). Provides per-station queue-limit/CoDel sites, generic
 SRAM descriptor rings, narrow mt76 hooks, and airoha_soc_bus WFO dataplane
 registration ready for future Kite (MT7916/MT7996) and Eagle
 (MT7991/MT7992/MT7993) silicon offload backends.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)/kernel
	$(CP) $(CURDIR)/kernel/* $(PKG_BUILD_DIR)/kernel/
	$(CP) $(CURDIR)/include $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(LINUX_DIR) $(KERNEL_MAKE_FLAGS) \
		M="$(PKG_BUILD_DIR)/kernel" modules
endef

$(eval $(call KernelPackage,airoha-wfo))
