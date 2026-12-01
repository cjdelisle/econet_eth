/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ECONET_ETH_H
#define ECONET_ETH_H

#include <linux/netdevice.h>
#include <linux/irq.h>

struct en75_qdma;

union desc_msg;

struct en75_eth_hook_ops {
	/**
	 * rx_hook - Handle an incoming packet
	 * @priv: User data supplied when registering the hook
	 * @skb: Received packet, raw, eth_type_trans() has not been called
	 * @msg: Hardware descriptor message associated with the packet
	 * @napi: NAPI context in which the packet was received
	 *
	 * Called when a packet is received and a hook is installed.
	 *
	 * The hook takes ownership of @skb and must either pass it to
	 * napi_gro_receive() or free it if the packet is to be dropped.
	 *
	 * The hook must not retain @msg beyond the duration of this
	 * callback unless it makes its own copy.
	 */
	void (*rx_hook)(void *priv, struct sk_buff *skb, union desc_msg *msg,
			struct napi_struct *napi);

	/**
	 * tx_hook - Handle an outgoing packet
	 * @priv: User data supplied when registering the hook
	 * @skb: Packet to transmit
	 * @msg: Descriptor message prepared by econet_eth, may be modified
	 * @qdma: QDMA instance to use for transmission
	 *
	 * Called when Linux submits a packet for transmission and a hook
	 * is installed.
	 *
	 * The hook may modify @msg before submitting the packet through
	 * en75_qdma_xmit().
	 *
	 * On success, the hook must return the result of
	 * en75_qdma_xmit(), which transfers ownership of @skb to the QDMA.
	 *
	 * On failure, the hook must return a non-zero error code without
	 * consuming @skb. The caller will free the packet.
	 *
	 * Return: 0 on success, or a non-zero error code if transmission
	 * could not be completed.
	 */
	int (*tx_hook)(void *priv, struct sk_buff *skb, union desc_msg *msg,
		       struct en75_qdma *qdma);

	/**
	 * irq - Handle a PON subsystem interrupt
	 * @priv: User data supplied when registering the hook
	 * @ips: Interrupt source: IPS_GPON_INT, IPS_EPON_INT or IPS_XPON_INT
	 *
	 * Called when a PON subsystem interrupt is received. Called in a
	 * a hard IRQ context.
	 */
	void (*irq)(void *priv, int ips);
};

/**
 * struct en75_eth_hook - Ethernet packet processing hooks
 * @ops: Callback operations
 * @priv: User data passed to each callback
 */
struct en75_eth_hook {
	const struct en75_eth_hook_ops	*ops;
	void				*priv;
};

/**
 * en75_qdma_set_hook() - Install or remove Ethernet processing hooks
 * @qdma: QDMA instance
 * @eh: Hook operations and private data, or NULL to remove the hook
 *
 * Install a set of callbacks to allow an external subsystem to manage
 * packet processing through the QDMA.
 *
 * Installing a hook puts the associated interface into managed mode:
 * outgoing and incoming packets are handed to the registered callbacks
 * rather than following the normal Ethernet processing path.
 *
 * Passing NULL removes the hook and returns the interface to normal
 * Ethernet operation.
 *
 * The hook structure and its operations must remain valid for as long
 * as the hook is installed.
 */
void en75_qdma_set_hook(struct en75_qdma *qdma, struct en75_eth_hook *eh);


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
