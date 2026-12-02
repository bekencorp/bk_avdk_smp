#include <common/bk_include.h>
#include <stdio.h>
#include <string.h>

#include <lwip/inet.h>
#include "netif/etharp.h"
#include "lwip/netif.h"
#include <lwip/netifapi.h>
#include <lwip/tcpip.h>
#include <lwip/dns.h>
#include <lwip/dhcp.h>
#include "lwip/prot/dhcp.h"
#include "lwip/apps/mdns.h"

#include <lwip/sockets.h>
#include "wlanif.h"

#include <components/system.h>
#include "bk_drv_model.h"
#include <os/mem.h>
#include "bk_wifi.h" //TODO use standard EVENT instead!!!
#include "lwip_netif_address.h"
#include <os/os.h>
#include "net.h"

#include "bk_wifi_types.h"
#include "bk_wifi.h"
#include <os/str.h>
#include <modules/wifi.h>
#include "bk_feature.h"
#if IP_NAPT
#include "lwip/lwip_napt.h"
#endif
#if (CONFIG_EASY_FLASH && CONFIG_EASY_FLASH_V4)
#include "bk_ef.h"
#endif

#ifdef CONFIG_WIFI_VNET_CONTROLLER
#include "controller_wifi_if.h"
#if CONFIG_P2P
#include "cif_cntrl.h"
#include "wifi_v2.h"
#endif
#endif

/* forward declaration */
FUNC_1PARAM_PTR bk_wlan_get_status_cb(void);

struct ipv4_config sta_ip_settings = {
	.addr_type = ADDR_TYPE_DHCP,
	.address = 0,
	.gw = 0,
	.netmask = 0,
	.dns1 = 0,
	.dns2 = 0,
};

struct ipv4_config uap_ip_settings = {
	.addr_type = ADDR_TYPE_STATIC,
	.address = 0x01bca8c0, //192.168.188.1
	.gw = 0x01bca8c0,      //192.168.188.1
	.netmask = 0x00ffffff, //255.255.255.0
	.dns1 = 0x01bca8c0,    //192.168.188.1
	.dns2 = 0,
};

#if CONFIG_P2P
struct ipv4_config p2p_go_ip_settings = {
	.addr_type = ADDR_TYPE_STATIC,
	.address = 0x0131a8c0, //192.168.49.1
	.gw = 0x0131a8c0,      //192.168.49.1
	.netmask = 0x00ffffff, //255.255.255.0
	.dns1 = 0x0131a8c0,    //192.168.49.1
	.dns2 = 0,
};

struct ipv4_config p2p_gc_ip_settings = {
	.addr_type = ADDR_TYPE_DHCP,
	.address = 0,
	.gw = 0,
	.netmask = 0,
	.dns1 = 0,
	.dns2 = 0,
};
#endif

#if CONFIG_BRIDGE
struct ipv4_config br_ip_settings = {
	.addr_type = ADDR_TYPE_DHCP,
	.address = 0,
	.gw = 0,
	.netmask = 0,
	.dns1 = 0,
	.dns2 = 0,
};
#endif

static char up_iface;
static bool sta_ip_start_flag = false;
bool uap_ip_start_flag = false;
#if CONFIG_P2P
bool p2p_go_ip_start_flag = false;
static bool p2p_gc_ip_start_flag = false;
#endif
#if CONFIG_BRIDGE
static bool bridge_ip_start_flag = false;
#endif

#ifdef CONFIG_IPV6
#define IPV6_ADDR_STATE_TENTATIVE       "Tentative"
#define IPV6_ADDR_STATE_PREFERRED       "Preferred"
#define IPV6_ADDR_STATE_INVALID         "Invalid"
#define IPV6_ADDR_STATE_VALID           "Valid"
#define IPV6_ADDR_STATE_DEPRECATED      "Deprecated"
#define IPV6_ADDR_TYPE_LINKLOCAL        "Link-Local"
#define IPV6_ADDR_TYPE_GLOBAL           "Global"
#define IPV6_ADDR_TYPE_UNIQUELOCAL      "Unique-Local"
#define IPV6_ADDR_TYPE_SITELOCAL        "Site-Local"
#define IPV6_ADDR_UNKNOWN               "Unknown"
#endif

#if LWIP_NETIF_EXT_STATUS_CALLBACK && LWIP_IPV6
NETIF_DECLARE_EXT_CALLBACK(netif_ipv6_callback)
static uint8_t s_sta_ip6_ll_reported;
static uint8_t s_sta_ip6_global_reported;
#endif

typedef void (*net_sta_ipup_cb_fn)(void *data);

struct iface {
	struct netif netif;
	ip_addr_t ipaddr;
	ip_addr_t nmask;
	ip_addr_t gw;
	const char *name;
};
FUNCPTR sta_connected_func;

static struct iface g_mlan = {{0}, .name = "sta"};
static struct iface g_uap = {{0}, .name = "ap"};
#if CONFIG_P2P
static struct iface g_p2p_go = {{0}, .name = "p2p_go"};
static struct iface g_p2p_gc = {{0}, .name = "p2p_gc"};
#endif
#if CONFIG_BRIDGE
static struct iface g_br = {{0}, .name = "br"};
#endif
net_sta_ipup_cb_fn sta_ipup_cb = NULL;

extern void *net_get_sta_handle(void);
extern void *net_get_uap_handle(void);
extern err_t lwip_netif_init(struct netif *netif);
extern err_t lwip_netif_uap_init(struct netif *netif);
extern int net_get_if_ip_addr(uint32_t *ip, void *intrfc_handle);
extern int net_get_if_ip_mask(uint32_t *nm, void *intrfc_handle);
extern int net_configure_address(struct ipv4_config *addr, void *intrfc_handle);
extern int dhcp_server_start(void *intrfc_handle);
extern void dhcp_server_stop(void);
#if CONFIG_P2P
extern void dhcp_server_stop_iface(void *intrfc_handle);
#endif
extern void net_configure_dns(struct iface *, struct wlan_ip_config *ip);
bk_err_t bk_wifi_get_ip_status(IPStatusTypedef *outNetpara, WiFi_Interface inInterface);


#ifdef CONFIG_IPV6
char *ipv6_addr_state_to_desc(unsigned char addr_state)
{
	if (ip6_addr_istentative(addr_state))
		return IPV6_ADDR_STATE_TENTATIVE;
	else if (ip6_addr_ispreferred(addr_state))
		return IPV6_ADDR_STATE_PREFERRED;
	else if (ip6_addr_isinvalid(addr_state))
		return IPV6_ADDR_STATE_INVALID;
	else if (ip6_addr_isvalid(addr_state))
		return IPV6_ADDR_STATE_VALID;
	else if (ip6_addr_isdeprecated(addr_state))
		return IPV6_ADDR_STATE_DEPRECATED;
	else
		return IPV6_ADDR_UNKNOWN;
}

char *ipv6_addr_type_to_desc(struct ipv6_config *ipv6_conf)
{
	if (ip6_addr_islinklocal((ip6_addr_t *)&ipv6_conf->address))
		return IPV6_ADDR_TYPE_LINKLOCAL;
	else if (ip6_addr_isglobal((ip6_addr_t *)&ipv6_conf->address))
		return IPV6_ADDR_TYPE_GLOBAL;
	else if (ip6_addr_isuniquelocal((ip6_addr_t *)&ipv6_conf->address))
		return IPV6_ADDR_TYPE_UNIQUELOCAL;
	else if (ip6_addr_issitelocal((ip6_addr_t *)&ipv6_conf->address))
		return IPV6_ADDR_TYPE_SITELOCAL;
	else
		return IPV6_ADDR_UNKNOWN;
}
#endif /* CONFIG_IPV6 */

int net_dhcp_hostname_set(char *hostname)
{
	netif_set_hostname(&g_mlan.netif, hostname);
	return 0;
}

