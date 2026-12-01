/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ECONET_ETH_H
#define ECONET_ETH_H

#include <linux/netdevice.h>

struct en75_qdma;

union desc_msg;

/**
 * en75_qdma_xmit() - Transmit a packet through the QDMA engine
 * @qdma: QDMA device instance
 * @skb: Socket buffer containing the packet to transmit
 * @msg: Descriptor message containing additional transmission metadata
 * @qid: The QDMA transmit chain (0 or 1), not the same as the QoS queue in msg
 *
 * Prepare and submit a packet for transmission through the QDMA engine,
 * using the supplied descriptor message and transmit queue.
 *
 * Return: 0 on success, or a negative error code on failure. In case of
 *	   failure, the caller must free the skb.
 */
int en75_qdma_xmit(struct en75_qdma *qdma, struct sk_buff *skb,
		   union desc_msg *msg, int qid);

/**
 * en75_gdm_qdma() - Get the QDMA associated with a device.
 * @gdm: The network device
 */
struct en75_qdma *en75_gdm_qdma(struct net_device *gdm);

#endif
