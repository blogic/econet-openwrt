#
# Copyright (C) 2026 John Crispin <john@phrozen.org>
#
# This is free software, licensed under the GNU Lesser General Public
# License v2.1.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=libomci-backend
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/blogic/omcid.git
PKG_SOURCE_DATE:=2027-01-01
PKG_SOURCE_VERSION:=d7e28a04d85dfcfd7463cce44f3e29672447f480
PKG_MIRROR_HASH:=61266c20c1638c816b61aeec4b3c82f77ea4f27ef7270fb3a7ab1d65954e237a

PKG_LICENSE:=LGPL-2.1-only
PKG_MAINTAINER:=John Crispin <john@phrozen.org>
PKG_BUILD_PARALLEL:=1
CMAKE_INSTALL:=1
CMAKE_SOURCE_SUBDIR:=libomci-backend
CMAKE_BINARY_SUBDIR:=build

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

TARGET_CFLAGS += -I$(STAGING_DIR)/usr/include

define Package/libomci-backend
  SECTION:=libs
  CATEGORY:=Libraries
  TITLE:=The distribution side of an OMCI stack, for OpenWrt
  DEPENDS:=+libubox +libubus +libuci +libudebug +procd
  ABI_VERSION:=0
endef

define Package/libomci-backend/description
 What an OMCI stack asks of the distribution it runs on: the event loop,
 the log, the trace rings, the status export, the bring-up of bridges and
 interfaces, the configuration, the image store and the reboot. The header
 names no OpenWrt type; this package implements it with uloop, ulog,
 udebug, ubus, procd service data, netifd and UCI.
endef

define Package/libomci-backend/install
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/libomci-backend.so.* $(1)/usr/lib/
	$(INSTALL_DIR) $(1)/usr/libexec/omci
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libomci-backend/files/swdl-verify $(1)/usr/libexec/omci/swdl-verify
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libomci-backend/files/factory-reset $(1)/usr/libexec/omci/factory-reset
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libomci-backend/files/reboot-onu $(1)/usr/libexec/omci/reboot-onu
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libomci-backend/files/onu-disabled $(1)/usr/libexec/omci/onu-disabled
	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/libomci-backend/files/onu-disabled.keep $(1)/lib/upgrade/keep.d/libomci-backend
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libomci-backend/files/91-omci-backend-iphost $(1)/etc/uci-defaults/
endef

$(eval $(call BuildPackage,libomci-backend))
