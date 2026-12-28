/* Tailscale (microlink) manager — settings load and lifecycle.
 *
 * Phase 1.5b: connect path drives the public microlink_config_t with
 * auth_key, device_name, max_peers, ctrl_host (Headscale support), and
 * advertise_routes (Hostinfo.RoutableIPs subnet route advertisement).
 * The full set of NVS-backed values reaches microlink through this
 * struct; no internal NVS bridging needed.
 */

#include "esp_mac.h"
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include "lwip/ip4_addr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "microlink.h"
#include "sdlog.h"
#include "tailscale_config.h"
#include "nvs_params.h"
#include "esp_sntp.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"

/* Local helper: load a string from NVS, defaulting to an empty heap
 * buffer when the key isn't there. Other modules assume non-NULL. */
static char *nvs_str_or_empty(const char *key)
{
    char *s = nvs_param_get_str(key);
    return s ? s : strdup("");
}

static const char *TAG = "tailscale_mgr";

int32_t tailscale_enabled = 0;
char* tailscale_auth_key = NULL;
char* tailscale_hostname = NULL;
char* tailscale_login_server = NULL;
char* tailscale_ipn_version = NULL;
char* tailscale_advertise_routes = NULL;
int32_t tailscale_advertise_ap = 1;
int32_t tailscale_advertise_exit_node = 0;
int32_t tailscale_max_peers = (TAILSCALE_MAX_PEERS_LIMIT < 16) ? TAILSCALE_MAX_PEERS_LIMIT : 16;
uint32_t tailscale_exit_node_ip = 0;
int32_t tailscale_netcheck_override = 1;          /* default: ON since 2026-10-13 — the relay region is the one the STUN probes measure as closest, like the official client. Was OFF while the netcheck read the replies only after the whole send sweep (RTTs were the send order, London for a Hungarian node); fixed in microlink. The first measurement after a start takes the fastest region; after that the region in use is left only for one at least tailscale_netcheck_threshold_ms and a third faster. Runtime-overridable via NVS (ts_nc_ovr). */
int32_t tailscale_netcheck_threshold_ms = 10;     /* default: 10 ms, the official client's value (was 100 while this also gated the first pick — a node whose closest region was under 100 ms faster than the Frankfurt default never left it). Only decides later switches now: at least this much AND a third faster. NVS ts_nc_thr overrides. */
int32_t tailscale_default_derp_region = 0;        /* 0 = unset → Frankfurt fallback in microlink */
int32_t tailscale_pq_hybrid = 0;                   /* 1 = hybrid post-quantum handshake (ML-KEM-768) with peers that support it; announces capability version 152. Experimental, default off. */
int32_t tailscale_lan_bypass = 1;                  /* 1 = exit-node lets LAN egress via STA, like tailscale --exit-node-allow-lan-access */
int32_t tailscale_accept_routes = 0;               /* 0 = default; 1 = honour subnet routes advertised by peers (tailscale --accept-routes) */
int32_t tailscale_snat_subnet_routes = 0;          /* 0 = default OFF; 1 = SNAT tunnel→STA forwarded subnet-route/exit-node-server traffic to our STA IP (tailscale --snat-subnet-routes), so upstream hosts can reply without a route back to the tailnet */

/* Accepted-routes table — rebuilt by route_supervisor_task. Stored in host
 * byte order to match the route-hook arithmetic. */
tailscale_accepted_route_t tailscale_accepted_routes[TAILSCALE_ACCEPTED_ROUTES_MAX];
int tailscale_accepted_routes_count = 0;

bool tailscale_connected = false;
uint32_t tailscale_tunnel_ip = 0;

static uint32_t tailscale_subnet_ip = 0;
static uint32_t tailscale_subnet_mask = 0;

/* Microlink instance owned by this module. */
static microlink_t *s_microlink = NULL;

