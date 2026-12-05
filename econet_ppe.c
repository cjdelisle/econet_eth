// SPDX-License-Identifier: GPL-2.0-only
/*
 * Packet Processing Engine (PPE) core for the EcoNet EN751221/EN7528.
 */
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/slab.h>

#include "econet_eth_pvt.h"
#include "econet_ppe.h"

#define EN75_PPE_WAIT_TIMEOUT_US	1000000
#define EN75_PPE_CACHE_TIMEOUT_US	1000

/*
 * en75_rreg()/en75_wreg() (econet_eth_pvt.h) are the one place in the driver
 * that knows how to do a plain 32-bit MMIO access; reuse them here instead
 * of a second, PPE-local readl/writel wrapper.
 */
static inline u32 ppe_r32(struct en75_ppe *ppe, u32 reg)
{
	return en75_rreg((u32 __iomem *)(ppe->base + reg));
}

static inline void ppe_w32(struct en75_ppe *ppe, u32 reg, u32 val)
{
	en75_wreg(val, (u32 __iomem *)(ppe->base + reg));
}

static int ppe_wait_busy(struct en75_ppe *ppe)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(ppe->base + EN75_PPE_GLO_CFG, val,
				 !(val & EN75_PPE_GLO_CFG_BUSY),
				 20, EN75_PPE_WAIT_TIMEOUT_US);
	if (ret)
		dev_err(ppe->dev, "PPE table busy\n");

	return ret;
}

static void en75_ppe_cache_clear(struct en75_ppe *ppe)
{
	u32 val;
	int ret;

	/*
	 * Vendor PpeCleanCache751221 sequence: gate the cache off, issue the
	 * clear-all command, wait for the REQ bit to self-clear, gate the
	 * cache back on. Called under foe_lock (including softirq context),
	 * so poll atomically.
	 */
	ppe_w32(ppe, EN75_PPE_CACHE_EN,
		ppe_r32(ppe, EN75_PPE_CACHE_EN) & ~EN75_PPE_CACHE_EN_EBL);
	ppe_w32(ppe, EN75_PPE_CACHE_CTL, EN75_PPE_CACHE_CTL_CLEAR_ALL);
	ret = readl_poll_timeout_atomic(ppe->base + EN75_PPE_CACHE_CTL, val,
					!(val & EN75_PPE_CACHE_CTL_REQ),
					1, EN75_PPE_CACHE_TIMEOUT_US);
	if (ret)
		pr_warn_ratelimited("econet-eth: PPE cache clear timed out\n");
	ppe_w32(ppe, EN75_PPE_CACHE_EN,
		ppe_r32(ppe, EN75_PPE_CACHE_EN) | EN75_PPE_CACHE_EN_EBL);
}

/* Caller must hold ppe->foe_lock. */
void __en75_ppe_foe_commit(struct en75_ppe *ppe, u32 hash,
			   struct en75_foe_entry *entry)
{
	struct en75_foe_entry *hwe = &ppe->foe[hash];
	size_t i, words = sizeof(*hwe) / sizeof(u32);
	const u32 *src = (const u32 *)entry;
	u32 *dst = (u32 *)hwe;

	lockdep_assert_held(&ppe->foe_lock);

	/*
	 * The FOE table is little-endian; convert every 32-bit word with
	 * cpu_to_le32() so big-endian EN751221 and little-endian EN7528 share
	 * one path. ib1 (word 0) holds the BIND state, so publish the body
	 * words first and ib1 last: the engine must never see a BIND-state
	 * entry whose body is half-written.
	 */
	for (i = 1; i < words; i++)
		dst[i] = cpu_to_le32(src[i]);
	wmb();
	dst[0] = cpu_to_le32(src[0]);
	dma_wmb();
	en75_ppe_cache_clear(ppe);
}

/* Caller must hold ppe->foe_lock. */
void __en75_ppe_foe_clear(struct en75_ppe *ppe, u32 hash)
{
	u32 ib1 = le32_to_cpu(ppe->foe[hash].ib1);

	lockdep_assert_held(&ppe->foe_lock);

	ib1 &= ~EN75_FOE_IB1_STATE;
	ppe->foe[hash].ib1 = cpu_to_le32(ib1);
	dma_wmb();
	en75_ppe_cache_clear(ppe);
}

