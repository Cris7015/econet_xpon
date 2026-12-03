# EcoNet xPON Driver

This is a GPON (and in the future, EPON) driver based on
[the work of Matheus Sampaio Queiroga and others](https://github.com/Sirherobrine23/openwrt/tree/03f3dd1ba80109aabcfcc9eec3e95192be64c2f0).
This implementation is customized to function as an independent module rather
than as a set of kernel patches. It is also de-coupled from the ethernet driver
via a simple RX + TX hook interface.

## Current status
* Working GPON demonstrated
* Sessions setup and tear down with `ifconfig up` and `ifconfig down`
* Network device shows `DOWN` until OLT (upstream) provides internet OMCI service (TCont / GEM port)
* Stats record correctly (though inflated by otherwise invisible OMCI packets)

## Tested GPON OLTs
* [Ainopol ZH-VOLT32](https://fr.aliexpress.com/item/1005010368639465.html) SFP OLT (Ethertype `0x88B6` / Magic `0xb958d63a`)

## TODO
* EPON support (?)
* Possible to auto-detect whether upstream signal is GPON or EPON ?

## Usage

For this to work, you will need an xPON PHY driver (`xpon_phy`) as well as an "optical frontend"
driver. This driver controls the PHY and in turn the PHY controls the optical frontend using an i2c
interface (similar to a SFP module). You will also need an ethernet driver
([econet_eth](https://github.com/cjdelisle/econet_eth)) and the 2nd port (`gmac1`) is connected to
this subsystem, so this driver takes control of it.

The `airoha,scu` is an instance of `econet,en751221-scu` which is needed in order to access some
global registers to the device which control GPON and EPON setup.

```c
	xpon: xmac@1fb60000 {
		compatible = "econet,en751221-xpon";

		reg = <0x1fb60000 0x10000>,
			<0x1fa2ff24 0x4>;
		reg-names = "mac", "tx-off";

		interrupt-parent = <&intc>;
		interrupts = <18>;
		interrupt-names = "dying-gasp";

		resets = <&scuclk EN751221_XPON_MAC_RST>;
		reset-names = "mac";

		phys = <&xpon_phy>;
		phy-names = "xpon";

		ethernet = <&gmac1>;
		airoha,scu = <&scuclk>;

		status = "disabled";
	};
```
