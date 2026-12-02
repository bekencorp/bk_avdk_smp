/**
 * @file
 * Ethernet Interface Skeleton
 *
 */

/*
 * Copyright (c) 2001-2004 Swedish Institute of Computer Science.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 * This file is part of the lwIP TCP/IP stack.
 *
 * Author: Adam Dunkels <adam@sics.se>
 *
 */

/*
 * This file is a skeleton for developing Ethernet network interface
 * drivers for lwIP. Add code to the low_level functions and do a
 * search-and-replace for the word "ethernetif" to replace it with
 * something that better describes your network interface.
 */

#include "common/bk_include.h"

#include "lwip/opt.h"
#include "lwip/def.h"
#include "lwip/mem.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include <lwip/stats.h>
#include <lwip/snmp.h>
#ifdef CONFIG_IPV6
#include <lwip/ethip6.h>
#endif
#include "lwip/prot/ethernet.h"
#include "lwip/prot/ip.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/udp.h"

#include "wlanif.h"

#include <stdio.h>
#include <string.h>

#include "netif/etharp.h"

#include "lwip_netif_address.h"

#include "bk_drv_model.h"
#include <os/mem.h>
#ifdef CONFIG_BRIDGE
#include "bridgeif.h"
#endif
#include "rwnx_config.h"
#include <os/os.h>

/* Define those to better describe your network interface. */
#define IFNAME0 'e'
#define IFNAME1 'n'

#include "bk_uart.h"
#include "bk_wifi.h"
#if CONFIG_P2P
#include <components/system.h>   /* bk_get_mac / MAC_TYPE_P2P */
#endif
#include "bk_private/bk_wifi.h"
#ifdef CONFIG_WIFI_VNET_CONTROLLER
#include "controller_wifi_if.h"
#endif

//TODO should use registered callback here!!!
#include "sk_intf.h"
extern int bmsg_tx_sender(struct pbuf *p, uint32_t vif_idx);
#if CONFIG_WIFI6_CODE_STACK
extern int bmsg_special_tx_sender(struct pbuf *p, uint32_t vif_idx);
#endif
extern bool mac_vif_mgmt_interface_is_configured_for_p2p(void *vif);
/* Forward declarations. */
void ethernetif_input(int iface, struct pbuf *p, uint8_t dst_idx);

/**
 * In this function, the hardware should be initialized.
 * Called from ethernetif_init().
 *
 * @param netif the already initialized lwip network interface structure
 *        for this ethernetif
 */

const char wlan_name[][6] =
{
    "wlan0\0",
    "wlan1\0",
    "wlan2\0",
    "wlan3\0",
};
#include "net.h"
static void low_level_init(struct netif *netif)
{
	u8 macptr[6] = {0};

	if (netif == net_get_sta_handle())
		bk_wifi_sta_get_mac(macptr);
	else if (netif == net_get_uap_handle())
		bk_wifi_ap_get_mac(macptr);
#if CONFIG_P2P
	/* GO and GC share one p2p device address (base ^ 0x02). */
	else if (netif == net_get_p2p_go_handle() ||
	         netif == net_get_p2p_gc_handle())
		bk_get_mac(macptr, MAC_TYPE_P2P);
#endif
	else
		return;

#if LWIP_NETIF_HOSTNAME
	/* Initialize interface hostname */
	{
		int idx = (netif == net_get_sta_handle()) ? 0 : 1;
#if CONFIG_P2P
		if (netif == net_get_p2p_go_handle())
			idx = 2;
		else if (netif == net_get_p2p_gc_handle())
			idx = 3;
#endif
		netif->hostname = (char*)&wlan_name[idx];
	}
#endif /* LWIP_NETIF_HOSTNAME */

    /* set MAC hardware address length */
    LWIP_LOGV("enter low level!\r\n");

    netif->hwaddr_len = ETHARP_HWADDR_LEN;
    os_memcpy(netif->hwaddr, macptr, ETHARP_HWADDR_LEN);
    /* maximum transfer unit */
    netif->mtu = 1500;
    /* device capabilities */
    /* don't set NETIF_FLAG_ETHARP if this device is not an ethernet one */
#if !CONFIG_BRIDGE
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP;
#else
	netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP;
#endif
 #ifdef LWIP_IGMP
    netif->flags |= NETIF_FLAG_IGMP;
 #endif
 #if defined (LWIP_IPV6_MLD) && (LWIP_IPV6_MLD == 1)
    netif->flags |= NETIF_FLAG_MLD6;
 #endif
    LWIP_LOGV("leave low level!\r\n");
}