/* Lifecycle serialization (ported from gszigethy's fork, 82aa72b).
 *
 * tailscale_connect_task is spawned from the STA got-IP handler, and nothing
 * used to stop two of them running at once: a WiFi flap inside the SNTP wait
 * (up to 30 s) starts a second task, and both end in tailscale_connect(),
 * which tears down s_microlink and builds a new instance. Two in there at
 * once means one calls microlink_destroy() on the handle the other is still
 * initialising through -- a use-after-free -- or both call microlink_init()
 * and the first instance leaks with its tasks and sockets still live. The
 * fork hit it from its per-interface route toggles; here the trigger is
 * rarer but the same WiFi bounce that already cost us one teardown panic.
 *
 * s_life_mux makes the connect/disconnect bodies mutually exclusive.
 * s_connect_queued additionally collapses redundant *requests*: a task that
 * has not yet started reads the config globals when it does, so it already
 * reflects whatever was saved meanwhile, and a second waiter would only
 * reconnect once more for nothing. One in flight plus one queued is enough
 * to guarantee no change is missed; every surplus task was a 30 s SNTP
 * waiter holding 4 KB of stack. */
static SemaphoreHandle_t s_life_mux = NULL;
static uint32_t s_life_generation = 0;
static portMUX_TYPE      s_queue_lock = portMUX_INITIALIZER_UNLOCKED;
static int               s_connect_queued = 0;

/* Tolerate a NULL mutex (alloc failure at boot) so a heap-starved device
 * degrades to the old unserialized behaviour rather than deadlocking. */
static inline void life_lock(void)
{
    if (s_life_mux) xSemaphoreTake(s_life_mux, portMAX_DELAY);
}
static inline void life_unlock(void)
{
    if (s_life_mux) xSemaphoreGive(s_life_mux);
}

bool tailscale_lifecycle_try_acquire(void)
{
    return s_life_mux && xSemaphoreTake(s_life_mux, 0) == pdTRUE;
}

void tailscale_lifecycle_release(void)
{
    life_unlock();
}

uint32_t tailscale_lifecycle_generation(void)
{
    return s_life_generation;
}

/* Start SNTP if it has not been started yet.  Called by tailscale_connect_task
 * (before the WireGuard handshake needs real wall-clock time) and by the WiFi
 * STA-got-IP event handler in esp32_nat_router.c. */
void init_sntp_if_needed(void)
{
    if (esp_sntp_enabled()) return;
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
}

void tailscale_init(void)
{
    int32_t v = 0;
    /* Before anything can spawn a connect task: app_main calls this once,
     * early, so every later caller finds the mutex already there. */
    if (s_life_mux == NULL) {
        s_life_mux = xSemaphoreCreateMutex();
        if (s_life_mux == NULL) {
            ESP_LOGE(TAG, "lifecycle mutex alloc failed - connect/disconnect unserialized");
        }
    }
    if (nvs_param_get_int("ts_enabled", &v) == ESP_OK) {
        tailscale_enabled = v;
    }
    tailscale_auth_key         = nvs_str_or_empty("ts_authkey");
    tailscale_hostname         = nvs_str_or_empty("ts_hostname");
    tailscale_login_server     = nvs_str_or_empty("ts_login");
    tailscale_ipn_version      = nvs_str_or_empty("ts_ipn_ver");
    tailscale_advertise_routes = nvs_str_or_empty("ts_routes");
    if (nvs_param_get_int("ts_adv_ap", &v) == ESP_OK) {
        tailscale_advertise_ap = v ? 1 : 0;
    }
    if (nvs_param_get_int("ts_adv_exit", &v) == ESP_OK) {
        tailscale_advertise_exit_node = v ? 1 : 0;
    }
    if (nvs_param_get_int("ts_maxpeers", &v) == ESP_OK && v >= 1 && v <= 64) {
        tailscale_max_peers = (v > TAILSCALE_MAX_PEERS_LIMIT) ? TAILSCALE_MAX_PEERS_LIMIT : v;
    }
    /* Exit-node IP stored as i32 in NVS. Tailnet CGNAT (100.64.0.0/10) fits
     * comfortably below 2^31 so the signed/unsigned reinterpret is safe. */
    if (nvs_param_get_int("ts_exit_node", &v) == ESP_OK) {
        tailscale_exit_node_ip = (uint32_t)v;
    }
    if (nvs_param_get_int("ts_nc_ovr", &v) == ESP_OK) {
        tailscale_netcheck_override = (v ? 1 : 0);
    }
    if (nvs_param_get_int("ts_nc_thr", &v) == ESP_OK && v >= 0 && v <= 5000) {
        tailscale_netcheck_threshold_ms = v;
    }
    if (nvs_param_get_int("ts_def_derp", &v) == ESP_OK && v >= 0 && v <= 65535) {
        tailscale_default_derp_region = v;
    }
    if (nvs_param_get_int("ts_pq_hyb", &v) == ESP_OK) {
        tailscale_pq_hybrid = (v ? 1 : 0);
    }
    if (nvs_param_get_int("ts_lan_bp", &v) == ESP_OK) {
        tailscale_lan_bypass = (v ? 1 : 0);
    }
    if (nvs_param_get_int("ts_acpt_rt", &v) == ESP_OK) {
        tailscale_accept_routes = (v ? 1 : 0);
    }
    if (nvs_param_get_int("ts_snat_sr", &v) == ESP_OK) {
        tailscale_snat_subnet_routes = (v ? 1 : 0);
    }
    ESP_LOGI(TAG, "Config loaded (enabled=%ld, max_peers=%ld, login_server=%s, exit_node=%lu.%lu.%lu.%lu)",
             (long)tailscale_enabled, (long)tailscale_max_peers,
             (tailscale_login_server && tailscale_login_server[0]) ? tailscale_login_server : "<saas>",
             (unsigned long)((tailscale_exit_node_ip >> 24) & 0xFF),
             (unsigned long)((tailscale_exit_node_ip >> 16) & 0xFF),
             (unsigned long)((tailscale_exit_node_ip >> 8) & 0xFF),
             (unsigned long)(tailscale_exit_node_ip & 0xFF));
}

