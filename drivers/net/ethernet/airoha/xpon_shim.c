// SPDX-License-Identifier: GPL-2.0-only
#include <linux/netdev.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/if_vlan.h>

#include <econet_eth.h>

#include "xpon_shim.h"
#include "airoha_eth.h"
#include "airoha_regs.h"

struct xpon_shim_pvt {
	struct xpon_shim pub;

	struct en75_eth_hook hook;

	struct airoha_xpon_oam_handler __rcu *xpon_oam;
	atomic64_t xpon_oam_rx_packets;
	atomic64_t xpon_oam_rx_bytes;
	atomic64_t xpon_oam_rx_delivered;
	atomic64_t xpon_oam_rx_dropped;
	atomic64_t xpon_oam_rx_no_handler;

	/* Serializes xPON registration, netdev notifications and control-plane IO. */
	struct mutex xpon_lock;
	const struct airoha_xpon_link_ops *xpon_ops;
	void *xpon_priv;
	enum airoha_xpon_mode xpon_mode;
	/* WAN transmits refused while the GDM2 channels are retired */
	bool xpon_tx_stopped;
	bool xpon_started;
	bool xpon_control_started;
	/* Protects the xPON state consumed by netdev and ethtool callbacks. */
	spinlock_t xpon_state_lock;
	struct airoha_xpon_link_state xpon_link;


	/* Protects GPON GEM/T-CONT service classification. */
	spinlock_t xpon_service_lock;
	struct airoha_xpon_service_cfg
		xpon_services[AIROHA_XPON_MAX_SERVICES];
	u32 xpon_service_cookies[AIROHA_XPON_MAX_SERVICES]
				 [AIROHA_XPON_SVC_MAX_COOKIES];
	u8 xpon_service_ncookies[AIROHA_XPON_MAX_SERVICES];
};

struct xpon_shim *xpon_shim_create(struct net_device *gdm_dev)
{
	struct xpon_shim_pvt *priv;

	if (!gdm_dev)
		return ERR_PTR(-EINVAL);

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return ERR_PTR(-ENOMEM);

	priv->pub.gdm_dev = gdm_dev;

	atomic64_set(&priv->xpon_oam_rx_packets, 0);
	atomic64_set(&priv->xpon_oam_rx_bytes, 0);
	atomic64_set(&priv->xpon_oam_rx_delivered, 0);
	atomic64_set(&priv->xpon_oam_rx_dropped, 0);
	atomic64_set(&priv->xpon_oam_rx_no_handler, 0);

	mutex_init(&priv->xpon_lock);
	spin_lock_init(&priv->xpon_state_lock);
	spin_lock_init(&priv->xpon_service_lock);

	priv->xpon_mode = AIROHA_XPON_MODE_GPON;

	return &priv->pub;
}

static struct xpon_shim_pvt *xpon_shim_pvt(struct xpon_shim *shim)
{
	return (struct xpon_shim_pvt *) shim;
}

void xpon_shim_destroy(struct xpon_shim *shim)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	WARN_ON_ONCE(rcu_access_pointer(port->xpon_oam));

	kfree(port);
}

int airoha_eth_set_xpon_mode(struct xpon_shim *shim,
			     enum airoha_xpon_mode mode)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	WRITE_ONCE(port->xpon_mode, mode);
	return 0;
}

int airoha_eth_set_xpon_datapath(struct xpon_shim *netdev,
				 enum airoha_xpon_mode mode, bool enable)
{
	return 0;
}

int airoha_eth_set_xpon_tcont_channel(struct xpon_shim *netdev,
				      unsigned int channel, bool enable)
{
	return 0;
}

static int airoha_gdm_xpon_start(struct xpon_shim_pvt *dev)
{
	int ret = 0;

	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_ops && !dev->xpon_started) {
		ret = dev->xpon_ops->start(dev->xpon_priv);
		if (!ret)
			dev->xpon_started = true;
	}
	mutex_unlock(&dev->xpon_lock);

	return ret;
}

static int econet_xpon_lookup_service(struct xpon_shim_pvt *pvt,
				      bool vlan_valid, u16 vlan_id,
				      bool pcp_valid, u8 pcp,
				      struct airoha_xpon_tx_info *info)
{
	const struct airoha_xpon_service_cfg *fallback = NULL;
	int i;

