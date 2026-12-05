// SPDX-License-Identifier: GPL-2.0-only
/*
 * EcoNet EN751221 has 2 GDM ports, one for LAN and one for WAN.
 * Each port has it's own registers and MAC address, and it's own
 * net_device instance.
 */

#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <linux/netdevice.h>
#include <net/dsa.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/of_net.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "econet_eth_pvt.h"
#include "econet_ppe.h"
#include "gdm_regs.h"
#include "qdma_desc.h"

struct en75_hw_stats {
	/* protect concurrent hw_stats accesses */
	spinlock_t lock;
	struct u64_stats_sync syncp;

	/* EN751221 gdm1 has only limited stats, gdm1 has all */
	bool g2_stats;

	/* get_stats64 */
	u64 rx_ok_pkts;
	u64 tx_ok_pkts;
	u64 rx_ok_bytes;
	u64 tx_ok_bytes;
	u64 rx_errors;
	u64 rx_drops;
	u64 tx_drops;
	u64 rx_over_errors;

	/* get_stats64 (requires gdm2 extended stats) */
	u64 rx_crc_error;
	u64 rx_multicast;

	/* ethtool stats (all requires gdm2 extended stats) */
	u64 tx_broadcast;
	u64 tx_multicast;
	u64 tx_len[7];
	u64 rx_broadcast;
	u64 rx_fragment;
	u64 rx_jabber;
	u64 rx_len[7];
};

 struct en75_gdm_port {
	struct net_device *dev;

	struct gdm __iomem *regs;

	/* Protects accesses to hardware regs */
	spinlock_t reg_lock;

	/* PPE engine for flow-table offload; NULL if offload is off. */
	struct en75_ppe *ppe;
	struct list_head tc_block_cb_list;

	struct en75_hw_stats stats;

	// DECLARE_BITMAP(qos_sq_bmap, AIROHA_NUM_QOS_CHANNELS);

	/* qos stats counters */
	u64 cpu_tx_packets;
	u64 fwd_tx_packets;

	// struct metadata_dst *dsa_meta[AIROHA_MAX_DSA_PORTS];

	struct en75_qdma *qdma;

	struct en75_eth *eth;

	enum etx_fport fport;

	int qid;
};

static void en75_set_macaddr(struct en75_gdm_port *port, const u8 *addr)
{
	struct gdm_mymac_msb msb;
	struct gdm_mymac_lsb lsb;

	scoped_guard(spinlock, &port->reg_lock) {
		msb = en75_rreg(&port->regs->mymac_msb);
		lsb = en75_rreg(&port->regs->mymac_lsb);
		set_gdm_mymac_msb_a(&msb, addr[0]);
		set_gdm_mymac_msb_b(&msb, addr[1]);
		set_gdm_mymac_lsb_c(&lsb, addr[2]);
		set_gdm_mymac_lsb_d(&lsb, addr[3]);
		set_gdm_mymac_lsb_e(&lsb, addr[4]);
		set_gdm_mymac_lsb_f(&lsb, addr[5]);
		en75_wreg(lsb, &port->regs->mymac_lsb);
		en75_wreg(msb, &port->regs->mymac_msb);
	}

	en75_port_set_macaddr(port->eth, port->fport, addr);
}

static int en75_dev_set_macaddr(struct net_device *dev, void *p)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	int err;

	err = eth_mac_addr(dev, p);
	if (err)
		return err;

	en75_set_macaddr(port, dev->dev_addr);

	return 0;
}

#define EN75_GDM1_LONG_LEN	1700
#define EN75_GDM_STAG_EN	BIT(24)
#define EN75_GDM_UNTAG_EN	BIT(25)

static u16 en75_gdm_oversize_len(struct en75_gdm_port *port, int mtu)
{
	u16 len = ETH_HLEN + mtu + ETH_FCS_LEN;

	if (port->fport == ETX_FPORT_GDM1)
		len = max_t(u16, len, EN75_GDM1_LONG_LEN);

	return len;
}