void en75_ppe_foe_commit(struct en75_ppe *ppe, u32 hash,
			 struct en75_foe_entry *entry)
{
	unsigned long flags;

	spin_lock_irqsave(&ppe->foe_lock, flags);
	__en75_ppe_foe_commit(ppe, hash, entry);
	spin_unlock_irqrestore(&ppe->foe_lock, flags);
}

void en75_ppe_foe_clear(struct en75_ppe *ppe, u32 hash)
{
	unsigned long flags;

	spin_lock_irqsave(&ppe->foe_lock, flags);
	__en75_ppe_foe_clear(ppe, hash);
	spin_unlock_irqrestore(&ppe->foe_lock, flags);
}

u16 en75_ppe_timestamp(struct en75_ppe *ppe)
{
	return en75_fe_foe_timestamp(ppe->eth) & EN75_FOE_IB1_BIND_TIMESTAMP;
}

struct en75_ppe *en75_ppe_init(struct en75_eth *eth, void __iomem *base,
			       struct dentry *debugfs_root)
{
	struct device *dev = eth->dev;
	struct en75_ppe *ppe;
	int err;

	ppe = devm_kzalloc(dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe)
		return ERR_PTR(-ENOMEM);

	ppe->eth = eth;
	ppe->dev = dev;
	ppe->base = base;

	ppe->foe = dmam_alloc_coherent(dev,
				       EN75_PPE_ENTRIES * sizeof(*ppe->foe),
				       &ppe->foe_phys, GFP_KERNEL);
	if (!ppe->foe) {
		devm_kfree(dev, ppe);
		return ERR_PTR(-ENOMEM);
	}

	ppe->test_hash = ~0u;
	spin_lock_init(&ppe->foe_lock);
	mutex_init(&ppe->offload_mutex);
	en75_ppe_debugfs_init(ppe, debugfs_root);

	err = en75_ppe_offload_init(ppe);
	if (err) {
		debugfs_remove_recursive(ppe->debugfs);
		ppe->debugfs = NULL;
		dmam_free_coherent(dev, EN75_PPE_ENTRIES * sizeof(*ppe->foe),
				   ppe->foe, ppe->foe_phys);
		devm_kfree(dev, ppe);
		return ERR_PTR(err);
	}

	return ppe;
}

