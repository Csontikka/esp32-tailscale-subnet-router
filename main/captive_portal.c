/* Captive-portal detection and sign-in window. See captive_portal.h; the
 * decisions themselves live in captive_logic.c.
 *
 * SPDX-License-Identifier: MIT
 */
#include "captive_portal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps: PSRAM stack */
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/ip4_addr.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

#include "dns_relay.h"
#include "microlink.h"
#include "nvs_params.h"
#include "tailscale_config.h"

static const char *TAG = "captive";

#define KEY_ENABLED    "cp_enabled"
#define KEY_PROBE_URL  "cp_url"
#define KEY_HOSTS      "cp_hosts"

#define PROBE_TIMEOUT_MS      5000
#define PROBE_RESP_MAX        (CAPTIVE_URL_MAX + 2048)   /* redirect plus other headers */
#define PORTAL_HOPS_MAX       4      /* redirects followed to learn the portal's hosts */
#define PORTAL_IPS_MAX        16

/* Time between probes. Short while someone may be signing in, so the window
 * closes within seconds of success; long once online, where a probe only has
 * to notice an expired session. */
#define POLL_WINDOW_MS        5000
#define POLL_NOT_ONLINE_MS    15000
#define POLL_TUNNEL_DOWN_MS   20000
#define POLL_ONLINE_MS        120000

/* Two operators, so one blocked or broken host is not read as a portal. */
static const char *const s_builtin_probes[] = {
    "http://connectivitycheck.gstatic.com/generate_204",
    "http://cp.cloudflare.com/generate_204",
};

static SemaphoreHandle_t s_mux;
static TaskHandle_t      s_task;
/* All under s_mux. */
static captive_logic_t  *s_logic;                            /* in PSRAM */
static char              s_probe_url[CAPTIVE_PROBE_URL_MAX];
static bool              s_enabled;
static bool              s_uplink_up;
static uint32_t          s_uplink_epoch;
static uint32_t          s_checks;
/* Written under s_mux, read per packet without it. */
static volatile bool     s_window;
static volatile uint32_t s_window_ends_ms;                   /* low 32 bits */
static volatile uint32_t s_portal_ips[PORTAL_IPS_MAX];       /* 0 = free */
static int               s_portal_ip_next;
static volatile uint16_t s_portal_ports[CAPTIVE_PORTS_MAX];  /* besides 80 and 443 */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* ───────────────────── What the window lets through ───────────────────── */

static void add_ip_locked(uint32_t ip_nbo)
{
    if (ip_nbo == 0) return;
    for (int i = 0; i < PORTAL_IPS_MAX; i++) {
        if (s_portal_ips[i] == ip_nbo) return;
    }
    s_portal_ips[s_portal_ip_next] = ip_nbo;
    s_portal_ip_next = (s_portal_ip_next + 1) % PORTAL_IPS_MAX;
}

static void forget_ips_locked(void)
{
    for (int i = 0; i < PORTAL_IPS_MAX; i++) s_portal_ips[i] = 0;
    s_portal_ip_next = 0;
}

/* Hosts written as an address never show up in a DNS query. */
static void add_literal_ips_locked(const char *hosts)
{
    char host[CAPTIVE_HOST_MAX];
    while (*hosts) {
        size_t len = strcspn(hosts, ",");
        ip4_addr_t a;
        if (len < sizeof host) {
            memcpy(host, hosts, len);
            host[len] = '\0';
            if (ip4addr_aton(host, &a)) add_ip_locked(a.addr);
        }
        hosts += len;
        if (*hosts == ',') hosts++;
    }
}

/* Push the current decision to the route hook. Call with s_mux held after
 * every change to *s_logic. */
static void publish_locked(void)
{
    if (s_logic->window_open) {
        for (int i = 0; i < CAPTIVE_PORTS_MAX; i++) s_portal_ports[i] = s_logic->found_ports[i];
        add_literal_ips_locked(s_logic->found_hosts);
        add_literal_ips_locked(s_logic->extra_hosts);
    }
    s_window_ends_ms = (uint32_t)s_logic->window_ends_ms;
    if (s_window != s_logic->window_open) {
        s_window = s_logic->window_open;
        if (!s_window) forget_ips_locked();
        /* Nothing learned on one side of the window may answer on the other. */
        dns_relay_flush_cache();
        ESP_LOGW(TAG, "sign-in window %s", s_window
                 ? "OPEN - the sign-in page is reachable outside the tunnel" : "closed");
    }
}

