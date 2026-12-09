#
# Copyright (C) 2026 John Crispin <john@phrozen.org>
#
# This is free software, licensed under the GNU General Public License v2.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=omcid
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/blogic/omcid.git
PKG_SOURCE_DATE:=2027-01-01
PKG_SOURCE_VERSION:=d7e28a04d85dfcfd7463cce44f3e29672447f480
PKG_MIRROR_HASH:=b9cdd7ead8adf61d9824a60baba92ddf3c45138bc29121b61bada9e065922a06

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=John Crispin <john@phrozen.org>
PKG_BUILD_DEPENDS:=pon-headers
PKG_BUILD_PARALLEL:=1
CMAKE_SOURCE_SUBDIR:=omcid
CMAKE_BINARY_SUBDIR:=build

OMCID_OLT_QUIRKS:=ADTRAN DASAN FIBERHOME HUAWEI NOKIA ZTE ZTE_TPID UNKNOWN

PKG_CONFIG_DEPENDS:=$(foreach quirk,$(OMCID_OLT_QUIRKS),CONFIG_OMCID_OLT_QUIRK_$(quirk))

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

TARGET_CFLAGS += -I$(STAGING_DIR)/usr/include/libnl-tiny -I$(STAGING_DIR)/usr/include
CMAKE_OPTIONS += -DOMCID_SCRIPTS=$(PKG_BUILD_DIR)/omcid/scripts \
	$(foreach quirk,$(OMCID_OLT_QUIRKS), \
		-DOLT_QUIRK_$(quirk)=$(if $(CONFIG_OMCID_OLT_QUIRK_$(quirk)),ON,OFF))

define Package/omcid
  SECTION:=net
  CATEGORY:=Network
  TITLE:=OMCI daemon for the PON subsystem
  DEPENDS:=+libubox +libnl-tiny +libpon +libomci-apply +libomci-backend \
	+kmod-sched-core +kmod-sched-ets +kmod-sched-flower +kmod-sched-act-vlan \
	+kmod-sched-act-police
  MENU:=1
endef

define Package/omcid/config
source "$(SOURCE)/Config.in"
endef

define Package/omcid/description
  The ONU side of ITU-T G.988. It answers the OLT over the OMCI channel
  of the pon generic netlink family and provisions the PON subsystem
  through the same family.
endef

define Package/omcid/conffiles
/etc/config/omci
endef

define Package/omcid/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_INSTALL_DIR)/usr/sbin/omcid $(1)/usr/sbin/
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/omcid.init $(1)/etc/init.d/omcid
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/omci.config $(1)/etc/config/omci
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/uci-defaults/92-omcid-udebug $(1)/etc/uci-defaults/
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./files/omcid.acl.json $(1)/usr/share/rpcd/acl.d/omcid.json
endef

$(eval $(call BuildPackage,omcid))
