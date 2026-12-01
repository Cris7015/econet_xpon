ccflags-y += -I$(src)/include -I$(src)/econet_eth

KBUILD_EXTRA_SYMBOLS += $(src)/econet_eth/econet-eth.symvers

obj-m += econet-xpon.o xpon-omci.o xpon.o

econet-xpon-y := drivers/net/ethernet/airoha/airoha_xpon.o \
	drivers/net/ethernet/airoha/airoha_ploam.o \
	drivers/net/ethernet/airoha/airoha_gpon_omci.o \
	drivers/net/ethernet/airoha/xpon_shim.o

xpon-omci-y := net/xpon/omci/core.o \
	net/xpon/omci/me.o \
	net/xpon/omci/agent.o \
	net/xpon/omci/wire.o \
	net/xpon/omci/identity.o \
	net/xpon/omci/profiles.o \
	net/xpon/omci/sysfs.o

## OAM has no module metadata so link it into OMCI module.
xpon-omci-y += net/xpon/oam/core.o net/xpon/oam/sysfs.o net/xpon/oam/wire.o

xpon-y := net/xpon/core.o net/xpon/sysfs.o net/xpon/leds.o net/xpon/genl.o