	spin_lock_bh(&pvt->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		const struct airoha_xpon_service_cfg *service;

		service = &pvt->xpon_services[i];
		if (!service->valid)
			continue;
		if (service->default_service)
			fallback = service;
		if (!service->vlan_valid && !service->pcp_valid)
			continue;
		if (service->vlan_valid &&
		    (!vlan_valid || service->vlan_id != vlan_id))
			continue;
		if (service->pcp_valid &&
		    (!pcp_valid || service->pcp != pcp))
			continue;
		fallback = service;
		break;
	}

	if (fallback) {
		info->gem_port_id = fallback->gem_port_id;
		info->tcont = fallback->tcont;
		info->queue = fallback->queue;
		info->oam = false;
	}
	spin_unlock_bh(&pvt->xpon_service_lock);

	return fallback ? 0 : -ENOENT;
}

static int econet_xpon_classify(struct xpon_shim_pvt *port,
				struct sk_buff *skb,
				struct airoha_xpon_tx_info *info)
{
	struct vlan_ethhdr vlan_hdr_buf;
	const struct vlan_ethhdr *vlan_hdr;
	u16 vlan_id = 0;
	u8 pcp = 0;
	bool vlan_valid;

	vlan_valid = skb_vlan_tag_present(skb);
	if (vlan_valid) {
		u16 tci = skb_vlan_tag_get(skb);

		vlan_id = tci & VLAN_VID_MASK;
		pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	} else {
		vlan_hdr = skb_header_pointer(skb, 0, sizeof(vlan_hdr_buf),
					      &vlan_hdr_buf);
		if (vlan_hdr && eth_type_vlan(vlan_hdr->h_vlan_proto)) {
			u16 tci = ntohs(vlan_hdr->h_vlan_TCI);

			vlan_id = tci & VLAN_VID_MASK;
			pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
			vlan_valid = true;
		}
	}

	/*
	 * An untagged frame still carries a priority: it is the default of
	 * zero, and the 802.1p mapper an OLT provisions has an entry for it.
	 * Treating such a frame as having no priority at all leaves it
	 * matching no service on an OLT that expresses its whole service graph
	 * through that mapper, and it is then dropped before ever reaching the
	 * hardware.
	 */
	return econet_xpon_lookup_service(port, vlan_valid, vlan_id,
					  true, pcp, info);
}

/**
* rx_hook - called on incoming packet from network
*
* After receiving this callback, call eth_type_trans() then napi_gro_receive()
* to handle the packet or call dev_kfree_skb() to drop it.
* @priv: User data
* @skb: The packet
* @msg: The packet descriptor
* @napi: The NAPI structure for continuing receive
*/
static void econet_rx_hook(void *priv, struct sk_buff *skb,
			   union desc_msg *msg, struct napi_struct *napi)
{
	struct airoha_xpon_oam_handler *handler;
	struct xpon_shim_pvt *port = priv;
	u32 raw0 = READ_ONCE(msg->raw[0]);
	bool consumed = false;
	u16 gem_port_id;
	u32 flags = 0;
	u32 skb_len;
	u8 channel;
	
	if (!(raw0 & ERX_XPON_OAM)) {
		skb->protocol = eth_type_trans(skb, port->pub.gdm_dev);
		napi_gro_receive(napi, skb);
		return;
	}

	if (WARN_ON_ONCE(!port->xpon_ops || !port->xpon_priv))
		return;

	gem_port_id = FIELD_GET(ERX_XPON_GEM_MASK, raw0);
	channel = FIELD_GET(ERX_XPON_CHANNEL_MASK, raw0);
	if (raw0 & ERX_XPON_CRC_ERROR)
		flags |= AIROHA_XPON_OAM_RX_F_CRC_ERROR;

	skb_len = skb->len;
	atomic64_inc(&port->xpon_oam_rx_packets);
	atomic64_add(skb_len, &port->xpon_oam_rx_bytes);

	rcu_read_lock();
	handler = rcu_dereference(port->xpon_oam);
	if (handler && handler->rx)
		consumed = handler->rx(handler->priv, skb, channel, gem_port_id, flags);
	else
		atomic64_inc(&port->xpon_oam_rx_no_handler);
	rcu_read_unlock();

	if (consumed) {
		atomic64_inc(&port->xpon_oam_rx_delivered);
	} else {
		atomic64_inc(&port->xpon_oam_rx_dropped);
		dev_kfree_skb_any(skb);
	}

