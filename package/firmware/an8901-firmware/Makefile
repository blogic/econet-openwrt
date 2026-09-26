#
# Copyright (C) 2026 Airoha Inc.
#
# SPDX-License-Identifier: GPL-2.0-only
#

include $(TOPDIR)/rules.mk

PKG_NAME:=an8901-firmware
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/an8901-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Airoha AN8901 optical module firmware
endef

define Package/an8901-firmware/description
  Program and data memory images for the microcontroller in the Airoha
  AN8901 optical module, loaded by the an8901 driver.
endef

define Build/Compile
endef

define Package/an8901-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/airoha
	$(INSTALL_DATA) ./files/an8901-pm.bin $(1)/lib/firmware/airoha/
	$(INSTALL_DATA) ./files/an8901-dm.bin $(1)/lib/firmware/airoha/
endef

$(eval $(call BuildPackage,an8901-firmware))
