/* DNS forwarder for AP clients.
 *
 * The ESP binds a UDP socket on the AP-side IP:53 and forwards every
 * query it receives to the configured upstream resolver, then sends the
 * response back to the originating client. Compared to handing the
 * upstream DNS to clients directly via DHCP Option 6, this protects AP
 * clients from stale-cache problems when the STA uplink (and hence the
 * effective upstream resolver) changes — clients always send queries to
 * the ESP and the ESP picks the live upstream at forward time.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise the relay: spawns the forwarder task and loads enable +
 * upstream-override from NVS. Idempotent. The task self-pauses on
 * recvfrom while disabled, so the call is cheap when the operator
 * leaves the feature off. */
void dns_relay_init(void);

/* Enable / disable the relay at runtime (mirrored to NVS). When off,
 * the forwarder closes its bind socket; AP clients see no listener on
 * 53/udp and DHCP should hand out the direct upstream instead. */
void dns_relay_set_enabled(bool on);
bool dns_relay_is_enabled(void);

/* True iff the forwarder task is bound and ready to serve queries.
 * softap_set_dns_addr gates the "advertise AP IP as DNS server" path on
 * this so DHCP clients never get pointed at a resolver that isn't there
 * (e.g. during boot, after a bind failure, or while the relay is
 * transitioning to/from enabled). */
bool dns_relay_is_healthy(void);

/* Register a callback invoked on every health-state transition. Used by
 * main.c to re-run softap_set_dns_addr the moment the relay flips
 * healthy ↔ not-healthy so the DHCP-offered DNS follows the actual
 * relay availability. Pass NULL to clear. */
typedef void (*dns_relay_state_cb_t)(bool healthy);
void dns_relay_set_state_cb(dns_relay_state_cb_t cb);

/* Override the upstream resolver (network byte order).
 * Pass 0 to fall back to the STA-learned DNS at forward time (1.1.1.1 with
 * an exit node). */
void dns_relay_set_upstream(uint32_t ip_nbo);
uint32_t dns_relay_get_upstream(void);

/* Tell the relay which local IP to bind on. main.c calls this once
 * with the AP IP just after wifi_init_softap configures it, and again
 * whenever the AP IP changes (rare — operator-driven only). */
void dns_relay_set_bind_addr(uint32_t ip_nbo);

/* How a client's query travels while an exit node is in use. Set once, before
 * dns_relay_init(); without it every query goes out by the default route.
 *
 * in_use: an exit node is set. The STA-learned resolver is then not used
 *   (it belongs to the network the exit node is meant to hide from); the
 *   upstream is the operator's, or 1.1.1.1.
 * query: send q to upstream and wait for the answer. Returns its length, 0 for
 *   none (timeout, or the tunnel is down), or DNS_RELAY_DIRECT when a client's
 *   own packet to this resolver would take the uplink too. */
#define DNS_RELAY_DIRECT (-1)
typedef struct {
    bool (*in_use)(void);
    int  (*query)(uint32_t upstream_nbo, const uint8_t *q, int qlen,
                  uint8_t *out, int out_size, int timeout_ms);
} dns_relay_tunnel_t;
void dns_relay_set_tunnel(const dns_relay_tunnel_t *t);

/* The sign-in page of a captive portal. A query for a name is_portal() accepts
 * goes to the uplink's own resolver, outside the tunnel and past the cache;
 * learned() gets every address in the answer before the client does. Set once,
 * before dns_relay_init(). */
typedef struct {
    bool (*is_portal)(const char *name);
    void (*learned)(const char *name, uint32_t ip_nbo);
} dns_relay_portal_t;
void dns_relay_set_portal(const dns_relay_portal_t *p);

/* The resolver the relay asks while an exit node is set (network order), or 0
 * without one. Safe to call per packet. */
uint32_t dns_relay_tunnel_upstream(void);

/* Drop every cached answer, and do not cache those still on their way. */
void dns_relay_flush_cache(void);

/* Runtime snapshot of the SPIRAM response cache + forwarder, for the
 * diagnostics page. Counters are cumulative since boot. */
typedef struct {
    uint32_t queries;      /* total client queries seen                     */
    uint32_t hits;         /* served from cache                             */
    uint32_t misses;       /* forwarded upstream (incl. uncacheable)        */
    uint32_t inserts;      /* responses written into the cache              */
    uint32_t evictions;    /* inserts that overwrote a different live entry */
    uint32_t entries;      /* currently-valid (unexpired) cache entries     */
    uint32_t capacity;     /* total cache slots                             */
    uint32_t cache_bytes;  /* SPIRAM footprint of the cache table           */
    uint32_t hit_pct;      /* hits*100/(hits+misses), 0 if no traffic yet   */
    uint8_t  enabled;      /* relay enabled                                 */
    uint8_t  healthy;      /* listener bound + serving                      */
} dns_relay_stats_t;

void dns_relay_get_stats(dns_relay_stats_t *out);

#ifdef __cplusplus
}
#endif