	netdev_dbg(port->pub.gdm_dev,
		   "EcoNet xPON OAM RX: len=%u msg0=%#010x channel=%u gem=%u crc=%u runt=%u long=%u consumed=%u\n",
		   skb_len, raw0, channel, gem_port_id,
		   !!(raw0 & ERX_XPON_CRC_ERROR),
		   !!(raw0 & ERX_XPON_RUNT),
		   !!(raw0 & ERX_XPON_LONG), consumed);
}

/**
* tx_hook - called when a packet is being sent from Linux
*
* After receiving this callback, call en75_qdma_xmit() to send the
* packet.
* @priv: User data
* @skb: The packet
* @qdma: The QDMA structure for continuing send
* @returns: Negative error code to drop packet, or else result of
*	     en75_qdma_xmit()
*/
static int econet_tx_hook(void *priv, struct sk_buff *skb, union desc_msg *msg,
			  struct en75_qdma *qdma)
{
	struct airoha_xpon_tx_info xpon_info = {0};
	struct xpon_shim_pvt *port = priv;
	int ret;

	if (READ_ONCE(port->xpon_tx_stopped))
		return -EINVAL;

	switch (READ_ONCE(port->xpon_mode)) {
	case AIROHA_XPON_MODE_GPON:
		ret = econet_xpon_classify(port, skb, &xpon_info);
		if (ret)
			return ret;

		if (!xpon_info.oam && skb->len < ETH_ZLEN)
			ret = skb_put_padto(skb, ETH_ZLEN);

		if (ret)
			return -EINVAL;

		break;
	case AIROHA_XPON_MODE_EPON:
		/* Initial EPON support uses LLID/channel 0. Multi-LLID
		 * classification can be layered on the service API later; the
		 * important part here is to emit a PWAN descriptor instead of
		 * an Ethernet/MT7530 special-tag descriptor.
		 */
		break;
	default:
		return -EINVAL;
	}

	set_etx_channel(&msg->etx, xpon_info.tcont);
	set_etx_xpon_gem(&msg->etx, xpon_info.gem_port_id);

	return en75_qdma_xmit(qdma, skb, msg, 0);
}

/**
* irq - called upon PON subsystem interrupt
*
* @priv: User data
* @ips: One of IPS_GPON_INT, IPS_EPON_INT or IPS_XPON_INT
*/
static void econet_irq_hook(void *priv, int ips)
{
	struct xpon_shim_pvt *port = priv;

	if (WARN_ON_ONCE(!port->xpon_ops || !port->xpon_priv))
		return;

	port->xpon_ops->mac_irq(port->xpon_priv);
}

static const struct en75_eth_hook_ops eth_hook_ops = {
	.rx_hook	= econet_rx_hook,
	.tx_hook	= econet_tx_hook,
	.irq		= econet_irq_hook,
};

int airoha_eth_register_xpon(struct xpon_shim *shim,
			     enum airoha_xpon_mode mode,
			     const struct airoha_xpon_link_ops *ops,
			     void *priv)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	struct en75_qdma *qdma;
	unsigned long flags;
	int ret = 0;

	if (!ops || !ops->start || !ops->stop || !ops->mac_irq)
		return -EINVAL;

	qdma = en75_gdm_qdma(shim->gdm_dev);
	if (WARN_ON_ONCE(!qdma))
		return -EINVAL;

	mutex_lock(&port->xpon_lock);
	if (port->xpon_ops) {
		ret = -EBUSY;
		goto out_unlock;
	}

	port->xpon_ops = ops;
	port->xpon_priv = priv;
	port->xpon_mode = mode;
	spin_lock_irqsave(&port->xpon_state_lock, flags);
	memset(&port->xpon_link, 0, sizeof(port->xpon_link));
	port->xpon_link.mode = mode;
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);
	netif_carrier_off(shim->gdm_dev);

	port->hook.ops = &eth_hook_ops;
	port->hook.priv = port;

	en75_qdma_set_hook(qdma, &port->hook);

	rtnl_lock();
	ret = netif_set_real_num_queues(shim->gdm_dev, ECONET_NUM_QUEUES,
					ECONET_NUM_QUEUES);
	rtnl_unlock();

	if (ret)
		goto out_unlock;

out_unlock:
	mutex_unlock(&port->xpon_lock);
	if (ret)
		return ret;

	return airoha_gdm_xpon_start(port);
}

