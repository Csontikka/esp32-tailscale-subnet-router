/* DNS forwarder + cache for AP clients.
 *
 * Architecture: one listener task binds AP:53/udp and recvfrom()s client
 * queries. A SPIRAM direct-mapped response cache answers repeats instantly
 * (no upstream round-trip); cache misses are handed over a small work queue
 * to a pool of worker tasks, each owning its own upstream UDP socket. So a
 * single bound listener (one port-53 socket) still serves many concurrent
 * in-flight upstream queries, and a slow/stuck upstream query ties up only
 * one worker — not the whole relay.
 *
 * The cache lives in SPIRAM (heap_caps), and per-miss work items are SPIRAM-
 * allocated, so the relay's internal-DRAM footprint is just the three small
 * task stacks. Lookup is O(1): FNV-1a hash of the question -> one slot, with
 * a full-question memcmp so a hash collision is a miss, never a wrong answer.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dns_relay.h"

#include <string.h>
#include <errno.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps — PSRAM stacks */
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#define DNS_RELAY_PORT          53
#define DNS_RELAY_BUF_SIZE      1232     /* The EDNS0 size resolvers settle on (no IP fragments). */
#define DNS_RELAY_UP_TIMEOUT_MS 3500
#define DNS_RELAY_BOOT_DELAY_MS 3000     /* Settle window before the first bind attempt. */
#define DNS_RELAY_TX_RETRIES    4        /* upstream sendto ENOMEM: retry, don't drop the query */
#define DNS_RELAY_TX_RETRY_MS   5        /* per-retry backoff; WiFi TX buffers free within a few ms */

/* PSRAM-backed stacks (see xTaskCreateWithCaps below), so generous sizing is
 * cheap. Bumped 2026-06-10: at INFO verbosity (SD recorder sd_level=3) the
 * per-line vsnprintf formatting on the task stack overflowed the old 4096-byte
 * listener stack at boot -> "stack overflow in task dns_relay" PANIC -> boot
 * loop. The recorder's INFO option is user-selectable and must not be able to
 * crash these tasks. */
#define DNS_LISTENER_STACK      8192
#define DNS_WORKER_STACK        8192
#define DNS_RELAY_TASK_PRIO     4
#define DNS_WORKER_COUNT        2
#define DNS_WORK_QUEUE_DEPTH    8

/* SPIRAM direct-mapped response cache. 256 entries * ~1.5 KB ~= 380 KB SPIRAM. */
#define DNS_CACHE_ENTRIES       256
#define DNS_CACHE_KEY_MAX       256      /* DNS question section ceiling (qname<=255 + qtype/qclass) */
#define DNS_CACHE_TTL_MIN_S     10
#define DNS_CACHE_TTL_MAX_S     3600
#define DNS_CACHE_TTL_NEG_S     15       /* empty / NXDOMAIN brief negative cache */
#define PORTAL_TTL_MAX_S        30       /* what clients may cache of a sign-in page */

#define DNS_RELAY_NVS_NS        "tsr"
#define KEY_ENABLED             "dns_relay_en"
#define KEY_UPSTREAM            "dns_relay_up"

#define DEFAULT_FALLBACK_UPSTREAM 0x01010101UL  /* 1.1.1.1, network order written below. */

static const char *TAG = "dns_relay";

static volatile bool     s_enabled       = false;
static volatile uint32_t s_upstream_nbo  = 0;      /* 0 = use STA-learned */
static volatile uint32_t s_bind_nbo      = 0;      /* AP IP; 0 = wait, don't bind yet */
static volatile bool     s_socket_dirty  = false;  /* tell the listener to rebind */
static volatile bool     s_healthy       = false;  /* bound and serving — softap_set_dns_addr gates on this */
static volatile int      s_listen_sock   = -1;     /* listener-owned; workers reply through it */

static TaskHandle_t s_listener = NULL;

/* Explicit registration-based health callback (see git history: weak-symbol
 * overrides didn't resolve reliably across the component link boundary). */
