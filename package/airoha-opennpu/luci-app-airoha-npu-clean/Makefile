# SPDX-License-Identifier: GPL-2.0-only
#
# LuCI cockpit for the Airoha OpenNPU RV32 cluster.

include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-airoha-npu-clean
LUCI_TITLE:=LuCI Airoha NPU cockpit
LUCI_DESCRIPTION:=OpenNPU RV32 6/8-hart dashboard with role switching, single-hart reset and self-test and idle-core clock and power savings
LUCI_DEPENDS:=@TARGET_airoha +luci-base +luci-lib-airoha-ui +rpcd-mod-ucode +airoha-soc-ctl
LUCI_PKGARCH:=all
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Airoha Open SoC Enablement Stack
LUCI_MAINTAINER:=Airoha Open SoC Enablement Stack

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
