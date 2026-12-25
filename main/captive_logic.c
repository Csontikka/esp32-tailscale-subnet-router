/* Captive-portal decision logic. See captive_logic.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "captive_logic.h"

#include <string.h>
#include <strings.h>

/* ───────────────────── Addresses ───────────────────── */

/* Letters, digits, '-', '_' and '.': a DNS name or an IPv4 address. */
static bool host_is_valid(const char *h, size_t len)
{
    if (len == 0 || len >= CAPTIVE_HOST_MAX || h[0] == '.') return false;
    for (size_t i = 0; i < len; i++) {
        char c = h[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool captive_url_parse(const char *url, captive_url_t *out)
{
    for (const char *p = url; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7F || strchr("\"'<>\\`", c)) return false;
    }
    if (strncasecmp(url, "http://", 7) == 0)       { out->https = false; url += 7; }
    else if (strncasecmp(url, "https://", 8) == 0) { out->https = true;  url += 8; }
    else return false;

    size_t auth_len = strcspn(url, "/?#");
    size_t host_len = strcspn(url, ":/?#");
    /* Also refuses user@host and IPv6 literals. */
    if (!host_is_valid(url, host_len)) return false;
    memcpy(out->host, url, host_len);
    out->host[host_len] = '\0';

    uint32_t port = out->https ? 443 : 80;
    if (host_len + 1 < auth_len) {
        port = 0;
        for (size_t i = host_len + 1; i < auth_len; i++) {
            if (url[i] < '0' || url[i] > '9') return false;
            port = port * 10 + (uint32_t)(url[i] - '0');
            if (port > 65535) return false;
        }
        if (port == 0) return false;
    }
    out->port     = (uint16_t)port;
    out->path     = url + auth_len;
    out->path_len = strcspn(out->path, "#");
    return true;
}

/* Length of a host name without the root dot. */
static size_t host_len(const char *h, size_t len)
{
    return len > 1 && h[len - 1] == '.' ? len - 1 : len;
}

static bool list_has(const char *list, const char *name, size_t nlen)
{
    nlen = host_len(name, nlen);
    if (nlen == 0) return false;
    while (*list) {
        size_t len = strcspn(list, ",");
        if (host_len(list, len) == nlen && strncasecmp(list, name, nlen) == 0) return true;
        list += len;
        if (*list == ',') list++;
    }
    return false;
}

/* Append a host once. False when the list is full. */
static bool list_add(char *list, const char *name, size_t nlen)
{
    if (list_has(list, name, nlen)) return true;
    size_t used = strlen(list);
    if (used + (used ? 1 : 0) + nlen >= CAPTIVE_HOSTS_MAX) return false;
    if (used) list[used++] = ',';
    memcpy(list + used, name, nlen);
    list[used + nlen] = '\0';
    return true;
}

static int list_count(const char *list)
{
    int n = *list != '\0';
    for (; *list; list++) n += *list == ',';
    return n;
}

static void list_drop_first(char *list)
{
    size_t len = strcspn(list, ",");
    if (list[len] == ',') len++;
    memmove(list, list + len, strlen(list + len) + 1);
}

/* ───────────────────── Probe classification ───────────────────── */

/* Find a header's value in the header block. Returns its start and sets *vlen,
 * or NULL. A last line without its newline was cut off and does not count.
 * `head` points at the status line, `end` just past the headers. */
static const char *find_header(const char *head, const char *end,
                               const char *name, size_t *vlen)
{
    size_t nlen = strlen(name);
    const char *line = memchr(head, '\n', (size_t)(end - head));
    while (line && ++line < end) {
        const char *eol = memchr(line, '\n', (size_t)(end - line));
        if (!eol) return NULL;
        const char *stop = eol;
        if ((size_t)(stop - line) > nlen && line[nlen] == ':' &&
            strncasecmp(line, name, nlen) == 0) {
            const char *v = line + nlen + 1;
            while (v < stop && (*v == ' ' || *v == '\t')) v++;
            while (stop > v && (stop[-1] == '\r' || stop[-1] == ' ' || stop[-1] == '\t')) stop--;
            *vlen = (size_t)(stop - v);
            return v;
        }
        line = eol;
    }
    return NULL;
}

captive_probe_result_t captive_classify(const char *resp, size_t len,
                                        char *url_out, size_t url_size)
{
    if (url_out && url_size) url_out[0] = '\0';

    /* "HTTP/1.x NNN" */
    if (!resp || len < 12 || memcmp(resp, "HTTP/1.", 7) != 0 || resp[8] != ' ')
        return CAPTIVE_PROBE_FAILED;
    int code = 0;
    for (int i = 9; i < 12; i++) {
        if (resp[i] < '0' || resp[i] > '9') return CAPTIVE_PROBE_FAILED;
        code = code * 10 + (resp[i] - '0');
    }

    if (code == 204) return CAPTIVE_PROBE_ONLINE;

    /* Headers end at the first blank line, or at the data we have. */
    const char *end = resp + len;
    for (const char *p = resp; p + 3 < resp + len; p++) {
        if (memcmp(p, "\r\n\r\n", 4) == 0) { end = p + 2; break; }
    }

    size_t vlen = 0;
    const char *v;
    if (code == 200) {
        /* Transparent proxies turn a 204 into an empty 200. Android reads
         * that as online as well. */
        v = find_header(resp, end, "Content-Length", &vlen);
        if (v && vlen == 1 && v[0] == '0') return CAPTIVE_PROBE_ONLINE;
        return CAPTIVE_PROBE_PORTAL;
    }
    if (code == 511) return CAPTIVE_PROBE_PORTAL;   /* RFC 6585 */
    if (code >= 300 && code < 400) {
        v = find_header(resp, end, "Location", &vlen);
        if (v && url_out && vlen < url_size) {
            memcpy(url_out, v, vlen);
            url_out[vlen] = '\0';
            captive_url_t u;
            if (memchr(v, '\0', vlen) || !captive_url_parse(url_out, &u)) url_out[0] = '\0';
        }
        return CAPTIVE_PROBE_PORTAL;
    }
    /* Other codes are a broken server or proxy, not a sign-in page. */
    return CAPTIVE_PROBE_FAILED;
}

/* ───────────────────── State and window ───────────────────── */

void captive_logic_init(captive_logic_t *l)
{
    memset(l, 0, sizeof *l);
    l->state = CAPTIVE_OFFLINE;
}

void captive_logic_uplink(captive_logic_t *l, bool up)
{
    l->window_open    = false;
    l->portal_url[0]  = '\0';
    l->found_hosts[0] = '\0';
    memset(l->found_ports, 0, sizeof l->found_ports);
    l->state          = up ? CAPTIVE_CHECKING : CAPTIVE_OFFLINE;
}

/* 80 and 443 are always allowed. No other port below 1024 is: a portal must not
 * get SSH or mail let through by naming it in a redirect. */
void captive_ports_add(uint16_t ports[CAPTIVE_PORTS_MAX], uint16_t port)
{
    if (port < 1024) return;
    for (int i = 0; i < CAPTIVE_PORTS_MAX; i++) {
        if (ports[i] == port) return;
    }
    memmove(ports + 1, ports, (CAPTIVE_PORTS_MAX - 1) * sizeof ports[0]);
    ports[0] = port;
}

void captive_logic_set_ports(captive_logic_t *l, const uint16_t ports[CAPTIVE_PORTS_MAX])
{
    if (l->state == CAPTIVE_OFFLINE || l->window_open) return;
    memcpy(l->found_ports, ports, sizeof l->found_ports);
}

/* The oldest entries make room: some portals make up a new name for every
 * request, and only the latest one leads to a page. */
bool captive_logic_add_page(captive_logic_t *l, const char *url)
{
    captive_url_t u;
    if (l->state == CAPTIVE_OFFLINE || l->window_open || !captive_url_parse(url, &u)) return false;
    size_t len = strlen(u.host);
    if (!list_has(l->found_hosts, u.host, len)) {
        while (list_count(l->found_hosts) >= CAPTIVE_FOUND_MAX ||
               !list_add(l->found_hosts, u.host, len)) {
            list_drop_first(l->found_hosts);
        }
    }
    captive_ports_add(l->found_ports, u.port);
    return true;
}

void captive_logic_probe(captive_logic_t *l, captive_probe_result_t r, const char *url)
{
    if (l->state == CAPTIVE_OFFLINE) return;

    switch (r) {
    case CAPTIVE_PROBE_ONLINE:
        /* Signed in: the window has done its job. */
        l->window_open   = false;
        l->portal_url[0] = '\0';
        l->state         = CAPTIVE_ONLINE;
        break;

    case CAPTIVE_PROBE_PORTAL:
        l->state = CAPTIVE_PORTAL;
        /* The window stays with the page it was opened for. */
        if (l->window_open) break;
        strncpy(l->portal_url, url ? url : "", sizeof l->portal_url - 1);
        l->portal_url[sizeof l->portal_url - 1] = '\0';
        captive_logic_add_page(l, l->portal_url);
        break;

    case CAPTIVE_PROBE_FAILED:
        /* Portals drop the odd probe. Keep the verdict while someone may be
         * in the middle of signing in. */
        if (l->state == CAPTIVE_PORTAL && l->window_open) break;
        l->portal_url[0] = '\0';
        l->state         = CAPTIVE_NO_INTERNET;
        break;
    }
}

bool captive_logic_set_extra(captive_logic_t *l, const char *list)
{
    char clean[CAPTIVE_HOSTS_MAX] = "";
    while (*list) {
        size_t skip = strspn(list, ", \t\r\n");
        list += skip;
        size_t len = strcspn(list, ", \t\r\n");
        if (len == 0) break;
        if (!host_is_valid(list, len) || !list_add(clean, list, len)) return false;
        list += len;
    }
    strcpy(l->extra_hosts, clean);
    return true;
}

bool captive_logic_is_portal_host(const captive_logic_t *l, const char *name)
{
    size_t len = strlen(name);
    return list_has(l->found_hosts, name, len) || list_has(l->extra_hosts, name, len);
}

bool captive_logic_open(captive_logic_t *l, int64_t now_ms)
{
    if (l->state != CAPTIVE_PORTAL && l->state != CAPTIVE_NO_INTERNET) return false;
    if (!l->found_hosts[0] && !l->extra_hosts[0]) return false;
    l->window_open    = true;
    l->window_ends_ms = now_ms + CAPTIVE_WINDOW_MS;
    return true;
}

void captive_logic_close(captive_logic_t *l) { l->window_open = false; }

void captive_logic_tick(captive_logic_t *l, int64_t now_ms)
{
    if (l->window_open && now_ms >= l->window_ends_ms) l->window_open = false;
}

const char *captive_state_name(captive_state_t s)
{
    switch (s) {
    case CAPTIVE_OFFLINE:     return "offline";
    case CAPTIVE_CHECKING:    return "checking";
    case CAPTIVE_ONLINE:      return "online";
    case CAPTIVE_PORTAL:      return "portal";
    case CAPTIVE_NO_INTERNET: return "no_internet";
    }
    return "offline";
}