static dns_relay_state_cb_t s_state_cb = NULL;
void dns_relay_set_state_cb(dns_relay_state_cb_t cb) { s_state_cb = cb; }
static void notify_state(bool healthy)
{
    dns_relay_state_cb_t cb = s_state_cb;
    if (cb) cb(healthy);
}

/* ---- listener -> worker hand-off: a pointer queue; items live in SPIRAM ---- */
typedef struct {
    struct sockaddr_in client;
    socklen_t          client_len;
    int                qlen;
    uint32_t           cache_gen;             /* s_cache_gen when the query left */
    uint8_t            q[DNS_RELAY_BUF_SIZE];
} dns_work_t;
static QueueHandle_t s_workq = NULL;

/* ---- SPIRAM direct-mapped response cache ---- */
typedef struct {
    int64_t  expiry_us;                 /* esp_timer_get_time() deadline; 0 = empty slot */
    uint16_t key_len;
    uint16_t resp_len;
    uint8_t  key[DNS_CACHE_KEY_MAX];    /* question section (from offset 12): qname+qtype+qclass */
    uint8_t  resp[DNS_RELAY_BUF_SIZE];  /* full upstream response */
} dns_cache_entry_t;
static dns_cache_entry_t *s_cache = NULL;       /* SPIRAM */
static SemaphoreHandle_t  s_cache_mtx = NULL;
static volatile uint32_t  s_cache_gen = 0;      /* counts flushes; written under s_cache_mtx */

/* Diagnostics counters. Unlocked: a torn increment only skews a stat by one,
 * which is irrelevant — the cache *data* is what the mutex protects. */
static volatile uint32_t st_queries, st_hits, st_misses, st_inserts, st_evictions;

static const dns_relay_tunnel_t *s_tunnel = NULL;
void dns_relay_set_tunnel(const dns_relay_tunnel_t *t) { s_tunnel = t; }

static const dns_relay_portal_t *s_portal = NULL;
void dns_relay_set_portal(const dns_relay_portal_t *p) { s_portal = p; }

uint32_t dns_relay_tunnel_upstream(void)
{
    if (!s_tunnel || !s_tunnel->in_use()) return 0;
    return s_upstream_nbo ? s_upstream_nbo : PP_HTONL(DEFAULT_FALLBACK_UPSTREAM);
}

/* The resolver the uplink's DHCP server gave us, or 0. */
static uint32_t uplink_resolver(void)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_dns_info_t info = {0};
    if (sta && esp_netif_get_dns_info(sta, ESP_NETIF_DNS_MAIN, &info) == ESP_OK)
        return info.ip.u_addr.ip4.addr;
    return 0;
}

/* Resolve the live upstream IP every forward. Priority: explicit override,
 * then STA-learned DNS (not with an exit node), then 1.1.1.1 (so we never
 * serve garbage). */
static uint32_t pick_upstream(void)
{
    uint32_t tunnel = dns_relay_tunnel_upstream();
    if (tunnel) return tunnel;
    if (s_upstream_nbo) return s_upstream_nbo;
    uint32_t learned = uplink_resolver();
    return learned ? learned : PP_HTONL(DEFAULT_FALLBACK_UPSTREAM);
}

/* Open + bind the listening socket. Returns the fd or -1. */
static int open_listen_sock(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        ESP_LOGE(TAG, "listen socket() failed: errno=%d", errno);
        return -1;
    }
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port   = htons(DNS_RELAY_PORT),
        .sin_addr.s_addr = s_bind_nbo ? s_bind_nbo : INADDR_ANY,
    };
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind() failed: errno=%d", errno);
        close(s);
        return -1;
    }
    struct timeval rcvto = { .tv_sec = 0, .tv_usec = 500 * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof(rcvto));
    ESP_LOGI(TAG, "listening on %d.%d.%d.%d:%d",
             (int)(addr.sin_addr.s_addr        & 0xFF),
             (int)((addr.sin_addr.s_addr >> 8) & 0xFF),
             (int)((addr.sin_addr.s_addr >> 16)& 0xFF),
             (int)((addr.sin_addr.s_addr >> 24)& 0xFF),
             DNS_RELAY_PORT);
    return s;
}