void net_ipv4stack_init(void)
{
	static bool tcpip_init_done = 0;

	if (tcpip_init_done)
		return;

	LWIP_LOGD("init TCP/IP\r\n");
	tcpip_init(NULL, NULL);
	tcpip_init_done = true;
}

#ifdef CONFIG_IPV6
void net_ipv6stack_init(struct netif *netif)
{
	bk_get_mac(netif->hwaddr, MAC_TYPE_STA);
	netif->hwaddr_len = 6;
}
#endif /* CONFIG_IPV6 */

int net_wlan_add_netif(uint8_t *mac);
static err_t net_wlan_add_iface(struct iface *wlan_if, void *vif);

void net_wlan_init(void)
{
	/* The fixed netifs exist for the whole runtime; their vifs are only
	 * created later, when sta/ap/p2p actually starts. */
	net_wlan_add_iface(&g_mlan, NULL);
	net_wlan_add_iface(&g_uap, NULL);
}

void net_set_sta_ipup_callback(void *fn)
{
	sta_ipup_cb = (net_sta_ipup_cb_fn)fn;
}

void user_connected_callback(FUNCPTR fn)
{
	sta_connected_func = fn;
}
extern void TOGGLE_GPIO18_DOWN();
extern uint8 sta_static_ip_flag;
#if defined(CONFIG_WIFI_ENABLE) && defined(CONFIG_WIFI_VNET_CONTROLLER) && CONFIG_P2P
static uint8_t cp_sta_connect_vif_idx(void)
{
	int role = 0;

	if (bk_wifi_p2p_get_role(&role) == BK_OK && role == 2)
		return 3;
	return 0;
}
#endif
static void wm_netif_status_static_callback(struct netif *n)
{
	if (n->flags & NETIF_FLAG_UP) {
		// static IP success;
		LWIP_LOGD("using static ip...\n");
#ifdef CONFIG_WIFI_ENABLE
		if (n == &g_mlan.netif) {
			wifi_netif_notify_sta_got_ip(IP4);

			if (bk_feature_fast_dhcp_enable() && !sta_static_ip_flag) {
				/* read stored IP from flash as the static IP */
				struct wlan_fast_connect_info fci = {0};
				wlan_read_fast_connect_info(&fci);
				ip_addr_set_ip4_u32(&n->ip_addr, *((u32 *)&fci.ip_addr));
				ip_addr_set_ip4_u32(&n->netmask, *((u32 *)&fci.netmask));
				ip_addr_set_ip4_u32(&n->gw, *((u32 *)&fci.gw));
				os_memcpy((char *)&n->dns1, (char *)&fci.dns1, sizeof(n->dns1));
				LWIP_LOGD("ip_addr: "BK_IP4_FORMAT" \r\n", BK_IP4_STR(ip_addr_get_ip4_u32(&n->ip_addr)));
			}

#ifdef CONFIG_WIFI_VNET_CONTROLLER
			wifi_link_status_t link_status = {0};
			char ssid[33] = {0};
			int ctrl_rssi;

			os_memset(&link_status, 0x0, sizeof(link_status));
			bk_wifi_sta_get_link_status(&link_status);
			os_memcpy(ssid, link_status.ssid, 32);
			ctrl_rssi = link_status.rssi;
			cif_handle_bk_cmd_connect_ind(ssid, ctrl_rssi, ip_addr_get_ip4_u32(&n->ip_addr),
				ip_addr_get_ip4_u32(&n->gw), ip_addr_get_ip4_u32(&n->netmask), n->dns1,
#if CONFIG_P2P
				cp_sta_connect_vif_idx());
#else
				0);
#endif
#endif

#if !CONFIG_DISABLE_DEPRECIATED_WIFI_API
			if (sta_ipup_cb != NULL)
				sta_ipup_cb(NULL);

			if (sta_connected_func != NULL)
				(*sta_connected_func)();
#endif // !CONFIG_DISABLE_DEPRECIATED_WIFI_API
		}
#endif // CONFIG_WIFI_ENABLE
	} else {
		// static IP fail;
	}
}

#ifdef CONFIG_RIO
extern int8_t bk_route_hook_init(void);
#endif
#if IP_NAPT
const ip_addr_t *sta_dns;
#endif
u8 ip4_addr_set = 0;
#if defined(CONFIG_WIFI_ENABLE) && defined(CONFIG_WIFI_VNET_CONTROLLER) && CONFIG_P2P
static u8 p2p_gc_ip4_sent = 0;
#endif
static void wm_netif_status_callback(struct netif *n)
{
	struct dhcp *dhcp;

	if (n->flags & NETIF_FLAG_UP) {
		dhcp = netif_dhcp_data(n);
#ifdef CONFIG_MDNS
		if (!ip_addr_isany(&n->ip_addr))
			mdns_resp_restart(n);

#endif
		if (dhcp != NULL) {
			/* dhcp success*/
			if (dhcp->state == DHCP_STATE_BOUND) {
#if defined(CONFIG_WIFI_ENABLE) && defined(CONFIG_WIFI_VNET_CONTROLLER) && CONFIG_P2P
				if (n == &g_p2p_gc.netif && !p2p_gc_ip4_sent) {
					wifi_link_status_t gc_link_status = {0};
					char gc_ssid[33] = {0};
					int gc_rssi;
					const ip_addr_t *gc_dns_server;

					p2p_gc_ip4_sent = 1;
					os_memset(&gc_link_status, 0x0, sizeof(gc_link_status));
					bk_wifi_sta_get_link_status(&gc_link_status);
					os_memcpy(gc_ssid, gc_link_status.ssid, 32);
					gc_rssi = gc_link_status.rssi;
					/* Capture DHCP DNS before sticky may overwrite slots. */
					gc_dns_server = dns_getserver(0);
					n->dns1 = ip_addr_get_ip4_u32(gc_dns_server);
					net_dns_override_apply_v4();
					cif_handle_bk_cmd_connect_ind(gc_ssid, gc_rssi,
						ip_addr_get_ip4_u32(&n->ip_addr),
						ip_addr_get_ip4_u32(&n->gw),
						ip_addr_get_ip4_u32(&n->netmask),
						n->dns1, 3);
				}
#endif
			if ((ip4_addr_set & IP4) == 0) {
#if IP_NAPT
				sta_dns = dns_getserver(0);
#endif
				if (0) {
#ifdef CONFIG_WIFI_ENABLE
				} else if (n == &g_mlan.netif) {
#if !CONFIG_DISABLE_DEPRECIATED_WIFI_API
					wifi_netif_call_status_cb_when_sta_got_ip();
#endif
					ip4_addr_set |= IP4;
					wifi_netif_notify_sta_got_ip(IP4);

#ifdef CONFIG_WIFI_VNET_CONTROLLER
					wifi_link_status_t link_status = {0};
					char ssid[33] = {0};
					int ctrl_rssi;
					const ip_addr_t *dns_server;

					os_memset(&link_status, 0x0, sizeof(link_status));
					bk_wifi_sta_get_link_status(&link_status);
					os_memcpy(ssid, link_status.ssid, 32);
					ctrl_rssi = link_status.rssi;
					/* Capture DHCP DNS before sticky may overwrite slots. */
					dns_server = dns_getserver(0);
					n->dns1 = ip_addr_get_ip4_u32(dns_server);
					net_dns_override_apply_v4();

					sta_ip_settings.address = ip_addr_get_ip4_u32(&n->ip_addr);
					sta_ip_settings.gw = ip_addr_get_ip4_u32(&n->gw);
					sta_ip_settings.netmask = ip_addr_get_ip4_u32(&n->netmask);
					sta_ip_settings.dns1 = n->dns1;
					cif_handle_bk_cmd_connect_ind(ssid, ctrl_rssi, sta_ip_settings.address,
						sta_ip_settings.gw, sta_ip_settings.netmask, sta_ip_settings.dns1,
#if CONFIG_P2P
						cp_sta_connect_vif_idx());
#else
						0);
#endif
#endif

					if (bk_feature_fast_dhcp_enable()) {
						/* store current IP to flash (n->dns1 = DHCP, not sticky) */
						struct wlan_fast_connect_info fci = { 0 };
						wlan_read_fast_connect_info(&fci);
						os_memset(&fci.ip_addr, 0, sizeof(fci.ip_addr));
						os_memcpy((char *)&fci.ip_addr, (char *)ip_2_ip4(&n->ip_addr), sizeof(fci.ip_addr));
						os_memcpy((char *)&fci.netmask, (char *)ip_2_ip4(&n->netmask), sizeof(fci.netmask));
						os_memcpy((char *)&fci.gw, (char *)ip_2_ip4(&n->gw), sizeof(fci.gw));
						os_memcpy((char *)&fci.dns1, (char *)&n->dns1, sizeof(fci.dns1));
						wlan_write_fast_connect_info(&fci);
					}

#if !CONFIG_DISABLE_DEPRECIATED_WIFI_API
					if (sta_ipup_cb)
						sta_ipup_cb(NULL);

					if (sta_connected_func)
						(*sta_connected_func)();
#endif
				}
#endif // CONFIG_WIFI_ENABLE
			} else {
				// dhcp fail
#ifdef CONFIG_WIFI_ENABLE
#if !CONFIG_DISABLE_DEPRECIATED_WIFI_API
				if (n == &g_mlan.netif)
					wifi_netif_call_status_cb_when_sta_dhcp_timeout();
#endif
#endif // CONFIG_WIFI_ENABLE
			}
			}
		} else {
			// static IP success;
		}
	} else {
		// dhcp fail;
	}
}

