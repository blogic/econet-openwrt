#
# Copyright (C) 2026 John Crispin <john@phrozen.org>
#
# This is free software, licensed under the GNU General Public License v2.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=pon-headers
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=John Crispin <john@phrozen.org>

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define Package/pon-headers
  SECTION:=devel
  CATEGORY:=Development
  TITLE:=Userspace headers of the net/pon generic netlink family
endef

define Package/pon-headers/description
 Installs the kernel uapi headers of the pon generic netlink family,
 pon.h and pon_link.h, into the staging directory, so that every
 userspace consumer builds against the headers of the kernel it runs on
 instead of a private copy.
endef

define Build/Prepare
endef

define Build/Configure
endef

define Build/Compile
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/linux
	$(CP) $(LINUX_DIR)/include/uapi/linux/pon.h $(1)/usr/include/linux/
	$(CP) ./files/pon_link.h $(1)/usr/include/linux/
endef

define Package/pon-headers/install
	true
endef

$(eval $(call BuildPackage,pon-headers))