/* ───────────────────── DNS packet helpers ───────────────────── */

/* Byte length of the question section starting at offset 12 (qname labels +
 * qtype + qclass), or 0 if malformed / oversized / not a single clean
 * question. Compression pointers are illegal in a question -> reject. */
static int dns_question_len(const uint8_t *p, int len)
{
    if (len < 12 + 5) return 0;          /* header + at least root(1) + qtype/qclass(4) */
    int i = 12;
    for (;;) {
        if (i >= len) return 0;              /* cut off before the root label */
        uint8_t c = p[i];
        if (c == 0) { i += 1 + 4; break; }   /* root label terminator + qtype + qclass */
        if (c & 0xC0) return 0;              /* compression / reserved in a question */
        i += 1 + c;
    }
    if (i > len) return 0;
    int qlen = i - 12;
    return (qlen >= 5 && qlen <= DNS_CACHE_KEY_MAX) ? qlen : 0;
}

/* Is r the answer to the query q? Same transaction id, and the same question
 * when both carry one (names compare without regard to case). An answer that
 * comes after the timeout stays in the worker's socket: without this check it
 * was sent to the next client, and cached under the next question. */
static bool dns_answers(const uint8_t *q, int qlen, const uint8_t *r, int rlen)
{
    if (qlen < 12 || rlen < 12) return false;
    if (q[0] != r[0] || q[1] != r[1] || !(r[2] & 0x80)) return false;
    int kl = dns_question_len(q, qlen);
    if (kl == 0 || ((r[4] << 8) | r[5]) == 0) return true;   /* some errors omit the question */
    if (dns_question_len(r, rlen) != kl) return false;
    for (int i = 0; i < kl - 4; i++) {
        if (tolower(q[12 + i]) != tolower(r[12 + i])) return false;
    }
    return memcmp(q + 12 + kl - 4, r + 12 + kl - 4, 4) == 0;   /* type and class */
}

/* Cacheable standard query? QR=0, opcode=0, QDCOUNT==1. */
static bool dns_is_std_query(const uint8_t *p, int len)
{
    if (len < 12) return false;
    if (p[2] & 0x80) return false;             /* QR=1 => a response, not a query */
    if ((p[2] >> 3) & 0x0F) return false;      /* opcode != 0 (QUERY) */
    return ((p[4] << 8) | p[5]) == 1;          /* QDCOUNT == 1 */
}

/* The question's name as text, e.g. "wifi.example.com". False when there is no
 * clean question, or a label holds a character that would read as something
 * else in text. */
static bool dns_question_name(const uint8_t *p, int len, char *out, int out_size)
{
    if (!dns_is_std_query(p, len) || dns_question_len(p, len) == 0) return false;
    int n = 0;
    for (int i = 12; p[i]; i += 1 + p[i]) {
        if (n + 1 + p[i] >= out_size) return false;
        if (n) out[n++] = '.';
        for (int k = 1; k <= p[i]; k++) {
            uint8_t ch = p[i + k];
            if (ch <= 0x20 || ch >= 0x7F || ch == '.' || ch == ',') return false;
            out[n++] = (char)ch;
        }
    }
    out[n] = '\0';
    return n > 0;
}

/* Is this query about the sign-in page? If so, name receives what it asks. */
static bool is_portal_query(const uint8_t *q, int qlen, char *name, int name_size)
{
    return s_portal && dns_question_name(q, qlen, name, name_size) && s_portal->is_portal(name);
}

/* Report every A record of a portal answer, and cap its TTL: the address is
 * forgotten when the sign-in window closes, so a client that signs in again
 * has to come back and ask. qlen as for dns_resp_ttl(). */