/* Checks the deadline itself: the task only gets to it between probes, which
 * can take most of a minute on a network that swallows DNS. */
static bool window_is_open(void)
{
    return s_window && (int32_t)((uint32_t)now_ms() - s_window_ends_ms) < 0;
}

bool captive_portal_allows(uint32_t dst_nbo)
{
    if (dst_nbo == 0 || !window_is_open()) return false;
    /* A portal can name any address. Were this one let through, clients that
     * ask it over HTTPS would leave the tunnel. */
    if (dst_nbo == dns_relay_tunnel_upstream()) return false;
    for (int i = 0; i < PORTAL_IPS_MAX; i++) {
        if (s_portal_ips[i] == dst_nbo) return true;
    }
    return false;
}

bool captive_portal_allows_port(uint16_t port)
{
    if (port == 80 || port == 443) return true;
    if (port == 0) return false;
    for (int i = 0; i < CAPTIVE_PORTS_MAX; i++) {
        if (s_portal_ports[i] == port) return true;
    }
    return false;
}

/* DNS relay: is this a name of the sign-in page, to be asked on the uplink? */
static bool relay_is_portal(const char *name)
{
    if (!window_is_open()) return false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool yes = s_logic->window_open && captive_logic_is_portal_host(s_logic, name);
    xSemaphoreGive(s_mux);
    return yes;
}

/* DNS relay: the uplink's resolver gave this address for name. The question
 * may have been sent on another network, hence the second look. */
static void relay_learned(const char *name, uint32_t ip_nbo)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_logic->window_open && captive_logic_is_portal_host(s_logic, name)) add_ip_locked(ip_nbo);
    xSemaphoreGive(s_mux);
}

/* ───────────────────── Probe ───────────────────── */

static void clear_dns_cb(void *arg) { (void)arg; dns_clear_cache(); }

/* Forget the router's own cached lookups: a portal's forged answer may carry an
 * hour-long TTL. Also aborts lookups in progress, so not for a working uplink. */
static void clear_own_dns(void) { tcpip_callback_wait(clear_dns_cb, NULL); }

/* Wait until the socket is ready or the deadline passes. */
static bool wait_sock(int s, bool for_write, int64_t deadline_ms)
{
    int64_t left = deadline_ms - now_ms();
    if (left <= 0) return false;
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(s, &fds);
    struct timeval tv = { .tv_sec = left / 1000, .tv_usec = (left % 1000) * 1000 };
    return select(s + 1, for_write ? NULL : &fds, for_write ? &fds : NULL, NULL, &tv) > 0;
}

/* One plain-HTTP GET. A raw socket because esp_http_client hides the parts
 * that matter here: answers that are not quite HTTP, and the redirect itself. */