/**
 * This function should do the actual transmission of the packet. The packet is
 * contained in the pbuf that is passed to the function. This pbuf
 * might be chained.
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @param p the MAC packet to send (e.g. IP packet including MAC addresses and type)
 * @return ERR_OK if the packet could be sent
 *         an err_t value if the packet couldn't be sent
 *
 * @note Returning ERR_MEM here if a DMA queue of your MAC is full can lead to
 *       strange results. You might consider waiting for space in the DMA queue
 *       to become availale since the stack doesn't retry to send a packet
 *       dropped because of memory failure (except for the TCP timers).
 */
#define WLANIF_DHCP_SERVER_PORT  67
#define WLANIF_BOOTP_OP_RESPONSE 2

#if CONFIG_P2P
struct wlanif_bootp_hdr {
	uint8_t op;
	uint8_t htype;
	uint8_t hlen;
	uint8_t hops;
	uint32_t xid;
	uint16_t secs;
	uint16_t flags;
	uint32_t ciaddr;
	uint32_t yiaddr;
	uint32_t siaddr;
	uint32_t riaddr;
	uint8_t chaddr[6];
} __attribute__((packed));

static void wlanif_dhcp_l2_unicast(struct netif *netif, struct pbuf *p)
{
	struct eth_hdr *ethhdr;
	struct ip_hdr *iphdr;
	struct udp_hdr *udphdr;
	struct wlanif_bootp_hdr *bootp;
	u16_t ip_hlen;
	u32_t bootp_off;
	void *vif;

	if (!netif || !p || p->len < SIZEOF_ETH_HDR + IP_HLEN + sizeof(struct udp_hdr))
		return;

	vif = netif->state;
	if (!vif || wifi_netif_vif_to_netif_type(vif) != NETIF_IF_AP)
		return;

	ethhdr = (struct eth_hdr *)p->payload;
	if (!(ethhdr->dest.addr[0] & 1))
		return;

	iphdr = (struct ip_hdr *)((u8_t *)p->payload + SIZEOF_ETH_HDR);
	if (IPH_PROTO(iphdr) != IP_PROTO_UDP)
		return;

	ip_hlen = (u16_t)(IPH_HL(iphdr) * 4);
	if (ip_hlen < sizeof(struct ip_hdr) ||
	    p->len < SIZEOF_ETH_HDR + ip_hlen + sizeof(struct udp_hdr))
		return;

	udphdr = (struct udp_hdr *)((u8_t *)iphdr + ip_hlen);
	if (lwip_ntohs(udphdr->src) != WLANIF_DHCP_SERVER_PORT)
		return;

	bootp_off = SIZEOF_ETH_HDR + ip_hlen + sizeof(struct udp_hdr);
	if (p->len < bootp_off + sizeof(struct wlanif_bootp_hdr))
		return;

	bootp = (struct wlanif_bootp_hdr *)((u8_t *)p->payload + bootp_off);
	if (bootp->op != WLANIF_BOOTP_OP_RESPONSE || bootp->hlen != 6)
		return;

	memcpy(ethhdr->dest.addr, bootp->chaddr, 6);
}
#endif /* CONFIG_P2P */

static err_t low_level_output(struct netif *netif, struct pbuf *p)
{
	int ret;
	err_t err = ERR_OK;
	uint8_t vif_idx = wifi_netif_vif_to_vifid(netif->state);

	// Sanity check
	if (vif_idx == 0xff)
		return ERR_ARG;

#if CONFIG_P2P
	wlanif_dhcp_l2_unicast(netif, p);
#endif

#if CONFIG_WIFI6_CODE_STACK
	//LWIP_LOGD("output:%x\r\n", p);
	extern bool special_arp_flag;
	if(special_arp_flag)
	{
		ret = bmsg_special_tx_sender(p, (uint32_t)vif_idx);
		special_arp_flag = false;
	}
	else
#endif
	{
		ret = bmsg_tx_sender(p, (uint32_t)vif_idx);
	}
	if(0 != ret)
	{
		err = ERR_TIMEOUT;
	}

    return err;
}