static void en75_set_gdm_port_fwd_cfg(struct en75_gdm_port *port,
				      enum etx_fport val)
{
	struct fwd_cfg fc;

	guard(spinlock)(&port->reg_lock);
	fc = en75_rreg(&port->regs->fwd_cfg);
	set_gdm_fwd_cfg_mymac_fport(&fc, val);
	set_gdm_fwd_cfg_mcast_fport(&fc, val);
	set_gdm_fwd_cfg_bcast_fport(&fc, val);
	set_gdm_fwd_cfg_default_fport(&fc, val);
	/*
	 * Bit 25 is GDM_UNTAG_EN on EN751221/EN7528 (not drop_oversize);
	 * leaving it set strips 802.1Q VLAN tags on RX.
	 */
	fc.word &= ~EN75_GDM_UNTAG_EN;
	en75_wreg(fc, &port->regs->fwd_cfg);
}

/*
 * Route routed/NAT traffic to the PPE for hardware offload. Until flows are
 * bound the PPE misses every packet and punts it to the CPU, so behaviour is
 * functionally unchanged. Called from probe once the PPE has been started.
 */
void en75_port_enable_ppe_fwd(struct net_device *dev, struct en75_ppe *ppe)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	struct fwd_cfg fc;
	u32 old;

	port->ppe = ppe;

	guard(spinlock)(&port->reg_lock);
	fc = en75_rreg(&port->regs->fwd_cfg);
	old = fc.word;
	set_gdm_fwd_cfg_mymac_fport(&fc, ETX_FPORT_PPE);
	set_gdm_fwd_cfg_default_fport(&fc, ETX_FPORT_PPE);
	en75_wreg(fc, &port->regs->fwd_cfg);

	netdev_dbg(dev, "PPE GDM fwd_cfg: old=%08x new=%08x mymac=%u bcast=%u mcast=%u default=%u\n",
		   old, fc.word, get_gdm_fwd_cfg_mymac_fport(&fc),
		   get_gdm_fwd_cfg_bcast_fport(&fc),
		   get_gdm_fwd_cfg_mcast_fport(&fc),
		   get_gdm_fwd_cfg_default_fport(&fc));
}

static int en75_dev_init(struct net_device *dev)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	enum etx_fport cpu_port;

	cpu_port = en75_qdma_cpu_port(port->qdma);

	en75_set_macaddr(port, dev->dev_addr);
	/* TODO: When the PPE is setup, we will want to route
	         evetything to that */
	en75_set_gdm_port_fwd_cfg(port, cpu_port);

	return 0;
}

static int en75_dev_open(struct net_device *dev)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	struct gdm_len_th rlt;

	netif_tx_start_all_queues(dev);

	/* TX-done completions are reported with ~3 ms latency. BQL reacts
	 * by clamping each queue's limit to a single packet, serializing
	 * TX to one packet per completion round-trip (~314 pps). Keep the
	 * per-queue floor above the TX ring capacity so the ring stays
	 * full; this takes TX from ~3.6 Mbit/s to ~92 Mbit/s. */
#ifdef CONFIG_BQL
	{
		unsigned int i;

		for (i = 0; i < dev->num_tx_queues; i++)
			netdev_get_tx_queue(dev, i)->dql.min_limit = 200000;
	}