static void airoha_gdm_xpon_stop(struct xpon_shim_pvt *dev)
{
	mutex_lock(&dev->xpon_lock);
	if (dev->xpon_ops && dev->xpon_started) {
		dev->xpon_started = false;
		dev->xpon_ops->stop(dev->xpon_priv);
	}
	mutex_unlock(&dev->xpon_lock);
}

void airoha_eth_unregister_xpon(struct xpon_shim *shim,
				const struct airoha_xpon_link_ops *ops,
				void *priv)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	unsigned long flags;

	if (READ_ONCE(port->xpon_ops) != ops || READ_ONCE(port->xpon_priv) != priv)
		return;

	airoha_gdm_xpon_stop(port);

	mutex_lock(&port->xpon_lock);
	if (port->xpon_ops == ops && port->xpon_priv == priv) {
		port->xpon_ops = NULL;
		port->xpon_priv = NULL;
	}
	mutex_unlock(&port->xpon_lock);

	spin_lock_irqsave(&port->xpon_state_lock, flags);
	memset(&port->xpon_link, 0, sizeof(port->xpon_link));
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);
}

static void airoha_eth_xpon_update_carrier_locked(
	struct xpon_shim_pvt *port)
{
	struct net_device *dev = port->pub.gdm_dev;
	unsigned long flags;
	bool has_service = false;
	bool carrier;

	/*
	 * GPON is not usable until at least one service has
	 * been provisioned.
	 */
	if (port->xpon_mode == AIROHA_XPON_MODE_GPON) {
		spin_lock_irqsave(&port->xpon_service_lock, flags);

		has_service = false;
		for (int i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
			if (port->xpon_services[i].valid) {
				has_service = true;
				break;
			}
		}

		spin_unlock_irqrestore(&port->xpon_service_lock, flags);
	} else {
		has_service = true;
	}

	carrier = port->xpon_link.valid &&
		  port->xpon_link.link &&
		  has_service &&
		  netif_running(dev);

	if (carrier)
		netif_carrier_on(dev);
	else
		netif_carrier_off(dev);
}

void airoha_eth_xpon_update_link(struct xpon_shim *shim,
				 const struct airoha_xpon_link_state *state)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	struct airoha_xpon_link_state new_state;
	unsigned long flags;

	if (!state)
		return;
	if (state->mode != READ_ONCE(port->xpon_mode))
		return;

	new_state = *state;
	new_state.valid = true;
	spin_lock_irqsave(&port->xpon_state_lock, flags);
	port->xpon_link = new_state;
	airoha_eth_xpon_update_carrier_locked(port);
	spin_unlock_irqrestore(&port->xpon_state_lock, flags);
}

int airoha_eth_xpon_control_start(struct xpon_shim *shim)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	int ret;

	mutex_lock(&port->xpon_lock);
	if (port->xpon_control_started) {
		ret = 0;
		goto out;
	}

	port->xpon_control_started = true;
	ret = 0;
out:
	mutex_unlock(&port->xpon_lock);
	return ret;
}

void airoha_eth_xpon_control_stop(struct xpon_shim *shim)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	mutex_lock(&port->xpon_lock);
	if (port->xpon_control_started) {
		port->xpon_control_started = false;
	}
	mutex_unlock(&port->xpon_lock);
}

void airoha_eth_xpon_dump_oam_rx_state(struct xpon_shim *shim)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	netdev_info(shim->gdm_dev,
		    "xPON OAM RX: packets=%lld bytes=%lld delivered=%lld dropped=%lld no-handler=%lld\n",// txchn=%#010x rxchn=%#010x hwf=%#010x\n",
		    (long long)atomic64_read(&port->xpon_oam_rx_packets),
		    (long long)atomic64_read(&port->xpon_oam_rx_bytes),
		    (long long)atomic64_read(&port->xpon_oam_rx_delivered),
		    (long long)atomic64_read(&port->xpon_oam_rx_dropped),
		    (long long)atomic64_read(&port->xpon_oam_rx_no_handler));
}

int airoha_eth_register_xpon_oam(struct xpon_shim *shim,
				 struct airoha_xpon_oam_handler *handler)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	if (!handler || !handler->rx)
		return -EINVAL;

	if (rcu_access_pointer(port->xpon_oam))
		return -EBUSY;

	rcu_assign_pointer(port->xpon_oam, handler);
	return 0;
}

