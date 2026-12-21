# Configuration reference

Every setting below is configured from the device web UI. Changes are
written to NVS; some require a reboot to take effect (the UI flags a
pending reboot when so).

> IP addresses, SSIDs and peer names shown in screenshots throughout the
> docs are generic placeholders.

## Network → Device-wide network

| Field | Meaning |
|---|---|
| **Hostname** | Name sent to the uplink network's DHCP server. The device does not answer mDNS (`.local`) queries. |
| **DNS mapping TTL override** | `0` = off. Overrides the TTL the device applies to DNS-learned routes, for roaming continuity. |

## Network → Uplink networks (STA)

Up to **5** networks, tried in order. Per network:

| Field | Meaning |
|---|---|
| **SSID** | Upstream 2.4 GHz network to join. |
| **Password** | WPA2/WPA3 PSK. Leave empty to keep the stored one. |
| **Static IP** *(optional)* | `ip` / `mask` / `gw` / `dns`; empty = DHCP. |
| **WPA2-Enterprise (EAP)** *(optional)* | Method, phase-2, identity/username/password, optional CA bundle. |

## Network → Wi-Fi sign-in (hotels, airports)

| Field | Default | Meaning |
|---|---|---|
| **Look for a sign-in page on the uplink** | off | Off: no check is sent. On: the router requests a small page over plain HTTP, every 15 s until the internet works and every 2 min after that. |
| **Extra hosts of the sign-in page** | — | Comma-separated host names or IPv4 addresses, matched exactly. Needed when the page loads parts from hosts the router did not find itself. |
| **Check address** | Google, Cloudflare | A plain `http://` address that answers `204`. Needed where the built-in ones are blocked. |

When the network answers with a sign-in page, the Status page shows a
**Sign in** button. It opens the page in a new tab and starts a sign-in
window that ends when the internet works, when you press **Stop**, when the
uplink drops, or after 10 minutes.

During the window, AP clients reach the sign-in page outside the tunnel,
also with an exit node set. Everything else keeps to its usual path:

- The page's hosts are the ones in the redirects the router received, plus
  the extra hosts. The DNS relay asks the uplink's resolver about these names
  only, so clients have to use the relay (the default).
- The names and ports are fixed when the window opens and shown in the sign-in
  bar. A page that turns up later needs **Stop** and a new **Sign in**.
- AP clients get through to the addresses in those answers only, over TCP
  to port 80, 443 and any port from 1024 up that the redirects named. With an
  exit node set, anything else they send to these addresses is dropped, unless
  it could leave outside the tunnel without a sign-in too (LAN bypass).
- What remains open during the window: web traffic from AP clients to the
  addresses the portal names, up to 16, leaves outside the tunnel, whatever is
  behind them. The network's own answers decide which addresses those are.
- With an exit node set, the DNS relay's own upstream is never let through,
  whatever the network answers. The relay drops its cache when a window opens
  and when it closes; the addresses are forgotten when it closes.
- A tailnet peer's address always stays in the tunnel, and so does the rest of
  100.64.0.0/10, unless the page is on the uplink's own subnet. The same goes
  for accepted routes.

The router's own checks always leave through the uplink, also with an exit
node set and the tunnel up: a DNS lookup of the check address with the uplink's
resolver and a plain HTTP request to it, for as long as the feature is on. The
uplink's network and the operator of the check address see them. While the
network answers with a sign-in page and no window is open, each check also
follows that page's redirects, up to four, to see which hosts and ports it uses
now.

Redirects inside an `https://` page cannot be read, so a page that moves on
to another host from there may need that host as an extra host. The sign-in
pop-up of phones and laptops may not appear with an exit node set; use the
button.

## Network → Access Point (AP)

