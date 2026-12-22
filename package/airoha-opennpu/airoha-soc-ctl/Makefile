# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-soc-ctl
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Airoha Open SoC Enablement Stack
PKG_BUILD_DEPENDS:=airoha-soc-specs
PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/airoha-soc-ctl
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Airoha SoC/xPON/PPE/NPU diagnostics CLI
  DEPENDS:=@TARGET_airoha
endef

define Package/airoha-soc-ctl/description
  JSON-capable diagnostic and control CLI for the airoha_xpon,
  airoha_qos, airoha_npu and airoha_soc Generic Netlink families.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra \
		-I$(PKG_BUILD_DIR) \
		-I$(STAGING_DIR)/usr/include/airoha-soc \
		-o $(PKG_BUILD_DIR)/airoha-soc-ctl \
		$(PKG_BUILD_DIR)/main.c $(PKG_BUILD_DIR)/airoha_nl.c \
		$(TARGET_LDFLAGS)
endef

define Package/airoha-soc-ctl/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/airoha-soc-ctl $(1)/usr/sbin/airoha-soc-ctl
endef

$(eval $(call BuildPackage,airoha-soc-ctl))