void airoha_eth_unregister_xpon_oam(struct xpon_shim *shim,
				    struct airoha_xpon_oam_handler *handler)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);

	if (rcu_access_pointer(port->xpon_oam) != handler)
		return;

	RCU_INIT_POINTER(port->xpon_oam, NULL);
	synchronize_rcu();
}

int airoha_eth_xmit_xpon_oam(struct xpon_shim *shim, struct sk_buff *skb,
			     u8 channel, u16 gem_port_id)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	union desc_msg msg = {};
	struct en75_qdma *qdma;
	int skb_len = skb->len;
	int ret;

	if (!skb || gem_port_id > FIELD_MAX(ETX_XPON_GEM_MASK) ||
	    !READ_ONCE(port->xpon_control_started))
		return -EINVAL;
	if (READ_ONCE(port->xpon_tx_stopped))
		return -ENETDOWN;
	if (skb_linearize(skb))
		return -ENOMEM;

	qdma = en75_gdm_qdma(shim->gdm_dev);

	set_etx_queue(&msg.etx, 0);
	set_etx_channel(&msg.etx, channel);
	set_etx_oam(&msg.etx, true);
	set_etx_xpon_gem(&msg.etx, gem_port_id);
	set_etx_fport(&msg.etx, ETX_FPORT_GDM2);

	skb->dev = shim->gdm_dev;
	skb_set_queue_mapping(skb, 0);

	ret = en75_qdma_xmit(qdma, skb, &msg, 0);

	netdev_dbg(port->pub.gdm_dev,
		   "EcoNet xPON OAM TX: len=%u channel=%u gem=%u\n",
		   skb_len, channel, gem_port_id);

	return ret < 0 ? ret : 0;
}

bool airoha_eth_xpon_has_gem_service(struct xpon_shim *shim, u16 gem_port_id)
{
	struct xpon_shim_pvt *pvt = xpon_shim_pvt(shim);
	bool found = false;
	int i;

	if (!pvt)
		return false;

	spin_lock_bh(&pvt->xpon_service_lock);
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++)
		if (pvt->xpon_services[i].valid &&
		    pvt->xpon_services[i].gem_port_id == gem_port_id) {
			found = true;
			break;
		}
	spin_unlock_bh(&pvt->xpon_service_lock);

	return found;
}

/* Slot currently referenced by @cookie, or -1. Caller holds the lock. */
static int econet_xpon_find_cookie(struct xpon_shim_pvt *port, u32 cookie)
{
	int i, j;

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (!port->xpon_services[i].valid)
			continue;
		for (j = 0; j < port->xpon_service_ncookies[i]; j++)
			if (port->xpon_service_cookies[i][j] == cookie)
				return i;
	}
	return -1;
}

/*
 * Drop @cookie from whichever rule holds it, freeing the slot once no cookie
 * references it any more.  Caller holds the lock.
 */
static void econet_xpon_forget_cookie(struct xpon_shim_pvt *port, u32 cookie)
{
	int i, j;

	i = econet_xpon_find_cookie(port, cookie);
	if (i < 0)
		return;
	for (j = 0; j < port->xpon_service_ncookies[i]; j++) {
		if (port->xpon_service_cookies[i][j] != cookie)
			continue;
		port->xpon_service_ncookies[i]--;
		port->xpon_service_cookies[i][j] =
			port->xpon_service_cookies[i][port->xpon_service_ncookies[i]];
		break;
	}
	if (!port->xpon_service_ncookies[i])
		memset(&port->xpon_services[i], 0,
		       sizeof(port->xpon_services[i]));
}

bool airoha_eth_xpon_del_service(struct xpon_shim *shim, u32 cookie,
				 u16 *gem_port_id)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	bool found = false;
	int i;

	if (!port)
		return false;

	spin_lock_bh(&port->xpon_service_lock);
	i = econet_xpon_find_cookie(port, cookie);
	if (i >= 0) {
		if (gem_port_id)
			*gem_port_id = port->xpon_services[i].gem_port_id;
		/* Frees the slot only when this was the last cookie on it. */
		econet_xpon_forget_cookie(port, cookie);
		found = true;
	}
	spin_unlock_bh(&port->xpon_service_lock);

	return found;
}

