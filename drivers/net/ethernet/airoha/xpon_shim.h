/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _XPON_SHIM_H
#define _XPON_SHIM_H

#include <linux/types.h>
#include <linux/module.h>
#include <linux/netdevice.h>

enum airoha_xpon_mode {
	AIROHA_XPON_MODE_GPON,
	AIROHA_XPON_MODE_EPON,
	AIROHA_XPON_MODE_XGSPON,
};

struct airoha_xpon_oam_handler {
	bool (*rx)(void *priv, struct sk_buff *skb, u8 channel,
		   u16 gem_port_id, u32 flags);
	void *priv;
};

/**
 * struct airoha_xpon_link_ops - xPON netdev lifecycle notifications
 * @start: notify the provider that the data netdev has been opened
 * @stop: notify the provider that the data netdev is being closed
 *
 * These callbacks control netdev-facing state only. Protocol control planes
 * such as OMCI acquire the shared GDM2/QDMA transport separately.
 */
struct airoha_xpon_link_ops {
	int (*start)(void *priv);
	void (*stop)(void *priv);
	/* EcoNet routes the GPON/EPON MAC interrupt through
	 * QDMA1 instead of exposing a dedicated platform IRQ.  Providers that
	 * need that path publish the hard-IRQ callback here.
	 */
	void (*mac_irq)(void *priv);
};

/**
 * struct airoha_xpon_link_state - xPON link state exposed by GDM2
 * @mode: active xPON protocol
 * @valid: true after the provider has published its first state
 * @link: true when the protocol is operational
 * @speed: ethtool-compatible nominal downstream speed
 * @duplex: ethtool duplex mode
 * @autoneg: ethtool autonegotiation mode
 * @port: ethtool port type
 * @rx_line_rate_bps: exact downstream line rate in bits per second
 * @tx_line_rate_bps: exact upstream line rate in bits per second
 *
 * GPON has asymmetric line rates, while ethtool exposes a single speed.
 * Keep the exact rates in the provider snapshot and use @speed for the
 * conventional netdev representation.
 */
struct airoha_xpon_link_state {
	enum airoha_xpon_mode mode;
	bool valid;
	bool link;
	u32 speed;
	u8 duplex;
	u8 autoneg;
	u8 port;
	u64 rx_line_rate_bps;
	u64 tx_line_rate_bps;
};

struct airoha_xpon_service_cfg {
	u32 cookie;
	u16 gem_port_id;
	u16 vlan_id;
	u8 tcont;
	u8 queue;
	u8 pcp;
	bool vlan_valid;
	bool pcp_valid;
	bool default_service;
	bool valid;
};

struct airoha_xpon_tx_info {
	u16 gem_port_id;
	u8 tcont;
	u8 queue;
	bool oam;
};

struct xpon_shim {
	struct net_device *gdm_dev;
};

struct xpon_shim *xpon_shim_create(struct net_device *gdm_dev);
void xpon_shim_destroy(struct xpon_shim *shim);

int airoha_eth_register_xpon_oam(struct xpon_shim *netdev,
				 struct airoha_xpon_oam_handler *handler);

void airoha_eth_unregister_xpon_oam(struct xpon_shim *netdev,
				    struct airoha_xpon_oam_handler *handler);

int airoha_eth_register_xpon(struct xpon_shim *netdev,
			     enum airoha_xpon_mode mode,
			     const struct airoha_xpon_link_ops *link_ops,
			     void *priv);

void airoha_eth_unregister_xpon(struct xpon_shim *netdev,
				const struct airoha_xpon_link_ops *link_ops,
				void *priv);

void airoha_eth_xpon_control_stop(struct xpon_shim *netdev);

int airoha_eth_set_xpon_tcont_channel(struct xpon_shim *netdev,
				      unsigned int channel, bool enable);

void airoha_eth_xpon_dump_oam_rx_state(struct xpon_shim *netdev);

int airoha_eth_set_xpon_mode(struct xpon_shim *netdev,
			     enum airoha_xpon_mode mode);

bool airoha_eth_xpon_del_service(struct xpon_shim *netdev, u32 cookie,
				 u16 *gem_port_id);

void airoha_eth_xpon_flush_services(struct xpon_shim *netdev);

int airoha_eth_xmit_xpon_oam(struct xpon_shim *netdev, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id);

void airoha_eth_xpon_update_link(struct xpon_shim *netdev,
				 const struct airoha_xpon_link_state *state);

void airoha_eth_xpon_retire_all(struct xpon_shim *netdev);

bool airoha_eth_xpon_has_gem_service(struct xpon_shim *netdev, u16 gem_port_id);

int airoha_eth_set_xpon_datapath(struct xpon_shim *netdev,
				 enum airoha_xpon_mode mode, bool enable);

int airoha_eth_xpon_add_service(struct xpon_shim *netdev,
				const struct airoha_xpon_service_cfg *cfg);

int airoha_eth_xpon_control_start(struct xpon_shim *netdev);

int airoha_eth_xpon_retire_channel(struct xpon_shim *netdev,
				   unsigned int channel);

int econet_xpon_get_tx_info(struct xpon_shim *shim, bool vlan_valid,
			    u16 vlan_id, bool pcp_valid, u8 pcp,
			    struct airoha_xpon_tx_info *info);

#endif