static void portal_learn(const char *name, uint8_t *p, int len, int qlen)
{
    int an = (p[6] << 8) | p[7];
    int i = 12 + qlen;
    for (int a = 0; a < an && i < len; a++) {
        while (i < len && p[i] && (p[i] & 0xC0) != 0xC0) i += 1 + p[i];
        i += (i < len && p[i]) ? 2 : 1;          /* pointer, or the root label */
        if (i + 10 > len) return;
        int type = (p[i] << 8) | p[i+1], class = (p[i+2] << 8) | p[i+3];
        int rdlen = (p[i+8] << 8) | p[i+9];
        i += 10;
        if (i + rdlen > len) return;
        if (type == 1 && class == 1 && rdlen == 4) {
            uint8_t *ttl = p + i - 6;
            if (ttl[0] || ttl[1] || ttl[2] || ttl[3] > PORTAL_TTL_MAX_S) {
                ttl[0] = ttl[1] = ttl[2] = 0;
                ttl[3] = PORTAL_TTL_MAX_S;
            }
            uint32_t ip_nbo;
            memcpy(&ip_nbo, p + i, 4);
            s_portal->learned(name, ip_nbo);
        }
        i += rdlen;
    }
}

/* Cache TTL for a response: min TTL across the answer RRs, clamped. Returns 0
 * if the response must not be cached (RCODE other than NOERROR/NXDOMAIN). An
 * empty answer section (incl. NXDOMAIN) gets a brief negative-cache TTL.
 * qlen is the question length from dns_question_len(). */
static uint32_t dns_resp_ttl(const uint8_t *p, int len, int qlen)
{
    uint8_t rcode = p[3] & 0x0F;
    if (rcode != 0 && rcode != 3) return 0;    /* only NOERROR / NXDOMAIN */
    uint16_t an = (p[6] << 8) | p[7];
    if (an == 0) return DNS_CACHE_TTL_NEG_S;
    int i = 12 + qlen;                          /* start of answer section */
    uint32_t minttl = 0xFFFFFFFFu;
    for (int a = 0; a < an; a++) {
        if (i + 1 > len) return DNS_CACHE_TTL_NEG_S;
        if ((p[i] & 0xC0) == 0xC0) {            /* compressed name -> 2 bytes */
            i += 2;
        } else {                                /* uncompressed labels */
            while (i < len && p[i]) i += 1 + p[i];
            i += 1;
        }
        if (i + 10 > len) return DNS_CACHE_TTL_NEG_S;
        uint32_t ttl = ((uint32_t)p[i+4] << 24) | ((uint32_t)p[i+5] << 16) |
                       ((uint32_t)p[i+6] << 8)  |  (uint32_t)p[i+7];
        uint16_t rdlen = (p[i+8] << 8) | p[i+9];
        if (ttl < minttl) minttl = ttl;
        i += 10 + rdlen;
    }
    if (minttl == 0xFFFFFFFFu) return DNS_CACHE_TTL_NEG_S;
    if (minttl < DNS_CACHE_TTL_MIN_S) minttl = DNS_CACHE_TTL_MIN_S;
    if (minttl > DNS_CACHE_TTL_MAX_S) minttl = DNS_CACHE_TTL_MAX_S;
    return minttl;
}

static uint32_t fnv1a(const uint8_t *d, int n)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) { h ^= d[i]; h *= 16777619u; }
    return h;
}

/* Look the question up. On hit, copies the response to out (*out_len set) and
 * rewrites the txid to the querying client's. Returns true on hit. */
static bool cache_get(const uint8_t *q, int key_len, uint8_t *out, int *out_len)
{
    if (!s_cache || !s_cache_mtx) return false;
    uint32_t slot = fnv1a(q + 12, key_len) % DNS_CACHE_ENTRIES;
    bool hit = false;
    xSemaphoreTake(s_cache_mtx, portMAX_DELAY);
    dns_cache_entry_t *e = &s_cache[slot];
    if (e->expiry_us != 0 && e->key_len == key_len &&
        esp_timer_get_time() < e->expiry_us &&
        memcmp(e->key, q + 12, key_len) == 0) {
        memcpy(out, e->resp, e->resp_len);
        *out_len = e->resp_len;
        hit = true;
    }
    xSemaphoreGive(s_cache_mtx);
    if (hit) { out[0] = q[0]; out[1] = q[1]; }   /* match the client's transaction id */
    return hit;
}