/* Same rule from the classifier's point of view?  The cookie is not part of it. */
static bool econet_xpon_rule_eq(const struct airoha_xpon_service_cfg *a,
				const struct airoha_xpon_service_cfg *b)
{
	return a->gem_port_id == b->gem_port_id && a->tcont == b->tcont &&
	       a->queue == b->queue &&
	       a->vlan_valid == b->vlan_valid && a->vlan_id == b->vlan_id &&
	       a->pcp_valid == b->pcp_valid && a->pcp == b->pcp &&
	       a->default_service == b->default_service;
}

int airoha_eth_xpon_add_service(struct xpon_shim *shim,
				const struct airoha_xpon_service_cfg *cfg)
{
	struct xpon_shim_pvt *port = xpon_shim_pvt(shim);
	int empty = -1, i;

	if (!port)
		return -EINVAL;

	if (!cfg || cfg->gem_port_id > FIELD_MAX(ETX_XPON_GEM_MASK) ||
	    cfg->tcont >= 32 || cfg->queue >= ECONET_NUM_QUEUES)
		return -EINVAL;

	spin_lock_bh(&port->xpon_service_lock);

	/* A cookie may come back with a changed rule: detach it first. */
	econet_xpon_forget_cookie(port, cfg->cookie);

	/*
	 * Share the slot when the very same rule is already installed.  Without
	 * this the table fills with duplicates -- the OMCI agent stages one
	 * service per UNI, so on a 4-LAN ONT every rule lands four or five
	 * times and a real provisioning run exhausts all 256 slots (measured on
	 * a Movistar AR line: 115 entries on GEM 257 alone, three of them byte
	 * identical apart from the cookie), making the last services fail with
	 * -ENOSPC.  Fewer entries also shortens the TX classifier scan.
	 */
	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (!port->xpon_services[i].valid ||
		    !econet_xpon_rule_eq(&port->xpon_services[i], cfg) ||
		    port->xpon_service_ncookies[i] >= AIROHA_XPON_SVC_MAX_COOKIES)
			continue;
		port->xpon_service_cookies[i][port->xpon_service_ncookies[i]++] =
			cfg->cookie;
		spin_unlock_bh(&port->xpon_service_lock);
		return 0;
	}

	for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++) {
		if (!port->xpon_services[i].valid) {
			empty = i;
			break;
		}
	}
	if (empty < 0) {
		spin_unlock_bh(&port->xpon_service_lock);
		return -ENOSPC;
	}
	if (cfg->default_service)
		for (i = 0; i < AIROHA_XPON_MAX_SERVICES; i++)
			port->xpon_services[i].default_service = false;
	port->xpon_services[empty] = *cfg;
	port->xpon_services[empty].valid = true;
	port->xpon_service_cookies[empty][0] = cfg->cookie;
	port->xpon_service_ncookies[empty] = 1;
	spin_unlock_bh(&port->xpon_service_lock);

	return 0;
}

void airoha_eth_xpon_flush_services(struct xpon_shim *shim)
{
	struct xpon_shim_pvt *pvt = xpon_shim_pvt(shim);

	if (!pvt)
		return;

	spin_lock_bh(&pvt->xpon_service_lock);
	memset(pvt->xpon_services, 0, sizeof(pvt->xpon_services));
	memset(pvt->xpon_service_cookies, 0, sizeof(pvt->xpon_service_cookies));
	memset(pvt->xpon_service_ncookies, 0, sizeof(pvt->xpon_service_ncookies));
	spin_unlock_bh(&pvt->xpon_service_lock);
}

int econet_xpon_get_tx_info(struct xpon_shim *shim, bool vlan_valid,
			    u16 vlan_id, bool pcp_valid, u8 pcp,
			    struct airoha_xpon_tx_info *info)
{
	struct xpon_shim_pvt *pvt = xpon_shim_pvt(shim);

	if (!info)
		return -EINVAL;

	return econet_xpon_lookup_service(pvt, vlan_valid, vlan_id,
					  pcp_valid, pcp, info);
}


void airoha_eth_xpon_retire_all(struct xpon_shim *shim)
{
	netdev_info(shim->gdm_dev, "Retire all channels\n");
}

int airoha_eth_xpon_retire_channel(struct xpon_shim *shim,
				   unsigned int channel)
{
	netdev_info(shim->gdm_dev, "Retire channel %d\n", channel);
	return 0;
}
