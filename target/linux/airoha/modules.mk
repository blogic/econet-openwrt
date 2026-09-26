# SPDX-License-Identifier: GPL-2.0-only

NETWORK_DEVICES_MENU:=Network Devices
OTHER_MENU:=Other modules


define KernelPackage/airoha-eth
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Airoha AN7581 ethernet
  DEPENDS:=@TARGET_airoha_an7581 +kmod-pon
  KCONFIG:= \
	CONFIG_NET_AIROHA=m \
	CONFIG_NET_AIROHA_NPU=m
  FILES:= \
	$(LINUX_DIR)/drivers/net/ethernet/airoha/airoha-eth.ko \
	$(LINUX_DIR)/drivers/net/ethernet/airoha/airoha_npu.ko
  AUTOLOAD:=$(call AutoProbe,airoha_npu airoha-eth,1)
endef

define KernelPackage/airoha-eth/description
 Kernel modules for the ethernet MACs and the NPU of the Airoha AN7581.
 A PON port of the same QDMA registers as a net/pon conduit, so the
 module links against the PON core. Loaded at boot, before preinit, so
 that the ports exist when preinit names them from the device tree and
 in failsafe mode.
endef

$(eval $(call KernelPackage,airoha-eth))


define KernelPackage/airoha-pon
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Airoha AN7581 XG(S)-PON MAC
  DEPENDS:=@TARGET_airoha_an7581 +kmod-pon +kmod-airoha-eth
  KCONFIG:=CONFIG_NET_AIROHA_PON
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/airoha/airoha-pon.ko
  AUTOLOAD:=$(call AutoProbe,airoha-pon)
endef

define KernelPackage/airoha-pon/description
 Kernel module for the XG(S)-PON MAC of the Airoha AN7581: the activation
 state machine, the key exchange and the T-CONT and GEM port tables.
endef

$(eval $(call KernelPackage,airoha-pon))


define KernelPackage/pon-phy-airoha
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Airoha AN7581 PON PHY
  DEPENDS:=@TARGET_airoha_an7581 +kmod-pon
  KCONFIG:= \
	CONFIG_PHY_AIROHA_PON \
	CONFIG_PCS_AIROHA=y \
	CONFIG_PCS_AIROHA_AN7581=y
  FILES:=$(LINUX_DIR)/drivers/phy/airoha/phy-airoha-pon.ko
  AUTOLOAD:=$(call AutoProbe,phy-airoha-pon)
endef

define KernelPackage/pon-phy-airoha/description
 Kernel module for the PON PHY of the Airoha AN7581: the serdes bring-up
 through the built-in PCS, the laser, the fibre transitions and the FEC
 counters.
endef

$(eval $(call KernelPackage,pon-phy-airoha))


define KernelPackage/pon-optics-an8901
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Airoha AN8901 optical module
  DEPENDS:=@TARGET_airoha_an7581 +kmod-pon +kmod-hwmon-core \
	+kmod-regmap-i2c +an8901-firmware
  KCONFIG:=CONFIG_PON_OPTICS_AN8901
  FILES:=$(LINUX_DIR)/drivers/net/pon/optics/an8901.ko
  AUTOLOAD:=$(call AutoProbe,an8901)
endef

define KernelPackage/pon-optics-an8901/description
 Kernel module for the Airoha AN8901 optical module: loads its firmware
 and restores its calibration over I2C.
endef

$(eval $(call KernelPackage,pon-optics-an8901))


define KernelPackage/pwm-airoha
  SUBMENU:=$(OTHER_MENU)
  TITLE:=Airoha AN7581, AN7583 and AN7589 PWM
  DEPENDS:=@TARGET_airoha_an7581||TARGET_airoha_an7583||TARGET_airoha_an7589
  KCONFIG:= \
        CONFIG_PWM=y \
        CONFIG_PWM_AIROHA=y
  FILES:= \
        $(LINUX_DIR)/drivers/pwm/pwm-airoha.ko
  AUTOLOAD:=$(call AutoProbe,pwm-airoha)
endef

define KernelPackage/pwm-airoha/description
 Kernel module to use the PWM channel on Airoha SoC
endef

$(eval $(call KernelPackage,pwm-airoha))