struct microlink_s *tailscale_get_microlink(void)
{
    return s_microlink;
}

void tailscale_set_subnet(uint32_t ip, uint32_t mask)
{
    tailscale_subnet_ip = ip;
    tailscale_subnet_mask = mask;
}

bool tailscale_in_subnet(uint32_t ip)
{
    if (tailscale_subnet_mask == 0) return false;
    return (ip & tailscale_subnet_mask) == tailscale_subnet_ip;
}

/* Hostinfo.IPNVersion (esphome-tailscale#39). The admin console gates some
 * operations on the reported client version and shows "Device is too old"
 * when it is empty. tailscale parses the field as version.Long()
 * ("x.y.z-t<hash>-g<hash>") and silently drops a bare semver, so a plain
 * "1.98.9" gets the zero hash suffix appended here. Off by default: a
 * public client should not claim a version it is not. Static buffer --
 * microlink keeps the pointer for the life of the instance. */
static const char *ipn_version_effective(void)
{
    static char buf[64];
    if (!tailscale_ipn_version || !tailscale_ipn_version[0]) return NULL;
    if (strchr(tailscale_ipn_version, '-')) {
        snprintf(buf, sizeof buf, "%s", tailscale_ipn_version);
    } else {
        snprintf(buf, sizeof buf, "%s-t00000000000-g00000000000", tailscale_ipn_version);
    }
    return buf;
}

/* The AP subnet as "a.b.c.d/p" from the same NVS keys wifi_init_softap
 * uses (ap_ip / ap_mask, default 192.168.4.1/24). Read from NVS rather
 * than the live netif so it is right at boot, before the AP is up. */
static bool ap_cidr_from_nvs(char *out, size_t out_size)
{
    char *ip_s = nvs_param_get_str("ap_ip");
    char *mask_s = nvs_param_get_str("ap_mask");
    ip4_addr_t ip, mask;
    bool ok = ip_s && ip_s[0] && mask_s && mask_s[0] &&
              ip4addr_aton(ip_s, &ip) && ip4addr_aton(mask_s, &mask);
    if (!ok) {
        ip4addr_aton("192.168.4.1", &ip);
        ip4addr_aton("255.255.255.0", &mask);
    }
    free(ip_s);
    free(mask_s);
    uint32_t m = lwip_ntohl(ip4_addr_get_u32(&mask));
    if (m == 0) return false;
    unsigned prefix = 0;
    for (uint32_t t = m; t & 0x80000000u; t <<= 1) prefix++;
    uint32_t net = lwip_ntohl(ip4_addr_get_u32(&ip)) & m;
    snprintf(out, out_size, "%u.%u.%u.%u/%u",
             (unsigned)(net >> 24) & 0xFF, (unsigned)(net >> 16) & 0xFF,
             (unsigned)(net >> 8) & 0xFF, (unsigned)net & 0xFF, prefix);
    return true;
}