static captive_probe_result_t probe_one(const char *url, char *resp,
                                        char *url_out, size_t url_size)
{
    url_out[0] = '\0';
    captive_url_t t;
    if (!captive_url_parse(url, &t) || t.https) return CAPTIVE_PROBE_FAILED;
    char port[6];
    snprintf(port, sizeof port, "%u", (unsigned)t.port);

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *ai = NULL;
    if (getaddrinfo(t.host, port, &hints, &ai) != 0 || !ai) return CAPTIVE_PROBE_FAILED;

    captive_probe_result_t result = CAPTIVE_PROBE_FAILED;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { freeaddrinfo(ai); return result; }

    /* Pin to the uplink: an answer that came through the tunnel says nothing
     * about the network we are sitting on. */
    struct ifreq ifr = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_netif_impl_name(sta, ifr.ifr_name) != ESP_OK ||
        setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof ifr) != 0) {
        goto out;
    }

    int64_t deadline = now_ms() + PROBE_TIMEOUT_MS;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    if (connect(s, ai->ai_addr, ai->ai_addrlen) != 0) {
        int err = 0;
        socklen_t elen = sizeof err;
        if (errno != EINPROGRESS || !wait_sock(s, true, deadline) ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            goto out;
        }
    }

    int n = snprintf(resp, PROBE_RESP_MAX,
                     "GET %s%.*s HTTP/1.1\r\nHost: %s:%s\r\nUser-Agent: Mozilla/5.0\r\n"
                     "Cache-Control: no-cache\r\nConnection: close\r\n\r\n",
                     t.path[0] == '/' ? "" : "/", (int)t.path_len, t.path, t.host, port);
    if (n >= PROBE_RESP_MAX || send(s, resp, n, 0) != n) goto out;

    /* Read until the headers are complete; the body does not matter. */
    size_t len = 0;
    while (len < PROBE_RESP_MAX - 1 && wait_sock(s, false, deadline)) {
        int r = recv(s, resp + len, PROBE_RESP_MAX - 1 - len, 0);
        if (r <= 0) break;
        len += (size_t)r;
        resp[len] = '\0';
        if (strstr(resp, "\r\n\r\n")) break;
    }
    result = captive_classify(resp, len, url_out, url_size);

out:
    close(s);
    freeaddrinfo(ai);
    return result;
}

/* One online answer wins. A portal verdict stands only when no probe host
 * contradicts it. url_out receives the address of the sign-in page: the
 * redirect target, or the probe's own address when the page came in its place. */
static captive_probe_result_t probe_all(const char *custom_url, char *resp,
                                        char *url_out, size_t url_size)
{
    captive_probe_result_t verdict = CAPTIVE_PROBE_FAILED;
    char url[CAPTIVE_URL_MAX];
    size_t n = custom_url[0] ? 1 : sizeof s_builtin_probes / sizeof s_builtin_probes[0];
    url_out[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        const char *probe = custom_url[0] ? custom_url : s_builtin_probes[i];
        captive_probe_result_t r = probe_one(probe, resp, url, sizeof url);
        if (r == CAPTIVE_PROBE_ONLINE) return r;
        if (r == CAPTIVE_PROBE_PORTAL) {
            verdict = r;
            if (!url_out[0]) strlcpy(url_out, url[0] ? url : probe, url_size);
        }
    }
    return verdict;
}

/* Many portals send the browser on to another host. Follow the redirects that
 * can be read without TLS, so those hosts are reachable as well. A chain read
 * to its end also says which ports the portal uses now.
 *
 * Done on every check, not once per portal: any page of the chain may move, and
 * the first one, which is all the probes see, need not show it. When a page does
 * not answer, the old ports stay. A window that opened meanwhile freezes names
 * and ports. url is overwritten. */
static void learn_portal_hosts(char *url, size_t url_size, char *resp, uint32_t epoch)
{
    char next[CAPTIVE_URL_MAX];
    uint16_t ports[CAPTIVE_PORTS_MAX] = {0};
    captive_url_t page;
    for (int hop = 0; hop < PORTAL_HOPS_MAX; hop++) {
        if (!captive_url_parse(url, &page)) return;
        captive_ports_add(ports, page.port);
        if (page.https) break;   /* cannot be read further */
        captive_probe_result_t r = probe_one(url, resp, next, sizeof next);
        if (r == CAPTIVE_PROBE_FAILED) return;
        if (r != CAPTIVE_PROBE_PORTAL || !next[0]) break;
        xSemaphoreTake(s_mux, portMAX_DELAY);
        bool added = epoch == s_uplink_epoch && captive_logic_add_page(s_logic, next);
        xSemaphoreGive(s_mux);
        if (!added) return;
        strlcpy(url, next, url_size);
    }
    /* After the last hop url is a page that was added but not looked at. */
    if (captive_url_parse(url, &page)) captive_ports_add(ports, page.port);
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (epoch == s_uplink_epoch) captive_logic_set_ports(s_logic, ports);
    xSemaphoreGive(s_mux);
}

/* The portal just let us through. Everything that was waiting on the internet
 * is sitting in a back-off by now: wake it up. */
