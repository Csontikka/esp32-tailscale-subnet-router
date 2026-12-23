/* Phase 1.5e exit-node default-route supervisor.
 *
 * 1.5c (Tailscale CGNAT routing for AP -> tailnet) works automatically:
 * the WG netif holds our 100.x.y.z/10 address, so lwIP's standard
 * subnet-match in ip4_route() sends any 100.x.x.x destination there.
 *
 * 1.5e (exit-node mode) needs the *default* route to point at the WG
 * netif. Internet traffic from AP clients then gets NAPT-ed into the
 * tunnel for the chosen exit node to forward out. The WG netif's own
 * encapsulated UDP packets must NOT use that default route (they would
 * loop back into the tunnel), so we pin the WG UDP socket to the
 * upstream STA netif via wireguardif_set_upstream_netif().
 *
 * A background task watches tailscale_exit_node_ip and the WG/STA
 * netif state and flips netif_default + the WG UDP pin in lockstep.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "captive_portal.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "lwip/err.h"
#include "lwip/tcpip.h"
#include "lwip/dns.h"
#include "lwip/dhcp.h"
#include "lwip/udp.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps — PSRAM stack */
#include "esp_heap_caps.h"            /* MALLOC_CAP_SPIRAM */
#include "nvs.h"
#include "nvs_params.h"               /* NVS_NAMESPACE */

#include "lwip_route_hook.h"
#include "dns_relay.h"
#include "microlink.h"
#include "tailscale_config.h"
#include "ping/ping_sock.h"

static const char *TAG = "exit_route";

/* Exit-node selection from tailscale_manager (0 = disabled). */
extern uint32_t tailscale_exit_node_ip;

/* Tailscale CGNAT: 100.64.0.0/10 */
#define TAILSCALE_CGNAT_NET   0x64400000UL
#define TAILSCALE_CGNAT_MASK  0xFFC00000UL

static inline bool ip_in_cgnat(uint32_t ip_host_order)
{
    return (ip_host_order & TAILSCALE_CGNAT_MASK) == TAILSCALE_CGNAT_NET;
}

/* RFC 1918 private space. This used to be spelled out inline four times --
 * twice in the live hook, twice in route_explain() -- so one definition keeps
 * the /diag explanation from drifting away from the decision it describes. */
static inline bool ip_is_rfc1918(uint32_t ip_host_order)
{
    return ((ip_host_order & 0xFF000000UL) == 0x0A000000UL) ||   /* 10/8      */
           ((ip_host_order & 0xFFF00000UL) == 0xAC100000UL) ||   /* 172.16/12 */
           ((ip_host_order & 0xFFFF0000UL) == 0xC0A80000UL);     /* 192.168/16 */
}

/* The WireGuard tunnel netif. wireguardif names it "wg" (the same test
 * tailscale_mtu.c and the SNMP agent use). Identified by name, not by a
 * 100.64.0.0/10 address: an uplink can legitimately hold a CGNAT address too
 * (Starlink, many LTE/5G routers, some ISPs), and whichever of the two came
 * first in netif_list used to be taken for the tunnel -- the uplink itself
 * whenever the tunnel had no address yet. */
static inline bool netif_is_wg(const struct netif *n)
{
    return n && n->name[0] == 'w' && n->name[1] == 'g';
}

static struct netif *find_wg_netif(void)
{
    extern struct netif *netif_list;
    for (struct netif *n = netif_list; n; n = n->next) {
        if (!netif_is_wg(n)) continue;
        const ip4_addr_t *addr = netif_ip4_addr(n);
        if (addr == NULL || ip4_addr_isany_val(*addr)) continue;
        return n;
    }
    return NULL;
}

/* esp-netif names AP interfaces "ap" and STA interfaces "st". */
static inline bool netif_is_ap(const struct netif *n)
{
    return n && n->name[0] == 'a' && n->name[1] == 'p';
}

static inline bool netif_is_sta(const struct netif *n)
{
    return n && n->name[0] == 's' && n->name[1] == 't';
}

/* An interface that leaves the router outside the tunnel: the Wi-Fi STA, or
 * the Ethernet, USB or PPP uplink of another build. lwIP's loopback is "lo". */
static inline bool netif_is_uplink(const struct netif *n)
{
    return n && !netif_is_wg(n) && !netif_is_ap(n) &&
           !(n->name[0] == 'l' && n->name[1] == 'o');
}

static struct netif *find_sta_netif(void)
{
    extern struct netif *netif_list;
    for (struct netif *n = netif_list; n; n = n->next) {
        if (netif_is_sta(n) && netif_is_up(n) && netif_is_link_up(n)) {
            return n;
        }
    }
    return NULL;
}

/* The real (non-tunnel) interface whose own prefix holds dst, or NULL. The
 * longest prefix wins: a wide uplink such as 192.168.0.0/16 can cover the AP
 * subnet, whose clients must stay on the AP. */
static struct netif *find_onlink_netif(uint32_t dst_hbo)
{
    extern struct netif *netif_list;
    struct netif *best = NULL;
    uint32_t best_mask = 0;
    for (struct netif *n = netif_list; n; n = n->next) {
        if (netif_is_wg(n) || !netif_is_up(n) || !netif_is_link_up(n)) continue;
        const ip4_addr_t *addr = netif_ip4_addr(n);
        const ip4_addr_t *mask = netif_ip4_netmask(n);
        if (addr == NULL || mask == NULL || ip4_addr_isany_val(*addr)) continue;
        uint32_t mask_hbo = lwip_ntohl(mask->addr);
        if (((dst_hbo ^ lwip_ntohl(addr->addr)) & mask_hbo) == 0 && mask_hbo > best_mask) {
            best = n;
            best_mask = mask_hbo;
        }
    }
    return best;
}

/* Tailnet addresses of every known peer (network byte order), published by
 * the route supervisor in TCP/IP context. The tunnel netif only exists once
 * the control plane has answered (seconds after boot, and not at all while the
 * uplink blocks it); microlink has the peers of the last session cached long
 * before. */
/* Table peers and parked peers (netmap members without a tunnel slot). */
#define ROUTE_HOOK_MAX_PEER_IPS (CONFIG_ML_MAX_PEERS + CONFIG_ML_PARKED_PEERS)
static uint32_t s_peer_ips[ROUTE_HOOK_MAX_PEER_IPS];
static int      s_peer_ip_count = 0;

/* True if dst is a peer the tunnel or the published peer list knows. */
static bool is_tailnet_peer(uint32_t dst_hbo)
{
    uint32_t dst_nbo = lwip_htonl(dst_hbo);
    struct netif *wg = find_wg_netif();
    /* Both sources: the tunnel's table fills only after its netif is up, and
     * holds at most its own slots. */
    if (wg && microlink_wg_has_peer_ip(wg, dst_nbo)) return true;
    for (int i = 0; i < s_peer_ip_count; i++) {
        if (s_peer_ips[i] == dst_nbo) return true;
    }
    return false;
}

/* The subnet route a peer advertises for dst, or NULL. */
static const tailscale_accepted_route_t *find_accepted_route(uint32_t dst_hbo)
{
    if (!tailscale_accept_routes) return NULL;
    for (int i = 0; i < tailscale_accepted_routes_count; i++) {
        uint8_t plen = tailscale_accepted_routes[i].prefix_len;
        if (plen == 0 || plen > 32) continue;
        uint32_t mask = (plen == 32) ? 0xFFFFFFFFUL : (0xFFFFFFFFUL << (32 - plen));
        if ((dst_hbo & mask) == (tailscale_accepted_routes[i].network & mask))
            return &tailscale_accepted_routes[i];
    }
    return NULL;
}

/* An uplink can live in 100.64.0.0/10 itself, or hand out a resolver from
 * it: Starlink, many LTE/5G routers and some ISPs do. "CGNAT destination ->
 * always the tunnel" then captures traffic only the uplink can carry -- the
 * DHCP-provided resolver first of all, after which the control plane and the
 * relays stop resolving and the node drops off the tailnet (issue #17).
 *
 * So before the tunnel rule: a CGNAT destination that is not a tailnet peer
 * goes out through a real interface when it is
 *   - on-link on an interface that is up (the uplink's own subnet), or
 *   - one of the resolvers in use, or
 *   - the uplink's DHCP server (a unicast renewal has to reach it).
 * Tailnet peers keep going to the tunnel even if the uplink's prefix covers
 * them (a /10 uplink covers every one of them): the WireGuard netif knows each
 * peer as a /32, and that is asked first.
 *
 * Returns NULL when the tunnel rule should apply. *why gets a short reason
 * for route_explain(). Runs in the TCP/IP thread from the hook. */