/* A subnet router's reason to exist is its AP subnet, so that is advertised
 * by default -- the free-text list only ever held what the operator typed,
 * and the UI merely *offered* the AP CIDR: a fresh device announced nothing
 * until someone filled the field (the reference router ran that way for
 * months). Advertising is harmless on its own: peers use the route only
 * after it is approved in the admin console. The AP CIDR follows the AP
 * settings, so changing the AP address needs no route edit any more. */
/* Is 0.0.0.0/0 one of the hand-typed routes? Before the switch existed that
 * was the way to offer an exit node, and such a configuration keeps offering
 * one after an upgrade -- so it has to bring the DNS service and the NAT
 * with it, or clients reach addresses but cannot resolve a single name. */
static bool manual_routes_offer_exit(void)
{
    static const char def[] = "0.0.0.0/0";
    const char *p = tailscale_advertise_routes ? tailscale_advertise_routes : "";
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        const char *end = p;
        while (*end && *end != '\r' && *end != '\n') end++;
        const char *trimmed = end;
        while (trimmed > p && (trimmed[-1] == ' ' || trimmed[-1] == '\t')) trimmed--;
        if ((size_t)(trimmed - p) == sizeof def - 1 && memcmp(p, def, sizeof def - 1) == 0) return true;
        p = end;
    }
    return false;
}

bool tailscale_exit_server_active(void)
{
    return tailscale_enabled != 0 && tailscale_exit_node_ip == 0 &&
           (tailscale_advertise_exit_node != 0 || manual_routes_offer_exit());
}

/* Append one route to the newline-separated list unless it is already there. */
static size_t routes_append_unique(char *buf, size_t cap, size_t pos, const char *route)
{
    size_t len = strlen(route);
    for (const char *p = buf; *p; ) {
        const char *eol = strchr(p, '\n');
        size_t l = eol ? (size_t)(eol - p) : strlen(p);
        if (l == len && strncmp(p, route, len) == 0) return pos;
        p = eol ? eol + 1 : p + l;
    }
    if (len + 2 >= cap - pos) return pos;
    if (pos > 0) buf[pos++] = '\n';
    memcpy(buf + pos, route, len);
    pos += len;
    buf[pos] = '\0';
    return pos;
}

const char *tailscale_advertise_routes_effective(void)
{
    static char buf[640];
    size_t pos = 0;
    buf[0] = '\0';
    char ap[32] = "";
    if (tailscale_advertise_ap && ap_cidr_from_nvs(ap, sizeof ap)) {
        pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s", ap);
    }
    const char *p = tailscale_advertise_routes ? tailscale_advertise_routes : "";
    while (*p && pos < sizeof buf - 2) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        size_t len = (size_t)(eol - p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
        bool dup = (len > 0 && ap[0] && strlen(ap) == len && strncmp(p, ap, len) == 0);
        if (len > 0 && !dup && len < sizeof buf - pos - 2) {
            if (pos > 0) buf[pos++] = '\n';
            memcpy(buf + pos, p, len);
            pos += len;
            buf[pos] = '\0';
        }
        p = eol;
        while (*p == '\n' || *p == '\r') p++;
    }
    /* An exit node is a node that advertises both default routes. The data
     * plane here is IPv4 only; ::/0 is announced because the control plane
     * wants the pair, and IPv6 traffic from a client is simply not carried. */
    if (tailscale_exit_server_active()) {
        pos = routes_append_unique(buf, sizeof buf, pos, "0.0.0.0/0");
        pos = routes_append_unique(buf, sizeof buf, pos, "::/0");
    }
    return buf[0] ? buf : NULL;
}

void tailscale_connect_task(void *pvParameters);

/* Largest stack a microlink task asks for (coord; wg_mgr with the hybrid handshake). */
#define TAILSCALE_MIN_INTERNAL_BLOCK (12 * 1024)

/* microlink replaced the node key because the old one expired, and the running
 * tunnel still holds the old key: restart the instance (stop, destroy, init,
 * start), which loads the new key and registers with it. Called from
 * microlink's coordination task, so the restart is handed to the connect task. */
static void on_microlink_restart_needed(struct microlink_s *ml, void *user_data)
{
    (void)ml; (void)user_data;
    ESP_LOGW(TAG, "Node key replaced after expiry - restarting the tunnel with the new key");
    xTaskCreate(tailscale_connect_task, "ts_connect", 4096, NULL, 5, NULL);
}