| Field | Default | Meaning |
|---|---|---|
| **AP SSID** | — | Network this device broadcasts. |
| **AP password** | — | WPA2 PSK; leave empty to keep current. |
| **Channel** | *auto* | Read-only. The single 2.4 GHz radio is shared with the STA, so the AP automatically follows the uplink channel in place (no reboot) — it is not operator-settable. The status page shows the channel the radio is actually on. |
| **AP IP / Subnet mask** | `192.168.4.1` / `255.255.255.0` | The AP subnet. Changing it offers to update the advertised Tailscale route. |
| **DNS served to AP clients** | this device | Empty = the on-board forwarder; or push a specific resolver. |
| **On-board DNS forwarder** | on | Resolver + PSRAM response cache for AP clients. |
| **Forwarder upstream** | learned / `1.1.1.1` | Upstream resolver the forwarder queries. With an exit node set, the uplink's resolver is not used: empty means `1.1.1.1`, asked through the tunnel, and only cached names are answered while the tunnel is down. Names that only the uplink's network knows do not resolve then. A private address on the uplink's LAN entered here is still asked directly, like any other LAN address. |
| **Hide SSID** | off | Stop broadcasting the SSID in beacons. |

## Network → DHCP, clients, denylist, port forwarding

- **DHCP reservations** — pin an IP to a MAC (max 16).
- **Connected clients / Active leases** — live tables with per-client signal.
- **Denied MAC addresses** — block specific clients from associating.
- **Port forwarding** — map an external port to an AP-side client.

## Tailscale

| Field | Meaning |
|---|---|
| **Enabled** | Master switch for the tailnet client. |
| **Auth key** | Tailscale auth key (`tskey-…`). Leave empty to keep current. |
| **Hostname** | Node name on the tailnet. |
| **Login server** | Custom control plane (Headscale). Empty = hosted Tailscale. Accepts `host`, `host:port`, `http://host[:port]`, `https://host[:port]` (TLS validates against public CAs only — no self-signed). Requires Headscale ≥ 0.26 (validated on v0.28.0). |
| **Client version** | `Hostinfo.IPNVersion` reported to the control plane. Empty (default) = not reported. The Tailscale admin console gates some operations (e.g. reassigning a node address) on this and shows "Device is too old" when empty; set e.g. `1.98.9` to clear it, the `version.Long()` hash suffix is added automatically. Headscale users need none of this. Applies on the next restart. |
| **Advertise the AP subnet** | On by default. The AP subnet is announced as a subnet route, computed from the AP settings (so changing the AP address needs no route edit). Peers use it only after you approve it in the admin console. Off = announce only the list below. |
| **Additional advertised subnet routes** | One CIDR per line, on top of the AP subnet — e.g. the uplink LAN (see Source-NAT). |
| **Source-NAT advertised routes** | Off by default. Masquerades traffic forwarded from the tunnel out to the uplink LAN (or out to the internet when this device is an exit node) to the device's own STA IP — the Tailscale default for subnet routers. **On** = the uplink subnet works the moment you advertise it (upstream hosts reply to this device, which un-NATs back into the tunnel). **Off** = the upstream router needs a static route for the tailnet (`100.64.0.0/10 → this device`) instead. Enabling it offers to add your uplink subnet to the advertised routes. ⚠️ Do **not** advertise *and* accept the same subnet — that loops the inbound route back into the tunnel. |
| **Exit node** | Route AP-client public traffic through this tailnet exit node. Fails closed if unreachable. |
| **Max peers** | Upper bound on tracked peers. |
| **Accept peer subnet routes** | Install routes other nodes advertise. |
| **Post-quantum hybrid handshake (experimental)** | Off by default. Uses the X25519 + ML-KEM-768 WireGuard handshake of Tailscale 1.106 with every peer that supports it; older peers keep the standard handshake. The two ends decide from what the control server says about each other and there is no fallback, as in the official client. Needs Headscale 0.29.8 or later when self-hosting. Takes effect after a restart. |
| **LAN bypass when using an exit node** | RFC1918 destinations stay on the local LAN even with an exit node selected. |

### Offering the router as an exit node

Switch on **Offer this router as an exit node**, save and restart, then
approve the exit node for the device in the Tailscale admin console and
select it on a client. That one switch does three things:

- advertises the default routes (`0.0.0.0/0` and `::/0`) next to the
  subnet routes;
- masquerades the clients' traffic behind the router's uplink address, so
  replies find their way back;
- advertises and runs the DNS service official Tailscale clients expect
  from an exit node. Without it a client reaches addresses but cannot
  resolve names.

What to expect:

- **IPv4 only.** `::/0` is announced because Tailscale wants the pair; IPv6
  traffic from a client is not carried.