static bool wlanif_forward_intra_bss(struct netif *netif, void *vif,
	struct pbuf *p, struct eth_hdr *ethhdr, uint8_t dst_idx)
{
	struct pbuf *q;
	bool is_mcast = (ethhdr->dest.addr[0] & 1);
	bool intra_bss_unicast = false;

	if (wifi_netif_vif_to_netif_type(vif) != NETIF_IF_AP)
		return false;

#if CONFIG_P2P
	if (mac_vif_mgmt_interface_is_configured_for_p2p(vif))
		return false;
#endif

	if (!is_mcast) {
		if (dst_idx == 0xff)
			return false;

		if (dst_idx < NX_REMOTE_STA_MAX) {
#if CONFIG_BRIDGE
			void *sta = sta_mgmt_get_entry(dst_idx);
			if (mac_sta_mgmt_get_inst_nbr(sta) != mac_vif_mgmt_get_index(vif))
				return false;
#endif
			intra_bss_unicast = true;
		}
	}

#if CONFIG_BRIDGE
	if (ethhdr->type == PP_HTONS(ETHTYPE_ARP)) {
		struct etharp_hdr *hdr = (struct etharp_hdr *)(ethhdr + 1);

		if (hdr->opcode == PP_HTONS(ARP_REQUEST) &&
			!memcmp(&hdr->dipaddr, &netif->ip_addr, 4)) {
			return false;
		}
	}
#endif

	q = pbuf_clone(PBUF_RAW_TX, PBUF_RAM, p);
	if (q != NULL) {
		low_level_output(netif, q);
		pbuf_free(q);
	} else {
		LWIP_LOGD("alloc pbuf failed, don't forward\r\n");
	}

	if (intra_bss_unicast) {
		pbuf_free(p);
		return true;
	}

	return false;
}

/**
 * This function should be called when a packet is ready to be read
 * from the interface. It uses the function low_level_input() that
 * should handle the actual reception of bytes from the network
 * interface. Then the type of the received packet is determined and
 * the appropriate input function is called.
 *
 * @param netif the lwip network interface structure for this ethernetif
 */
void
ethernetif_input(int iface, struct pbuf *p, uint8_t dst_idx)
{
    struct eth_hdr *ethhdr;
	struct netif *netif;
	void *vif;

	if (p->len <= SIZEOF_ETH_HDR) {
		pbuf_free(p);
		return;
	}

	ethhdr = (struct eth_hdr *)p->payload;
	vif = wifi_netif_vifid_to_vif(iface);

	/*
	 * EAPOL must reach wpa_supplicant even when lwip netif is not registered
	 * yet (e.g. net_wlan_add_netif failed at STA enable).
	 */
	if (htons(ethhdr->type) == ETHTYPE_EAPOL) {
		u8 *vif_mac = vif ? wifi_netif_vif_to_mac(vif) : NULL;

		if (vif_mac &&
		    memcmp(vif_mac, ethhdr->src.addr, NETIF_MAX_HWADDR_LEN) == 0) {
			pbuf_free(p);
			return;
		}
		{
			struct ke_sk_params params = {
				.buf = p->payload,
				.len = p->len,
				.flag = iface,
				.freq = 0
			};
			ke_l2_packet_tx(&params);
		}
		pbuf_free(p);
		return;
	}

	netif = vif ? (struct netif *)wifi_netif_get_vif_private_data(vif) : NULL;
	if (!netif) {
		pbuf_free(p);
		return;
	}
    if( (memcmp(netif->hwaddr,ethhdr->src.addr,NETIF_MAX_HWADDR_LEN)==0) && (htons(ethhdr->type) !=ETHTYPE_ARP) )
    {
        LWIP_DEBUGF(ETHARP_DEBUG ,("ethernet_input frame is my send,drop it\r\n"));
        pbuf_free(p);
        return;
    }

	if (wlanif_forward_intra_bss(netif, vif, p, ethhdr, dst_idx))
		return;

#if defined(CONFIG_WIFI_VNET_CONTROLLER) && \
	!((defined(CONFIG_QUICK_TRACK) && CONFIG_QUICK_TRACK) || \
	  (defined(CONFIG_WFA_CERT) && CONFIG_WFA_CERT))
	if(false == cif_rx_local_packet_check(&p,ethhdr,vif,dst_idx))
	{
		return;
	}
#endif

    switch (htons(ethhdr->type))
    {
        /* IP or ARP packet? */
    case ETHTYPE_IP:
    case ETHTYPE_ARP:
#ifdef CONFIG_IPV6
    case ETHTYPE_IPV6:
	wlan_set_multicast_flag();
#endif
#if PPPOE_SUPPORT
        /* PPPoE packet? */
    case ETHTYPE_PPPOEDISC:
    case ETHTYPE_PPPOE:
#endif /* PPPOE_SUPPORT */
        /* full packet send to tcpip_thread to process */
        if (netif->input(p, netif) != ERR_OK)    // ethernet_input
        {
            LWIP_DEBUGF(NETIF_DEBUG, ("ethernetif_input: IP input error\r\n"));
            pbuf_free(p);
            p = NULL;
        }
        break;

#if CONFIG_WAPI_SUPPORT
    case ETHTYPE_WAI:
#endif
    case ETHTYPE_EAPOL:
		{
			struct ke_sk_params params = {
				.buf = p->payload,
				.len = p->len,
				.flag = iface,
				.freq = 0
			};
			ke_l2_packet_tx(&params);
		}
		pbuf_free(p);
		p = NULL;
        break;

    default:
        pbuf_free(p);
        p = NULL;
        break;
    }

}

