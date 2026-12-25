/* Captive-portal decision logic: what a probe answer means, which hosts belong
 * to the sign-in page, and when AP clients may reach them outside the tunnel.
 *
 * Plain C with no ESP-IDF dependency, so tools/host_tests can run it on a PC.
 * captive_portal.c owns the sockets, the task and the locking around it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Portals pack client, gateway and original address into the redirect: openNDS
 * alone sends over 600 characters. */
#define CAPTIVE_URL_MAX   1024
#define CAPTIVE_HOST_MAX  128
#define CAPTIVE_HOSTS_MAX 512   /* a comma-separated list of hosts */
#define CAPTIVE_FOUND_MAX 8     /* hosts taken from redirects; the oldest makes room */
#define CAPTIVE_PORTS_MAX 4     /* ports taken from redirects, besides 80 and 443 */

/* The longest a sign-in window stays open when nobody finishes the sign-in. */
#define CAPTIVE_WINDOW_MS (10 * 60 * 1000)

typedef enum {
    CAPTIVE_OFFLINE = 0,   /* no uplink address, or the feature is off */
    CAPTIVE_CHECKING,      /* uplink is up, no verdict yet */
    CAPTIVE_ONLINE,        /* the probe got the answer it expects */
    CAPTIVE_PORTAL,        /* something answered in place of the probe host */
    CAPTIVE_NO_INTERNET,   /* nothing usable answered */
} captive_state_t;

typedef enum {
    CAPTIVE_PROBE_FAILED = 0,
    CAPTIVE_PROBE_ONLINE,
    CAPTIVE_PROBE_PORTAL,
} captive_probe_result_t;

typedef struct {
    bool        https;
    uint16_t    port;
    char        host[CAPTIVE_HOST_MAX];
    const char *path;       /* into the parsed string; "" or starts with / or ? */
    size_t      path_len;   /* without the fragment */
} captive_url_t;

typedef struct {
    captive_state_t state;
    bool            window_open;
    int64_t         window_ends_ms;
    char            portal_url[CAPTIVE_URL_MAX];
    char            found_hosts[CAPTIVE_HOSTS_MAX];   /* seen in redirects on this uplink */
    uint16_t        found_ports[CAPTIVE_PORTS_MAX];   /* the same, 1024 and up only; 0 = free */
    char            extra_hosts[CAPTIVE_HOSTS_MAX];   /* entered by the operator */
} captive_logic_t;

/* Split an absolute http(s) URL. Rejects anything but printable ASCII without
 * quoting or markup characters: portal URLs come from an untrusted network and
 * end up in a request and as a link in the web UI. */
bool captive_url_parse(const char *url, captive_url_t *out);

/* Classify the raw HTTP response to a generate_204 request. `len` bytes of
 * `resp` are valid, no NUL needed. On CAPTIVE_PROBE_PORTAL, url_out receives
 * the redirect target if captive_url_parse() accepts it, else "". */
captive_probe_result_t captive_classify(const char *resp, size_t len,
                                        char *url_out, size_t url_size);

void captive_logic_init(captive_logic_t *l);

/* The uplink got an address (true) or lost its link (false). Either way it may
 * be another network now: the window closes and the found hosts are dropped. */
void captive_logic_uplink(captive_logic_t *l, bool up);

/* Feed one probe verdict; url is the address of the sign-in page. Ignored
 * while offline: a probe can finish after its link has gone. */
void captive_logic_probe(captive_logic_t *l, captive_probe_result_t r, const char *url);

/* Add the host and port of a page the portal redirected to. False, adding
 * nothing, while the window is open: what the operator allowed must not grow
 * by the network's doing. */
bool captive_logic_add_page(captive_logic_t *l, const char *url);

/* Add a port to a list, newest first. Leaves out 80 and 443, which always
 * pass, and every other port below 1024. */
void captive_ports_add(uint16_t ports[CAPTIVE_PORTS_MAX], uint16_t port);

/* Replace the ports by those of a chain of redirects read to its end, so that
 * a port the portal no longer uses does not stay open. Changes nothing while
 * the window is open or the uplink is down. */
void captive_logic_set_ports(captive_logic_t *l, const uint16_t ports[CAPTIVE_PORTS_MAX]);

/* Replace the operator's list. False, changing nothing, if an entry is not a
 * plain host name or IPv4 address, or the list is too long. */
bool captive_logic_set_extra(captive_logic_t *l, const char *list);

/* Is this name part of the sign-in page? Exact match, without regard to case. */
bool captive_logic_is_portal_host(const captive_logic_t *l, const char *name);

/* Open the window. Fails unless the network lacks internet and at least one
 * portal host is known. */
bool captive_logic_open(captive_logic_t *l, int64_t now_ms);
void captive_logic_close(captive_logic_t *l);

/* Close the window once its time is up. */
void captive_logic_tick(captive_logic_t *l, int64_t now_ms);

const char *captive_state_name(captive_state_t s);