static void on_signed_in(void)
{
    dns_relay_flush_cache();
    clear_own_dns();
    if (esp_sntp_enabled()) esp_sntp_restart();
    for (int i = 0; i < 10; i++) {
        if (tailscale_lifecycle_try_acquire()) {
            microlink_t *ml = tailscale_get_microlink();
            if (ml) microlink_rebind(ml);
            tailscale_lifecycle_release();
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGW(TAG, "tunnel busy, leaving the reconnect to its own retry");
}

/* The route supervisor holds the lifecycle lease for a moment every 2 s, so
 * a busy lease says nothing: retry for a second, then keep the last answer. */
static bool tunnel_is_up(void)
{
    static bool last = false;
    if (!tailscale_enabled) return last = false;
    for (int i = 0; i < 5; i++) {
        if (tailscale_lifecycle_try_acquire()) {
            last = tailscale_is_connected();
            tailscale_lifecycle_release();
            return last;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return last;
}

static uint32_t next_poll_ms(captive_state_t state, bool window_open, bool tunnel_up)
{
    if (window_open) return POLL_WINDOW_MS;
    if (state != CAPTIVE_ONLINE) return POLL_NOT_ONLINE_MS;
    return tailscale_enabled && !tunnel_up ? POLL_TUNNEL_DOWN_MS : POLL_ONLINE_MS;
}

static void captive_task(void *arg)
{
    char *resp = arg;
    char url[CAPTIVE_URL_MAX];
    char probe_url[CAPTIVE_PROBE_URL_MAX];
    bool portal_seen = false;   /* since the last time we were online */

    for (;;) {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        captive_logic_tick(s_logic, now_ms());
        publish_locked();
        captive_state_t before = s_logic->state;
        uint32_t epoch = s_uplink_epoch;
        strlcpy(probe_url, s_probe_url, sizeof probe_url);
        xSemaphoreGive(s_mux);

        if (before == CAPTIVE_OFFLINE) {
            portal_seen = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        bool tunnel_up = tunnel_is_up();
        if (before != CAPTIVE_ONLINE && !tunnel_up) clear_own_dns();
        captive_probe_result_t r = probe_all(probe_url, resp, url, sizeof url);

        xSemaphoreTake(s_mux, portMAX_DELAY);
        /* The uplink changed underneath the probe: its answer is about the
         * previous network. */
        bool stale = epoch != s_uplink_epoch;
        if (!stale) {
            s_checks++;
            captive_logic_probe(s_logic, r, url);
            captive_logic_tick(s_logic, now_ms());
            publish_locked();
        }
        captive_state_t after = s_logic->state;
        bool window = s_logic->window_open;
        xSemaphoreGive(s_mux);
        if (stale) {
            portal_seen = false;
            continue;
        }

        if (after != before) {
            ESP_LOGW(TAG, "uplink: %s -> %s", captive_state_name(before), captive_state_name(after));
        }
        if (after == CAPTIVE_PORTAL) {
            portal_seen = true;
            if (!window) learn_portal_hosts(url, sizeof url, resp, epoch);
        }
        if (after == CAPTIVE_ONLINE && portal_seen) {
            portal_seen = false;
            if (!tunnel_up) on_signed_in();
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(next_poll_ms(after, window, tunnel_up)));
    }
}

/* ───────────────────── Public API ───────────────────── */

static esp_err_t start_task(void)
{
    if (s_task) return ESP_OK;
    char *resp = heap_caps_malloc(PROBE_RESP_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* PSRAM stack: the task never writes flash (settings are saved from the
     * web server's task). */
    if (!resp || xTaskCreateWithCaps(captive_task, "captive", 9216, resp, 4, &s_task,
                                     MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "out of memory - no captive-portal support");
        heap_caps_free(resp);
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void captive_portal_init(void)
{
    if (s_mux) return;

    s_logic = heap_caps_malloc(sizeof *s_logic, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    SemaphoreHandle_t mux = xSemaphoreCreateMutex();
    if (!s_logic || !mux) {
        ESP_LOGE(TAG, "init failed - no captive-portal support this boot");
        heap_caps_free(s_logic);
        if (mux) vSemaphoreDelete(mux);
        return;
    }
    captive_logic_init(s_logic);

    char *str = nvs_param_get_str(KEY_PROBE_URL);
    if (str) strlcpy(s_probe_url, str, sizeof s_probe_url);
    free(str);
    str = nvs_param_get_str(KEY_HOSTS);
    if (str) captive_logic_set_extra(s_logic, str);
    free(str);
    s_mux = mux;

    static const dns_relay_portal_t relay = {
        .is_portal = relay_is_portal,
        .learned   = relay_learned,
    };
    dns_relay_set_portal(&relay);

    uint8_t on = 0;
    nvs_param_get_u8(KEY_ENABLED, &on);
    s_enabled = on && start_task() == ESP_OK;
}

static void wake_task(void) { if (s_task) xTaskNotifyGive(s_task); }

/* Start over: another uplink, or the feature was switched. */
static void restart_locked(void)
{
    s_uplink_epoch++;
    captive_logic_uplink(s_logic, s_enabled && s_uplink_up);
    publish_locked();
}

void captive_portal_uplink(bool up)
{
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    /* STA_DISCONNECTED repeats on every failed reconnect attempt. */
    bool changed = up || s_uplink_up;
    s_uplink_up = up;
    if (changed) restart_locked();
    xSemaphoreGive(s_mux);
    if (changed) wake_task();
}

void captive_portal_get(captive_info_t *out)
{
    memset(out, 0, sizeof *out);
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    int64_t left = s_logic->window_ends_ms - now_ms();
    out->enabled       = s_enabled;
    out->state         = s_logic->state;
    out->window_open   = s_logic->window_open && left > 0;
    out->window_left_s = out->window_open ? (uint32_t)(left / 1000) : 0;
    out->checks        = s_checks;
    strlcpy(out->portal_url, s_logic->portal_url, sizeof out->portal_url);
    strlcpy(out->found_hosts, s_logic->found_hosts, sizeof out->found_hosts);
    memcpy(out->found_ports, s_logic->found_ports, sizeof out->found_ports);
    strlcpy(out->extra_hosts, s_logic->extra_hosts, sizeof out->extra_hosts);
    strlcpy(out->probe_url, s_probe_url, sizeof out->probe_url);
    xSemaphoreGive(s_mux);
}

bool captive_portal_open(void)
{
    if (!s_mux) return false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool ok = captive_logic_open(s_logic, now_ms());
    publish_locked();
    xSemaphoreGive(s_mux);
    wake_task();
    return ok;
}

void captive_portal_close(void)
{
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    captive_logic_close(s_logic);
    publish_locked();
    xSemaphoreGive(s_mux);
    wake_task();
}

void captive_portal_recheck(void) { wake_task(); }

esp_err_t captive_portal_set_enabled(bool on)
{
    if (!s_mux) return ESP_ERR_INVALID_STATE;
    if (on) {
        esp_err_t err = start_task();
        if (err != ESP_OK) return err;
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_enabled != on) {
        s_enabled = on;
        restart_locked();
    }
    xSemaphoreGive(s_mux);
    wake_task();
    return nvs_param_set_u8(KEY_ENABLED, on ? 1 : 0);
}

esp_err_t captive_portal_set_probe_url(const char *url)
{
    if (!s_mux) return ESP_ERR_INVALID_STATE;
    captive_url_t t;
    if (url[0] && (strlen(url) >= CAPTIVE_PROBE_URL_MAX || !captive_url_parse(url, &t) || t.https))
        return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    strlcpy(s_probe_url, url, sizeof s_probe_url);
    xSemaphoreGive(s_mux);
    wake_task();
    return nvs_param_set_str(KEY_PROBE_URL, url);
}

esp_err_t captive_portal_set_extra_hosts(const char *hosts)
{
    if (!s_mux) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool ok = captive_logic_set_extra(s_logic, hosts);
    if (ok) {
        /* A host removed during a sign-in stays reachable until the window
         * closes: its address may serve the others too. */
        publish_locked();
    }
    xSemaphoreGive(s_mux);
    return ok ? nvs_param_set_str(KEY_HOSTS, hosts) : ESP_ERR_INVALID_ARG;
}