#if LWIP_NETIF_EXT_STATUS_CALLBACK && LWIP_IPV6
static void
wm_netif_ipv6_status_callback(struct netif *netif, netif_nsc_reason_t reason, const netif_ext_callback_args_t *args)
{
	u8 *ipv6_addr;
	char ip6_str[40];
	s8_t addr_index;
	LWIP_UNUSED_ARG(args);

	if (reason & LWIP_NSC_IPV6_ADDR_STATE_CHANGED) {
		addr_index = args->ipv6_addr_state_changed.addr_index;
		ipv6_addr = (u8 *)(ip_2_ip6(&netif->ip6_addr[addr_index]))->addr;
		if (!ip6_addr_ispreferred(netif_ip6_addr_state(netif, addr_index)))
			return;
		snprintf(ip6_str, sizeof(ip6_str),
			 "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
			 ipv6_addr[0], ipv6_addr[1], ipv6_addr[2], ipv6_addr[3],
			 ipv6_addr[4], ipv6_addr[5], ipv6_addr[6], ipv6_addr[7],
			 ipv6_addr[8], ipv6_addr[9], ipv6_addr[10], ipv6_addr[11],
			 ipv6_addr[12], ipv6_addr[13], ipv6_addr[14], ipv6_addr[15]);

		if (ip6_addr_islinklocal(ip_2_ip6(&netif->ip6_addr[addr_index]))) {
			if (s_sta_ip6_ll_reported & (1U << addr_index))
				return;
			s_sta_ip6_ll_reported |= (1U << addr_index);
			LWIP_LOGD("ipv6_addr[%d] linklocal_addr: %s\r\n", addr_index, ip6_str);
			if (netif == &g_mlan.netif)
				wifi_netif_notify_sta_got_ip6_ll(addr_index, ip6_str);
			cif_handle_bk_cmd_ipv6_ind(netif);
		} else {
			if (s_sta_ip6_global_reported & (1U << addr_index))
				return;
			s_sta_ip6_global_reported |= (1U << addr_index);
			LWIP_LOGD("ipv6_addr[%d]: %s type:0x%x state:0x%x\r\n", addr_index, ip6_str,
				  netif->ip6_addr[addr_index].type, netif->ip6_addr_state[addr_index]);

			if (netif == &g_mlan.netif)
				wifi_netif_notify_sta_got_ip6_global(addr_index, ip6_str);
			cif_handle_bk_cmd_ipv6_ind(netif);
#if !CONFIG_DISABLE_DEPRECIATED_WIFI_API
			if (sta_ipup_cb)
				sta_ipup_cb(NULL);

			if (sta_connected_func)
				(*sta_connected_func)();
#endif

		}
	}
}
#endif /*LWIP_NETIF_EXT_STATUS_CALLBACK*/

static int check_iface_mask(void *handle, uint32_t ipaddr)
{
	uint32_t interface_ip, interface_mask;
	net_get_if_ip_addr(&interface_ip, handle);
	net_get_if_ip_mask(&interface_mask, handle);
	if (interface_ip > 0)
		if ((interface_ip & interface_mask) ==
			(ipaddr & interface_mask))
			return 0;
	return -1;
}

void *net_ip_to_interface(uint32_t ipaddr)
{
	int ret;
	void *handle;

	/* Check mlan handle */
	handle = net_get_sta_handle();
	ret = check_iface_mask(handle, ipaddr);
	if (ret == 0)
		return handle;

	/* Check uap handle */
	handle = net_get_uap_handle();
	ret = check_iface_mask(handle, ipaddr);
	if (ret == 0)
		return handle;

	/* If more interfaces are added then above check needs to done for
	 * those newly added interfaces
	 */
	return NULL;
}

void *net_sock_to_interface(int sock)
{
	struct sockaddr_in peer;
	unsigned long peerlen = sizeof(struct sockaddr_in);
	void *req_iface = NULL;

	getpeername(sock, (struct sockaddr *)&peer, &peerlen);
	req_iface = net_ip_to_interface(peer.sin_addr.s_addr);
	return req_iface;
}

void *net_get_sta_handle(void)
{
	return &g_mlan.netif;
}

void *net_get_uap_handle(void)
{
	return &g_uap.netif;
}

#if CONFIG_P2P
void *net_get_p2p_go_handle(void)
{
	return &g_p2p_go.netif;
}

void *net_get_p2p_gc_handle(void)
{
	return &g_p2p_gc.netif;
}
#endif

#if CONFIG_BRIDGE
void *net_get_br_handle(void)
{
	return &g_br.netif;
}
#endif

void *net_get_netif_handle(uint8_t iface)
{
	return NULL;
}

void net_interface_up(void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	netifapi_netif_set_up(&if_handle->netif);
}

void net_interface_down(void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	netifapi_netif_set_down(&if_handle->netif);
}


void net_interface_dhcp_stop(void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	netifapi_dhcp_stop(&if_handle->netif);
	netif_set_status_callback(&if_handle->netif, NULL);
}

static void net_dns_servers_zero(void);

void sta_ip_down(void)
{
	if (sta_ip_start_flag) {
		LWIP_LOGI("sta ip down\r\n");

		sta_ip_start_flag = false;
		ip4_addr_set = 0;
		netif_set_status_callback(&g_mlan.netif, NULL);
		netifapi_dhcp_stop(&g_mlan.netif);
		netifapi_netif_set_down(&g_mlan.netif);
#if LWIP_IPV6
#if LWIP_NETIF_EXT_STATUS_CALLBACK
		netif_remove_ext_callback(&netif_ipv6_callback);
		s_sta_ip6_ll_reported = 0;
		s_sta_ip6_global_reported = 0;
#endif
		for (u8_t addr_idx = 1; addr_idx < LWIP_IPV6_NUM_ADDRESSES; addr_idx++) {
			netif_ip6_addr_set(&g_mlan.netif, addr_idx, (const ip6_addr_t *)IP6_ADDR_ANY);
			g_mlan.netif.ip6_addr_state[addr_idx] = IP6_ADDR_INVALID;
		}
		netif_ip6_addr_set(&g_mlan.netif, 0, (const ip6_addr_t *)IP6_ADDR_ANY);
		g_mlan.netif.ip6_addr_state[0] = IP6_ADDR_INVALID;
#if defined(CONFIG_WIFI_VNET_CONTROLLER)
		cif_send_ipv6_clear_ind(0);
#endif
#endif
		/* Drop active DNS only; sticky kept unless bk_netif_clear_dns_servers(). */
		net_dns_servers_zero();
	}
}