static struct netif *cgnat_local_exception(uint32_t dst_hbo, const char **why)
{
    ip4_addr_t dst;
    dst.addr = lwip_htonl(dst_hbo);

    /* With neither a tunnel nor a peer list no address is a known peer: the
     * exceptions below still let the uplink keep its own subnet, resolver and
     * DHCP server, and every other CGNAT address goes to the tunnel. */
    if (is_tailnet_peer(dst_hbo)) return NULL;

    struct netif *onlink = find_onlink_netif(dst_hbo);
    if (onlink) {
        if (why) *why = "on-link on this interface, not a tailnet peer";
        return onlink;
    }

    struct netif *uplink = find_sta_netif();
    if (uplink == NULL) return NULL;
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        const ip_addr_t *srv = dns_getserver(i);
        if (srv && IP_IS_V4(srv) && !ip_addr_isany(srv) &&
            ip4_addr_get_u32(ip_2_ip4(srv)) == dst.addr) {
            if (why) *why = "uplink DNS resolver, not a tailnet peer";
            return uplink;
        }
    }
    struct dhcp *dhcp = netif_dhcp_data(uplink);
    if (dhcp && !ip_addr_isany_val(dhcp->server_ip_addr) && IP_IS_V4(&dhcp->server_ip_addr) &&
        ip4_addr_get_u32(ip_2_ip4(&dhcp->server_ip_addr)) == dst.addr) {
        if (why) *why = "uplink DHCP server, not a tailnet peer";
        return uplink;
    }
    return NULL;
}

/* Is src an address on the access point's subnet, other than the router's own? */
static bool is_ap_client(uint32_t src_hbo)
{
    extern struct netif *netif_list;
    for (struct netif *n = netif_list; n; n = n->next) {
        if (!netif_is_ap(n) || !netif_is_up(n)) continue;
        uint32_t addr = lwip_ntohl(netif_ip4_addr(n)->addr);
        uint32_t mask = lwip_ntohl(netif_ip4_netmask(n)->addr);
        if (addr && src_hbo != addr && ((src_hbo ^ addr) & mask) == 0) return true;
    }
    return false;
}

/* The interface for a packet from an AP client to the sign-in page of a
 * captive portal, or NULL when dst is not one of its addresses or no sign-in
 * window is open. A portal sits on a private or a public address, so this
 * comes before those rules. 100.64.0.0/10 keeps its own rule, which lets the
 * uplink's own subnet through. An accepted route keeps the tunnel, unless the
 * address is on the uplink's own subnet.
 *
 * The router's own traffic never gets this exception, the DNS relay's queries
 * least of all. The hook does not see protocol and port: what else a client
 * sends to the address, portal_packet() refuses. */
static struct netif *portal_netif(uint32_t src_hbo, uint32_t dst_hbo)
{
    if (!captive_portal_allows(lwip_htonl(dst_hbo))) return NULL;
    if (dst_hbo >= 0xE0000000UL || ip_in_cgnat(dst_hbo) || is_tailnet_peer(dst_hbo)) return NULL;
    if (!is_ap_client(src_hbo)) return NULL;
    struct netif *onlink = find_onlink_netif(dst_hbo);
    if (onlink) return onlink;
    return find_accepted_route(dst_hbo) ? NULL : find_sta_netif();
}

/* Fail closed: must a packet from an AP client to dst be dropped rather than
 * leave through the uplink? The route hook can only prefer an interface.
 * When the tunnel netif does not exist (before the control plane answered,
 * during a reconnect) its choice falls through to the default route, which is
 * the uplink, so __wrap_ip_napt_forward asks here before letting go.
 *
 * Knows nothing of the sign-in page: the DNS relay chooses its path by this
 * answer, and a portal can claim any address, that of the relay's resolver
 * included. */
static bool uplink_forbidden(uint32_t dst_hbo)
{
    if (!tailscale_enabled) return false;

    if (ip_in_cgnat(dst_hbo)) {
        if (cgnat_local_exception(dst_hbo, NULL)) return false;
        return true;
    }

    /* An accepted route that overlaps the uplink's own subnet is still the
     * home network. */
    if (find_accepted_route(dst_hbo)) return true;
    if (tailscale_exit_node_ip == 0) return false;
    bool onlink = find_onlink_netif(dst_hbo) != NULL;
    /* The same exceptions the hook makes: LAN bypass, and private addresses on
     * the uplink's own subnet, which ip4_route() always delivered directly. */
    if (ip_is_rfc1918(dst_hbo)) return !tailscale_lan_bypass && !onlink;
    return !(tailscale_lan_bypass && onlink);
}

static struct netif *s_original_default = NULL;
static bool s_wg_udp_pinned = false;
static esp_ping_handle_t s_keepalive_ping = NULL;
static uint32_t s_keepalive_target = 0;

static void keepalive_on_success(esp_ping_handle_t hdl, void *args) { (void)hdl; (void)args; }
static void keepalive_on_timeout(esp_ping_handle_t hdl, void *args) { (void)hdl; (void)args; }
static void keepalive_on_end(esp_ping_handle_t hdl, void *args) { (void)hdl; (void)args; }

static void keepalive_stop(void)
{
    if (s_keepalive_ping) {
        esp_ping_stop(s_keepalive_ping);
        esp_ping_delete_session(s_keepalive_ping);
        s_keepalive_ping = NULL;
        ESP_LOGI(TAG, "exit-node keepalive stopped");
    }
    s_keepalive_target = 0;
}

static void keepalive_start(uint32_t target_ip_hbo)
{
    if (s_keepalive_target == target_ip_hbo && s_keepalive_ping) {
        return;  /* already running for this target */
    }
    keepalive_stop();
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = ESP_PING_COUNT_INFINITE;
    cfg.interval_ms = 25000;  /* matches tailscale's WG persistent keepalive */
    cfg.timeout_ms = 6000;
    cfg.data_size = 16;
    /* Same stack-sizing rationale as the exit_route supervisor: the
     * ESP-IDF "ping" task does socket I/O, ICMP packet building, and
     * fires ESP_LOG callbacks — 3072 B underran the vApplicationStack-
     * OverflowHook on a busier tunnel (multiple peers + accept-routes
     * + microlink probes contending). 5120 B gives >1 KB headroom on
     * the observed worst case. */
    cfg.task_stack_size = 5120;
    ip_addr_t addr;
    IP_SET_TYPE_VAL(addr, IPADDR_TYPE_V4);
    ip4_addr_set_u32(ip_2_ip4(&addr), lwip_htonl(target_ip_hbo));
    cfg.target_addr = addr;
    esp_ping_callbacks_t cbs = {
        .on_ping_success = keepalive_on_success,
        .on_ping_timeout = keepalive_on_timeout,
        .on_ping_end = keepalive_on_end,
        .cb_args = NULL,
    };
    if (esp_ping_new_session(&cfg, &cbs, &s_keepalive_ping) == ESP_OK &&
        esp_ping_start(s_keepalive_ping) == ESP_OK) {
        s_keepalive_target = target_ip_hbo;
        ESP_LOGI(TAG, "exit-node keepalive started -> %lu.%lu.%lu.%lu (25s interval)",
                 (unsigned long)((target_ip_hbo >> 24) & 0xFF),
                 (unsigned long)((target_ip_hbo >> 16) & 0xFF),
                 (unsigned long)((target_ip_hbo >> 8) & 0xFF),
                 (unsigned long)(target_ip_hbo & 0xFF));
    } else {
        if (s_keepalive_ping) {
            esp_ping_delete_session(s_keepalive_ping);
            s_keepalive_ping = NULL;
        }
        ESP_LOGW(TAG, "exit-node keepalive failed to start");
    }
}

static void set_default_cb(void *ctx)
{
    netif_set_default(ctx);
}

static void set_default_via_tcpip(struct netif *target)
{
    tcpip_callback_wait(set_default_cb, target);
}

typedef struct {
    struct netif *wg;
    struct netif *uplink;
    bool wg_ready;
} supervisor_netifs_t;

static void supervisor_netifs_cb(void *ctx)
{
    supervisor_netifs_t *state = ctx;
    state->wg = find_wg_netif();
    state->uplink = find_sta_netif();
    state->wg_ready = state->wg && netif_is_up(state->wg);
}

typedef struct {
    tailscale_accepted_route_t routes[TAILSCALE_ACCEPTED_ROUTES_MAX];
    int count;
    bool routes_ok;      /* replace the accepted-routes table */
    uint32_t peer_ips[ROUTE_HOOK_MAX_PEER_IPS];
    int peer_ip_count;
    bool peers_ok;       /* replace the peer snapshot */
} supervisor_routes_t;