static void cache_put(const uint8_t *q, int key_len,
                      const uint8_t *resp, int resp_len, uint32_t ttl_s, uint32_t gen)
{
    if (!s_cache || !s_cache_mtx) return;
    if (key_len <= 0 || key_len > DNS_CACHE_KEY_MAX) return;
    if (resp_len <= 0 || resp_len > DNS_RELAY_BUF_SIZE) return;
    uint32_t slot = fnv1a(q + 12, key_len) % DNS_CACHE_ENTRIES;
    xSemaphoreTake(s_cache_mtx, portMAX_DELAY);
    if (gen != s_cache_gen) {          /* asked before a flush: as stale as what it dropped */
        xSemaphoreGive(s_cache_mtx);
        return;
    }
    dns_cache_entry_t *e = &s_cache[slot];
    bool was_other = (e->expiry_us != 0 &&
                      !(e->key_len == key_len && memcmp(e->key, q + 12, key_len) == 0));
    e->expiry_us = esp_timer_get_time() + (int64_t)ttl_s * 1000000;
    e->key_len   = (uint16_t)key_len;
    memcpy(e->key, q + 12, key_len);
    e->resp_len  = (uint16_t)resp_len;
    memcpy(e->resp, resp, resp_len);
    xSemaphoreGive(s_cache_mtx);
    st_inserts++;
    if (was_other) st_evictions++;
}

void dns_relay_flush_cache(void)
{
    if (!s_cache || !s_cache_mtx) return;
    xSemaphoreTake(s_cache_mtx, portMAX_DELAY);
    s_cache_gen++;
    for (int i = 0; i < DNS_CACHE_ENTRIES; i++) s_cache[i].expiry_us = 0;
    xSemaphoreGive(s_cache_mtx);
}

/* ───────────────────── Worker pool ───────────────────── */

/* Send the answer to the client, and cache it if asked to and cacheable. One that
 * did not fit (rlen above DNS_RELAY_BUF_SIZE) goes out as header and question
 * with the TC bit, so the client knows at once that it is incomplete. */
static void deliver(const dns_work_t *w, uint8_t *r, int rlen, bool cacheable)
{
    bool cut = rlen > DNS_RELAY_BUF_SIZE;
    if (cut) {
        r[2] |= 0x02;                  /* TC */
        memset(r + 6, 0, 6);           /* no answer, authority or additional records */
        rlen = 12 + dns_question_len(r, DNS_RELAY_BUF_SIZE);
        if (rlen == 12) r[4] = r[5] = 0;
    }
    int ls = s_listen_sock;            /* listener-owned; bound to AP:53 */
    if (ls >= 0) {
        sendto(ls, r, rlen, 0, (const struct sockaddr *)&w->client, w->client_len);
    }
    int kl = cacheable && !cut && dns_is_std_query(w->q, w->qlen) ? dns_question_len(w->q, w->qlen) : 0;
    if (kl > 0) {
        uint32_t ttl = dns_resp_ttl(r, rlen, kl);
        if (ttl) cache_put(w->q, kl, r, rlen, ttl, w->cache_gen);
    }
}

/* Keep a socket on the Wi-Fi uplink whatever the routing table says. */
static bool bind_to_uplink(int s)
{
    struct ifreq ifr = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    return sta && esp_netif_get_netif_impl_name(sta, ifr.ifr_name) == ESP_OK &&
           setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof ifr) == 0;
}

/* Each worker owns one upstream UDP socket so concurrent in-flight queries
 * never cross responses. A send/recv hard error rebuilds just this socket. */
