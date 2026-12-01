# EcoNet xPON Driver

This is a GPON (and in the future, EPON) driver based on
[the work of Matheus Sampaio Queiroga](https://github.com/Sirherobrine23/openwrt/tree/03f3dd1ba80109aabcfcc9eec3e95192be64c2f0).
This implementation is customized to function as an independent module rather
than as a set of kernel patches. It is also de-coupled from the ethernet driver
via a simple RX + TX hook interface.

## Current status
* Working GPON demonstrated, but eth1 must be enabled before connection completes

## Tested GPON OLTs
* [Ainopol ZH-VOLT32](https://fr.aliexpress.com/item/1005010368639465.html) SFP OLT (Ethertype `0x88B6` / Magic `0xb958d63a`)