- **Roughly 5–6 Mbit/s, and it depends on the setup.** On the reference
  bench an official Linux client gets about 5 Mbit/s on one connection and
  about 6 on four over a direct path (5 MB in 8 s); a contributor measured
  6.3 Mbit/s with a phone on 5G. Less when the path is relayed or when the
  WiFi link to the uplink is poor. Fine for browsing and API calls; do not
  plan video around it.
- **Leave the console log level at WARN** (System → SD card logging) unless
  you are reading the log. Console output is written synchronously on the
  115200-baud UART, so an INFO console costs the tasks that log their
  share of the wire time; before 0.1.32 that alone capped the tunnel at
  about 0.9 Mbit/s. The SD recorder's own level is not affected.
- It **cannot be combined with using an exit node** (the setting below):
  the peers' traffic would go straight back into the tunnel. The save is
  refused if both are set.
- With a selected exit node the same combination is ignored at boot, the
  exit node in use wins.
- A `0.0.0.0/0` typed into the additional routes (how it was done before
  the switch existed) counts as the switch being on, so an upgraded router
  that already offered an exit node also gets the DNS service and the NAT.

The DNS service is a small HTTP server on its own port (41180; clients
learn it from the node's Hostinfo). It runs only in this mode and answers
only requests that arrive on the router's tailnet address from a known
tailnet peer; anything from the AP or the uplink side gets `403`. Lookups
are forwarded to the uplink resolver, over UDP, with TCP for truncated
answers. `POST /dns-query` takes `application/dns-message`,
`GET /dns-query?dns=` takes unpadded base64url; messages up to 4096 bytes.
It does not interpret tailnet ACLs beyond that: a peer the control plane
lets talk to the router may use it.

### Tunnel MTU

`Auto` is recommended — 1280, the Tailscale tunnel MTU. Every peer's tun
device is 1280 whether the path is direct or DERP-relayed, so that is the
largest packet the far end carries; the AP-side TCP MSS clamp (1240) and the
ICMP path-MTU replies follow from it. A fixed MTU can be forced (576–1500)
if a path misbehaves.

## Firewall

Four chains, **first match wins**; an empty chain allows by default.

| Chain | Direction |
|---|---|
| `TO_ESP` | Internet → ESP |
| `FROM_ESP` | ESP → Internet |
| `TO_AP` | Clients → ESP |
| `FROM_AP` | ESP → Clients |

Per rule: **source** / **destination** (`any` or CIDR), **protocol**
(Any / ICMP / TCP / UDP), **source/dest port** (`0` = any, TCP/UDP only),
**action** (Allow / Deny).

## SNMP

Read-only SNMPv1/v2c agent, **off by default**. When enabled it binds
UDP `0.0.0.0:161` on every interface — including the tailnet, so a poller
anywhere on your tailnet can reach it without opening anything to the LAN.
Requests whose community string does not match are dropped without a reply,
so a wrong community is indistinguishable from the agent being off.

| Field | Meaning |
|---|---|
| **Enable SNMP** | Starts/stops the agent in place; no reboot. |
| **Community** | Shared secret for v1/v2c. There is no v3 — treat this as a password sent in clear text and prefer reaching the device over the tailnet. |
| **sysName / sysContact / sysLocation** | Served as `1.3.6.1.2.1.1.{5,4,6}.0`. Free text. |

Each text field is limited to 255 UTF-8 bytes. An enabled agent requires a
nonempty community; if an older installation has an empty community stored,
the agent stays off at boot until a valid one is saved. The four fields and
enable flag are saved together, and existing individual NVS keys are read
for migration.

Only GET and GETNEXT are answered; there is no SET, so nothing can be
changed over SNMP. GETBULK is accepted but returns one successor per
varbind, so bulk walks simply take more round trips.

### What it serves

| MIB | OIDs | Notes |
|---|---|---|
| MIB-II system | `1.3.6.1.2.1.1` | sysDescr carries the firmware version. |
| MIB-II interfaces | `1.3.6.1.2.1.2` | Fixed indices: **1** `eth0`, **2** `wlan0`, **3** `ts0` (Tailscale tunnel). Octet and packet counters on all three. |
| HOST-RESOURCES-MIB | `1.3.6.1.2.1.25` | `hrProcessorLoad.{1,2}` per core (0–100, 5 s window), `hrStorageTable` for internal DRAM and PSRAM, `hrSystemProcesses` for the task count. |
| ENTITY-SENSOR-MIB | `1.3.6.1.2.1.99` | Die temperature, deci-degrees Celsius (`entPhySensorPrecision` = 1, so 508 means 50.8 °C). |
| Private | `1.3.6.1.4.1.99999.1.1.4.0` | `heapMinFreeBytes`, the all-time-low free-heap watermark — the one reading with no standard equivalent. **99999 is not an IANA-assigned enterprise number**; do not grow this tree. |

Interface indices are deliberately fixed rather than derived from lwIP's
`netif_list`, so a graph pointed at ifIndex 2 keeps meaning `wlan0` even
as interfaces come and go. An interface that is down — or that this board
does not have at all, such as `eth0` on a WiFi-only build — reports
`ifOperStatus down` with zero counters rather than disappearing and
renumbering the rows after it.

Quick check from any machine with net-snmp:

```bash
snmpwalk -v2c -c <community> <device-ip> 1.3.6.1.2.1.1        # system
snmpwalk -v2c -c <community> <device-ip> 1.3.6.1.2.1.2.2.1.10 # ifInOctets
snmpget  -v2c -c <community> <device-ip> 1.3.6.1.2.1.25.3.3.1.2.1  # CPU core 0
snmpget  -v2c -c <community> <device-ip> 1.3.6.1.2.1.99.1.1.1.4.1  # temperature
```

## System

| Field | Meaning |
|---|---|
| **Device name** | Friendly name shown in the UI header and `/api`. |
| **Timezone** | Device TZ; a real change flags a pending reboot. |
| **TX power** | 0 = IDF default (≈ 20 dBm), 8–84 in 0.25 dBm steps. Applied live and at boot. |
| **WiFi power save** | On by default (modem sleep, the lower-current choice). With it on, traffic sent *to* the router waits for the uplink AP's next beacon: LAN ping 1–135 ms (average about 50) on the reference router against 1–35 ms (average about 8) with it off, and the same shift on tunnel round trips. Throughput is the same either way. Applied live and at boot. |
| **Anonymous telemetry** | On by default; one toggle in the **About** card opts out. Daily anonymous hash + counters (see README → Telemetry). |
| **SD card logging** | Enable + per-sink (console / SD) log level; the on-device flight recorder. |
| **Firmware update (OTA)** | Manual upload, or polled auto-install window. Optional **beta channel** also offers GitHub pre-releases (off by default = stable releases only). |
| **Encrypted backup / restore** | Export/import the full config, encrypted with a passphrase. |
| **Danger zone** | Reboot, factory reset, reset Tailscale identity. |

## Preseeding: a router that comes up configured

`tools/preseed.py` puts the settings into the firmware image, so a router joins
its Wi-Fi and the tailnet on the first boot, with no setup on the device.

```
pip install esp-idf-nvs-partition-gen
python tools/preseed.py settings.json --factory factory-full.bin
esptool --chip esp32s3 write_flash 0x0 preseeded-full.bin
```

`factory-full.bin` is the asset of the release. `settings.json`:

```json
{
  "wifi_ssid": "HomeNet",
  "wifi_password": "secret-password",
  "auth_key": "tskey-auth-...",
  "login_server": "",
  "hostname": "esp-router",
  "advertise_routes": "192.168.1.0/24",
  "ap_ssid": "ESP32-Router",
  "ap_password": "another-password"
}
```

Only `wifi_ssid` and `auth_key` are required. `login_server` is for Headscale.

- `preseeded-full.bin`, `nvs.bin` and `settings.json` hold the Wi-Fi password and
  the auth key in plain text. Use a one-time, short-lived auth key and delete
  the files after flashing.
- The image carries no admin password: the web UI asks for one the first time
  it is opened, and until then anyone on the network can set it.
- Advertised routes still need approval in the admin console, unless the auth
  key's tags are auto-approved.
- Flashing at `0x0` replaces every earlier setting on the device.