#endif

	guard(spinlock)(&port->reg_lock);
	if (netdev_uses_dsa(dev)) {
		struct gdm_vlan gvl = en75_rreg(&port->regs->vlan);
		struct fwd_cfg fc = en75_rreg(&port->regs->fwd_cfg);

		/*
		 * Behind a DSA switch, tell the GDM that frames carry the MTK
		 * special tag (vendor macEN7512STagEnable()): without ttx the
		 * QDMA computes TX checksums at the wrong offset, and without
		 * stag_en the PPE cannot parse received DSA-tagged frames.
		 */
		fc.word &= ~EN75_GDM_UNTAG_EN;
		fc.word |= EN75_GDM_STAG_EN;
		en75_wreg(fc, &port->regs->fwd_cfg);

		set_gdm_vlan_ttx(&gvl, true);
		en75_wreg(gvl, &port->regs->vlan);
		en75_wreg(1U, &port->regs->stag_en);
		netdev_dbg(dev, "special tag: fwd_cfg %08x vlan %08x stag_en %08x\n",
			   fc.word, gvl.word, en75_rreg(&port->regs->stag_en));
	}

	rlt = en75_rreg(&port->regs->rx_len_threshold);
	set_gdm_len_th_runt_len(&rlt, 60);
	set_gdm_len_th_oversize_len(&rlt, en75_gdm_oversize_len(port, dev->mtu));
	en75_wreg(rlt, &port->regs->rx_len_threshold);

	return en75_qdma_use(port->qdma);
}

static int en75_dev_stop(struct net_device *dev)
{
	struct en75_gdm_port *port = netdev_priv(dev);

	netif_tx_disable(dev);

	return en75_qdma_unuse(port->qdma);
}

static int en75_dev_change_mtu(struct net_device *dev, int mtu)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	struct gdm_len_th rlt;

	guard(spinlock)(&port->reg_lock);
	rlt = en75_rreg(&port->regs->rx_len_threshold);
	set_gdm_len_th_oversize_len(&rlt, en75_gdm_oversize_len(port, mtu));
	en75_wreg(rlt, &port->regs->rx_len_threshold);

	WRITE_ONCE(dev->mtu, mtu);

	return 0;
}

static netdev_tx_t en75_dev_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	int qid = skb_get_queue_mapping(skb);
	union desc_msg msg = {0};

	/*
	 * EN7528's LAN arbiter routes QDMA_LAN channels 0, 5, 6, 7 (mod 8) to
	 * WDMA when WED is active and channels 1..4 to GDM1/GSW. Keep wired
	 * GDM1 CPU TX strictly on channels 1..4 on EN7528.
	 */
	if (!IS_ENABLED(CONFIG_CPU_BIG_ENDIAN) && port->fport == ETX_FPORT_GDM1)
		set_etx_channel(&msg.etx, 1 + (qid / EN75_NUM_QUEUES) % 4);
	else
		set_etx_channel(&msg.etx, qid / EN75_NUM_QUEUES);
	set_etx_queue(&msg.etx, qid % EN75_NUM_QUEUES);
	set_etx_fport(&msg.etx, port->fport);

	/*
	 * The QDMA generates IP/TCP/UDP checksums on demand (ICO/UCO/TCO).
	 * Setting all three is safe: hardware only applies the ones matching
	 * the parsed packet, matching mtk_eth_soc's TX_DMA_CHKSUM convention.
	 */
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		set_etx_ico(&msg.etx, true);
		set_etx_uco(&msg.etx, true);
		set_etx_tco(&msg.etx, true);
	}

	/* Non-linear skbs are unsupported, we shouldn't get them but
	 * if we do, we'll attempt to linearize. */
	if (skb_linearize(skb))
		goto error;

	/* QDMA/GDM does not reliably pad runt frames. A default PPPoE PADI
	 * over VLAN35 is shorter than ETH_ZLEN and is visible on the local
	 * netdev but not on the wire unless it is padded here. eth_skb_pad()
	 * frees the skb on error, so do not fall through to the common error
	 * path in that case. */
	if (eth_skb_pad(skb)) {
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	if (!en75_qdma_xmit_hooked(port->qdma, skb, &msg, 0))
		return NETDEV_TX_OK;

error:
	dev_kfree_skb_any(skb);
	dev->stats.tx_dropped++;

	return NETDEV_TX_OK;
}