static esp_err_t tailscale_connect_locked(void)
{
    /* A generation, rather than an address, detects allocator reuse after
     * reconnect. Readers hold the lifecycle mutex when inspecting it. */
    ++s_life_generation;
    if (!tailscale_enabled) {
        ESP_LOGI(TAG, "Tailscale not enabled");
        return ESP_ERR_INVALID_STATE;
    }
    if (!tailscale_auth_key || !tailscale_auth_key[0]) {
        ESP_LOGE(TAG, "Missing auth key (ts_authkey)");
        return ESP_ERR_INVALID_ARG;
    }

    if (s_microlink) {
        ESP_LOGW(TAG, "Already initialized; tearing down prior instance first");
        /* Stop the SD recorder from sampling this instance before we free it:
         * its writer task calls microlink_get_* accessors on the handle, and
         * between destroy() and the sdlog_set_microlink() further down it
         * would read freed memory. Clear the handle first to close that
         * teardown window (paired with microlink_stop's socket unblocking,
         * the fix for the 2026-05-26 ml_derp_tx teardown crash). */
        /* The same holds for every other reader -- web UI, telemetry, peer
         * DNS -- which fetch the handle through tailscale_get_microlink()
         * without the lifecycle lock: the handle goes NULL before the
         * teardown, not after it, so none of them can pick up an instance
         * that is being stopped and freed. */
        struct microlink_s *old = s_microlink;
        s_microlink = NULL;
        sdlog_set_microlink(NULL);
        microlink_stop(old);
        microlink_destroy(old);
    }

    /* Local UDP port of WireGuard/DISCO, from the MAC address: devices behind
     * one NAT must not share it (the NAT keeps a source port for one of them
     * only), and it stays the same across restarts. Same rule as in
     * esphome-tailscale. */
    uint8_t wg_mac[6] = {0};
    esp_read_mac(wg_mac, ESP_MAC_WIFI_STA);
    uint32_t wg_h = 2166136261u;
    for (int i = 0; i < 6; i++) wg_h = (wg_h ^ wg_mac[i]) * 16777619u;

    microlink_config_t cfg = {
        .auth_key = tailscale_auth_key,
        .device_name = (tailscale_hostname && tailscale_hostname[0]) ? tailscale_hostname : NULL,
        .enable_derp = true,
        .enable_stun = true,
        .enable_disco = true,
        .max_peers = (uint8_t)tailscale_max_peers,
        .wg_port = (uint16_t)(49152 + wg_h % 16384),
        .wifi_tx_power_dbm = 0,
        .priority_peer_ip = 0,
        .exit_node_ip = tailscale_exit_node_ip,
        .disco_heartbeat_ms = 0,
        .stun_interval_ms = 0,
        .ctrl_watchdog_ms = 0,
        .ctrl_host = (tailscale_login_server && tailscale_login_server[0]) ? tailscale_login_server : NULL,
        .ipn_version = ipn_version_effective(),
        .advertise_routes = tailscale_advertise_routes_effective(),
        .peer_api_port = tailscale_exit_server_active() ? TAILSCALE_PEERAPI_PORT : 0,
        .netcheck_override_enabled = (tailscale_netcheck_override != 0),
        .pq_hybrid_enabled = (tailscale_pq_hybrid != 0),
        .netcheck_override_threshold_ms = (uint32_t)tailscale_netcheck_threshold_ms,
        .preferred_derp_region = (uint16_t)tailscale_default_derp_region,
    };

    s_microlink = microlink_init(&cfg);
    if (!s_microlink) {
        ESP_LOGE(TAG, "microlink_init failed");
        return ESP_FAIL;
    }
    microlink_set_restart_callback(s_microlink, on_microlink_restart_needed, NULL);

    /* Hand the SD flight-recorder the handle so its SNAP line can sample
     * task states + DERP heartbeat age — the wedge-catching signals. */
    sdlog_set_microlink(s_microlink);

    /* The tunnel tasks take their stacks from internal RAM, each in one piece
     * (up to 12 KB). Say so when that will not fit: the failure itself only
     * reports that a task could not be created. */
    size_t int_blk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (int_blk < TAILSCALE_MIN_INTERNAL_BLOCK) {
        ESP_LOGW(TAG, "Low internal RAM: largest free block is %u bytes (%u free in total); "
                      "the tunnel tasks need up to %u in one piece and may fail to start",
                 (unsigned)int_blk, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)TAILSCALE_MIN_INTERNAL_BLOCK);
    }
    if (tailscale_pq_hybrid && esp_psram_get_size() == 0) {
        ESP_LOGW(TAG, "Post-quantum hybrid handshake is on, but this board has no PSRAM: "
                      "it takes about 4 KB more internal RAM and is untested without PSRAM");
    }

    esp_err_t err = microlink_start(s_microlink);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "microlink_start failed: %s", esp_err_to_name(err));
        sdlog_set_microlink(NULL);   /* handle was set above; unset before free */
        microlink_destroy(s_microlink);
        s_microlink = NULL;
        return err;
    }

    tailscale_connected = true;
    ESP_LOGI(TAG, "Tailscale started (device=%s, ctrl=%s, routes=%s, max_peers=%d)",
             cfg.device_name ? cfg.device_name : "<auto>",
             cfg.ctrl_host ? cfg.ctrl_host : "<saas>",
             (cfg.advertise_routes && cfg.advertise_routes[0]) ? cfg.advertise_routes : "<none>",
             cfg.max_peers);
    return ESP_OK;
}

