# SPDX-License-Identifier: GPL-2.0-only
#
# EcoNet ethernet drivers
#

obj-$(CONFIG_NET_ECONET_EN751221_ETH) += en751221-eth.o
en751221-eth-y := econet_eth.o econet_port.o econet_ppe.o econet_qdma.o
en751221-eth-$(CONFIG_NET_ECONET_EN751221_ETH_PON) += econet_pon.o
obj-$(CONFIG_NET_ECONET_EN751221_ETH_KUNIT_TEST) += econet_pon_test.o \
						    econet_ppe_flow_test.o \
						    econet_ppe_pppoe_test.o \
						    econet_ppe_test.o \
						    econet_qdma_test.o

obj-$(CONFIG_NET_ECONET_EN751221_GPON) += en751221-gpon.o
en751221-gpon-y := econet_gpon.o econet_gpon_gtc.o econet_gpon_hw.o \
		   econet_gpon_net.o econet_gpon_ploam.o econet_gpon_table.o

obj-$(CONFIG_NET_ECONET_EN751221_GPON_KUNIT_TEST) += econet_gpon_hw_test.o \
						     econet_gpon_ploam_test.o \
						     econet_gpon_table_test.o