static void worker_task(void *arg)
{
    (void)arg;
    int up = -1;
    bool up_portal = false;                     /* up is bound to the uplink */
    char name[DNS_CACHE_KEY_MAX];
    const int rsize = DNS_RELAY_BUF_SIZE + 1;   /* one more, to see that an answer was cut */
    uint8_t *rbuf = heap_caps_malloc(rsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rbuf) rbuf = malloc(rsize);   /* SPIRAM preferred; fall back to internal */
    if (!rbuf) { ESP_LOGE(TAG, "worker rbuf alloc failed"); vTaskDeleteWithCaps(NULL); return; }

    for (;;) {
        dns_work_t *w = NULL;
        if (xQueueReceive(s_workq, &w, portMAX_DELAY) != pdTRUE || !w) continue;

        w->cache_gen = s_cache_gen;
        /* Read once: the path is chosen for this address. */
        const bool portal = is_portal_query(w->q, w->qlen, name, sizeof name);
        const uint32_t upstream = portal ? uplink_resolver() : pick_upstream();
        if (upstream == 0) { heap_caps_free(w); continue; }
        if (!portal && s_tunnel && s_tunnel->in_use()) {
            int n = s_tunnel->query(upstream, w->q, w->qlen, rbuf, rsize,
                                    DNS_RELAY_UP_TIMEOUT_MS);
            if (n != DNS_RELAY_DIRECT) {
                if (n > 0 && dns_answers(w->q, w->qlen, rbuf, n)) deliver(w, rbuf, n, true);
                heap_caps_free(w);
                continue;
            }
        }

        if (up >= 0 && up_portal != portal) { close(up); up = -1; }
        if (up < 0) {
            up = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            up_portal = portal;
            if (up >= 0 && portal && !bind_to_uplink(up)) { close(up); up = -1; }
        }
        if (up < 0) { heap_caps_free(w); continue; }

        struct sockaddr_in up_addr = {
            .sin_family = AF_INET,
            .sin_port   = htons(DNS_RELAY_PORT),
            .sin_addr.s_addr = upstream,
        };
        int sent = -1;
        for (int attempt = 0; attempt < DNS_RELAY_TX_RETRIES; attempt++) {
            sent = sendto(up, w->q, w->qlen, 0, (struct sockaddr *)&up_addr, sizeof(up_addr));
            if (sent >= 0) break;
            /* ENOMEM/EAGAIN here is a transient WiFi TX-buffer shortage (the
             * DMA/cache TX pool is momentarily full under forwarding load), not
             * a socket error — the buffers free within a few ms. Back off and
             * retry rather than dropping the query: a dropped DNS query stalls
             * the client's "connecting..." for its full 1-5s resolver timeout.
             * Any other errno is a real socket fault → break and rebuild. */
            if (errno != ENOMEM && errno != EAGAIN && errno != EWOULDBLOCK) break;
            vTaskDelay(pdMS_TO_TICKS(DNS_RELAY_TX_RETRY_MS));
        }
        if (sent < 0) {
            ESP_LOGW(TAG, "upstream sendto() failed: errno=%d", errno);
            close(up); up = -1;
            heap_caps_free(w);
            continue;
        }
        int rlen;
        int64_t give_up_us = esp_timer_get_time() + (int64_t)DNS_RELAY_UP_TIMEOUT_MS * 1000;
        for (;;) {
            int64_t left_us = give_up_us - esp_timer_get_time();
            if (left_us < 1000) { rlen = -1; errno = EAGAIN; break; }
            struct timeval to = { .tv_sec = left_us / 1000000, .tv_usec = left_us % 1000000 };
            setsockopt(up, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
            struct sockaddr_in from = {0};
            socklen_t from_len = sizeof(from);
            rlen = recvfrom(up, rbuf, rsize, 0, (struct sockaddr *)&from, &from_len);
            if (rlen <= 0) break;
            if (from.sin_addr.s_addr == up_addr.sin_addr.s_addr && from.sin_port == up_addr.sin_port &&
                dns_answers(w->q, w->qlen, rbuf, rlen)) break;
            ESP_LOGD(TAG, "late or foreign answer dropped");
        }
        if (rlen <= 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) { close(up); up = -1; }
            heap_caps_free(w);
            continue;
        }

        if (portal && rlen <= DNS_RELAY_BUF_SIZE)
            portal_learn(name, rbuf, rlen, dns_question_len(rbuf, rlen));
        deliver(w, rbuf, rlen, !portal);
        heap_caps_free(w);
    }
}

/* ───────────────────── Listener ───────────────────── */