esp_err_t tailscale_connect(void)
{
    life_lock();
    esp_err_t err = tailscale_connect_locked();
    life_unlock();
    return err;
}

void tailscale_disconnect(void)
{
    /* Same mutex as connect: a disconnect landing in the middle of a
     * connect's teardown/re-init would double-free s_microlink. */
    life_lock();
    tailscale_connected = false;
    ++s_life_generation;
    tailscale_tunnel_ip = 0;
    if (s_microlink) {
        struct microlink_s *old = s_microlink;
        s_microlink = NULL;          /* readers see no instance before it is torn down */
        sdlog_set_microlink(NULL);   /* detach recorder before freeing the instance */
        microlink_stop(old);
        microlink_destroy(old);
    }
    life_unlock();
    ESP_LOGI(TAG, "Tailscale stopped");
}

bool tailscale_is_connected(void)
{
    if (!s_microlink) return false;
    bool connected = microlink_is_connected(s_microlink);
    if (connected) {
        /* microlink_get_vpn_ip returns host byte order; cache as network byte order
         * to match the existing VPN tunnel-IP convention used by netif hooks. */
        uint32_t host_ip = microlink_get_vpn_ip(s_microlink);
        if (host_ip) {
            tailscale_tunnel_ip = htonl(host_ip);
        }
    }
    return connected;
}

void tailscale_connect_task(void *pvParameters)
{
    /* Collapse redundant requests: one task in flight plus one queued behind
     * it is enough (the queued one reads the config globals only when it
     * runs), anything beyond that would reconnect again for the same state. */
    bool coalesced = false;
    portENTER_CRITICAL(&s_queue_lock);
    if (s_connect_queued >= 1) {
        coalesced = true;
    } else {
        s_connect_queued++;
    }
    portEXIT_CRITICAL(&s_queue_lock);
    if (coalesced) {
        ESP_LOGW(TAG, "connect already queued - coalescing this request");
        vTaskDelete(NULL);
        return;
    }

    init_sntp_if_needed();

    /* Microlink's Noise handshake is timestamped; we need real wall-clock
     * before the first registration attempt, same as WireGuard's TAI64N. */
    const int max_retry = 60;
    int retry = 0;
    time_t now = 0;
    while (retry < max_retry) {
        time(&now);
        if (now > 1577836800) break;
        if (retry % 4 == 0) {
            ESP_LOGI(TAG, "Waiting for SNTP time sync... (%d/%ds)", retry / 2, max_retry / 2);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        retry++;
    }
    if (now > 1577836800) {
        struct tm timeinfo;
        localtime_r(&now, &timeinfo);
        ESP_LOGI(TAG, "Time synchronized: %04d-%02d-%02d %02d:%02d:%02d",
                 timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
                 timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    } else {
        ESP_LOGW(TAG, "SNTP timeout after %ds, attempting Tailscale connect anyway", max_retry / 2);
    }

    /* Serialize the actual work, and free the queue slot as we enter it: a
     * request arriving from here on reflects state we have not read yet, so
     * it must be allowed to queue rather than be dropped as a duplicate. */
    life_lock();
    portENTER_CRITICAL(&s_queue_lock);
    if (s_connect_queued > 0) s_connect_queued--;
    portEXIT_CRITICAL(&s_queue_lock);
    (void)tailscale_connect_locked();
    life_unlock();
    vTaskDelete(NULL);
}