/* What a pass of the supervisor may replace. A session is live once its
 * microlink instance has applied a full netmap to the peer table (a new
 * lifecycle generation is a new instance, which starts at zero). Before that, peers come
 * from the NVS cache, which holds no routes, or not at all (the netmap of a
 * reconnect can arrive with no peers yet), so an empty list or an empty route
 * table only means "not known yet" and must not replace the last one. */
static void routes_decide(supervisor_routes_t *s, bool live)
{
    s->routes_ok = live;
    s->peers_ok  = live || s->peer_ip_count > 0;
}

static void publish_routes_cb(void *ctx)
{
    const supervisor_routes_t *state = ctx;
    if (state->routes_ok) {
        memcpy(tailscale_accepted_routes, state->routes,
               (size_t)state->count * sizeof state->routes[0]);
        tailscale_accepted_routes_count = state->count;
    }
    if (state->peers_ok) {
        memcpy(s_peer_ips, state->peer_ips,
               (size_t)state->peer_ip_count * sizeof state->peer_ips[0]);
        s_peer_ip_count = state->peer_ip_count;
    }
}

/* Accepted routes across a cold boot. The peer cache in NVS holds no routes,
 * so until the first live netmap the table would be empty and traffic to a
 * peer's subnet would leave through the uplink. The last live table is kept
 * in NVS and installed at boot; the first live netmap replaces it. Written
 * only when it changes. */
#define ACCEPTED_ROUTES_NVS_KEY "ts_acc_rts"

/* What NVS holds. A count of -1 means a write or erase failed and the state
 * is unknown: the supervisor tries again after SAVE_RETRY_MS. */
static tailscale_accepted_route_t s_saved_routes[TAILSCALE_ACCEPTED_ROUTES_MAX];
static int s_saved_count = 0;
static TickType_t s_save_retry_at = 0;
#define SAVE_RETRY_MS 60000
static tailscale_accepted_route_t s_save_routes[TAILSCALE_ACCEPTED_ROUTES_MAX];
static int s_save_count = 0;
static volatile bool s_save_busy = false;
/* Set by lwip_route_hook_forget_routes(): the table of the running instance
 * belongs to an identity or key that is being replaced, so the only table to
 * keep is none. Lifted by the first full netmap of a later lifecycle
 * generation, which is the new identity's own table. */
static volatile bool s_save_frozen = false;
static volatile uint32_t s_frozen_generation = 0;

/* Held across every NVS write of the table and the bookkeeping after it, so
 * an erase cannot land between a save's write and its record, or before a
 * save that was already queued. */
static SemaphoreHandle_t save_lock(void)
{
    static StaticSemaphore_t buf;
    static SemaphoreHandle_t lock;
    if (!lock) lock = xSemaphoreCreateMutexStatic(&buf);   /* first call: init */
    return lock;
}

/* One peer into the supervisor's snapshot: its tailnet address, and with
 * accept-routes its subnet routes, each route once. */
static void supervisor_add_peer(supervisor_routes_t *nr, uint32_t vpn_ip_hbo,
                                const microlink_route_t *routes, int route_count)
{
    if (vpn_ip_hbo != 0 && nr->peer_ip_count < ROUTE_HOOK_MAX_PEER_IPS) {
        uint32_t ip_nbo = lwip_htonl(vpn_ip_hbo);
        bool dup = false;
        for (int k = 0; k < nr->peer_ip_count && !dup; k++) dup = nr->peer_ips[k] == ip_nbo;
        if (!dup) nr->peer_ips[nr->peer_ip_count++] = ip_nbo;
    }
    if (!tailscale_accept_routes) return;
    for (int r = 0; r < route_count && nr->count < TAILSCALE_ACCEPTED_ROUTES_MAX; r++) {
        bool dup = false;
        for (int k = 0; k < nr->count && !dup; k++) {
            dup = nr->routes[k].network == routes[r].network &&
                  nr->routes[k].prefix_len == routes[r].prefix_len;
        }
        if (dup) continue;
        nr->routes[nr->count].network = routes[r].network;
        nr->routes[nr->count].prefix_len = routes[r].prefix_len;
        nr->count++;
    }
}

static bool routes_equal(const tailscale_accepted_route_t *a, int na,
                         const tailscale_accepted_route_t *b, int nb)
{
    if (na != nb) return false;
    for (int i = 0; i < na; i++) {
        if (a[i].network != b[i].network || a[i].prefix_len != b[i].prefix_len)
            return false;
    }
    return true;
}

/* Caller holds save_lock(). An empty table erases the key. */
static void write_saved_routes(const tailscale_accepted_route_t *routes, int count)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = count > 0
            ? nvs_set_blob(h, ACCEPTED_ROUTES_NVS_KEY, routes,
                           (size_t)count * sizeof routes[0])
            : nvs_erase_key(h, ACCEPTED_ROUTES_NVS_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) {
        if (count > 0) memcpy(s_saved_routes, routes, (size_t)count * sizeof routes[0]);
        s_saved_count = count;
    } else {
        ESP_LOGW(TAG, "saving accepted routes failed: %s", esp_err_to_name(err));
        s_saved_count = -1;
        s_save_retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(SAVE_RETRY_MS);
    }
}

/* NVS writes run on an internal-RAM stack: the supervisor's is in PSRAM. */
static void save_routes_task(void *arg)
{
    (void)arg;
    xSemaphoreTake(save_lock(), portMAX_DELAY);
    /* A forget since this save was queued wins. */
    write_saved_routes(s_save_routes, s_save_frozen ? 0 : s_save_count);
    xSemaphoreGive(save_lock());
    s_save_busy = false;
    vTaskDelete(NULL);
}

static void save_routes_if_changed(const supervisor_routes_t *s)
{
    static const supervisor_routes_t none;
    if (s_save_frozen) s = &none;
    if (s_save_busy ||
        routes_equal(s->routes, s->count, s_saved_routes, s_saved_count))
        return;
    if (s_saved_count < 0 && (int32_t)(xTaskGetTickCount() - s_save_retry_at) < 0)
        return;
    memcpy(s_save_routes, s->routes, sizeof s_save_routes);
    s_save_count = s->count;
    s_save_busy = true;
    /* 4096 B: nvs_commit plus the log chain on failure; the supervisor once
     * overflowed 3072 B with less. */
    if (xTaskCreate(save_routes_task, "rt_save", 4096, NULL, 3, NULL) != pdPASS) {
        s_save_busy = false;
    }
}

/* One pass of the supervisor: install what this snapshot may replace, and
 * keep a live accepted-routes table for the next cold boot. Packet hooks run
 * in TCP/IP context: entries and count are published there together, without
 * depending on CONFIG_LWIP_TCPIP_CORE_LOCKING. */
static void routes_publish(supervisor_routes_t *s, bool live)
{
    routes_decide(s, live);
    tcpip_callback_wait(publish_routes_cb, s);
    /* With accept-routes off the snapshot holds no routes: the saved table
     * is erased, so a later boot does not hold routes nobody accepts. */
    if (!tailscale_accept_routes) {
        static const supervisor_routes_t none;
        save_routes_if_changed(&none);
    } else if (s->routes_ok) {
        save_routes_if_changed(s);
    }
}

static void load_saved_routes(void)
{
    static supervisor_routes_t boot;   /* too big for app_main's stack frame */
    memset(&boot, 0, sizeof boot);
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof boot.routes;
    esp_err_t err = nvs_get_blob(h, ACCEPTED_ROUTES_NVS_KEY, boot.routes, &len);
    nvs_close(h);
    if (err != ESP_OK || len % sizeof boot.routes[0] != 0) return;
    boot.count = (int)(len / sizeof boot.routes[0]);
    memcpy(s_saved_routes, boot.routes, sizeof s_saved_routes);
    s_saved_count = boot.count;
    boot.routes_ok = true;   /* peers_ok stays false: the peer list is not touched */
    tcpip_callback_wait(publish_routes_cb, &boot);
    ESP_LOGI(TAG, "%d accepted route(s) from the last session held until the first netmap",
             boot.count);
}

void lwip_route_hook_forget_routes(void)
{
    s_frozen_generation = tailscale_lifecycle_generation();
    __sync_synchronize();
    s_save_frozen = true;
    /* A save under way finishes first; one queued behind sees the freeze.
     * A failed erase leaves the count at -1, and the supervisor erases again. */
    xSemaphoreTake(save_lock(), portMAX_DELAY);
    write_saved_routes(NULL, 0);
    xSemaphoreGive(save_lock());
}

/* The library queues its PCB update rather than waiting for execution.
 * Queue a completion behind it and keep the lifecycle lease until both have
 * run. tcpip_callback_wait is not a queue barrier with core locking enabled. */