static void listener_task(void *arg)
{
    (void)arg;
    int listen_sock = -1;
    uint8_t qbuf[DNS_RELAY_BUF_SIZE];
    uint8_t cbuf[DNS_RELAY_BUF_SIZE];      /* cache-hit response scratch */
    char name[DNS_CACHE_KEY_MAX];

    /* Settle delay before the first bind: the very first DNS relay we shipped
     * panicked at boot trying to bind 53/udp before WiFi drove lwIP. */
    vTaskDelay(pdMS_TO_TICKS(DNS_RELAY_BOOT_DELAY_MS));
    ESP_LOGI(TAG, "task started (enabled=%d, upstream override=0x%08x, cache=%s)",
             (int)s_enabled, (unsigned)s_upstream_nbo, s_cache ? "on" : "off");

    int bind_backoff_ms = 2000;
    for (;;) {
        bool want_listening = s_enabled && s_bind_nbo != 0;
        if (want_listening && (listen_sock < 0 || s_socket_dirty)) {
            if (listen_sock >= 0) { s_listen_sock = -1; close(listen_sock); listen_sock = -1; }
            listen_sock = open_listen_sock();
            s_socket_dirty = false;
            if (listen_sock < 0) {
                s_healthy = false;
                vTaskDelay(pdMS_TO_TICKS(bind_backoff_ms));
                if (bind_backoff_ms < 30000) bind_backoff_ms *= 2;
                continue;
            }
            bind_backoff_ms = 2000;
            s_listen_sock = listen_sock;
            bool was_healthy = s_healthy;
            s_healthy = true;
            if (!was_healthy) {
                ESP_LOGI(TAG, "first healthy transition — notifying softap dns reapply");
                notify_state(true);
            }
        } else if (!want_listening && listen_sock >= 0) {
            ESP_LOGI(TAG, "disabled — closing listen socket");
            s_listen_sock = -1;
            close(listen_sock);
            listen_sock = -1;
            bool was_healthy = s_healthy;
            s_healthy = false;
            if (was_healthy) notify_state(false);
        }

        if (listen_sock < 0) {
            s_healthy = false;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        struct sockaddr_in client = {0};
        socklen_t client_len = sizeof(client);
        int qlen = recvfrom(listen_sock, qbuf, sizeof(qbuf), 0,
                            (struct sockaddr *)&client, &client_len);
        if (qlen <= 0) continue;            /* timeout -> re-check enable state */

        st_queries++;

        /* Cache fast-path: serve repeats straight from SPIRAM, no worker. */
        int kl = dns_is_std_query(qbuf, qlen) ? dns_question_len(qbuf, qlen) : 0;
        if (kl > 0 && !is_portal_query(qbuf, qlen, name, sizeof name)) {
            int rl = 0;
            if (cache_get(qbuf, kl, cbuf, &rl)) {
                st_hits++;
                sendto(listen_sock, cbuf, rl, 0, (struct sockaddr *)&client, client_len);
                continue;
            }
        }

        /* Miss (or uncacheable): dispatch to a worker. */
        st_misses++;
        dns_work_t *w = heap_caps_malloc(sizeof(dns_work_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!w) continue;                   /* out of SPIRAM -> drop; client retries */
        w->client     = client;
        w->client_len = client_len;
        w->qlen       = qlen;
        memcpy(w->q, qbuf, qlen);
        if (xQueueSend(s_workq, &w, 0) != pdTRUE) {
            heap_caps_free(w);              /* both workers busy + queue full -> drop */
        }
    }
}

/* ───────────────────── Public API ───────────────────── */

void dns_relay_init(void)
{
    if (s_listener) return;

    nvs_handle_t h;
    if (nvs_open(DNS_RELAY_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 1;
        if (nvs_get_u8(h, KEY_ENABLED, &en) != ESP_OK) en = 1;
        s_enabled = en != 0;

        char up_str[20] = {0};
        size_t len = sizeof(up_str);
        if (nvs_get_str(h, KEY_UPSTREAM, up_str, &len) == ESP_OK && up_str[0]) {
            ip4_addr_t a;
            if (ip4addr_aton(up_str, &a) && a.addr) s_upstream_nbo = a.addr;
        }
        nvs_close(h);
    } else {
        s_enabled = true;
    }

    /* SPIRAM response cache + hand-off queue. If SPIRAM is exhausted the relay
     * still works, just cache-less (cache_get/put degrade to no-ops). */
    s_cache = heap_caps_calloc(DNS_CACHE_ENTRIES, sizeof(dns_cache_entry_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_cache) ESP_LOGW(TAG, "SPIRAM cache alloc failed — running cache-less");
    s_cache_mtx = xSemaphoreCreateMutex();
    s_workq     = xQueueCreate(DNS_WORK_QUEUE_DEPTH, sizeof(dns_work_t *));
    if (!s_workq) { ESP_LOGE(TAG, "work queue alloc failed"); return; }

    /* Stacks in PSRAM (TCB stays internal): these tasks never touch SPI flash,
     * and XIP_FROM_PSRAM keeps the cache live during flash ops, so PSRAM stacks
     * are safe here. Frees ~13K internal DRAM for the WiFi DMA pools. */
    xTaskCreateWithCaps(listener_task, "dns_relay", DNS_LISTENER_STACK, NULL,
                        DNS_RELAY_TASK_PRIO, &s_listener, MALLOC_CAP_SPIRAM);
    for (int i = 0; i < DNS_WORKER_COUNT; i++) {
        xTaskCreateWithCaps(worker_task, "dns_worker", DNS_WORKER_STACK, NULL,
                            DNS_RELAY_TASK_PRIO, NULL, MALLOC_CAP_SPIRAM);
    }
}

void dns_relay_set_enabled(bool on)
{
    if (s_enabled == on) return;
    s_enabled = on;
    s_socket_dirty = true;

    nvs_handle_t h;
    if (nvs_open(DNS_RELAY_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, KEY_ENABLED, on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "enabled=%d", (int)on);
}

bool dns_relay_is_enabled(void) { return s_enabled; }
bool dns_relay_is_healthy(void) { return s_healthy; }

void dns_relay_set_upstream(uint32_t ip_nbo)
{
    s_upstream_nbo = ip_nbo;

    nvs_handle_t h;
    if (nvs_open(DNS_RELAY_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (ip_nbo == 0) {
            nvs_erase_key(h, KEY_UPSTREAM);
        } else {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d.%d.%d.%d",
                     (int)( ip_nbo        & 0xFF),
                     (int)((ip_nbo >>  8) & 0xFF),
                     (int)((ip_nbo >> 16) & 0xFF),
                     (int)((ip_nbo >> 24) & 0xFF));
            nvs_set_str(h, KEY_UPSTREAM, buf);
        }
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "upstream override=0x%08x", (unsigned)ip_nbo);
}

uint32_t dns_relay_get_upstream(void) { return s_upstream_nbo; }

void dns_relay_set_bind_addr(uint32_t ip_nbo)
{
    if (s_bind_nbo == ip_nbo) return;
    s_bind_nbo = ip_nbo;
    s_socket_dirty = true;
    ESP_LOGI(TAG, "bind addr changed to 0x%08x — rebinding", (unsigned)ip_nbo);
}

void dns_relay_get_stats(dns_relay_stats_t *out)
{
    if (!out) return;
    out->queries     = st_queries;
    out->hits        = st_hits;
    out->misses      = st_misses;
    out->inserts     = st_inserts;
    out->evictions   = st_evictions;
    out->capacity    = DNS_CACHE_ENTRIES;
    out->cache_bytes = s_cache ? (uint32_t)(DNS_CACHE_ENTRIES * sizeof(dns_cache_entry_t)) : 0;
    out->enabled     = s_enabled ? 1 : 0;
    out->healthy     = s_healthy ? 1 : 0;

    uint32_t denom = st_hits + st_misses;
    out->hit_pct = denom ? (uint32_t)(((uint64_t)st_hits * 100) / denom) : 0;

    uint32_t used = 0;
    if (s_cache && s_cache_mtx) {
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_cache_mtx, portMAX_DELAY);
        for (int i = 0; i < DNS_CACHE_ENTRIES; i++)
            if (s_cache[i].expiry_us > now) used++;
        xSemaphoreGive(s_cache_mtx);
    }
    out->entries = used;
}