void sta_ip_start(void)
{
#ifdef CONFIG_WIFI_ENABLE
	struct wlan_ip_config address = { 0 };
	if (!sta_ip_start_flag) {
		LWIP_LOGI("sta ip start\r\n");
		sta_ip_start_flag = true;
		net_configure_address(&sta_ip_settings, net_get_sta_handle());
		return;
	}

	LWIP_LOGD("sta ip start: %pIn\n", &address.ipv4.address);
	net_get_if_addr(&address, net_get_sta_handle());
	if (wifi_netif_sta_is_connected() && address.ipv4.address)
		wifi_netif_notify_sta_got_ip(IP4);
#endif
}

#if CONFIG_BRIDGE
void bridge_set_ip_start_flag(bool enable)
{
	bridge_ip_start_flag = enable;
}

void bridge_ip_start(void)
{

	if (!bridge_ip_start_flag) {
		LWIP_LOGV("bridge ip start\r\n");
		bridge_ip_start_flag = true;
		net_configure_address(&br_ip_settings, net_get_br_handle());
		return;
	}
}

extern void bridgeif_deinit(struct netif *netif);
extern u8_t bridgeif_netif_client_id;

static void beken_reset_bridge(struct netif *netif)
{
	netif_set_client_data((struct netif *)net_get_sta_handle(), bridgeif_netif_client_id, NULL);
	netif_set_flags((struct netif *)net_get_sta_handle(), NETIF_FLAG_ETHARP);
	netif_set_client_data((struct netif *)net_get_uap_handle(), bridgeif_netif_client_id, NULL);
	netif_set_flags((struct netif *)net_get_uap_handle(), NETIF_FLAG_ETHARP);
#if LWIP_NETIF_CLIENT_DATA
	if (netif != NULL) {
		netif_set_client_data(netif, LWIP_NETIF_CLIENT_DATA_INDEX_DHCP, NULL);
	}
#else
	LWIP_UNUSED_ARG(netif);
#endif
	LWIP_LOGD("bridg ip down\r\n");
	netif_set_status_callback(&g_br.netif, NULL);
}

void bridge_netif_teardown(void)
{
	struct netif *br = (struct netif *)net_get_br_handle();

	if (br == NULL || br->state == NULL) {
		bridge_ip_start_flag = false;
		return;
	}

	netifapi_netif_common(br, beken_reset_bridge, NULL);
	netifapi_netif_remove(br);
	netifapi_netif_common(br, bridgeif_deinit, NULL);
#if LWIP_IPV6
	for (u8_t addr_idx = 1; addr_idx < LWIP_IPV6_NUM_ADDRESSES; addr_idx++) {
		netif_ip6_addr_set(&g_br.netif, addr_idx, (const ip6_addr_t *)IP6_ADDR_ANY);
		g_br.netif.ip6_addr_state[addr_idx] = IP6_ADDR_INVALID;
	}
#endif
	bridge_ip_start_flag = false;
}

void bridge_ip_stop(void)
{
	bridge_netif_teardown();
}

uint32_t bridge_ip_is_start(void)
{
	return bridge_ip_start_flag;
}
#endif

void sta_set_default_netif(void)
{
	netifapi_netif_set_default(net_get_sta_handle());
}

void ap_set_default_netif(void)
{
	// as the default netif is sta's netif, so ap need to send
	// boardcast or not sub net packets, need set ap netif before
	// send those packets, after finish sending, reset default netif
	// to sat's netif.
	netifapi_netif_set_default(net_get_uap_handle());
#ifdef CONFIG_WIFI_REAPETER
#if (IP_FORWARD && IP_NAPT)
	if (netif_is_up(&g_mlan.netif))
		netifapi_netif_set_default(net_get_sta_handle());
#endif
#endif
}

void reset_default_netif(void)
{
	if (sta_ip_is_start()) {
		netifapi_netif_set_default(net_get_sta_handle());
	} else {
		netifapi_netif_set_default(NULL);
	}
}

uint32_t sta_ip_is_start(void)
{
	return sta_ip_start_flag;
}

void uap_ip_down(void)
{
	if (uap_ip_start_flag) {
		LWIP_LOGD("uap ip down\r\n");
		uap_ip_start_flag = false;

		netifapi_netif_set_down(&g_uap.netif);
		netif_set_status_callback(&g_uap.netif, NULL);
#if CONFIG_P2P
		dhcp_server_stop_iface(net_get_uap_handle());
#else
		dhcp_server_stop();
#endif
	}
}

void uap_ip_start(void)
{
	if (uap_ip_start_flag) {
		/* VIF may have been recreated (channel change / restart with P2P GO). */
		netifapi_netif_set_down(&g_uap.netif);
		netif_set_status_callback(&g_uap.netif, NULL);
#if CONFIG_P2P
		dhcp_server_stop_iface(net_get_uap_handle());
#else
		dhcp_server_stop();
#endif
		uap_ip_start_flag = false;
	}

	LWIP_LOGV("uap ip start\r\n");
	uap_ip_start_flag = true;
	net_configure_address(&uap_ip_settings, net_get_uap_handle());
#if IP_NAPT
	ip_napt_enable(ip4_addr_get_u32(ip_2_ip4(&g_uap.ipaddr)), 1);
#endif
}

extern bk_err_t bk_wifi_p2p_get_mac(uint8_t *mac);

#if CONFIG_P2P
void p2p_go_ip_start(void)
{
	uint8_t mac[6] = {0};

	if (!p2p_go_ip_start_flag) {
		if (bk_wifi_p2p_get_mac(mac) == BK_OK) {
			memcpy(g_p2p_go.netif.hwaddr, mac, 6);
			g_p2p_go.netif.hwaddr_len = 6;
		}

		p2p_go_ip_start_flag = true;
		net_configure_address(&p2p_go_ip_settings, net_get_p2p_go_handle());
	}
#if CONFIG_P2P && CONFIG_WIFI_VNET_CONTROLLER
	cif_handle_bk_cmd_p2p_go_start_ind(mac);
#endif
}

void p2p_go_ip_down(void)
{
	if (p2p_go_ip_start_flag) {
#if CONFIG_P2P && CONFIG_WIFI_VNET_CONTROLLER
		cif_handle_bk_cmd_p2p_go_stop_ind();
#endif
		LWIP_LOGD("p2p_go ip down\r\n");
		p2p_go_ip_start_flag = false;

		netifapi_netif_set_down(&g_p2p_go.netif);
		netif_set_status_callback(&g_p2p_go.netif, NULL);
		dhcp_server_stop_iface(net_get_p2p_go_handle());
	}
}

uint32_t p2p_go_ip_is_start(void)
{
	return p2p_go_ip_start_flag;
}

void net_get_p2p_go_cfg_addr(struct wlan_ip_config *addr)
{
	if (!addr)
		return;

	os_memset(addr, 0, sizeof(*addr));
	addr->ipv4.address = p2p_go_ip_settings.address;
	addr->ipv4.gw = p2p_go_ip_settings.gw;
	addr->ipv4.netmask = p2p_go_ip_settings.netmask;
	addr->ipv4.dns1 = p2p_go_ip_settings.dns1;
}

void p2p_gc_ip_start(void)
{
	if (!p2p_gc_ip_start_flag) {
		p2p_gc_ip_start_flag = true;
		net_configure_address(&p2p_gc_ip_settings, net_get_p2p_gc_handle());
	}
}

void p2p_gc_ip_down(void)
{
	if (p2p_gc_ip_start_flag) {
		LWIP_LOGD("p2p_gc ip down\r\n");
		p2p_gc_ip_start_flag = false;
#if defined(CONFIG_WIFI_ENABLE) && defined(CONFIG_WIFI_VNET_CONTROLLER)
		p2p_gc_ip4_sent = 0;
#endif

		netif_set_status_callback(&g_p2p_gc.netif, NULL);
		netifapi_dhcp_stop(&g_p2p_gc.netif);
		netifapi_netif_set_down(&g_p2p_gc.netif);
	}
}