int en75_ppe_start(struct en75_ppe *ppe)
{
	u32 val;
	int ret;

	if (IS_ERR_OR_NULL(ppe))
		return -ENODEV;

	/* Point the engine at the (zeroed) FOE table. */
	ppe_w32(ppe, EN75_PPE_TB_BASE, ppe->foe_phys);

	val = EN75_PPE_TB_CFG_AGE_NON_L4 |
	      EN75_PPE_TB_CFG_AGE_UNBIND |
	      EN75_PPE_TB_CFG_AGE_TCP |
	      EN75_PPE_TB_CFG_AGE_UDP |
	      EN75_PPE_TB_CFG_AGE_TCP_FIN |
	      /*
	       * FORWARD_BUILD: on a search miss the engine auto-learns an
	       * UNBIND entry at its true hash slot and punts the packet to
	       * the CPU (crsn 0x0d/0x0e/0x0f). RX commit then matches that
	       * UNBIND slot and upgrades it in-place to BIND.
	       */
	      FIELD_PREP(EN75_PPE_TB_CFG_SEARCH_MISS,
			 EN75_PPE_SEARCH_MISS_ACTION_FORWARD_BUILD) |
	      FIELD_PREP(EN75_PPE_TB_CFG_KEEPALIVE,
			 EN75_PPE_KEEPALIVE_DISABLE) |
	      FIELD_PREP(EN75_PPE_TB_CFG_HASH_MODE, 1) |
	      /* Do NOT set bit16: unlike mtk netsys there is no SCAN_MODE
	       * field at [17:16] on EN751221. Vendor hw_nat programs the FOE
	       * entry size as bit16/bit3 = 1/0 (32B), 0/0 (64B), 0/1 (80B).
	       * Setting bit16 together with ENTRY_80B made the engine walk the
	       * table with a 64-byte stride while the driver wrote 80-byte
	       * slots, so driver BINDs were never hit (only 0d/0e/0f, no 16).
	       */
	      FIELD_PREP(EN75_PPE_TB_CFG_ENTRY_NUM, EN75_PPE_ENTRIES_SHIFT) |
	      EN75_PPE_TB_CFG_ENTRY_80B;
	ppe_w32(ppe, EN75_PPE_TB_CFG, val);

	ppe_w32(ppe, EN75_PPE_IP_PROTO_CHK,
		EN75_PPE_IP_PROTO_CHK_IPV4 | EN75_PPE_IP_PROTO_CHK_IPV6);

	/* Enable the FOE cache; the table is freshly zeroed so nothing is
	 * stale to flush.
	 */
	ppe_w32(ppe, EN75_PPE_CACHE_EN, EN75_PPE_CACHE_EN_MAGIC);

	if (!IS_ENABLED(CONFIG_CPU_BIG_ENDIAN)) {
		/* Match live-verified EN7528 type-3 flow profile (0x07e1f740). */
		val = GENMASK(26, 21) |
		      EN75_PPE_FLOW_CFG_FOE_EBL |
		      EN75_PPE_FLOW_CFG_UDP_IP4 |
		      EN75_PPE_FLOW_CFG_IP4_DSLITE |
		      EN75_PPE_FLOW_CFG_IP4_NAPT |
		      EN75_PPE_FLOW_CFG_IP4_NAT |
		      EN75_PPE_FLOW_CFG_IP6_6RD |
		      EN75_PPE_FLOW_CFG_IP6_5T_ROUTE |
		      EN75_PPE_FLOW_CFG_IP6_3T_ROUTE |
		      EN75_PPE_FLOW_CFG_IP4_TCP_FRAG;
	} else {
		val = EN75_PPE_FLOW_CFG_IP6_3T_ROUTE |
		      EN75_PPE_FLOW_CFG_IP6_5T_ROUTE |
		      EN75_PPE_FLOW_CFG_IP6_6RD |
		      EN75_PPE_FLOW_CFG_IP4_NAT |
		      EN75_PPE_FLOW_CFG_IP4_NAPT |
		      EN75_PPE_FLOW_CFG_IP4_DSLITE |
		      EN75_PPE_FLOW_CFG_IP4_NAT_FRAG |
		      EN75_PPE_FLOW_CFG_IP4_TCP_FRAG |
		      EN75_PPE_FLOW_CFG_IP4_UDP_FRAG |
		      EN75_PPE_FLOW_CFG_UDP_IP4 |
		      EN75_PPE_FLOW_CFG_FOE_EBL;
	}
	ppe_w32(ppe, EN75_PPE_FLOW_CFG, val);

	/* Airoha vendor sets this alongside FLOW_CFG (PpeParseLayerInfo). */
	ppe_w32(ppe, EN75_PPE_PARSE_LAYER_INFO, EN75_PPE_PARSE_LAYER_INFO_VAL);

	val = FIELD_PREP(EN75_PPE_UNBIND_AGE_MIN_PACKETS, 1000) |
	      FIELD_PREP(EN75_PPE_UNBIND_AGE_DELTA, 3);
	ppe_w32(ppe, EN75_PPE_UNBIND_AGE, val);

	val = FIELD_PREP(EN75_PPE_BIND_AGE0_DELTA_UDP, 12) |
	      FIELD_PREP(EN75_PPE_BIND_AGE0_DELTA_NON_L4, 1);
	ppe_w32(ppe, EN75_PPE_BIND_AGE0, val);

	val = FIELD_PREP(EN75_PPE_BIND_AGE1_DELTA_TCP_FIN, 1) |
	      FIELD_PREP(EN75_PPE_BIND_AGE1_DELTA_TCP, 7);
	ppe_w32(ppe, EN75_PPE_BIND_AGE1, val);

	val = EN75_PPE_BIND_LIMIT0_QUARTER | EN75_PPE_BIND_LIMIT0_HALF;
	ppe_w32(ppe, EN75_PPE_BIND_LIMIT0, val);

	val = EN75_PPE_BIND_LIMIT1_FULL |
	      FIELD_PREP(EN75_PPE_BIND_LIMIT1_NON_L4, 1);
	ppe_w32(ppe, EN75_PPE_BIND_LIMIT1, val);

	val = FIELD_PREP(EN75_PPE_BIND_RATE_BIND, 30) |
	      FIELD_PREP(EN75_PPE_BIND_RATE_PREBIND, 1);
	ppe_w32(ppe, EN75_PPE_BIND_RATE, val);

	if (!IS_ENABLED(CONFIG_CPU_BIG_ENDIAN)) {
		ppe_w32(ppe, EN75_PPE_HASH_SEED, EN75_PPE_HASH_SEED_VAL);
		/*
		 * Preserve EN7528 FE reset-default bits (0x3000) and apply the
		 * vendor type-3 GLO_CFG set (0x3743), clearing CS_DROP/TTL_DROP.
		 */
		val = ppe_r32(ppe, EN75_PPE_GLO_CFG);
		val &= ~(EN75_PPE_GLO_CFG_IP4_L4_CS_DROP |
			 EN75_PPE_GLO_CFG_IP4_CS_DROP |
			 EN75_PPE_GLO_CFG_TTL_DROP |
			 EN75_PPE_GLO_CFG_BSWAP);
		val |= EN75_PPE_GLO_CFG_EN |
		       EN75_PPE_GLO_CFG_EN7528_BIT1 |
		       EN75_PPE_GLO_CFG_PSE_HASH_OFS |
		       EN75_PPE_GLO_CFG_EN7528_BIT8 |
		       EN75_PPE_GLO_CFG_FLOW_DROP_UPDATE |
		       EN75_PPE_GLO_CFG_EN7528_BIT10;
	} else {
		val = EN75_PPE_GLO_CFG_EN |
		      EN75_PPE_GLO_CFG_IP4_L4_CS_DROP |
		      EN75_PPE_GLO_CFG_IP4_CS_DROP |
		      EN75_PPE_GLO_CFG_FLOW_DROP_UPDATE;
	}
	ppe_w32(ppe, EN75_PPE_GLO_CFG, val);

	/*
	 * Default CPU port for punted (unbound / miss) traffic. Vendor writes
	 * 0x500 here from three separate code paths (SetGdmaFwd / force-port);
	 * we previously wrote 0, which also selected the CPU but did not match
	 * the vendor's PSE egress port encoding used when a bound flow hits.
	 */
	ppe_w32(ppe, EN75_PPE_VPM_TPID, ETH_P_8021Q);
	ppe_w32(ppe, EN75_PPE_DEFAULT_CPU_PORT, 0x500);

	ret = ppe_wait_busy(ppe);
	if (ret) {
		ppe_w32(ppe, EN75_PPE_CACHE_EN,
			ppe_r32(ppe, EN75_PPE_CACHE_EN) & ~EN75_PPE_CACHE_EN_EBL);
		ppe_w32(ppe, EN75_PPE_GLO_CFG, 0);
		return ret;
	}

	dev_info(ppe->dev,
		 "PPE enabled: %u FOE entries @ %pad, GLO_CFG=%#x TB_CFG=%#x\n",
		 EN75_PPE_ENTRIES, &ppe->foe_phys,
		 ppe_r32(ppe, EN75_PPE_GLO_CFG),
		 ppe_r32(ppe, EN75_PPE_TB_CFG));

	return 0;
}

void en75_ppe_stop(struct en75_ppe *ppe)
{
	if (IS_ERR_OR_NULL(ppe))
		return;

	en75_ppe_offload_deinit(ppe);

	debugfs_remove_recursive(ppe->debugfs);
	ppe->debugfs = NULL;

	ppe_w32(ppe, EN75_PPE_CACHE_EN,
		ppe_r32(ppe, EN75_PPE_CACHE_EN) & ~EN75_PPE_CACHE_EN_EBL);
	ppe_w32(ppe, EN75_PPE_GLO_CFG, 0);
	ppe_wait_busy(ppe);
}
