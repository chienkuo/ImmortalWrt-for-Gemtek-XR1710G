# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-ppe-ext-kmod
PKG_VERSION:=1.0.0
PKG_RELEASE:=1

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/airoha-ppe-ext
  SUBMENU:=Airoha SoC
  TITLE:=Airoha dual PPE flow-offload extension and Port2 IQ guardian
  DEPENDS:=@TARGET_airoha
  MAINTAINER:=Airoha Open SoC Clean-Room Project
  FILES:=$(PKG_BUILD_DIR)/airoha_ppe_ext.ko
  AUTOLOAD:=$(call AutoProbe,airoha_ppe_ext)
endef

define KernelPackage/airoha-ppe-ext/description
 Clean-room dual PPE extension: 8K SRAM per PPE + 56K DRAM FOE table
 (63.5K usable hash slots), 3 s unbind aging, lockless FOE commit,
 L2_BRIDGE / IPv4_HNAPT / IPv6_5T construction, xPON DP-ops egress
 resolution, T-CONT eviction export, 1 Hz Port2 IQ deadlock detector and
 millisecond cooperative PSE+QDMA+xPON soft reset.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/include/airoha-soc $(PKG_BUILD_DIR)/include/kshim $(PKG_BUILD_DIR)/include/dp
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) ../../airoha-soc-specs/include/*.h $(PKG_BUILD_DIR)/include/airoha-soc/
	$(CP) ../include/kshim/*.h $(PKG_BUILD_DIR)/include/kshim/
	$(CP) ../include/airoha_dp_local.h $(PKG_BUILD_DIR)/include/dp/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" \
		EXTRA_CFLAGS="-I$(PKG_BUILD_DIR)/include/airoha-soc -I$(PKG_BUILD_DIR)/include/kshim -I$(PKG_BUILD_DIR)/include/dp" \
		modules
endef

$(eval $(call KernelPackage,airoha-ppe-ext))