uint32_t p2p_gc_ip_is_start(void)
{
	return p2p_gc_ip_start_flag;
}
#endif /* CONFIG_P2P */

uint32_t uap_ip_is_start(void)
{
	return uap_ip_start_flag;
}

#define DEF_UAP_IP        0xc0a80a01UL /* 192.168.10.1 */

void ip_address_set(int iface, int dhcp, char *ip, char *mask, char *gw, char *dns)
{
	uint32_t tmp;
	struct ipv4_config addr;

	memset(&addr, 0, sizeof(struct ipv4_config));
	if (dhcp == 1) {
		addr.addr_type = ADDR_TYPE_DHCP;
	} else {
		addr.addr_type = ADDR_TYPE_STATIC;
		tmp = inet_addr((char *)ip);
		addr.address = (tmp);
		tmp = inet_addr((char *)mask);
		if (tmp == 0xFFFFFFFF)
			tmp = 0x00FFFFFF; // if not set valid netmask, set as 255.255.255.0
		addr.netmask = (tmp);
		tmp = inet_addr((char *)gw);
		addr.gw = (tmp);

		tmp = inet_addr((char *)dns);
		addr.dns1 = (tmp);
	}

	if (iface == 0)
		memcpy(&uap_ip_settings, &addr, sizeof(addr));
	else if (iface == 1) // Station
		memcpy(&sta_ip_settings, &addr, sizeof(addr));
#if CONFIG_BRIDGE
	else if (iface == 2)
		memcpy(&br_ip_settings, &addr, sizeof(addr));
#endif
}

bk_err_t bk_wifi_get_ip_status(IPStatusTypedef *outNetpara, WiFi_Interface inInterface)
{
	bk_err_t ret = kNoErr;
	struct wlan_ip_config addr;

	os_memset(&addr, 0, sizeof(struct wlan_ip_config));

	switch (inInterface) {
	case BK_SOFT_AP:
		net_get_if_addr(&addr, net_get_uap_handle());
		net_get_if_macaddr(outNetpara->mac, net_get_uap_handle());
		break;

	case BK_STATION:
		net_get_if_addr(&addr, net_get_sta_handle());
		net_get_if_macaddr(outNetpara->mac, net_get_sta_handle());
		break;

	default:
		ret = kGeneralErr;
		break;
	}

	if (ret == kNoErr) {
		outNetpara->dhcp = addr.ipv4.addr_type;
		os_strcpy(outNetpara->ip, inet_ntoa(addr.ipv4.address));
		os_strcpy(outNetpara->mask, inet_ntoa(addr.ipv4.netmask));
		os_strcpy(outNetpara->gate, inet_ntoa(addr.ipv4.gw));
		os_strcpy(outNetpara->dns, inet_ntoa(addr.ipv4.dns1));
	}

	return ret;
}

void sta_ip_mode_set(int dhcp)
{
	if (dhcp == 1) {
		ip_address_set(1, DHCP_CLIENT, NULL, NULL, NULL, NULL);
	} else if (dhcp == 2) {
		uint32_t use_fast_dhcp = 0;
		#if !CONFIG_STA_USE_STATIC_IP
		{
			/* read stored IP from flash as the static IP */
			struct wlan_fast_connect_info fci = {0};
			wlan_read_fast_connect_info(&fci);
			if ((fci.ip_addr[0] != 0) && (fci.ip_addr[0] != 0xFF))
			{
				struct ipv4_config* n = &sta_ip_settings;
				n->addr_type = ADDR_TYPE_FAST_DHCP;
				os_memcpy((char *)&n->address, (char *)&fci.ip_addr, sizeof(fci.ip_addr));
				os_memcpy((char *)&n->netmask, (char *)&fci.netmask, sizeof(fci.netmask));
				os_memcpy((char *)&n->gw, (char *)&fci.gw, sizeof(fci.gw));
				os_memcpy((char *)&n->dns1, (char *)&fci.dns1, sizeof(fci.dns1));
				use_fast_dhcp = 1;
			}
		}
		#endif // !CONFIG_STA_USE_STATIC_IP
		if(use_fast_dhcp == 0)
			ip_address_set(1, DHCP_CLIENT, NULL, NULL, NULL, NULL);
	} else {
		IPStatusTypedef ipStatus;
		bk_err_t ret = kNoErr;
		os_memset(&ipStatus, 0x0, sizeof(IPStatusTypedef));
		ret = bk_wifi_get_ip_status(&ipStatus, BK_STATION);
		if (ret == kNoErr)
			ip_address_set(1, DHCP_DISABLE, ipStatus.ip, ipStatus.mask, ipStatus.gate, ipStatus.dns);
	}
}

void net_restart_dhcp(void)
{
	if (!sta_ip_is_start()) {
		LWIP_LOGD("bk wifi sta is not started or disconnected\r\n");
		return;
	}
	sta_ip_down();
	ip_address_set(BK_STATION, DHCP_CLIENT, NULL, NULL, NULL, NULL);
	sta_ip_start();
}

int net_configure_address(struct ipv4_config *addr, void *intrfc_handle)
{
	if (!intrfc_handle)
		return -1;

	struct iface *if_handle = (struct iface *)intrfc_handle;

	char *ip_type = NULL;
	if(addr->addr_type == ADDR_TYPE_DHCP)
		ip_type = "DHCP client";
	else if(addr->addr_type == ADDR_TYPE_STATIC)
		ip_type = "Static IP";
	else if(addr->addr_type == ADDR_TYPE_FAST_DHCP)
		ip_type = "Fast DHCP client";

	LWIP_LOGD("configuring iface %s (with %s)\n", if_handle->name, ip_type);
	netifapi_netif_set_down(&if_handle->netif);

	/* De-register previously registered DHCP Callback for correct
	 * address configuration.
	 */
	netif_set_status_callback(&if_handle->netif, NULL);

	switch (addr->addr_type) {
	case ADDR_TYPE_STATIC:
#ifdef CONFIG_WFA_CERT
		/* if set to static IP, disable DHCP client */
		netifapi_dhcp_stop(&if_handle->netif);
#endif
		ip_addr_set_ip4_u32(&if_handle->ipaddr, addr->address);
		ip_addr_set_ip4_u32(&if_handle->nmask, addr->netmask);
		ip_addr_set_ip4_u32(&if_handle->gw, addr->gw);

		netifapi_netif_set_addr(&if_handle->netif, ip_2_ip4(&if_handle->ipaddr),
								ip_2_ip4(&if_handle->nmask), ip_2_ip4(&if_handle->gw));

		if (if_handle == &g_mlan) {
			netif_set_status_callback(&if_handle->netif, wm_netif_status_static_callback);
			netifapi_netif_set_up(&if_handle->netif);
			net_configure_dns(if_handle, (struct wlan_ip_config *)addr);
#if CONFIG_BRIDGE
		} else if (if_handle == &g_br) {
			netifapi_netif_set_default(net_get_br_handle());
#endif
		} else {
			/*AP never configure DNS server address!!!*/
			netifapi_netif_set_up(&if_handle->netif);
		}
		break;

	case ADDR_TYPE_DHCP:
	case ADDR_TYPE_FAST_DHCP:
		/* Reset the address since we might be transitioning from static to DHCP */
		memset(&if_handle->ipaddr, 0, sizeof(ip_addr_t));
		memset(&if_handle->nmask, 0, sizeof(ip_addr_t));
		memset(&if_handle->gw, 0, sizeof(ip_addr_t));
		netifapi_netif_set_addr(&if_handle->netif, ip_2_ip4(&if_handle->ipaddr),
				ip_2_ip4(&if_handle->nmask), ip_2_ip4(&if_handle->gw));
		ip4_addr_set = 0;
		netif_set_status_callback(&if_handle->netif, wm_netif_status_callback);
#if LWIP_NETIF_EXT_STATUS_CALLBACK && LWIP_IPV6
		netif_add_ext_callback(&netif_ipv6_callback, wm_netif_ipv6_status_callback);
#endif
		netifapi_netif_set_up(&if_handle->netif);
		netifapi_dhcp_start(&if_handle->netif);
		break;

	default:
		break;
	}
	/* Finally this should send the following event. */
	if (if_handle == &g_mlan) {
		// static IP up;

		/* XXX For DHCP, the above event will only indicate that the
		 * DHCP address obtaining process has started. Once the DHCP
		 * address has been obtained, another event,
		 * WD_EVENT_NET_DHCP_CONFIG, should be sent to the wlcmgr.
		 */
		up_iface = 1;

		// we always set sta netif as the default.
		sta_set_default_netif();
#if CONFIG_P2P
	} else if (if_handle == &g_p2p_gc) {
		up_iface = 0;
	} else if (if_handle == &g_p2p_go) {
		dhcp_server_start(net_get_p2p_go_handle());
		up_iface = 0;
#endif
	} else if (if_handle == &g_uap) {
		dhcp_server_start(net_get_uap_handle());
		ap_set_default_netif();
		up_iface = 0;
	} else {
		up_iface = 0;
	}

	return 0;
}