static void pin_complete_cb(void *ctx)
{
    xSemaphoreGive((SemaphoreHandle_t)ctx);
}

static esp_err_t pin_wg_output_sync(microlink_t *ml, struct netif *uplink,
                                    SemaphoreHandle_t done,
                                    struct tcpip_callback_msg *completion)
{
    esp_err_t err = microlink_pin_wg_output_netif(ml, uplink);
    if (err != ESP_OK) return err;
    /* Reuse a preallocated completion message: retry mailbox pressure while
     * retaining the lease, without needing another heap allocation. */
    while (tcpip_callbackmsg_trycallback(completion) != ERR_OK) {
        vTaskDelay(1);
    }
    xSemaphoreTake(done, portMAX_DELAY);
    return ESP_OK;
}

static void route_supervisor_task(void *arg)
{
    (void)arg;
    SemaphoreHandle_t pin_done = xSemaphoreCreateBinary();
    struct tcpip_callback_msg *pin_completion = pin_done
        ? tcpip_callbackmsg_new(pin_complete_cb, pin_done) : NULL;
    if (!pin_completion) {
        if (pin_done) vSemaphoreDelete(pin_done);
        ESP_LOGE(TAG, "supervisor completion allocation failed");
        vTaskDeleteWithCaps(NULL);
        return;
    }
    ESP_LOGI(TAG, "supervisor task started (exit_node=%lu)",
             (unsigned long)tailscale_exit_node_ip);
    while (1) {
        if (!tailscale_lifecycle_try_acquire()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        static uint32_t seen_generation = 0;
        uint32_t generation = tailscale_lifecycle_generation();
        if (generation != seen_generation) {
            s_wg_udp_pinned = false;
            seen_generation = generation;
        }
        /* This executes in TCP/IP context with core locking off, or under
         * the core lock with it on. The lease keeps the WG pointer alive. */
        supervisor_netifs_t netifs = {0};
        if (tcpip_callback_wait(supervisor_netifs_cb, &netifs) != ERR_OK) {
            tailscale_lifecycle_release();
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        struct netif *wg = netifs.wg;
        struct netif *uplink = netifs.uplink;
        /* wireguardif only flips its netif to LINK_UP after at least one
         * peer has a valid session, which is exactly the chicken/egg case
         * we are trying to bootstrap for the exit node. Treat the netif
         * as usable as soon as it has its IP and is administratively up. */
        bool wg_ready = netifs.wg_ready;

        if (s_original_default == NULL && netif_default != NULL &&
            (!wg || netif_default != wg)) {
            s_original_default = netif_default;
            ESP_LOGI(TAG, "Cached original default route: %c%c%d",
                     netif_default->name[0], netif_default->name[1],
                     netif_default->num);
        }

        struct netif *want = NULL;
        if (tailscale_exit_node_ip != 0) {
            if (wg_ready && uplink != NULL) {
                microlink_t *ml = tailscale_get_microlink();
                /* Retry every pass: the library does not propagate failure
                 * to enqueue its pin callback, so cached success is unsafe. */
                esp_err_t pr = ml ? pin_wg_output_sync(ml, uplink, pin_done, pin_completion) : ESP_ERR_INVALID_STATE;
                if (pr == ESP_OK) {
                    if (!s_wg_udp_pinned) {
                        ESP_LOGI(TAG, "WG UDP pin requested on upstream %c%c%d",
                                 uplink->name[0], uplink->name[1], uplink->num);
                    }
                    s_wg_udp_pinned = true;
                }
                want = wg;
                /* Keep the WG session warm on the chosen exit node — without
                 * this its tailscaled lazy-trims us after ~4 minutes idle. */
                keepalive_start(tailscale_exit_node_ip);
            } else {
                /* No tunnel: the pings would leave by the uplink and show the
                 * exit node's tailnet address to its operator. */
                keepalive_stop();
            }
        } else {
            want = s_original_default;
            if (s_wg_udp_pinned) {
                microlink_t *ml = tailscale_get_microlink();
                if (ml) pin_wg_output_sync(ml, NULL, pin_done, pin_completion);
                s_wg_udp_pinned = false;
                ESP_LOGI(TAG, "WG UDP unpinned (exit node off)");
            }
            keepalive_stop();
        }

        if (want != NULL && want != netif_default) {
            ESP_LOGI(TAG, "Switching default route: %c%c%d -> %c%c%d (exit_node=%lu)",
                     netif_default ? netif_default->name[0] : '?',
                     netif_default ? netif_default->name[1] : '?',
                     netif_default ? netif_default->num : 0,
                     want->name[0], want->name[1], want->num,
                     (unsigned long)tailscale_exit_node_ip);
            set_default_via_tcpip(want);
        }

        /* Phase 1.9n: rebuild accept-routes table from microlink peer info.
         * When tailscale_accept_routes=1 the route hook redirects any
         * destination matching one of these CIDRs into the WG tunnel — the
         * way `tailscale up --accept-routes` does on the official client. */
        static supervisor_routes_t new_routes;   /* too big for this stack */
        memset(&new_routes, 0, sizeof new_routes);
        microlink_t *ml = tailscale_get_microlink();
        /* Live once this session's microlink has applied a full netmap: the
         * connected state is set when the MapRequest goes out, and until the
         * netmap is in, the peers are the NVS cache, which holds no routes.
         * Read before the peer table: wg_mgr counts a netmap after applying
         * it, so the table read below already holds the one counted here. */
        bool live = ml && microlink_netmaps_applied(ml) > 0;
        __sync_synchronize();
        if (live && s_save_frozen && generation != s_frozen_generation) {
            s_save_frozen = false;
            ESP_LOGI(TAG, "Saving accepted routes again: first netmap after the identity change");
        }
        int peer_n = ml ? microlink_get_peer_count(ml) : 0;
        for (int i = 0; i < peer_n; i++) {
            microlink_peer_info_t pi;
            if (microlink_get_peer_info(ml, i, &pi) != ESP_OK) continue;
            supervisor_add_peer(&new_routes, pi.vpn_ip,
                                pi.subnet_routes, pi.subnet_route_count);
        }
        /* Parked peers: netmap members microlink keeps without a peer-table
         * slot (the table is full). Their routes are accepted the same way,
         * after the table's, so the table's own routes come first within
         * the limit. Such a peer has no WireGuard entry: traffic for its
         * routes reaches the tunnel netif, which finds no peer for it and
         * drops it, or, while the tunnel is down, is refused at the uplink
         * by uplink_forbidden(). It never takes the uplink. */
        int parked_n = ml ? microlink_get_parked_peer_slots(ml) : 0;
        for (int i = 0; i < parked_n; i++) {
            microlink_parked_peer_info_t pk;
            if (microlink_get_parked_peer_info(ml, i, &pk) != ESP_OK) continue;
            supervisor_add_peer(&new_routes, pk.vpn_ip,
                                pk.subnet_routes, pk.subnet_route_count);
        }
        routes_publish(&new_routes, live);
        tailscale_lifecycle_release();

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void lwip_route_hook_init(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    (void)save_lock();
    load_saved_routes();
    /* Stack budget: ESP_LOGI uses a 256 B vsnprintf scratch, the peer
     * iteration parks a ~150 B microlink_peer_info_t on the stack, and
     * set_default_via_tcpip() crosses into the lwIP TCPIP context. The
     * original 3072 B drove a vApplicationStackOverflowHook PANIC on a
     * busier tailnet (~6 peers + accept-routes). 5120 B leaves >1 KB
     * headroom on the observed worst case. */
    /* Stack in PSRAM (TCB stays internal): supervisor task, never deleted,
     * no SPI-flash writes; XIP keeps the cache live during flash ops. ~5K. */
    xTaskCreateWithCaps(route_supervisor_task, "exit_route", 5120, NULL, 5, NULL, MALLOC_CAP_SPIRAM);
}

/* Linker-wrapped: ESP-IDF defines ip4_route_src_hook as a strong symbol
 * (components/lwip/port/hooks/lwip_default_hooks.c) and LWIP_HOOK_FILENAME
 * is reserved for IDF's own hook header. We can't replace the macro
 * definition cleanly, so we wrap the symbol at link time and call
 * __real_ip4_route_src_hook for anything we don't decide ourselves.
 *
 * Mirrors the upstream Tailscale Go decision (wgengine/userspace.go +
 * ipnlocal/local.go ExitNodeAllowLANAccess): rather than hard-coding
 * RFC 1918 ranges, walk the netif list and look for a *non-wg* netif
 * whose configured prefix contains the destination. Plus a pragmatic
 * RFC 1918 fallback for off-prefix LAN addresses (192.168.1.1 router
 * reachable via the STA gateway).
 *
 * Order of precedence:
 *   0. From an AP client to an address of a captive portal's sign-in page,
 *      while a sign-in window is open: the uplink (portal_netif()).
 *   1. CGNAT dst (100.64.0.0/10) — always to wg netif (Phase 1.5c).
 *   2. Exit-node on AND lan_bypass on AND dst is in some non-wg netif's
 *      prefix → that netif.
 *   3. Exit-node on AND lan_bypass on AND dst is RFC1918 private → STA.
 *   4. Fall through to ESP-IDF default behavior (matching src IP →
 *      netif).
 */
extern struct netif *__real_ip4_route_src_hook(const ip4_addr_t *src,
                                                 const ip4_addr_t *dest);

/* Diagnostic log throttle for the route hook. The hook is on the hot
 * forwarding path (every IP packet routed through the ESP), so any
 * unconditional log would flood the UART. 100 ms cap = max 10 log
 * lines/sec across all decision branches. Per-branch granularity isn't
 * needed for the current upload-stall investigation — we only want to
 * see whether the AP→phone-upload SYN burst lands on the WG netif
 * (suspected) or STA (expected). */
static uint32_t s_route_log_last_ms = 0;

/* Per-packet route-hook tracing is OFF by default: on a busy tunnel it was
 * ~5 lines/s (the dominant share of the WARN volume on the SD recorder) and
 * it carries no control-plane-wedge signal — it only confirms a packet
 * routed, which the data plane already proves. Flip it back on at runtime
 * (no rebuild) with lwip_route_hook_set_verbose(true) for a routing debug
 * session; nothing is lost, the trace just stays quiet until asked for. */
static volatile bool s_route_log_enabled = false;

void lwip_route_hook_set_verbose(bool enabled)
{
    s_route_log_enabled = enabled;
}

static inline bool should_log_route_hook(void)
{
    if (!s_route_log_enabled) return false;
    uint32_t now = esp_log_timestamp();
    if (now - s_route_log_last_ms < 100) return false;
    s_route_log_last_ms = now;
    return true;
}

struct netif *__wrap_ip4_route_src_hook(const ip4_addr_t *src,
                                          const ip4_addr_t *dest)
{
    if (dest == NULL) return NULL;
    uint32_t dst_hbo = lwip_ntohl(dest->addr);
    uint32_t src_hbo = (src != NULL) ? lwip_ntohl(src->addr) : 0;

    /* 0. The sign-in page of a captive portal, while signing in. */
    struct netif *portal = portal_netif(src_hbo, dst_hbo);
    if (portal != NULL) return portal;

    /* 1. Tailnet CGNAT -> WG, unless the address belongs to the uplink side
     * (see cgnat_local_exception). */
    if (ip_in_cgnat(dst_hbo)) {
        struct netif *local = cgnat_local_exception(dst_hbo, NULL);
        if (local != NULL) return local;
        if (should_log_route_hook()) {
            ESP_LOGW(TAG, "[ROUTE_HOOK] CGNAT src=%lu.%lu.%lu.%lu dst=%lu.%lu.%lu.%lu -> wg",
                     (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                     (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF);
        }
        return find_wg_netif();
    }

    /* 1b. Accept-routes — when enabled, peer-advertised subnet routes from
     * the netmap (AllowedIPs) are honoured: traffic to any matching CIDR
     * goes into the WG tunnel just like CGNAT-bound traffic does.
     *
     * IMPORTANT: only apply this to FORWARDED traffic (where src is some
     * AP-client IP, not one of our own netif IPs). The ESP itself sends
     * its own UDP probes — microlink DISCO pings out to peer endpoints
     * that may legitimately sit on 192.168.x.x LANs reachable via STA —
     * and those would loop into the tunnel if we redirected them. Local
     * origin keeps the IDF default behaviour: STA-bound, no WG. */
    if (tailscale_accept_routes && tailscale_accepted_routes_count > 0 &&
        src && !ip4_addr_isany_val(*src)) {
        bool src_is_local = false;
        extern struct netif *netif_list;
        for (struct netif *n = netif_list; n; n = n->next) {
            const ip4_addr_t *na = netif_ip4_addr(n);
            if (na && ip4_addr_cmp(src, na)) { src_is_local = true; break; }
        }
        if (!src_is_local) {
            for (int i = 0; i < tailscale_accepted_routes_count; i++) {
                uint8_t plen = tailscale_accepted_routes[i].prefix_len;
                if (plen == 0 || plen > 32) continue;
                uint32_t mask = (plen == 32) ? 0xFFFFFFFFUL
                                             : (0xFFFFFFFFUL << (32 - plen));
                if ((dst_hbo & mask) ==
                    (tailscale_accepted_routes[i].network & mask)) {
                    if (should_log_route_hook()) {
                        uint32_t net = tailscale_accepted_routes[i].network;
                        ESP_LOGW(TAG, "[ROUTE_HOOK] ACCEPT_ROUTE src=%lu.%lu.%lu.%lu "
                                 "dst=%lu.%lu.%lu.%lu match=%lu.%lu.%lu.%lu/%u -> wg",
                                 (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                                 (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF,
                                 (net>>24)&0xFF, (net>>16)&0xFF, (net>>8)&0xFF, net&0xFF, plen);
                    }
                    return find_wg_netif();
                }
            }
        }
    }

    /* 2. Exit-node + lan_bypass: send LAN-class traffic to STA, not the
     * tunnel. Two passes, mirroring tailscale Go but extended:
     *   2a. Netif-prefix match — the upstream behaviour. Catches the
     *       STA's DHCP-assigned subnet directly (e.g. 192.168.1.0/24).
     *   2b. RFC 1918 private fallback — sends non-netif-prefix private
     *       addresses (e.g. 192.168.1.1 on the home router behind the
     *       STA's gateway) to the STA. This is *broader* than upstream
     *       tailscale, which only knows about netif-attached prefixes,
     *       but matches user intent: "anything reachable through my
     *       physical LAN should not detour via the exit node". */
    if (tailscale_exit_node_ip != 0 && tailscale_lan_bypass) {
        extern struct netif *netif_list;
        struct netif *sta_match = NULL;

        for (struct netif *n = netif_list; n; n = n->next) {
            const ip4_addr_t *addr = netif_ip4_addr(n);
            const ip4_addr_t *mask = netif_ip4_netmask(n);
            if (addr == NULL || mask == NULL) continue;
            if (ip4_addr_isany_val(*addr)) continue;
            /* Only interfaces that can actually carry the packet. Returning a
             * netif from this hook bypasses the up/link-up test ip4_route()
             * would otherwise apply, so a down interface that still holds a
             * stale address became a silent black hole rather than a routing
             * failure the caller can report. */
            if (!netif_is_up(n) || !netif_is_link_up(n)) continue;
            /* Skip the WG netif (CGNAT — handled in step 1, would loop). */
            if (netif_is_wg(n)) continue;

            /* 2a: dst sits inside this netif's own prefix. This MUST include
             * the AP netif — packets to 192.168.4.x (AP clients, e.g. Pi at
             * 192.168.4.2 forwarded from a tailnet peer) need to egress via
             * AP. Otherwise the RFC1918 fallback below would catch
             * 192.168.4.0/16 and redirect the AP-bound traffic to STA — a
             * silent black-hole. */
            if ((dest->addr & mask->addr) == (addr->addr & mask->addr)) {
                if (should_log_route_hook()) {
                    ESP_LOGW(TAG, "[ROUTE_HOOK] LAN_SUBNET src=%lu.%lu.%lu.%lu "
                             "dst=%lu.%lu.%lu.%lu -> %c%c%u",
                             (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                             (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF,
                             n->name[0], n->name[1], n->num);
                }
                return n;
            }
            /* Remember the first non-wg, non-AP netif for the RFC1918
             * fallback below — that's where we'd route LAN traffic
             * that doesn't sit in our own subnet but is reachable
             * via the upstream router. */
            if (sta_match == NULL && netif_is_sta(n) &&
                netif_is_up(n) && netif_is_link_up(n)) {
                sta_match = n;
            }
        }

        /* 2b: RFC 1918 fallback. */
        bool is_private = ip_is_rfc1918(dst_hbo);
        if (is_private && sta_match != NULL) {
            if (should_log_route_hook()) {
                ESP_LOGW(TAG, "[ROUTE_HOOK] LAN_RFC1918 src=%lu.%lu.%lu.%lu "
                         "dst=%lu.%lu.%lu.%lu -> %c%c%u",
                         (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                         (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF,
                         sta_match->name[0], sta_match->name[1], sta_match->num);
            }
            return sta_match;
        }
    }

    /* 3. Self-origin public destination (NEW 2026-05-20):
     * Raw sockets and TLS connect() calls that originate on the ESP
     * itself often pass src=NULL or src=INADDR_ANY into lwIP's route
     * lookup. In exit-node mode we WANT non-self traffic to follow the
     * tunnel, but the ESP's own DERP/STUN/control-plane sessions are
     * what KEEP the tunnel alive — routing those via wg would loop
     * (chicken & egg). So we split here:
     *   - self-origin to public dst → STA upstream
     *   - forwarded (non-self) to public dst → WG tunnel (the actual
     *     exit-node egress). This is the egress path we previously
     *     relied on netif_default for, but the esp_netif framework
     *     keeps resetting netif_default back to STA on link/DHCP
     *     events — so we must steer explicitly from the hook. */
    if (tailscale_exit_node_ip != 0) {
        bool src_is_self = (src == NULL) || ip4_addr_isany_val(*src);
        if (!src_is_self) {
            extern struct netif *netif_list;
            for (struct netif *n = netif_list; n; n = n->next) {
                const ip4_addr_t *na = netif_ip4_addr(n);
                if (na && ip4_addr_cmp(src, na)) { src_is_self = true; break; }
            }
        }
        bool is_priv = ip_is_rfc1918(dst_hbo);
        if (src_is_self) {
            /* CGNAT was already returned in step 1; here we just need
             * to bypass exit-node for the remaining public space. */
            if (!is_priv) {
                extern struct netif *netif_list;
                for (struct netif *n = netif_list; n; n = n->next) {
                    if (netif_is_sta(n) && netif_is_up(n) && netif_is_link_up(n)) {
                        if (should_log_route_hook()) {
                            ESP_LOGW(TAG, "[ROUTE_HOOK] SELF_PUBLIC src=%lu.%lu.%lu.%lu "
                                     "dst=%lu.%lu.%lu.%lu -> %c%c%u",
                                     (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                                     (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF,
                                     n->name[0], n->name[1], n->num);
                        }
                        return n;
                    }
                }
            }
        } else if (!is_priv) {
            /* Forwarded packet (AP client → public). Steer into the
             * tunnel explicitly — don't fall through to the IDF default
             * which would land on STA (because esp_netif keeps
             * netif_default pinned to STA across DHCP renews). */
            struct netif *wg = find_wg_netif();
            if (wg && netif_is_up(wg)) {
                if (should_log_route_hook()) {
                    ESP_LOGW(TAG, "[ROUTE_HOOK] FWD_PUBLIC src=%lu.%lu.%lu.%lu "
                             "dst=%lu.%lu.%lu.%lu -> wg",
                             (src_hbo>>24)&0xFF, (src_hbo>>16)&0xFF, (src_hbo>>8)&0xFF, src_hbo&0xFF,
                             (dst_hbo>>24)&0xFF, (dst_hbo>>16)&0xFF, (dst_hbo>>8)&0xFF, dst_hbo&0xFF);
                }
                return wg;
            }
        }
    }

    /* 4. Fall through to ESP-IDF default. The IDF default uses
     * ip4_addr_cmp(src, netif->ip) (EXACT equality, not prefix-match)
     * to find a source-binding netif. For forwarded AP-client packets
     * exit-node-off this lands on netif_default (= STA), which is the
     * desired vanilla behaviour. */
    return __real_ip4_route_src_hook(src, dest);
}

/* ---------------------------------------------------------------------
 * Route explanation — used by /diag "Route lookup". Runs the exact same
 * decision tree as __wrap_ip4_route_src_hook so the GUI shows the live
 * hook behaviour and won't drift from it. Caller passes a destination
 * in host byte order; we emit a netif label ("wg0", "st1", "ap2") and
 * a short reason string.
 * --------------------------------------------------------------------- */
extern int32_t tailscale_accept_routes;
extern int tailscale_accepted_routes_count;

static void name_netif(const struct netif *n, char *buf, size_t buf_size)
{
    if (!n) { snprintf(buf, buf_size, "no-route"); return; }
    snprintf(buf, buf_size, "%c%c%d", n->name[0], n->name[1], n->num);
}

/* Strip the trailing tailnet suffix (e.g. ".tailnet.ts.net") from a
 * peer hostname so the explanation reads "via home-server" rather than the
 * full FQDN. Falls back to the whole string when no dot is present. */
static void short_peer_name(const char *src, char *dst, size_t dst_size)
{
    if (!src || !*src) { snprintf(dst, dst_size, "(unnamed)"); return; }
    const char *dot = strchr(src, '.');
    size_t n = dot ? (size_t)(dot - src) : strlen(src);
    if (n >= dst_size) n = dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void route_explain(uint32_t src_hbo, uint32_t dst_hbo,
                   char *out_netif, size_t out_netif_size,
                   char *out, size_t out_size)
{
    extern struct netif *netif_list;
    extern struct netif *netif_default;

    out[0] = '\0';
    name_netif(NULL, out_netif, out_netif_size);

    ip4_addr_t dst;
    dst.addr = lwip_htonl(dst_hbo);

    /* Treat src_hbo==0 as "self-origin" (matches the hook's src==NULL /
     * src==INADDR_ANY case). Non-zero src is a forwarded packet. We also
     * flag a non-zero src that exactly matches one of our own netif IPs
     * as self — that's how the live hook decides between self vs forward. */
    bool src_is_self = (src_hbo == 0);
    if (!src_is_self) {
        for (struct netif *n = netif_list; n; n = n->next) {
            const ip4_addr_t *na = netif_ip4_addr(n);
            if (na && lwip_ntohl(na->addr) == src_hbo) { src_is_self = true; break; }
        }
    }

    struct netif *portal = portal_netif(src_hbo, dst_hbo);
    if (portal != NULL) {
        name_netif(portal, out_netif, out_netif_size);
        snprintf(out, out_size, "Wi-Fi sign-in page, open to web traffic (TCP) while signing in");
        return;
    }

    /* 1. CGNAT (mirrors the hook, exception included). */
    if (ip_in_cgnat(dst_hbo)) {
        const char *why = NULL;
        struct netif *local = cgnat_local_exception(dst_hbo, &why);
        if (local != NULL) {
            name_netif(local, out_netif, out_netif_size);
            snprintf(out, out_size, "CGNAT address, but %s", why ? why : "local");
            return;
        }
        struct netif *wg = find_wg_netif();
        if (wg) {
            name_netif(wg, out_netif, out_netif_size);
            snprintf(out, out_size,
                     "CGNAT (100.64.0.0/10) → WG tunnel (Phase 1.5c built-in)");
            return;
        }
        /* With Tailscale off, uplink_forbidden() lets it through: the
         * router's own packet and that one go on as below. */
        if (!src_is_self && tailscale_enabled) {
            snprintf(out, out_size, "needs the tunnel, which is down → dropped");
            return;
        }
    }

    /* 1b. Accept-routes table lookup — only kicks in for FORWARDED
     * traffic (mirrors the hook: peer subnet routes are programmed
     * only for AP-client packets, not for the ESP's own LAN probes). */
    if (!src_is_self &&
        tailscale_accept_routes && tailscale_accepted_routes_count > 0) {
        for (int i = 0; i < tailscale_accepted_routes_count; i++) {
            uint8_t plen = tailscale_accepted_routes[i].prefix_len;
            if (plen == 0 || plen > 32) continue;
            uint32_t mask = (plen == 32) ? 0xFFFFFFFFUL
                                         : (0xFFFFFFFFUL << (32 - plen));
            if ((dst_hbo & mask) ==
                (tailscale_accepted_routes[i].network & mask)) {
                struct netif *wg = find_wg_netif();
                if (wg == NULL) {
                    /* Same test as the forward path: with Tailscale off it
                     * leaves by the default route, explained below. */
                    if (!tailscale_enabled) break;
                    snprintf(out, out_size, "needs the tunnel, which is down → dropped");
                    return;
                }
                name_netif(wg, out_netif, out_netif_size);
                uint32_t nw = tailscale_accepted_routes[i].network;
                /* Resolve the advertising peer's hostname. */
                char peer_host[40] = "unknown peer";
                microlink_t *ml = tailscale_get_microlink();
                if (ml) {
                    int pn = microlink_get_peer_count(ml);
                    for (int p = 0; p < pn; p++) {
                        microlink_peer_info_t pi;
                        if (microlink_get_peer_info(ml, p, &pi) != ESP_OK) continue;
                        for (int r = 0; r < pi.subnet_route_count; r++) {
                            if (pi.subnet_routes[r].network == nw &&
                                pi.subnet_routes[r].prefix_len == plen) {
                                short_peer_name(pi.hostname, peer_host,
                                                sizeof(peer_host));
                                goto found_peer;
                            }
                        }
                    }
                }
                /* Not in the table: a parked peer has no tunnel slot, so the
                 * tunnel drops it. */
                if (ml) {
                    int kn = microlink_get_parked_peer_slots(ml);
                    for (int k = 0; k < kn; k++) {
                        microlink_parked_peer_info_t pk;
                        if (microlink_get_parked_peer_info(ml, k, &pk) != ESP_OK) continue;
                        for (int r = 0; r < pk.subnet_route_count; r++) {
                            if (pk.subnet_routes[r].network == nw &&
                                pk.subnet_routes[r].prefix_len == plen) {
                                short_peer_name(pk.hostname, peer_host, sizeof(peer_host));
                                snprintf(out, out_size,
                                         "matches accepted route %lu.%lu.%lu.%lu/%u of %s, "
                                         "which has no tunnel slot → dropped",
                                         (unsigned long)((nw >> 24) & 0xFF),
                                         (unsigned long)((nw >> 16) & 0xFF),
                                         (unsigned long)((nw >>  8) & 0xFF),
                                         (unsigned long)( nw        & 0xFF),
                                         plen, peer_host);
                                return;
                            }
                        }
                    }
                }
            found_peer: ;
                snprintf(out, out_size,
                         "matches accepted route %lu.%lu.%lu.%lu/%u "
                         "→ WG tunnel via %s",
                         (unsigned long)((nw >> 24) & 0xFF),
                         (unsigned long)((nw >> 16) & 0xFF),
                         (unsigned long)((nw >>  8) & 0xFF),
                         (unsigned long)( nw        & 0xFF),
                         plen, peer_host);
                return;
            }
        }
    }

    /* 2. Exit-node + lan-bypass — netif prefix match, then RFC1918. */
    if (tailscale_exit_node_ip != 0 && tailscale_lan_bypass) {
        struct netif *sta_match = NULL;
        for (struct netif *n = netif_list; n; n = n->next) {
            const ip4_addr_t *addr = netif_ip4_addr(n);
            const ip4_addr_t *mask = netif_ip4_netmask(n);
            if (!addr || !mask || ip4_addr_isany_val(*addr)) continue;
            if (!netif_is_up(n) || !netif_is_link_up(n)) continue;  /* mirrors the hook */
            if (netif_is_wg(n)) continue;   /* mirrors the hook */
            if ((dst.addr & mask->addr) == (addr->addr & mask->addr)) {
                name_netif(n, out_netif, out_netif_size);
                snprintf(out, out_size,
                         "netif prefix match (lan-bypass step 2a, exit-node on)");
                return;
            }
            if (!sta_match && netif_is_sta(n) && netif_is_up(n) && netif_is_link_up(n)) {
                sta_match = n;
            }
        }
        bool is_private = ip_is_rfc1918(dst_hbo);
        if (is_private && sta_match) {
            name_netif(sta_match, out_netif, out_netif_size);
            snprintf(out, out_size,
                     "RFC1918 destination, lan-bypass → STA upstream");
            return;
        }
    }

    /* 2c. Exit-node split — mirrors the live hook's step 3. Self-origin
     * public destinations egress via STA (chicken-and-egg bypass for the
     * ESP's own DERP/STUN sessions); forwarded public destinations egress
     * via the WG tunnel (the actual exit-node forwarding path). */
    if (tailscale_exit_node_ip != 0) {
        bool is_priv = ip_is_rfc1918(dst_hbo);
        if (!is_priv) {
            if (src_is_self) {
                for (struct netif *n = netif_list; n; n = n->next) {
                    if (netif_is_sta(n) && netif_is_up(n) && netif_is_link_up(n)) {
                        name_netif(n, out_netif, out_netif_size);
                        snprintf(out, out_size,
                                 "self-origin public dst → STA "
                                 "(bypassing exit-node to break chicken-and-egg)");
                        return;
                    }
                }
            } else {
                struct netif *wg = find_wg_netif();
                if (wg && netif_is_up(wg)) {
                    /* Look up the exit-node peer's hostname. */
                    char en_host[40] = "exit-node peer";
                    microlink_t *ml = tailscale_get_microlink();
                    if (ml) {
                        int pn = microlink_get_peer_count(ml);
                        for (int p = 0; p < pn; p++) {
                            microlink_peer_info_t pi;
                            if (microlink_get_peer_info(ml, p, &pi) != ESP_OK) continue;
                            if (pi.vpn_ip == tailscale_exit_node_ip) {
                                short_peer_name(pi.hostname, en_host, sizeof(en_host));
                                break;
                            }
                        }
                    }
                    name_netif(wg, out_netif, out_netif_size);
                    snprintf(out, out_size,
                             "forwarded public dst → WG tunnel via exit-node %s",
                             en_host);
                    return;
                }
            }
        }
    }

    /* 2d. The default route below is the uplink while there is no tunnel:
     * __wrap_ip_napt_forward drops what may not go there. */
    if (!src_is_self && netif_is_uplink(netif_default) && uplink_forbidden(dst_hbo)) {
        snprintf(out, out_size, "needs the tunnel, which is down → dropped");
        return;
    }

    /* 3. Fall through to subnet match + netif_default (mirrors what
     * ip4_route() does after our hook returns NULL). */
    for (struct netif *n = netif_list; n; n = n->next) {
        const ip4_addr_t *addr = netif_ip4_addr(n);
        const ip4_addr_t *mask = netif_ip4_netmask(n);
        if (!addr || !mask || ip4_addr_isany_val(*addr)) continue;
        if (!netif_is_up(n) || !netif_is_link_up(n)) continue;
        if ((dst.addr & mask->addr) == (addr->addr & mask->addr)) {
            name_netif(n, out_netif, out_netif_size);
            snprintf(out, out_size, "subnet match on %c%c%d's own prefix",
                     n->name[0], n->name[1], n->num);
            return;
        }
    }
    /* 4. netif_default (exit-node mode points it at wg0; otherwise STA). */
    if (netif_default) {
        name_netif(netif_default, out_netif, out_netif_size);
        if (tailscale_exit_node_ip != 0 &&
            netif_default == find_wg_netif()) {
            /* Look up the exit-node peer's hostname. */
            char en_host[40] = "exit-node peer";
            microlink_t *ml = tailscale_get_microlink();
            if (ml) {
                int pn = microlink_get_peer_count(ml);
                for (int p = 0; p < pn; p++) {
                    microlink_peer_info_t pi;
                    if (microlink_get_peer_info(ml, p, &pi) != ESP_OK) continue;
                    if (pi.vpn_ip == tailscale_exit_node_ip) {
                        short_peer_name(pi.hostname, en_host, sizeof(en_host));
                        break;
                    }
                }
            }
            snprintf(out, out_size,
                     "exit-node default route → WG tunnel via %s", en_host);
        } else {
            snprintf(out, out_size, "netif_default fallback");
        }
        return;
    }
    snprintf(out, out_size, "no route");
}

/* ---------------------------------------------------------------------
 * The DNS relay's queries with an exit node.
 *
 * The relay asks on behalf of AP clients, so its query takes the path the
 * client's own packet would. The router's other traffic to public addresses
 * uses the uplink on purpose, and lwIP cannot tell the two apart by route:
 * a query for the tunnel is therefore handed to the WG netif directly, with
 * no route lookup. Choosing the path and sending are one step on the TCPIP
 * thread, so a tunnel that goes away in between cannot turn it to the uplink.
 * One pcb per query: an answer after the timeout finds no pcb.
 * --------------------------------------------------------------------- */
typedef struct {
    uint32_t          upstream_nbo;
    const uint8_t    *q;
    int               qlen;
    uint8_t          *out;
    int               out_size;
    int               out_len;
    struct udp_pcb   *pcb;
    SemaphoreHandle_t done;
} dns_query_t;

static void dns_query_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                           const ip_addr_t *addr, u16_t port)
{
    (void)pcb;
    dns_query_t *d = (dns_query_t *)arg;
    /* Only from the tunnel, and only this query's transaction id: anything
     * else is ignored and the wait goes on. An answer larger than the buffer
     * is cut; the relay handles that. */
    if (d->out_len == 0 && port == 53 && IP_IS_V4(addr) && netif_is_wg(ip_current_input_netif()) &&
        ip4_addr_get_u32(ip_2_ip4(addr)) == d->upstream_nbo &&
        p->tot_len >= 12 && pbuf_get_at(p, 0) == d->q[0] && pbuf_get_at(p, 1) == d->q[1]) {
        d->out_len = pbuf_copy_partial(p, d->out, p->tot_len, 0);
        xSemaphoreGive(d->done);
    }
    pbuf_free(p);
}

static esp_err_t dns_query_send(void *ctx)
{
    dns_query_t *d = (dns_query_t *)ctx;
    if (d->qlen < 12) return ESP_ERR_INVALID_ARG;
    if (!uplink_forbidden(lwip_ntohl(d->upstream_nbo))) return ESP_ERR_NOT_SUPPORTED;
    struct netif *wg = find_wg_netif();
    if (wg == NULL || !netif_is_up(wg)) return ESP_ERR_INVALID_STATE;

    d->pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (d->pcb == NULL) return ESP_ERR_NO_MEM;
    udp_recv(d->pcb, dns_query_recv, d);
    err_t e = udp_bind(d->pcb, IP4_ADDR_ANY, 0);
    struct pbuf *p = (e == ERR_OK) ? pbuf_alloc(PBUF_TRANSPORT, d->qlen, PBUF_RAM) : NULL;
    if (p == NULL) return ESP_ERR_NO_MEM;
    pbuf_take(p, d->q, d->qlen);
    ip_addr_t dst = IPADDR4_INIT(d->upstream_nbo);
    e = udp_sendto_if_src(d->pcb, p, &dst, 53, wg, netif_ip_addr4(wg));
    pbuf_free(p);
    return e == ERR_OK ? ESP_OK : ESP_FAIL;
}

static esp_err_t dns_query_close(void *ctx)
{
    dns_query_t *d = (dns_query_t *)ctx;
    if (d->pcb) udp_remove(d->pcb);
    d->pcb = NULL;
    return ESP_OK;
}

bool lwip_route_hook_exit_node_in_use(void)
{
    return tailscale_enabled && tailscale_exit_node_ip != 0;
}

int lwip_route_hook_dns_query(uint32_t upstream_nbo, const uint8_t *q, int qlen,
                              uint8_t *out, int out_size, int timeout_ms)
{
    dns_query_t d = { .upstream_nbo = upstream_nbo, .q = q, .qlen = qlen,
                      .out = out, .out_size = out_size };
    d.done = xSemaphoreCreateBinary();
    if (d.done == NULL) return 0;
    esp_err_t err = esp_netif_tcpip_exec(dns_query_send, &d);
    if (err == ESP_OK) xSemaphoreTake(d.done, pdMS_TO_TICKS(timeout_ms));
    esp_netif_tcpip_exec(dns_query_close, &d);
    vSemaphoreDelete(d.done);
    if (err == ESP_ERR_NOT_SUPPORTED) return DNS_RELAY_DIRECT;
    return d.out_len;
}

/* ---------------------------------------------------------------------
 * Phase 1.9k: ip_napt_forward wrapper.
 *
 * Hooked via --wrap=ip_napt_forward in main/CMakeLists.txt. We intercept
 * every NAPT decision made by ip4_forward and short-circuit it for any
 * packet destined to the Tailscale CGNAT range (100.64.0.0/10) — those
 * packets must keep their original source IP so the TCP 4-tuple at the
 * tailnet peer matches the connection the peer opened.
 *
 * Returning ERR_OK without touching the packet is exactly the
 * "no translation needed" path that ip4_forward expects: it then
 * proceeds with a vanilla forward to the chosen outbound netif (the
 * WG netif in our case), which the tailnet accepts because the
 * 192.168.4.0/24 subnet route is approved on the control plane and
 * the WG peer's allowed-source-IPs cover 0.0.0.0/0 in exit-node mode
 * (or specifically the subnet otherwise — the WG side is permissive
 * for inbound matches by destination).
 *
 * Non-CGNAT destinations get the original behavior (NAPT rewrites src
 * to the outbound netif IP) so the regular WAN path keeps working.
 *
 * Signature must match upstream:
 *   err_t ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr,
 *                         struct netif *inp, struct netif *outp);
 * --------------------------------------------------------------------- */
extern err_t __real_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr,
                                      struct netif *inp, struct netif *outp);

/* Selective NAPT skip for tailnet (CGNAT) destinations.
 *
 * Why only TCP: TCP carries a strict 4-tuple match at the peer. When a
 * tailnet peer initiates an inbound connection to an AP-side server
 * (e.g. `peer → 192.168.4.2:80`), the Pi's SYN-ACK / data / ACK / FIN
 * packets MUST keep src=192.168.4.x — if NAPT rewrites them to
 * src=<wg netif CGNAT IP>, the peer drops them as not matching the
 * connection it opened. Pi-initiated TCP to tailnet peers also has to
 * preserve src because the peer's reply otherwise targets the wrong
 * address; it only works if the peer runs with --accept-routes (the
 * subnet route on the control plane is enabled).
 *
 * Why ICMP/UDP keep NAPT: those use the lwIP NAPT translation table
 * to undo the src rewrite end-to-end (ICMP id + UDP src-port), so the
 * Pi can ping/DNS-resolve toward tailnet peers EVEN if the peer is
 * NOT running --accept-routes — the peer just sees our WG IP. This is
 * the pre-1.9k behaviour we want to preserve for non-TCP flows.
 *
 * Net effect:
 *   inbound TCP (tailnet → AP):     works (peer 4-tuple OK)
 *   outbound TCP (AP → tailnet):    works only when peer has accept-routes
 *   inbound ICMP/UDP (tailnet → AP):works (no 4-tuple, NAPT-state aware)
 *   outbound ICMP/UDP (AP → tailnet):works via NAPT (src rewritten as before)
 */

/* May this packet leave through outp because it is a client's web request to
 * the sign-in page? A later fragment carries no ports and is refused. */
static bool portal_packet(const struct pbuf *p, const struct ip_hdr *iphdr,
                          const struct netif *outp)
{
    u16_t hlen = IPH_HL_BYTES(iphdr);
    if (IPH_PROTO(iphdr) != 6 /* IPPROTO_TCP */ ||
        (IPH_OFFSET(iphdr) & PP_HTONS(IP_OFFMASK)) != 0 || p->len < hlen + 4) {
        return false;
    }
    const uint8_t *tcp = (const uint8_t *)iphdr + hlen;
    return captive_portal_allows_port((uint16_t)((tcp[2] << 8) | tcp[3])) &&
           portal_netif(lwip_ntohl(iphdr->src.addr), lwip_ntohl(iphdr->dest.addr)) == outp;
}

err_t __wrap_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr,
                               struct netif *inp, struct netif *outp)
{
    if (iphdr != NULL) {
        uint32_t dest_hbo = lwip_ntohl(iphdr->dest.addr);
        /* Any error makes ip4_forward drop the packet. */
        if (netif_is_ap(inp) && netif_is_uplink(outp) && uplink_forbidden(dest_hbo) &&
            !portal_packet(p, iphdr, outp)) {
            return ERR_RTE;
        }
        if (ip_in_cgnat(dest_hbo) && IPH_PROTO(iphdr) == 6 /* IPPROTO_TCP */) {
            return ERR_OK;
        }

        /* SNAT advertised subnet routes (opt-in, tailscale --snat-subnet-routes
         * semantics, default OFF). A packet forwarded FROM the tunnel (WG netif)
         * OUT through the STA uplink keeps its tailnet source (100.x) today,
         * because esp-lwip only masquerades when the INBOUND netif has napt set
         * (ip4_napt.c: `if (!inp->napt) return ERR_OK`) and only the AP netif is
         * napt-enabled. Without SNAT the uplink host replies to 100.x via its own
         * gateway, which has no tailnet route → return path lost. We opt this one
         * forward call into masquerade by transiently setting inp(WG)->napt around
         * __real, so the src is rewritten to the STA netif IP; the reply then
         * lands on the ESP and ip4_input's un-NAT (ip4.c, `!inp->napt && dest==inp`
         * on the STA side) reverses it automatically. Gated to inp==wg && outp==sta
         * so AP→tunnel / tunnel→AP / AP→WAN paths are untouched (no regression).
         * Runs in the single-threaded tcpip context, so the toggle is race-free. */
        if ((tailscale_snat_subnet_routes || tailscale_exit_server_active()) &&
            inp && outp && inp != outp &&
            !ip_in_cgnat(dest_hbo) &&
            inp == find_wg_netif() && netif_is_sta(outp)) {
            uint8_t saved = inp->napt;
            inp->napt = 1;
            err_t r = __real_ip_napt_forward(p, iphdr, inp, outp);
            inp->napt = saved;
            return r;
        }
    }
    return __real_ip_napt_forward(p, iphdr, inp, outp);
}
