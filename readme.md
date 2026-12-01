# EcoNet xPON Driver

This is a GPON (and in the future, EPON) driver based on
[the work of Matheus Sampaio Queiroga](https://github.com/Sirherobrine23/openwrt/tree/03f3dd1ba80109aabcfcc9eec3e95192be64c2f0).
This implementation is customized to function as an independent module rather
than as a set of kernel patches. It is also de-coupled from the ethernet driver
via a simple RX + TX hook interface.

## Current status
* Intermediate commit, exact copy of files from 03f3dd1ba80109aabcfcc9eec3e95192be64c2f0.
* Builds and fails with modpost errors from missing symbols.