struct ipv4_config* bk_wifi_get_sta_settings(void)
{
	return &sta_ip_settings;
}

int net_get_if_addr(struct wlan_ip_config *addr, void *intrfc_handle)
{
	const ip_addr_t *tmp;
	struct iface *if_handle = (struct iface *)intrfc_handle;

	if (netif_is_up(&if_handle->netif)) {
		if (if_handle == &g_mlan) {
			/* STA Mode */
			addr->ipv4.address = ip_addr_get_ip4_u32(&if_handle->netif.ip_addr);
			addr->ipv4.netmask = ip_addr_get_ip4_u32(&if_handle->netif.netmask);
			addr->ipv4.gw = ip_addr_get_ip4_u32(&if_handle->netif.gw);

			tmp = dns_getserver(0);
			addr->ipv4.dns1 = ip_addr_get_ip4_u32(tmp);
			tmp = dns_getserver(1);
			addr->ipv4.dns2 = ip_addr_get_ip4_u32(tmp);
		} else {
			/* SoftAP Mode */
			addr->ipv4.address = ip_addr_get_ip4_u32(&if_handle->netif.ip_addr);
			addr->ipv4.netmask = ip_addr_get_ip4_u32(&if_handle->netif.netmask);
			addr->ipv4.gw = ip_addr_get_ip4_u32(&if_handle->netif.gw);
		}
	}

	return 0;
}

int net_get_if_macaddr(void *macaddr, void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	os_memcpy(macaddr, &if_handle->netif.hwaddr[0], if_handle->netif.hwaddr_len);

	return 0;
}

#ifdef CONFIG_IPV6
int net_get_if_ipv6_addr(struct wlan_ip_config *addr, void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;
	int i;

	for (i = 0; i < MAX_IPV6_ADDRESSES; i++) {
		memcpy(&addr->ipv6[i].address,
			   ip_2_ip6(&(if_handle->netif.ip6_addr[i])), 16);
		addr->ipv6[i].addr_state = if_handle->netif.ip6_addr_state[i];
	}
	/* TODO carry out more processing based on IPv6 fields in netif */
	return 0;
}

int net_get_if_ipv6_pref_addr(struct wlan_ip_config *addr, void *intrfc_handle)
{
	int i, ret = 0;
	struct iface *if_handle = (struct iface *)intrfc_handle;

	for (i = 0; i < MAX_IPV6_ADDRESSES; i++) {
		if (if_handle->netif.ip6_addr_state[i] == IP6_ADDR_PREFERRED) {
			memcpy(&addr->ipv6[ret++].address,
				   &(if_handle->netif.ip6_addr[i]), 16);
		}
	}
	return ret;
}
#endif /* CONFIG_IPV6 */

int net_get_if_ip_addr(uint32_t *ip, void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	*ip = ip_addr_get_ip4_u32(&if_handle->netif.ip_addr);
	return 0;
}

int net_get_if_gw_addr(uint32_t *ip, void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	*ip = ip_addr_get_ip4_u32(&if_handle->netif.gw);

	return 0;
}

int net_get_if_ip_mask(uint32_t *nm, void *intrfc_handle)
{
	struct iface *if_handle = (struct iface *)intrfc_handle;

	*nm = ip_addr_get_ip4_u32(&if_handle->netif.netmask);
	return 0;
}

/* Sticky DNS override: survives DHCP / RDNSS so CP HTTP keepalive can use custom DNS. */
#if DNS_IPV4_SERVER_SLOTS > NETIF_DNS_SERVER_MAX
#error "DNS_IPV4_SERVER_SLOTS exceeds NETIF_DNS_SERVER_MAX"
#endif
#if CONFIG_IPV6 && (DNS_IPV6_SERVER_SLOTS > NETIF_DNS_SERVER_MAX)
#error "DNS_IPV6_SERVER_SLOTS exceeds NETIF_DNS_SERVER_MAX"
#endif

static uint8_t s_dns_override_v4_en;
static uint8_t s_dns_override_v4_cnt;
static uint32_t s_dns_override_v4[DNS_IPV4_SERVER_SLOTS];
#if CONFIG_IPV6
static uint8_t s_dns_override_v6_en;
static uint8_t s_dns_override_v6_cnt;
static ip_addr_t s_dns_override_v6[DNS_IPV6_SERVER_SLOTS];
#endif

static void net_dns_servers_zero_v4(void)
{
	u8_t i;

	for (i = 0; i < DNS_IPV4_SERVER_SLOTS && i < DNS_MAX_SERVERS; i++)
		dns_setserver(i, NULL);
}

#if CONFIG_IPV6
static void net_dns_servers_zero_v6(void)
{
	u8_t i;

	for (i = 0; i < DNS_IPV6_SERVER_SLOTS &&
	     (DNS_IPV6_SERVER_BASE + i) < DNS_MAX_SERVERS; i++)
		dns_setserver((u8_t)(DNS_IPV6_SERVER_BASE + i), NULL);
}
#endif

static void net_dns_servers_zero(void)
{
	net_dns_servers_zero_v4();
#if CONFIG_IPV6
	net_dns_servers_zero_v6();
#endif
}

void net_dns_override_apply_v4(void)
{
	ip_addr_t tmp;
	u8_t i;

	if (!s_dns_override_v4_en)
		return;
	for (i = 0; i < DNS_IPV4_SERVER_SLOTS && i < DNS_MAX_SERVERS; i++) {
		ip_addr_set_ip4_u32(&tmp, s_dns_override_v4[i]);
		dns_setserver(i, &tmp);
	}
}

#if CONFIG_IPV6
void net_dns_override_apply_v6(void)
{
	u8_t i;

	if (!s_dns_override_v6_en)
		return;
	for (i = 0; i < DNS_IPV6_SERVER_SLOTS &&
	     (DNS_IPV6_SERVER_BASE + i) < DNS_MAX_SERVERS; i++) {
		dns_setserver((u8_t)(DNS_IPV6_SERVER_BASE + i),
			      &s_dns_override_v6[i]);
	}
}
#endif

int net_dns_override_enabled(void)
{
	return s_dns_override_v4_en;
}

uint32_t net_dns_override_get(uint8_t idx)
{
	if (idx >= DNS_IPV4_SERVER_SLOTS || !s_dns_override_v4_en)
		return 0;
	return s_dns_override_v4[idx];
}