static void en75_update_hw_stats(struct en75_gdm_port *port)
{
	struct gdm_counters __iomem *c = &port->regs->counters;
	struct clear_counters cc = {0};
	u32 i = 0;

	guard(spinlock)(&port->stats.lock);
	u64_stats_update_begin(&port->stats.syncp);

	port->stats.tx_ok_pkts += en75_rreg(&c->tx.tx_pkts);
	port->stats.tx_ok_bytes += en75_rreg(&c->tx.bytes);
	port->stats.tx_drops += en75_rreg(&c->tx.drops);
	if (port->stats.g2_stats) {
		port->stats.tx_broadcast += en75_rreg(&c->tx.g2.tx_bcast);
		port->stats.tx_multicast += en75_rreg(&c->tx.g2.tx_mcast);
		
		port->stats.tx_len[i] += en75_rreg(&c->tx.g2.f_less_64);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_64);

		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_65_127);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_128_255);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_256_511);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_512_1023);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_1024_1518);
		port->stats.tx_len[i++] += en75_rreg(&c->tx.g2.f_more_1518);
	}

	port->stats.rx_ok_pkts += en75_rreg(&c->rx.pkts);
	port->stats.rx_ok_bytes += en75_rreg(&c->rx.bytes);
	port->stats.rx_errors += en75_rreg(&c->rx.drops_err);
	port->stats.rx_over_errors += en75_rreg(&c->rx.drops_overflow);
	if (port->stats.g2_stats) {
		port->stats.rx_drops += en75_rreg(&c->rx.g2.edrops);
		port->stats.rx_broadcast += en75_rreg(&c->rx.g2.bcast);
		port->stats.rx_multicast += en75_rreg(&c->rx.g2.mcast);
		port->stats.rx_crc_error += en75_rreg(&c->rx.g2.ecrc);
		port->stats.rx_fragment += en75_rreg(&c->rx.g2.efrag);
		port->stats.rx_jabber += en75_rreg(&c->rx.g2.ejabber);

		i = 0;
		port->stats.rx_len[i] += en75_rreg(&c->rx.g2.f_less_64);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_64);

		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_65_127);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_128_255);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_256_511);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_512_1023);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_1024_1518);
		port->stats.rx_len[i++] += en75_rreg(&c->rx.g2.f_more_1518);
	} else {
		port->stats.rx_drops += en75_rreg(&c->rx.drops_err);
		port->stats.rx_drops += en75_rreg(&c->rx.drops_fc);
		port->stats.rx_drops += en75_rreg(&c->rx.drops_rc);
		port->stats.rx_drops += en75_rreg(&c->rx.drops_overflow);
	}

	set_gdm_cl_cnt_rx(&cc, true);
	set_gdm_cl_cnt_tx(&cc, true);
	en75_wreg(cc, &port->regs->clear_counters);

	u64_stats_update_end(&port->stats.syncp);
}

static void en75_dev_get_stats64(struct net_device *dev,
				 struct rtnl_link_stats64 *storage)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	unsigned int start;

	en75_update_hw_stats(port);
	do {
		start = u64_stats_fetch_begin(&port->stats.syncp);
		storage->rx_packets = port->stats.rx_ok_pkts;
		storage->tx_packets = port->stats.tx_ok_pkts;
		storage->rx_bytes = port->stats.rx_ok_bytes;
		storage->tx_bytes = port->stats.tx_ok_bytes;
		storage->rx_errors = port->stats.rx_errors;
		storage->rx_dropped = port->stats.rx_drops;
		storage->tx_dropped = port->stats.tx_drops;
		storage->rx_over_errors = port->stats.rx_over_errors;
		if (port->stats.g2_stats) {
			storage->multicast = port->stats.rx_multicast;
			storage->rx_crc_errors = port->stats.rx_crc_error;
		}
	} while (u64_stats_fetch_retry(&port->stats.syncp, start));
}

static void en75_ethtool_get_drvinfo(struct net_device *dev,
				     struct ethtool_drvinfo *info)
{
	struct device *eth = dev->dev.parent;

	strscpy(info->driver, eth->driver->name, sizeof(info->driver));
	strscpy(info->bus_info, dev_name(eth), sizeof(info->bus_info));
}

