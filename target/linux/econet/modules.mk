# SPDX-License-Identifier: GPL-2.0-only

define KernelPackage/en751221-eth
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=EcoNet EN751221 Ethernet driver
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon
  CONFLICTS:=kmod-econet-eth
  KCONFIG:= \
	CONFIG_NET_VENDOR_ECONET=y \
	CONFIG_NET_ECONET_EN751221_ETH
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/econet/en751221-eth.ko
  AUTOLOAD:=$(call AutoLoad,90,en751221-eth)
endef

define KernelPackage/en751221-eth/description
 The Ethernet driver of the EcoNet EN751221 SoC family. It serves the
 internal switch and is the conduit of a PON MAC driver.
endef

$(eval $(call KernelPackage,en751221-eth))

define KernelPackage/pon-phy-en751221
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=EcoNet EN751221 xPON PHY
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon
  KCONFIG:=CONFIG_PHY_ECONET_EN751221_XPON
  FILES:=$(LINUX_DIR)/drivers/phy/econet/phy-econet-en751221-xpon.ko
  AUTOLOAD:=$(call AutoProbe,phy-econet-en751221-xpon)
endef

define KernelPackage/pon-phy-en751221/description
 Kernel module for the xPON PHY of the EcoNet EN751221 SoC family: the
 GPON bring-up, the transmitter disable line and the downstream state.
endef

$(eval $(call KernelPackage,pon-phy-en751221))

define KernelPackage/pon-optics-en7570
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=EcoNet EN7570 laser driver
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon +kmod-hwmon-core +kmod-regmap-i2c
  KCONFIG:=CONFIG_PON_OPTICS_EN7570
  FILES:=$(LINUX_DIR)/drivers/net/pon/optics/en7570.ko
  AUTOLOAD:=$(call AutoProbe,en7570)
endef

define KernelPackage/pon-optics-en7570/description
 Kernel module for the EcoNet EN7570 laser driver: restores its
 calibration over I2C and reports its diagnostics through hwmon.
endef

$(eval $(call KernelPackage,pon-optics-en7570))

define KernelPackage/pon-optics-en7571
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=EcoNet EN7571 laser driver
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon +kmod-hwmon-core +kmod-regmap-i2c
  KCONFIG:=CONFIG_PON_OPTICS_EN7571
  FILES:=$(LINUX_DIR)/drivers/net/pon/optics/en7571.ko
  AUTOLOAD:=$(call AutoProbe,en7571)
endef

define KernelPackage/pon-optics-en7571/description
 Kernel module for the EcoNet EN7571 laser driver: restores its
 calibration over I2C and reports its diagnostics through hwmon.
endef

$(eval $(call KernelPackage,pon-optics-en7571))

define KernelPackage/en751221-gpon
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=EcoNet EN751221 GPON MAC driver
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon +kmod-en751221-eth \
	+kmod-pon-phy-en751221
  KCONFIG:=CONFIG_NET_ECONET_EN751221_GPON
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/econet/en751221-gpon.ko
  AUTOLOAD:=$(call AutoProbe,en751221-gpon)
endef

define KernelPackage/en751221-gpon/description
 The GPON MAC driver of the EcoNet EN751221 SoC family. It runs the ONU
 activation of ITU-T G.984.3 and registers a PON device with net/pon.
endef

$(eval $(call KernelPackage,en751221-gpon))

define KernelPackage/en751221-eth-kunit
  SUBMENU:=$(OTHER_MENU)
  TITLE:=KUnit tests of the EN751221 Ethernet driver
  DEFAULT:=n
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon +kmod-kunit
  KCONFIG:= \
	CONFIG_NET_VENDOR_ECONET=y \
	CONFIG_NET_ECONET_EN751221_ETH_KUNIT_TEST
  FILES:= \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_pon_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_ppe_pppoe_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_ppe_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_ppe_flow_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_qdma_test.ko
endef

define KernelPackage/en751221-eth-kunit/description
 KUnit tests of the Ethernet driver of the EcoNet EN751221 SoC family. They
 run against fakes and touch no hardware. Nothing loads them at boot: use
 modprobe to run them.
endef

$(eval $(call KernelPackage,en751221-eth-kunit))

define KernelPackage/en751221-gpon-kunit
  SUBMENU:=$(OTHER_MENU)
  TITLE:=KUnit tests of the EN751221 GPON MAC driver
  DEFAULT:=n
  DEPENDS:=@TARGET_econet_en751221 +kmod-pon +kmod-kunit
  KCONFIG:= \
	CONFIG_NET_VENDOR_ECONET=y \
	CONFIG_NET_ECONET_EN751221_GPON_KUNIT_TEST
  FILES:= \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_gpon_hw_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_gpon_ploam_test.ko \
	$(LINUX_DIR)/drivers/net/ethernet/econet/econet_gpon_table_test.ko
endef

define KernelPackage/en751221-gpon-kunit/description
 KUnit tests of the GPON MAC driver of the EcoNet EN751221 SoC family. They
 run against fakes and touch no hardware. Nothing loads them at boot: use
 modprobe to run them.
endef

$(eval $(call KernelPackage,en751221-gpon-kunit))