/* Parse all entries first; commit only on full success (no half-write). */
static int net_dns_override_store_v4(const char *servers[], uint8_t count)
{
	ip_addr_t addr;
	uint32_t tmp[DNS_IPV4_SERVER_SLOTS];
	uint32_t last = 0;
	u8_t i, n;

	if (!servers || count == 0)
		return -1;

	n = count;
	if (n > DNS_IPV4_SERVER_SLOTS)
		n = DNS_IPV4_SERVER_SLOTS;

	for (i = 0; i < n; i++) {
		if (!servers[i] || !servers[i][0] ||
		    !ipaddr_aton(servers[i], &addr) ||
		    !IP_IS_V4_VAL(addr) || ip_addr_isany(&addr))
			return -1;
		last = ip_addr_get_ip4_u32(&addr);
		tmp[i] = last;
	}
	for (; i < DNS_IPV4_SERVER_SLOTS; i++)
		tmp[i] = last;

	os_memcpy(s_dns_override_v4, tmp, sizeof(tmp));
	s_dns_override_v4_cnt = n;
	s_dns_override_v4_en = 1;
	return 0;
}

#if CONFIG_IPV6
static int net_dns_override_store_v6(const char *servers[], uint8_t count)
{
	ip_addr_t addr, last;
	ip_addr_t tmp[DNS_IPV6_SERVER_SLOTS];
	u8_t i, n;

	if (!servers || count == 0)
		return -1;

	n = count;
	if (n > DNS_IPV6_SERVER_SLOTS)
		n = DNS_IPV6_SERVER_SLOTS;

	ip_addr_set_zero_ip6(&last);
	for (i = 0; i < n; i++) {
		if (!servers[i] || !servers[i][0] ||
		    !ipaddr_aton(servers[i], &addr) ||
		    !IP_IS_V6_VAL(addr) || ip_addr_isany(&addr))
			return -1;
		tmp[i] = addr;
		last = addr;
	}
	for (; i < DNS_IPV6_SERVER_SLOTS; i++)
		tmp[i] = last;

	os_memcpy(s_dns_override_v6, tmp, sizeof(tmp));
	s_dns_override_v6_cnt = n;
	s_dns_override_v6_en = 1;
	return 0;
}
#endif

int net_dns_override_set(const char *servers[], uint8_t count)
{
	u8_t i;

	if (net_dns_override_store_v4(servers, count) != 0)
		return -1;
	net_dns_override_apply_v4();
	for (i = 0; i < s_dns_override_v4_cnt; i++)
		LWIP_LOGI("dns v4 override[%u]: %s\r\n", i, servers[i]);
	return 0;
}

#if CONFIG_IPV6
int net_dns_override_set_v6(const char *servers[], uint8_t count)
{
	u8_t i;

	if (net_dns_override_store_v6(servers, count) != 0)
		return -1;
	net_dns_override_apply_v6();
	for (i = 0; i < s_dns_override_v6_cnt; i++)
		LWIP_LOGI("dns v6 override[%u]: %s\r\n", i, servers[i]);
	return 0;
}
#endif

void net_dns_override_clear(void)
{
	s_dns_override_v4_en = 0;
	s_dns_override_v4_cnt = 0;
	os_memset(s_dns_override_v4, 0, sizeof(s_dns_override_v4));
#if CONFIG_IPV6
	s_dns_override_v6_en = 0;
	s_dns_override_v6_cnt = 0;
	os_memset(s_dns_override_v6, 0, sizeof(s_dns_override_v6));
#endif
	net_dns_servers_zero();
	LWIP_LOGI("dns override cleared\r\n");
}

int net_dns_override_from_config(const netif_dns_config_t *cfg)
{
	const char *v4_ptrs[NETIF_DNS_SERVER_MAX];
#if CONFIG_IPV6
	const char *v6_ptrs[NETIF_DNS_SERVER_MAX];
#endif
	/* Staging: validate both families before touching sticky / slots. */
	uint32_t stage_v4[DNS_IPV4_SERVER_SLOTS];
#if CONFIG_IPV6
	ip_addr_t stage_v6[DNS_IPV6_SERVER_SLOTS];
	u8_t stage_v6_cnt = 0;
#endif
	u8_t stage_v4_cnt = 0;
	u8_t i, n;
	ip_addr_t addr;
	uint32_t last4 = 0;
#if CONFIG_IPV6
	ip_addr_t last6;
#endif

	if (!cfg)
		return -1;

	if (!cfg->v4_en && !cfg->v6_en) {
		net_dns_override_clear();
		return 0;
	}

	/* ---- validate / stage (no sticky mutation on failure) ---- */
	if (cfg->v4_en) {
		if (cfg->dns4_cnt == 0 || cfg->dns4_cnt > NETIF_DNS_SERVER_MAX)
			return -1;
		n = cfg->dns4_cnt;
		if (n > DNS_IPV4_SERVER_SLOTS)
			n = DNS_IPV4_SERVER_SLOTS;
		for (i = 0; i < cfg->dns4_cnt; i++)
			v4_ptrs[i] = cfg->dns4[i];
		for (i = 0; i < n; i++) {
			if (!v4_ptrs[i] || !v4_ptrs[i][0] ||
			    !ipaddr_aton(v4_ptrs[i], &addr) ||
			    !IP_IS_V4_VAL(addr) || ip_addr_isany(&addr))
				return -1;
			last4 = ip_addr_get_ip4_u32(&addr);
			stage_v4[i] = last4;
		}
		for (; i < DNS_IPV4_SERVER_SLOTS; i++)
			stage_v4[i] = last4;
		stage_v4_cnt = n;
	}

#if CONFIG_IPV6
	if (cfg->v6_en) {
		if (cfg->dns6_cnt == 0 || cfg->dns6_cnt > NETIF_DNS_SERVER_MAX)
			return -1;
		n = cfg->dns6_cnt;
		if (n > DNS_IPV6_SERVER_SLOTS)
			n = DNS_IPV6_SERVER_SLOTS;
		for (i = 0; i < cfg->dns6_cnt; i++)
			v6_ptrs[i] = cfg->dns6[i];
		ip_addr_set_zero_ip6(&last6);
		for (i = 0; i < n; i++) {
			if (!v6_ptrs[i] || !v6_ptrs[i][0] ||
			    !ipaddr_aton(v6_ptrs[i], &addr) ||
			    !IP_IS_V6_VAL(addr) || ip_addr_isany(&addr))
				return -1;
			stage_v6[i] = addr;
			last6 = addr;
		}
		for (; i < DNS_IPV6_SERVER_SLOTS; i++)
			stage_v6[i] = last6;
		stage_v6_cnt = n;
	}
#endif

	/* ---- commit + slot update ---- */
	if (cfg->v4_en) {
		os_memcpy(s_dns_override_v4, stage_v4, sizeof(stage_v4));
		s_dns_override_v4_cnt = stage_v4_cnt;
		s_dns_override_v4_en = 1;
		net_dns_override_apply_v4();
	} else {
		s_dns_override_v4_en = 0;
		s_dns_override_v4_cnt = 0;
		os_memset(s_dns_override_v4, 0, sizeof(s_dns_override_v4));
		net_dns_servers_zero_v4();
	}

#if CONFIG_IPV6
	if (cfg->v6_en) {
		os_memcpy(s_dns_override_v6, stage_v6, sizeof(stage_v6));
		s_dns_override_v6_cnt = stage_v6_cnt;
		s_dns_override_v6_en = 1;
		net_dns_override_apply_v6();
	} else {
		s_dns_override_v6_en = 0;
		s_dns_override_v6_cnt = 0;
		os_memset(s_dns_override_v6, 0, sizeof(s_dns_override_v6));
		net_dns_servers_zero_v6();
	}
#endif
	return 0;
}