static void en75_ethtool_get_mac_stats(struct net_device *dev,
				       struct ethtool_eth_mac_stats *stats)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	unsigned int start;

	en75_update_hw_stats(port);

	if (!port->stats.g2_stats)
		return;

	do {
		start = u64_stats_fetch_begin(&port->stats.syncp);
		stats->MulticastFramesXmittedOK = port->stats.tx_multicast;
		stats->BroadcastFramesXmittedOK = port->stats.tx_broadcast;
		stats->BroadcastFramesReceivedOK = port->stats.rx_broadcast;
	} while (u64_stats_fetch_retry(&port->stats.syncp, start));
}

static const struct ethtool_rmon_hist_range en75_ethtool_rmon_ranges[] = {
	{    0,    64 },
	{   65,   127 },
	{  128,   255 },
	{  256,   511 },
	{  512,  1023 },
	{ 1024,  1518 },
	{ 1519, 10239 },
	{},
};

static void
en75_ethtool_get_rmon_stats(struct net_device *dev,
			    struct ethtool_rmon_stats *stats,
			    const struct ethtool_rmon_hist_range **ranges)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	struct en75_hw_stats *hw_stats = &port->stats;
	unsigned int start;

	BUILD_BUG_ON(ARRAY_SIZE(en75_ethtool_rmon_ranges) !=
		     ARRAY_SIZE(hw_stats->tx_len) + 1);
	BUILD_BUG_ON(ARRAY_SIZE(en75_ethtool_rmon_ranges) !=
		     ARRAY_SIZE(hw_stats->rx_len) + 1);

	*ranges = en75_ethtool_rmon_ranges;
	en75_update_hw_stats(port);

	if (!port->stats.g2_stats)
		return;

	do {
		int i;

		start = u64_stats_fetch_begin(&port->stats.syncp);
		stats->fragments = hw_stats->rx_fragment;
		stats->jabbers = hw_stats->rx_jabber;
		for (i = 0; i < ARRAY_SIZE(en75_ethtool_rmon_ranges) - 1;
		     i++) {
			stats->hist[i] = hw_stats->rx_len[i];
			stats->hist_tx[i] = hw_stats->tx_len[i];
		}
	} while (u64_stats_fetch_retry(&port->stats.syncp, start));
}

/*
 * Flowtable offload. A DSA user port hands TC_SETUP_FT to its conduit
 * (dsa_user_setup_ft_block()), so the GDM netdev has to accept the block.
 */
static int en75_setup_tc_block_cb(enum tc_setup_type type, void *type_data,
				  void *cb_priv)
{
	struct net_device *dev = cb_priv;
	struct en75_gdm_port *port = netdev_priv(dev);

	if (type != TC_SETUP_CLSFLOWER || IS_ERR_OR_NULL(port->ppe))
		return -EOPNOTSUPP;

	return en75_ppe_offload_cmd(port->ppe, type_data);
}