/**
 * Should be called at the beginning of the program to set up the
 * network interface. It calls the function low_level_init() to do the
 * actual setup of the hardware.
 *
 * This function should be passed as a parameter to netif_add().
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @return ERR_OK if the loopif is initialized
 *         ERR_MEM if private data couldn't be allocated
 *         any other err_t on error
 */
err_t
wlanif_init(struct netif *netif)
{
    LWIP_ASSERT("netif != NULL", (netif != NULL));

    /*
     * Initialize the snmp variables and counters inside the struct netif.
     * The last argument should be replaced with your link speed, in units
     * of bits per second.
     */
    NETIF_INIT_SNMP(netif, snmp_ifType_ethernet_csmacd, 10000000);

    netif->name[0] = IFNAME0;
    netif->name[1] = IFNAME1;
    /* We directly use etharp_output() here to save a function call.
     * You can instead declare your own function an call etharp_output()
     * from it if you have to do some checks before sending (e.g. if link
     * is available...) */
    netif->output = etharp_output;
    netif->linkoutput = low_level_output;
#ifdef CONFIG_IPV6
    netif->output_ip6 = ethip6_output;
#endif

    /* initialize the hardware */
    low_level_init(netif);

    return ERR_OK;
}

/**
 * Should be called at the beginning of the program to set up the
 * network interface. It calls the function low_level_init() to do the
 * actual setup of the hardware.
 *
 * This function should be passed as a parameter to netifapi_netif_add().
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @return ERR_OK if the loopif is initialized
 *         ERR_MEM if private data couldn't be allocated
 *         any other err_t on error
 */
err_t lwip_netif_init(struct netif *netif)
{
	LWIP_ASSERT("netif != NULL", (netif != NULL));

	/*
	 * Initialize the snmp variables and counters inside the struct netif.
	 * The last argument should be replaced with your link speed, in units
	 * of bits per second.
	 */
	NETIF_INIT_SNMP(netif, snmp_ifType_ethernet_csmacd, 10000000);

	netif->name[0] = IFNAME0;
	netif->name[1] = IFNAME1;
	/* We directly use etharp_output() here to save a function call.
	 * You can instead declare your own function an call etharp_output()
	 * from it if you have to do some checks before sending (e.g. if link
	 * is available...) */
	netif->output = etharp_output;
	netif->linkoutput = low_level_output;
#ifdef CONFIG_IPV6
	netif->output_ip6 = ethip6_output;
#endif

	/* initialize the hardware */
	low_level_init(netif);
	return ERR_OK;
}

err_t lwip_netif_uap_init(struct netif *netif)
{
	LWIP_ASSERT("netif != NULL", (netif != NULL));

	//netif->state = NULL;
	netif->name[0] = 'u';
	netif->name[1] = 'a';
	/* We directly use etharp_output() here to save a function call.
	 * You can instead declare your own function an call etharp_output()
	 * from it if you have to do some checks before sending (e.g. if link
	 * is available...) */
	netif->output = etharp_output;
	netif->linkoutput = low_level_output;

	/* initialize the hardware */
	low_level_init(netif);

	return ERR_OK;
}

// eof