void net_configure_dns(struct iface *if_handle, struct wlan_ip_config *ip)
{
	ip_addr_t tmp;
	u8_t i;

	if (ip->ipv4.addr_type == ADDR_TYPE_STATIC) {
		if (net_dns_override_enabled()) {
			ip->ipv4.dns1 = net_dns_override_get(0);
#if DNS_IPV4_SERVER_SLOTS > 1
			ip->ipv4.dns2 = net_dns_override_get(1);
#endif
		}
		if (ip->ipv4.dns1 == 0) {
			if (if_handle == &g_mlan && bk_feature_fast_dhcp_enable()) {
#ifdef CONFIG_WIFI_ENABLE
				struct wlan_fast_connect_info fci = {0};
				wlan_read_fast_connect_info(&fci);
				os_memcpy((char *)&ip->ipv4.dns1, (char *)&fci.dns1, sizeof(fci.dns1));
#endif
			} else {
				ip->ipv4.dns1 = ip->ipv4.gw;
			}
		}
		if (ip->ipv4.dns2 == 0)
			ip->ipv4.dns2 = ip->ipv4.dns1;

		for (i = 0; i < DNS_IPV4_SERVER_SLOTS && i < DNS_MAX_SERVERS; i++) {
			ip_addr_set_ip4_u32(&tmp, (i == 0) ? ip->ipv4.dns1 : ip->ipv4.dns2);
			dns_setserver(i, &tmp);
		}
	} else {
		/* DHCP path: re-apply IPv4 sticky after stack may have set DNS. */
		net_dns_override_apply_v4();
	}

	/* DNS MAX Retries should be configured in lwip/dns.c to 3/4 */
	/* DNS Cache size of about 4 is sufficient */
}

void net_wlan_initial(void)
{
	net_ipv4stack_init();

#ifdef CONFIG_IPV6
	net_ipv6stack_init(&g_mlan.netif);
#endif /* CONFIG_IPV6 */

#if CONFIG_MDNS
	mdns_resp_init();
#endif
}

#if CONFIG_P2P
extern bool mac_vif_mgmt_interface_is_configured_for_p2p(void *vif);
#endif

/* Map a vif to its netif: the vif type + p2p flag is authoritative, the MAC
 * alone cannot tell an infra sta vif from a p2p one. */
static struct iface *net_wlan_iface_by_vif(void *vif, bool *is_p2p)
{
	netif_if_t type = wifi_netif_vif_to_netif_type(vif);

	if (type == NETIF_IF_INVALID)
		return NULL;
#if CONFIG_P2P
	if (mac_vif_mgmt_interface_is_configured_for_p2p(vif)) {
		if (is_p2p)
			*is_p2p = true;
		return (type == NETIF_IF_AP) ? &g_p2p_go : &g_p2p_gc;
	}
#endif
	if (is_p2p)
		*is_p2p = false;
	return (type == NETIF_IF_AP) ? &g_uap : &g_mlan;
}

/* Add the netif only once, then only refresh the vif binding, because p2p
 * vifs are recreated on every enable/disable. */
static err_t net_wlan_add_iface(struct iface *wlan_if, void *vif)
{
	struct netif *n;
	err_t err;

	for (n = netif_list; n != NULL; n = n->next) {
		if (n != &wlan_if->netif)
			continue;
		wlan_if->netif.state = vif;
		if (vif) {
			u8 *vif_mac = wifi_netif_vif_to_mac(vif);

			wifi_netif_set_vif_private_data(vif, &wlan_if->netif);
			if (vif_mac)
				memcpy(wlan_if->netif.hwaddr, vif_mac, ETH_ALEN);
		}
		LWIP_LOGI("netif vif%d already added, refresh\n",
		          wifi_netif_vif_to_vifid(vif));
		return ERR_OK;
	}

	ip_addr_set_ip4_u32(&wlan_if->ipaddr, INADDR_ANY);
	err = netifapi_netif_add(&wlan_if->netif,
		ip_2_ip4(&wlan_if->ipaddr), ip_2_ip4(&wlan_if->ipaddr),
		ip_2_ip4(&wlan_if->ipaddr), vif, wlanif_init, tcpip_input);
	if (err) {
		LWIP_LOGE("net_wlan_add_netif failed(%d)\n", err);
		return err;
	}
	wifi_netif_set_vif_private_data(vif, &wlan_if->netif);
#if CONFIG_IPV6
	if (wlan_if == &g_mlan) {
		netif_create_ip6_linklocal_address(&wlan_if->netif, 1);
		netif_set_ip6_autoconfig_enabled(&wlan_if->netif, 1);
	}
#endif
	LWIP_LOGV("add vif%d\n", wifi_netif_vif_to_vifid(vif));
	return ERR_OK;
}

int net_wlan_add_netif(uint8_t *mac)
{
	struct iface *wlan_if;
	void *vif = wifi_netif_mac_to_vif(mac);

	/* Called after the role vif is created (sta/ap enable, vif recreate). */
	if (!vif)
		return ERR_ARG;

	wlan_if = net_wlan_iface_by_vif(vif, NULL);
	if (!wlan_if) {
		LWIP_LOGE("unknown netif\r\n");
		return ERR_ARG;
	}
	return net_wlan_add_iface(wlan_if, vif);
}

/* Remove a dynamic (p2p) netif.  The fixed sta/ap netifs stay linked for the
 * whole runtime and must be unbound with net_wlan_unbind_netif() instead. */
int net_wlan_remove_netif(uint8_t *mac)
{
	void *vif = wifi_netif_mac_to_vif(mac);
	struct iface *wlan_if;
	bool is_p2p = false;
	err_t err;

	if (!vif)
		return ERR_ARG;

	wlan_if = net_wlan_iface_by_vif(vif, &is_p2p);
	if (!wlan_if || !is_p2p) {
		LWIP_LOGD("remove netif, vif%d is not a p2p netif\n",
		          wifi_netif_vif_to_vifid(vif));
		return ERR_ARG;
	}

	err = netifapi_netif_remove(&wlan_if->netif);
	if (err != ERR_OK) {
		LWIP_LOGE("remove netif, failed(%d)\n", err);
		return err;
	}
	wlan_if->netif.state = NULL;
	wifi_netif_set_vif_private_data(vif, NULL);
	LWIP_LOGD("remove vif%d\n", wifi_netif_vif_to_vifid(vif));
	return ERR_OK;
}

/* Unbind the netif from the vif which is about to be destroyed: p2p netifs are
 * dynamic and get removed, fixed sta/ap netifs only lose the binding. */
int net_wlan_unbind_netif(uint8_t *mac)
{
	void *vif = wifi_netif_mac_to_vif(mac);
	struct iface *wlan_if;
	bool is_p2p = false;

	if (!vif) {
		/* ERR_ARG is also the "already cleaned up" answer expected by
		 * the callers, keep it out of the error log. */
		LWIP_LOGD("unbind netif, vif%d not found\n",
		          wifi_netif_mac_to_vifid(mac));
		return ERR_ARG;
	}

	wlan_if = net_wlan_iface_by_vif(vif, &is_p2p);
	if (!wlan_if) {
		LWIP_LOGE("unknown netif\r\n");
		return ERR_ARG;
	}

	if (is_p2p)
		return net_wlan_remove_netif(mac);

	wlan_if->netif.state = NULL;
	wifi_netif_set_vif_private_data(vif, NULL);
	LWIP_LOGD("keep fixed netif for vif%d\n", wifi_netif_vif_to_vifid(vif));
	return ERR_OK;
}

#if CONFIG_WIFI6_CODE_STACK
bool etharp_tmr_flag = false;
#if CONFIG_BRIDGE
bool g_bk_ap_connected = false;
#endif
void net_begin_send_arp_reply(bool is_send_arp, bool is_allow_send_req)
{
#if CONFIG_BRIDGE
	// If connected to beken repeater, don't send arp response
	if (g_bk_ap_connected)
		return;
#endif
	//send reply
	if (is_send_arp && !is_allow_send_req) {
		etharp_tmr_flag = true;
		LWIP_LOGD("send reply %s\n", __func__);
	}
	//stop send reply
	if (!is_send_arp && is_allow_send_req) {
		etharp_tmr_flag = false;
		LWIP_LOGD("stop send reply %s\n", __func__);
		return;
	}
	etharp_reply();
}
#endif

