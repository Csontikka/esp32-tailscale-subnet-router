/* Captive-portal support: detect a hotel-style sign-in page on the uplink and
 * let AP clients reach that page, and nothing else, outside the tunnel.
 *
 * With an exit node set, client traffic only leaves through the tunnel, and
 * the tunnel cannot come up until somebody has signed in. While a sign-in
 * window is open, the route hook sends web requests from AP clients to the
 * portal's own addresses out of the uplink, and the DNS relay asks the uplink's resolver about the
 * portal's own host names. Everything else stays in the tunnel or is dropped.
 *
 * Off by default. Off means no probe is sent and no task runs.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "captive_logic.h"

#define CAPTIVE_PROBE_URL_MAX 128

typedef struct {
    bool            enabled;
    captive_state_t state;
    bool            window_open;
    uint32_t        window_left_s;
    uint32_t        checks;        /* checks finished since boot */
    char            portal_url[CAPTIVE_URL_MAX];        /* "" when unknown */
    char            found_hosts[CAPTIVE_HOSTS_MAX];
    uint16_t        found_ports[CAPTIVE_PORTS_MAX];     /* besides 80 and 443; 0 = free */
    char            extra_hosts[CAPTIVE_HOSTS_MAX];
    char            probe_url[CAPTIVE_PROBE_URL_MAX];   /* "" = built-in probes */
} captive_info_t;

/* Load settings; start the probe task if the feature is on. Call once, before
 * WiFi and the DNS relay start. */
void captive_portal_init(void);

/* From the WiFi event handler: uplink got an address / lost the link. */
void captive_portal_uplink(bool up);

/* May an AP client's web request to this address, and to this TCP port, leave
 * outside the tunnel? Lock-free; called per packet from the route hook. */
bool captive_portal_allows(uint32_t dst_nbo);
bool captive_portal_allows_port(uint16_t port);

void captive_portal_get(captive_info_t *out);

bool captive_portal_open(void);      /* false when there is no page to sign in to */
void captive_portal_close(void);
void captive_portal_recheck(void);

esp_err_t captive_portal_set_enabled(bool on);
/* "" restores the built-in probes. Otherwise a plain http:// URL that answers
 * 204. ESP_ERR_INVALID_ARG if it does not parse. */
esp_err_t captive_portal_set_probe_url(const char *url);
/* Comma-separated hosts the sign-in page needs besides the ones found. */
esp_err_t captive_portal_set_extra_hosts(const char *hosts);