static int en75_setup_tc_block(struct net_device *dev,
			       struct flow_block_offload *f)
{
	struct en75_gdm_port *port = netdev_priv(dev);
	flow_setup_cb_t *cb = en75_setup_tc_block_cb;
	struct flow_block_cb *block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &port->tc_block_cb_list;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		block_cb = flow_block_cb_alloc(cb, dev, dev, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &port->tc_block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int en75_dev_setup_tc(struct net_device *dev, enum tc_setup_type type,
			     void *type_data)
{
	struct en75_gdm_port *port = netdev_priv(dev);

	if (IS_ERR_OR_NULL(port->ppe))
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_FT:
		return en75_setup_tc_block(dev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct net_device_ops en75_netdev_ops = {
	.ndo_init		= en75_dev_init,
	.ndo_open		= en75_dev_open,
	.ndo_stop		= en75_dev_stop,
	.ndo_change_mtu		= en75_dev_change_mtu,
	.ndo_start_xmit		= en75_dev_xmit,
	.ndo_setup_tc		= en75_dev_setup_tc,
	.ndo_get_stats64        = en75_dev_get_stats64,
	.ndo_set_mac_address	= en75_dev_set_macaddr,
};

static const struct ethtool_ops en75_ethtool_ops = {
	.get_drvinfo		= en75_ethtool_get_drvinfo,
	.get_eth_mac_stats      = en75_ethtool_get_mac_stats,
	.get_rmon_stats		= en75_ethtool_get_rmon_stats,
};

struct net_device *en75_alloc_gdm_port(struct en75_eth *eth,
				       struct device_node *np,
				       struct gdm __iomem *regs,
				       struct en75_qdma *qdma,
				       enum etx_fport fport,
				       bool has_g2_stats)
{
	struct en75_gdm_port *port;
	struct net_device *ndev;
	int err;

	ndev = devm_alloc_etherdev_mqs(eth->dev, sizeof(*port),
				       EN75_NUM_SOFT_QUEUES,
				       EN75_NUM_SOFT_QUEUES);
	if (!ndev) {
		dev_err(eth->dev, "alloc_etherdev failed\n");
		return ERR_PTR(-ENOMEM);
	}

	ndev->netdev_ops = &en75_netdev_ops;
	ndev->ethtool_ops = &en75_ethtool_ops;
	ndev->max_mtu = EN75_MAX_PACKET_SIZE;
	ndev->watchdog_timeo = 5 * HZ;

	/*
	 * NETIF_F_TSO | NETIF_F_TSO6:
	 *   - Supported in EN751627, not in EN751221, not used in forwarding.
	 *
	 * NETIF_F_RXCSUM:
	 *   - Left disabled for simplicity (RX already marks skbs
	 *     CHECKSUM_UNNECESSARY).
	 *
	 * NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM:
	 *   - TX checksum generation via ICO/UCO/TCO enables in the TX
	 *     message. Matters for the CPU path (Wi-Fi forwarding, tunnels,
	 *     locally originated traffic); the PPE path never sees the CPU.
	 *
	 * NETIF_F_HW_TC:
	 *   - Enabled for TC_SETUP_BLOCK / TC_SETUP_FT PPE flow-table offload.
	 */
	ndev->hw_features = NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | NETIF_F_HW_TC;

	ndev->features |= ndev->hw_features;
	ndev->vlan_features = ndev->hw_features;
	ndev->dev.of_node = np;
	SET_NETDEV_DEV(ndev, eth->dev);

	err = of_get_ethdev_address(np, ndev);
	if (err) {
		if (err == -EPROBE_DEFER)
			return ERR_PTR(err);

		eth_hw_addr_random(ndev);
		dev_info(eth->dev, "generated random MAC address %pM\n",
			 ndev->dev_addr);
	}

	port = netdev_priv(ndev);
	u64_stats_init(&port->stats.syncp);
	spin_lock_init(&port->stats.lock);
	spin_lock_init(&port->reg_lock);
	INIT_LIST_HEAD(&port->tc_block_cb_list);
	port->stats.g2_stats = has_g2_stats;
	port->dev = ndev;
	port->regs = regs;
	port->fport = fport;
	port->qdma = qdma;
	port->eth = eth;

	// TODO: This is pretty easy to enable
// 	err = airoha_metadata_dst_alloc(port);
// 	if (err)
// 		return err;

	err = register_netdev(ndev);
	if (err)
		goto free_metadata_dst;

	dev_info(eth->dev, "port %d%s registered with %pM\n",
		fport,
		(fport == ETX_FPORT_GDM1) ? " (LAN)" :
		(fport == ETX_FPORT_GDM2) ? " (WAN)" : "",
		ndev->dev_addr);

	return ndev;

free_metadata_dst:
// 	airoha_metadata_dst_free(port);
	return ERR_PTR(err);
}

struct en75_qdma *en75_gdm_qdma(struct net_device *gdm)
{
	struct en75_gdm_port *port = netdev_priv(gdm);

	return port->qdma;
}
EXPORT_SYMBOL_GPL(en75_gdm_qdma);
