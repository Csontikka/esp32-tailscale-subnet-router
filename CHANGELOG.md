# Changelog

All notable changes to this project are documented here. The format is
based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and
this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.1.55] — 2026-12-31

### Fixed
- **The hybrid handshake no longer uses up PSRAM.** With the post-quantum switch on, every handshake that the other side started left 1184 bytes allocated, about 1.2 KB every two minutes per hybrid peer. After several days the PSRAM would have run out. Affects 0.1.52 to 0.1.54, only with the switch on.
- **Single-core chips no longer stop at start (microlink).** Three tasks were pinned to core 1, which does not exist on the ESP32-C3 or C6. They run on core 0 there. Nothing changes on the ESP32-S3. Not tested on a single-core board (#34).

### Added
- **Build option for the tunnel task stacks in PSRAM (microlink, off by default).** `ML_TASK_STACKS_IN_PSRAM` moves the stacks of the five tunnel tasks to PSRAM, which frees about 47 KB of internal RAM. This firmware is built with it off. Contributed by NHKirst (#34).

### Changed
- **The microlink README says what is tested.** Boards without PSRAM are listed as a known limit: the map buffers do not fit into internal RAM there (#34).

## [0.1.54] — 2026-12-28

### Fixed
- **The SD recorder no longer deletes the log it is writing.** The file number was kept only in the settings, so after a factory reset, or with a card that came from another board, new files got lower numbers than the ones on a full card and were removed as the "oldest" right after they were created; the status page kept counting bytes while the file was already gone. The recorder now continues after the highest number on the card and never removes the file it is writing (#31, reported by NHKirst).

### Added
- **Low internal RAM is visible.** The `SNAP` line of the SD log also shows the largest free block of internal RAM (`idram=free/min/blk`), and the log warns before the tunnel starts if that block is smaller than the 12 KB a tunnel task needs. A fragmented heap could refuse a task with plenty of memory free in total, and nothing pointed at memory (#32).
- **Warning for the hybrid handshake without PSRAM.** With the post-quantum switch on and no PSRAM on the board, the log and the Tailscale page say that it takes about 4 KB more internal RAM and is untested there (#32).

## [0.1.53] — 2026-12-25

### Fixed
- **An expired node key no longer needs a factory reset.** When the key expired, the router offered the same key again on every attempt, also after a new auth key had been entered; only a factory reset got it back. It now replaces the key and registers the new one with the stored auth key, as the official client does, and comes back as the same device with its address and approved routes. If the stored auth key is no longer valid, the log says so, and entering a new one is enough.
- **Expiry is noticed while running.** The router used to stay "connected" with its peers already gone. It now sees the expiry from the control server's clock and registers again within about a minute; the tunnel restarts with the new key, the device does not reboot.

## [0.1.52] — 2026-12-25

### Added
- **Post-quantum hybrid handshake (experimental, off by default).** Tailscale 1.106 adds an ML-KEM-768 key exchange to the WireGuard handshake between two clients that both support it. With **Post-quantum hybrid handshake** turned on (Tailscale settings) the router does the same with every peer on 1.106 or later, and keeps the standard handshake with older peers. A handshake takes 40–60 ms on the ESP32-S3 in place of about 33 ms, and about 19 KB of memory while it runs. As in the official client there is no fallback: the two ends decide from what the control server says about each other. Headscale needs 0.29.8 or later. Takes effect after a restart. (#23)

### Fixed
- **Wi-Fi sign-in: a sign-in page that moves to another port is noticed.** The router followed the portal's redirects once. When a later page of the chain moved, for example from port 2050 to 2060, the old port stayed in the list and the page did not load, not even in a new sign-in window. The redirects are now followed on every check while no window is open, and the ports of a chain read to its end replace the old ones. (#30, thanks @tburman)

## [0.1.51] — 2026-12-24

### Fixed
- **Two devices behind the same NAT no longer collide on one UDP port.** Every router used local port 51820 for WireGuard. A home router keeps that port on the outside for one device only, so a second router, or an ESPHome device with the Tailscale component, could report a symmetric NAT and fall back to the relay. The port is now taken from the MAC address (49152–65535): different per device, the same after every restart. A port-forward for 51820 made by hand no longer matches.

## [0.1.50] — 2026-12-24

### Fixed
- **Connections the router starts to a peer in another relay region now work** (#24). A relay region only forwards to clients connected to it, and the router kept one relay connection, to its own region. It now opens a second one to the peer's region when it has to send there, and closes it after 60 seconds without use. While that connection is open it costs about 2 KB of internal RAM.
- The NAT type is measured again after a reconnect or a change of the public address. It used to keep the first network's answer after roaming to another uplink.

## [0.1.49] — 2026-12-23

### Added
- **`tools/preseed.py`** (#22): builds a firmware image with Wi-Fi, auth key, hostname, routes and AP settings in place, so a router joins the tailnet on its first boot without setup. See *Preseeding* in `docs/CONFIGURATION.md`.
- **Sign-in pages on hotel and airport Wi-Fi** (#26, by tburman in #28). Off by default (Network → Wi-Fi sign-in). When on, the router checks over plain HTTP whether the uplink's network answers with a sign-in page instead of the internet, and the Status page then shows a **Sign in** button. For up to 10 minutes, or until the internet works, AP clients can reach that page outside the tunnel. With an exit node set nothing else of theirs gets out: only TCP to ports 80, 443 and the port of the page's own address if that is 1024 or higher, and only to the addresses that the uplink's resolver gave for the page's host names. The DNS relay asks that resolver about those names only; all other lookups stay in the tunnel. The names and ports are fixed when the sign-in starts and shown next to the button. Hosts come from the redirects the router can read; more can be added by hand. Tailnet peers always keep the tunnel, and so do accepted routes, except for a page on the uplink's own subnet.

### Fixed
- **A symmetric NAT could be reported as a normal one.** The check needs the answers of two STUN servers; if the probe to the second one was lost, the router compared the first server with itself. It now waits for the second server's own answer and repeats the probe.

## [0.1.48] — 2026-12-23

### Changed
- **WireGuard encryption takes half the time** (microlink #5, by tburman). ChaCha20 and Poly1305 were rewritten in C to work on 32-bit words: a 1424-byte packet took 436 µs on an ESP32-S3 and takes 328 µs with that. A further rework of Poly1305, still in C, brings it to 275 µs, and a ChaCha20 block in assembly for the ESP32-S3 (microlink #7, by tburman) to 222 µs: half of what it was. On a link where the CPU is the limit this is an estimated 18% more throughput.

### Fixed
- **Uploading firmware over WiFi no longer stops with "recv failed" when the connection stalls.** Erasing the update partition can stall WiFi for seconds, and the sender's TCP then backs off past the web server's receive timeout. One timeout ended the upload; it now waits through up to six in a row.
- A failed write of the peer cache is tried again with the next save; it used to wait for the next change of a peer.

## [0.1.47] — 2026-12-23

### Changed
- **Less work per WireGuard packet** (microlink #4 and #6, by tburman). A burst of received packets is read without a `select()` call per packet, and the WireGuard task wakes for the next packet instead of sleeping a fixed 10 ms. On a link where the CPU is the limit this raises throughput; on the test link here, which is limited elsewhere, there was no measurable change.
- **The microlink fork also builds under ESP-IDF 6.1** (mbedTLS 4). The control channel uses the ChaCha20-Poly1305 that WireGuard already carries, the relay's TLS takes its random numbers from the stack on mbedTLS 4, and the WireGuard device is no longer kept in a field of the network interface that ESP-IDF 6.1 writes to. This firmware stays on ESP-IDF 5.5; nothing changes for it.

### Removed
- **The remote console** (#27, reported by tburman). Nothing in the firmware could turn it on, yet it reserved an 8 KB buffer in internal RAM and intercepted every `printf`. Free internal RAM with the tunnel up went from 39 KB to 48 KB on the reference router.

### Fixed
- A peer that stops advertising its subnet routes is now logged; before, its allowed ranges changed without a line in the log.

## [0.1.46] — 2026-12-22

### Security
- **With an exit node, AP clients' DNS queries go through the tunnel.** The DNS relay asked the uplink's resolver, with the tunnel up or down, so the network the exit node is meant to hide from saw every name the clients looked up (the known limitation of 0.1.45). With an exit node set, the relay now asks the configured upstream, or 1.1.1.1 when there is none, through the tunnel, and while the tunnel is down only names still in the relay's cache are answered. With the relay off, clients get 1.1.1.1 from DHCP instead of the uplink's resolver, unless "DNS served to AP clients" is set. Names that only the uplink's network knows no longer resolve with an exit node. A private address on the uplink's own network, or any private address with the LAN bypass on, is still asked directly when it is entered as the upstream. The router's own lookups use the uplink's resolver as before.

### Fixed
- **Every subnet route of a peer is reachable, not only the first.** The WireGuard layer kept two address ranges per peer: its own address and one more. A second subnet of the same router was dropped, and an exit node's subnets were all dropped, because its default route took the second place. It now keeps 10, enough for the 8 routes read per peer. A route a peer stops advertising is also removed while running; it used to stay until the next start.
- **The DNS relay no longer passes on an answer to another question.** An upstream answer that came after the 3.5 s timeout was given to the next query, and stored in the cache under that query's name. The relay now checks the sender, the transaction id and the question, and drops what does not match. Answers up to 1232 bytes are passed on (1024 before); a larger one is marked as truncated instead of being cut.
- **The beta channel keeps finding updates as the release notes grow.** It read the last 10 releases, 104 KB of a 128 KB buffer; it now reads 5.

## [0.1.45] — 2026-12-22

### Security
- **An exit node fails closed while the tunnel is down** (GHSA-gr8g-6947-48rm, reported by tburman). The tunnel's interface only exists once the control plane has answered: for several seconds after every start, during a reconnect, and for as long as the uplink blocks the control plane. In that time the route hook had no tunnel to choose, so traffic from AP clients fell through to the default route and left through the uplink with the uplink's public address, although an exit node was set. Tailnet addresses and accepted subnet routes went the same way, onto a foreign network that may use the same addresses. The NAPT forward step now drops what may only use the tunnel, whatever interface it would leave by (Wi-Fi, or the Ethernet, USB or PPP uplink of another build): with an exit node, everything except the LAN bypass and private addresses on the uplink's own subnet; tailnet addresses except a CGNAT uplink's own hosts; accepted routes always. A CGNAT uplink keeps its own subnet on any interface, but its resolver and DHCP server are still worked out for the Wi-Fi uplink only. The peer list survives a reconnect: an empty list replaces it only once microlink has applied the session's first complete netmap, and a netmap that lost a peer update on the way (no memory, or the queue stayed full) does not count. Accepted routes are replaced only from that netmap on, and survive a cold boot through NVS: the last table is installed at boot and kept until the first netmap. The first boot after updating to this version has no saved table yet, so it is still open until its first netmap. Routes a peer starts advertising while the router is offline are only known from that netmap on. A removed peer no longer keeps its address and routes in microlink's peer list. The saved table is erased when accept-routes is turned off, when a different auth key is saved and when the identity is reset; a write or erase that fails is tried again a minute later. The peer table holds 32 peers on this build; a peer beyond them is parked, and its routes are dropped as well. The router knows at most 8 routes per peer and 32 accepted routes, and up to 16 parked peers: a route or peer beyond these is unknown to it, and its traffic uses the uplink as before. Behind a captive portal, AP clients cannot reach the sign-in page while an exit node is set, or when an accepted route covers the portal's address; to sign in, clear the exit node or turn off accept-routes. The router's own traffic (the control plane, DERP, the DNS relay's queries to the uplink's resolver, NTP) uses the uplink on purpose and is not affected; with the relay off, clients get the uplink's resolver from DHCP, and their queries to it leave through the uplink when it is a private address on the uplink's subnet. An accepted route that covers the uplink's own subnet wins over it: while the tunnel is down, client traffic to that subnet is dropped, the resolver the clients got from DHCP included. The exit-node keepalive stops while the tunnel is down: it pinged the exit node's tailnet address through the uplink. The route check (`/api/tools/route`) says "needs the tunnel, which is down → dropped" for these.

### Fixed
- **A new online peer is no longer left out when the peer table is full** (seen on a tailnet with more devices than table slots). The table held 16 peers, and its slots stayed with older peers, offline ones included, reloaded from the peer cache on every start; the Max peers setting accepted up to 64 but was cut to 16 without a word. The table now holds 32 peers, Max peers limits it and the web UI offers no more than the build allows. When the table is full, an online peer takes the slot of an offline one; a peer without a slot is kept aside and added as soon as it is online and a slot is free. The decision waits for the end of a peer list, so a peer late in the list is not pushed out by one early in it.
- **Web UI requests with long headers are no longer refused with "431 Header fields are too long"** (#25, reported by NHKirst). All headers of a request share one limit. It was whatever the ESP-IDF version of the build defaulted to: 1024 B in the release binaries, 512 B in a build from source with an older ESP-IDF, where an ordinary browser request to save settings could exceed it. A Chrome request is about 670–730 B, and more when the browser holds other cookies for the same address. The limit is now 2048 B in every build.

### Documentation
- Configuration guide: the hostname is sent to the uplink's DHCP server only; the device does not answer mDNS queries (#25).

## [0.1.44] — 2026-12-16

A fix in microlink's NAT detection, found by the esphome-tailscale project: every start on a relay map with several regions reported the NAT as symmetric, and the first endpoint sent to the peers could carry the wrong port. Device-tested before tagging on the WiFi-only reference router, behind a NAT that rewrites the port: two starts of 0.1.43 against three of the fixed build, with the NAT type and the endpoints checked in the Tailscale API as well; manual OTA; the home relay region checks of 0.1.42; a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake; six forced uplink roams with the heap flat; an official client using the router as exit node; using an exit node from an AP client. Not covered by a device test: a NAT that really is symmetric, and Headscale.

### Fixed
- **The NAT type is no longer misreported as symmetric** (microlink; ported from esphome-tailscale). The relay region measurement stored the public IP it saw without a port, so the first answer of the real STUN probe was taken for a second mapping and compared with port 0 ("Symmetric NAT detected: port 0 vs 25180" in the log). The control plane was then told for the rest of the run that the mapping varies by destination, and the first endpoint announcement could go out as the public IP with the local port, which is wrong behind a NAT that rewrites ports. The measurement no longer records an address; the STUN probe sent from the tunnel's own socket is the only source of the public endpoint.

### Documentation
- README: the known limitations now say that tunnels use the standard WireGuard handshake, without the post-quantum key exchange of Tailscale 1.106 and later. With Headscale, clients on 1.106 or later need server version 0.29.8 or later to reach this device.

## [0.1.43] — 2026-12-02

A follow-up to 0.1.42 in microlink's home relay region choice, found by the esphome-tailscale project: a region already in use was kept after the control plane started to mark it as one to avoid. Device-tested before tagging on the WiFi-only reference router: manual OTA; the 0.1.42 region checks again (first pick, override off, two control reconnects); a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake; six forced uplink roams with the heap flat; an official client using the router as exit node; using an exit node from an AP client. The fix itself was shown with a test-only build that marks the region in use in every later relay map, against the same hook on the 0.1.42 code. Not covered by a device test: a region whose nodes turn STUN-only, the announcement of a replacement region, and Headscale.

### Fixed
- **A home relay region that the control plane starts to mark as one to avoid is given up** (microlink; ported from esphome-tailscale). 0.1.42 stopped picking such regions, and regions with only STUN nodes, but the region already in use was not checked: the new measurement ran, and the rule that keeps the region in use unless another is clearly faster held on to it until the next restart. The region in use now has to pass the same check. Reproduced on the reference router with a test build that marks the region in use in every later relay map: 0.1.42 stayed on it, the fixed build moves to the fastest region and the relay connection follows.
- **A replacement home region is announced right away** (microlink; ported from esphome-tailscale). When the home region is not in the relay map and the relay connection falls back to another region, the new region goes out with the next Hostinfo instead of waiting for an endpoint change to carry it. The log line for this is a warning only when the missing region was configured.

## [0.1.42] — 2026-12-02

Home relay region choice in microlink. A router whose closest relay region was less than 100 ms faster than the built-in Frankfurt stayed on Frankfurt for good, and a configured default region was ignored; the first measurement after a start now takes the fastest region, and later changes follow the official client's rule. After this update a router may therefore move to another relay region on its first start; between regions a few milliseconds apart the choice can differ from start to start. Device-tested before tagging on the WiFi-only reference router: manual OTA; the first pick with the configured region set to Dubai (110 ms against about 20 ms) and the threshold at 100 ms, with the relay another node is handed for the router checked on that node; the override off with and without a configured region; two control reconnects with the region kept; a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake with the exit node's tailscaled frozen for 40 s; six forced uplink roams with the heap flat; an official client using the router as exit node; using an exit node from an AP client. The later-change rule was exercised with a test-only build that starts as if the run had picked Dubai (stays with the threshold at 100 ms, moves with it at 10 ms and the relay connection follows), and its decision function by a host unit test. Not covered by a device test: the filters for regions marked to be avoided and STUN-only regions, a home region removed from the relay map, a relay map that changes only in those properties, and Headscale.

### Fixed
- **The relay region is the closest one from the first measurement on** (microlink; ported from esphome-tailscale). A node starts on the built-in Frankfurt region, and the measured closest region replaced it only when it was at least `netcheck_threshold_ms` (100 ms) faster, the first time as well. A node whose closest region was less than 100 ms faster than Frankfurt therefore never left it: from the US east coast New York is about 80 ms closer, so the router kept its home relay across the Atlantic, and every relayed packet to it took that way. The first measurement after a start now takes the fastest region as it is, as the official client does; where two regions are a few milliseconds apart (Frankfurt and Nuremberg from Hungary), either can be the one a given start picks. Reproduced on the reference router with a build whose built-in region was Dubai (110 ms against Frankfurt's 18 ms): it stayed on Dubai; the fixed build moves to Frankfurt on the first measurement.
- **A configured default relay region takes effect** (`default_derp_region`, API only; microlink, ported from esphome-tailscale). The first netmap set the home region to the built-in Frankfurt before the configured one was looked at, so the setting was ignored. With `netcheck_override` off the configured region is now the home region; with it on (the default) the first measurement replaces it with the fastest region. With the override off and nothing configured the home region is the built-in one from the start, not the region the control plane remembers from an earlier boot.
- **Regions that cannot be a home relay are not picked** (microlink; ported from esphome-tailscale). A region the control plane marks to be avoided, or one that has only STUN nodes, could measure fastest and be chosen; the relay connection then went to another region and the choice was repeated with every map. A relay that answers in under a millisecond is no longer recorded as "no answer". A home region the control plane has removed from the relay map is given up even while the old connection is still open. A relay map that differs from the measured one only in a region newly marked to be avoided, a node turned STUN-only or a relay port is measured again instead of reusing the last result, and when the home region has no relay node, the replacement is a region that is not marked to be avoided where the map has one.

### Changed
- **Later relay-region changes follow the official client's rule; `netcheck_threshold_ms` defaults to 10 instead of 100** (microlink; ported from esphome-tailscale). Once a run has picked its region, a later measurement moves it only to a region that is at least `netcheck_threshold_ms` and a third faster, or when the region in use no longer answers. With the old default of 100 ms that would never happen between nearby regions; 10 ms is the official client's value. A threshold stored through the API keeps its value and only applies to these later changes. The official client's five-minute measurement history and the control plane's per-region scores are not implemented: the router measures once per connect, two probes per region.

## [0.1.41] — 2026-11-25

Connect-time work in microlink. The relay latency check that runs before the map stream no longer waits on a relay region that never answers, so the tunnel is up about 20 s sooner after a boot or an uplink change; a relay map that arrives again unchanged is not measured again; a relay reconnect resumes the TLS session instead of a full handshake; and the peer cache in flash is written only when a peer changes. Device-tested before tagging on the WiFi-only reference router: manual OTA; a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake with the exit node's tailscaled frozen for 40 s; six forced uplink roams with the heap flat; three control and relay reconnects with the instance kept; an official client using the router as exit node; using an exit node from an AP client, A-B-A-B against 0.1.40. Not covered by a device test: the single-region shortcut, a saved TLS session offered to a relay with a different certificate, and the flash write counts.

### Changed
- **The tunnel is up about 20 s sooner after a boot or an uplink change** (microlink). The relay latency check runs before the map stream starts, and it waited on every region: one relay region that never answers held the second measuring round back for 5 s and then the exit until the deadline, with the map stream waiting: 12 s or more on the reference router after every connect. A probe that has been out for 2 s is no longer waited for, and the budget when nothing answers at all is 10 s instead of 25 s. Measured on the reference router: first tunnel reply about 24 s after boot over five reboots, 40-50 s before.
- **An unchanged relay map is not measured again** (microlink; ported from esphome-tailscale). The control plane sends the relay map again on the stream right after the initial one, and on every reconnect; each copy started a new latency sweep that held the map stream. The same map within 30 minutes now reuses the last result, and a map with a single region skips the measurement. Netmap handling after a control reconnect: 0.6 s instead of 6.6 s.
- **Relay reconnects resume the TLS session** (microlink; ported from esphome-tailscale). The session of a successful relay connection is kept and offered on the next connect to the same relay name; a relay that cannot resume it gets a full handshake with the certificate check. TLS handshake on a reconnect: 28-48 ms instead of about 1.8 s.
- **The peer cache in flash is written only when a peer changes** (microlink; found in upstream microlink). Every peer of every netmap rewrote the whole cache blob.

## [0.1.40] — 2026-11-24

Hardening in microlink, from a review of the fork against esphome-tailscale's vendored copy and upstream microlink 2.3.0. A peer's tailnet address can no longer become its WireGuard endpoint (with the default routing that looped the packet back into the tunnel until the stack overflowed), a cookie reply no longer moves an endpoint, the WireGuard interface's link flag is set on the TCPIP thread, and STUN, relay and key-expiry input is checked. The idle log at the default level is about a tenth of what it was. Device-tested before tagging on the WiFi-only reference router: manual OTA; a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake with the exit node's tailscaled frozen for 40 s; six forced uplink roams with the heap flat; an official client using the router as exit node; using an exit node from an AP client. The refusal of a tailnet endpoint itself is not covered by a device test.

### Fixed
- **A tailnet address is refused as a peer's endpoint** (microlink, wireguard-lwip). An authenticated WireGuard packet moved the peer's endpoint to whatever address it came from. The WireGuard socket listens on every interface, so a tailnet peer can reach it through the tunnel; the packet then arrives from the peer's tailnet address, and that became its endpoint. The output socket is only pinned to the uplink while an exit node is in use, so with the default routing every packet to that peer went back into the WireGuard interface and was encrypted for the same peer again, until the stack overflowed. Unspecified, loopback, link-local, multicast and broadcast addresses, the router's own tunnel address and any peer's tailnet address are now refused on the receive path, in the endpoint setter, in the CallMeMaybe candidates and as a DISCO pong source. The rest of 100.64.0.0/10 stays allowed, because an uplink can live there (Starlink, LTE routers, carrier NAT). Found in upstream microlink.
- **A cookie reply no longer moves a peer's endpoint** (microlink, wireguard-lwip). A cookie reply proves no session; as in wireguard-go, only an authenticated initiation, response or transport packet updates the endpoint. Found in upstream microlink.
- **The WireGuard interface's link flag is set on the TCPIP thread** (microlink, wireguard-lwip). The link went up or down on whichever task finished a handshake or found every peer down, usually the WireGuard manager task, while the TCPIP thread reads and writes the same interface flags; this firmware runs lwIP without core locking. Same class as the 0.1.39 ARP-table fix. Ported from esphome-tailscale.
- **The DERP TLS contexts are freed before they are initialised again** (microlink). A relay connect that failed late, or a session torn down without the regular disconnect, left TLS buffers orphaned and a half-initialised context for the next handshake. Ported from esphome-tailscale.
- **Input checks on STUN, the relay and the key expiry** (microlink; found in upstream microlink). A STUN response is accepted only while a request is outstanding (after a successful probe any response could rewrite the advertised endpoint). A relay packet too short to carry a source key is dropped. The relay upgrade is accepted on a `101` status line, not on "101" anywhere in the headers. The key-expiry fields are range-checked, and a key without expiry reads as 0 instead of a negative time.

### Changed
- **The idle log is about a tenth of what it was** (microlink). The relay heartbeat was still a temporary WARN every 2 s and the relay status line a WARN every 10 s; both are INFO once a minute. The steps of a handshake that completes are INFO. Failures and session resets stay at WARN, so the SD recorder keeps them at its default level. A DISCO message that is not sealed for this node is logged once a minute with a count. At the default level an idle router writes about 3 lines a minute instead of about 36.

## [0.1.39] — 2026-11-17

Two fixes in microlink. A 0.1.38 router in the field rebooted inside lwIP's ARP table: the WireGuard manager task was sending handshakes and keepalives on the raw UDP socket itself, next to the TCPIP thread; those packets are now sent from the TCPIP thread. And a direct endpoint that stopped delivering is given up after 30 s instead of being kept for as long as the peer's packets arrive through the relay (aviadra's fix from esphome-tailscale). Device-tested before tagging on the WiFi-only reference router: manual OTA; a 4-minute tunnel soak through rekeys; a reboot; a dead-peer re-handshake with the exit node's tailscaled frozen for 40 s; six forced uplink roams with the heap flat; an official client using the router as exit node; using an exit node from an AP client; 7.6 days of uptime on the candidate build without a reset.

### Fixed
- **WireGuard handshakes and keepalives are sent from the TCPIP thread** (microlink). The data path and the WireGuard timer already ran there, but the WireGuard manager task also sent packets on the raw UDP socket itself: handshake initiations started by a path decision, handshake responses, cookie replies and the keepalive after a handshake. This firmware runs lwIP without core locking, so that was a second thread inside lwIP's ARP table; a 0.1.38 router in the field rebooted there (`free_etharp_q` under `etharp_query`). Packets sent off the TCPIP thread are now handed over to it as a private copy. The data path is unchanged.
- **A direct endpoint that stopped delivering is given up after 30 s** (microlink, wireguard-lwip; ported from aviadra's fix in esphome-tailscale). The check that keeps a direct endpoint "while data is flowing" looked at the last authenticated packet from the peer on any path, so a peer whose packets only arrived through the relay kept an endpoint alive that delivered nothing, and the router's packets to it were lost for as long as the peer kept talking. The WireGuard layer now records the last authenticated packet that came from a real UDP source; the check reads that, re-checks a kept endpoint on every tick, and moves the peer back to the relay after 30 s without one. The `[WG_SNAP]` log line carries `lastrx_direct`.

## [0.1.38] — 2026-10-20

A regression fix and a send-path change. **0.1.37 can reboot the router on an uplink roam or reconnect**: the WireGuard interface teardown it moved onto the TCPIP thread did not wait for that thread, so the interface was freed while still on lwIP's list, and the next timer that walked the list corrupted the heap. Every 0.1.37 router should take this update. WireGuard packets are now encrypted in place in the buffer that goes out on the WiFi, saving two allocations and two copies per packet (6% less CPU per packet, throughput unchanged). Device-tested before tagging on the WiFi-only reference router: manual OTA; a 4-minute tunnel soak through rekeys without loss; 20 forced uplink roams with heap poisoning on 0.1.37 (4 reboots) against the fix (none), then 20 more on the release candidate with the heap flat; the exit node's tailscaled frozen for 40 s; an official client using the router as exit node; using an exit node from an AP client; the two send paths A/B in the same boot; the web endpoints; peers direct.

### Fixed
- **Uplink roams no longer corrupt the heap and reboot the router** (microlink; regression in 0.1.37). 0.1.37 moved the WireGuard interface's lwIP teardown onto the TCPIP thread through `tcpip_callback_with_block()`, which only blocks on posting the request, not on its completion: the WireGuard manager task freed the interface while the TCPIP thread had not yet unlinked it from the interface list, and the next timer that walked the list (DHCP, DNS, neighbour discovery) read freed memory. With heap poisoning on, 4 of 20 forced roams rebooted on 0.1.37 and 0 of 20 on 0.1.36; without it the corruption surfaced less often, as a `PANIC` in the TCPIP task on a later allocation. The four TCPIP-thread steps (interface init, bring-up, output PCB, teardown) now run through `esp_netif_tcpip_exec()`, which waits for them. Device-tested: 20 forced roams with heap poisoning without a reboot, then 20 more on the release candidate with the heap flat.
- **The tunnel handle is withdrawn before the tunnel is torn down** (router). Every reader outside the lifecycle lock (web UI, telemetry, peer DNS, the SD recorder) fetched the instance handle while it was being stopped and freed on an uplink roam; the handle now goes NULL first, and the SD recorder's snapshot holds a mutex while it reads the instance, so a snapshot in progress is waited out instead of raced.

### Changed
- **WireGuard packets are encrypted in place in the buffer that goes out on the WiFi** (microlink). The transport packet used to be built in an internal-RAM buffer, encrypted, copied into a SPIRAM buffer and copied again into the socket buffer: four allocations (two of them internal RAM, ~1.3 KB per packet) and three copies per packet. It is now built and encrypted in the SPIRAM socket buffer itself: two allocations (32 B of internal RAM), one copy. Measured in the same boot with a runtime switch (`POST /api/debug/wg-tx`): 715 µs instead of 763 µs of CPU per packet on the send path, throughput unchanged (the air time is the limit, 3.0/5.2 Mbit/s either way), internal-RAM minimum unchanged. The per-packet cost counters are reported under `memory.wg_tx_*` in `/api/system/diag`. Idea from the DannyNov fork's wgopt1 experiment.

## [0.1.37] — 2026-10-19

Three robustness fixes in microlink, found while reading the other maintained forks (MedAouadhi, DannyNov) after 0.1.36. A control connection that stalls in the middle of a frame is given up after 5 s instead of hours; the WireGuard interface joins and leaves lwIP on the TCPIP thread, where this firmware's lwIP (no core locking) requires it; and a tunnel stop that times out leaves the instance out of service rather than idle. Device-tested before tagging on the WiFi-only reference router: manual OTA; a 4-minute tunnel soak through rekeys without loss; six forced uplink roams, each a full stop and restart of the tunnel, with the heap flat and the tunnel back every time; the web endpoints; peers direct.

### Fixed
- **A control connection that stalls in the middle of a frame is given up after 5 s, not hours** (microlink). The coordinator's Noise frames are read in two parts (header, payload); if the server went away between them, or mid-payload, the reader retried 300 times on a socket whose timeout is 60 s on the long poll, with the coordinator task (and the 120 s stream watchdog it drives) stuck inside for up to five hours, and when it finally gave up it reported "no data yet", so the long poll kept reading a stream it could no longer parse. A stall after a partial read is now bounded by the clock (5 s) and reported as a transport error, which reconnects. Spotted while reading the MedAouadhi microlink fork.
- **The WireGuard interface joins and leaves lwIP on the TCPIP thread** (microlink). The interface was linked into lwIP's netif list, its UDP PCB created and its timer armed from the WireGuard manager task, and unlinked, the PCB removed and the timer disarmed from the same task at teardown, while the TCPIP thread walks that list for every forwarded packet and owns the PCB and timeout lists; this firmware runs lwIP without core locking, so these were races. Both directions now run as blocking callbacks on the TCPIP thread. Device-tested with six forced uplink roams (each a full stop, destroy and restart of the tunnel): heap flat (+64 B), uptime continuous, the tunnel back after every roam. Spotted while reading the MedAouadhi and DannyNov forks.
- **A tunnel stop that times out leaves the instance out of service instead of idle** (microlink). If a task was still running 15 s after the stop request, the instance was marked idle, which let a second start build a new set of tasks on top of the old ones. It is now marked as errored and the stop reports a timeout; the destroy path already refused to free such an instance. Spotted while reading the DannyNov fork's lifecycle experiment.

## [0.1.36] — 2026-10-19

Two fixes in microlink from this week's pass over the other maintained microlink forks (MedAouadhi, espkvm). The relay region the router reports to the control plane is now the one it actually sits on (since 0.1.34 it reported the configured default while connecting to the measured one, so peers outside Europe could be sent to the wrong relay), and a peer that silently lost its WireGuard session is re-handshaked after 15 s instead of up to 180 s. Device-tested before tagging on the WiFi-only reference router: manual OTA; the reported region checked from an official client (Tailscale 1.102 on Linux) with the default forced to Dallas, against 0.1.35; the exit node's tailscaled frozen for 40 s, against 0.1.35; a 4-minute tunnel soak through rekeys; an official client using the router as exit node; using an exit node with LAN bypass from an AP client; the web endpoints; peers direct.

### Fixed
- **The relay region reported to the control plane is the one the router actually uses** (microlink). Since 0.1.34 the router connects to the relay region the STUN measurement finds closest, but it kept reporting the configured default region (`PreferredDERP`), and the control plane echoes that back to every peer as the router's home relay. A peer with no direct path therefore sent its WireGuard packets to a relay the router was not connected to; in Europe the two regions coincide (Frankfurt), elsewhere they can differ. The reported region is now the one in use, the control plane's echo no longer overwrites the measured pick on each netmap, a changed pick is sent to the control plane at once, and the relay connection moves to the new region instead of waiting for the next reconnect. Device-tested with the default forced to Dallas: the measurement keeps Frankfurt, and an official client on the tailnet now sees the router's relay as `fra` where 0.1.35 showed `dfw`. Found by comparing notes with the MedAouadhi microlink fork.
- **A peer that silently lost its session gets a new handshake after 15 s** (microlink, wireguard-lwip). When the router sends data on a valid session and nothing authenticated comes back for 15 s, it starts a new handshake, the way wireguard-go's `timerNewHandshake` does. A peer that restarted drops the router's packets without a word and, with no traffic of its own, never initiates; until now the tunnel to it stayed dead until the key aged out (up to 180 s). Keepalives do not arm the timer and any authenticated packet from the peer disarms it, so a live peer never triggers it; a dead one is retried every 15 s while something still sends to it. Device-tested with the exit node's tailscaled frozen for 40 s: the router sent its handshake 17 s after the last reply and again 17 s later, the tunnel was back one second after the thaw, and a 60 s and a 4-minute tunnel soak afterwards showed no spurious handshake. Found in the espkvm microlink fork.

## [0.1.35] — 2026-10-13

Two security fixes and a control-plane fix, all in microlink, from the second pass over the other maintained microlink forks (TimelyToga, TailTiny). Two tasks could encrypt WireGuard packets under the same nonce; the coordinator's Noise handshake reply was not bounds-checked; and a control session the server had closed went unnoticed until the 120 s watchdog, which showed the node offline in the admin console for up to two minutes at each connection rotation. Device-tested before tagging on the WiFi-only reference router: manual OTA; A/B/A throughput against 0.1.34 with no difference; an official client (Tailscale 1.102 on Linux) using the router as exit node; using an exit node with LAN bypass from an AP client; no spurious control reconnect over the rounds; the web endpoints; peers direct.

### Security
- **Two tasks can no longer encrypt WireGuard packets under the same nonce** (microlink, wireguard-lwip). Transport packets are encrypted from the TCP/IP thread (forwarded traffic) and from the WireGuard manager task (keepalives from the receive path and the periodic timer). The send counter is the AEAD nonce; two packets reading it before either incremented it would have been encrypted under the same nonce, which breaks ChaCha20-Poly1305. One mutex now covers "read counter, encrypt, increment". Found in the TimelyToga fork.
- **The coordinator's Noise handshake reply is bounds-checked** (microlink). The reply's 3-byte header was read into a buffer that could be 1–2 bytes long, and a reply longer than the 48 bytes the Noise IK pattern allows was decrypted into a null buffer. Both are refused now. Found in the TimelyToga fork.

### Fixed
- **A dead control connection is noticed at once instead of after the 120 s watchdog** (microlink). A server GOAWAY, an RST_STREAM or END_STREAM on the map session, and an orderly close of the socket (which recv() reports with a stale errno) were skipped like any unknown frame, so the router stayed on a dead session until the watchdog fired and the admin console showed it offline for up to two minutes each time the control server rotated connections. Each case now triggers the reconnect immediately. The TailTiny fork found the same (upstream #40).

## [0.1.34] — 2026-10-13

A security fix and three protocol fixes, all in microlink, found by comparing notes with the other maintained microlink forks (eikopf, TimelyToga, TailTiny, Garionhk) and reading wireguard-go and magicsock. The relay (DERP) connection now verifies the relay's TLS certificate, as the coordinator connection always has; WireGuard anti-replay, key lifetimes and handshake state follow the protocol; the relay region is the one measured closest (the measurement was wrong, so the selection had been off) and the tailnet comes up about 10 s sooner after boot; WireGuard packets go only to a DISCO-confirmed address or over the relay. Device-tested before tagging on the WiFi-only reference router: manual OTA; the relay refused when its name resolves to a self-signed certificate and connecting again once it resolves correctly; a 4-minute tunnel soak through rekeys without loss; three A/B reboots against 0.1.33 with the same session start; the relay region moved back to Frankfurt from a forced New York default; an official client (Tailscale 1.102 on Linux) using the router as exit node downloads 5 MB in 9 s (4.6 Mbit/s, 5.1 on four connections); using an exit node with LAN bypass from an AP client; the web endpoints; peers direct.

### Security
- **The relay (DERP) connection now verifies the relay's TLS certificate** (microlink). The coordinator connection has always been checked against the ESP-IDF CA bundle; the DERP connection was opened with verification off, so anyone on the path could terminate the TLS session and read the relay protocol (who talks to whom, discovery messages, WireGuard handshakes; the WireGuard payload inside stays encrypted). The relay's certificate is now checked against the same CA bundle and the DERP node's name, with the two DERPMap knobs the official client honours: `CertName` (check against this name instead of `HostName`) and `InsecureForTests` (verification off for that node). Device-tested with the relay's name pointed at a self-signed certificate: every attempt is refused (`certificate of derp4i.tailscale.com rejected ... not signed by a trusted CA`), nothing connects, and the real relay connects as before once the name resolves correctly again. A Headscale with its embedded relay behind a self-signed certificate will now be refused the same way the official client refuses it. Found by comparing notes with the TimelyToga and eikopf microlink forks.

### Fixed
- **WireGuard transport and handshake state are checked the way the protocol specifies** (microlink, wireguard-lwip). A data packet's counter is now validated against the anti-replay window right after authentication and before any peer state is updated, keepalives included; the window arithmetic keeps the full 64-bit counter difference (a jump beyond 2^32 used to wrap and let an old counter back in), and a counter at the rejection limit is refused before decryption. The previous and next transport keys now expire on their own clocks (180 s), not only the current one; an unfinished handshake is erased after 540 s together with its cookie state; the session-index allocator stops at the first collision instead of letting a later peer mask it; the per-peer initiation rate limiter measured time backwards and never fired, and it now lets the first initiation after boot through; the receive path no longer requires our own send counter to be below the limit; and a decrypted packet shorter than an IP header is dropped before its header is read. X25519 clears bit 255 of the input coordinate as RFC 7748 requires (the aligned copy was made and then ignored). A malformed node or disco key in a netmap now skips that peer instead of leaving a half-decoded key behind. The WireGuard timestamp floor is persisted on synced boots too, so a boot before time sync no longer starts far below what the peers have already seen. Ported after reading the eikopf and TimelyToga microlink forks against wireguard-go.

### Changed
- **The relay region is the one measured closest, like the official client** (microlink netcheck; the router's `netcheck_override` setting is now on by default, `netcheck_threshold_ms` stays 100). The STUN probe that measures every DERP region used to read the replies only after the whole send sweep: the six-deep UDP mailbox dropped most of a 28-region burst, and the survivors' "latency" was the send order (a 400/450/500 ms staircase in the diagnostics, London picked for a Hungarian node), which is why the selection had been switched off. Replies are now read while probing, two samples per region with the lower one kept (WiFi modem-sleep adds up to 100 ms of jitter to a single sample), and the probe ends as soon as every region has answered: about 2 s instead of 17, so the tailnet comes up 10 s sooner after boot. The decision is sticky: the region changes only when the measured one beats the *current* one by the threshold, so two close regions no longer alternate from netmap to netmap. Measured on the reference router: all 28 regions answer, Frankfurt 19–21 ms, Nuremberg 21, Amsterdam 29; with the default region forced to New York the measurement moves home back to Frankfurt. The diagnostics now list all 28 regions instead of 16.
- **WireGuard packets go only to an address DISCO has confirmed, or over the relay** (microlink). A new peer's WireGuard endpoint used to be seeded with the first endpoint in the netmap, an address nobody had verified: a peer's LAN or container address, or a port its NAT no longer maps. The endpoint now stays empty, which routes to the relay, until a direct DISCO reply sets it; that confirmed address is also what a stale-session reset falls back to. The netmap endpoints are still probed by DISCO. This is how the official client behaves.

## [0.1.33] — 2026-10-13

One setting. The WiFi modem-sleep that the ESP-IDF enables by default can now be switched off on the System card for routers where latency matters more than current draw; the default stays on, so nothing changes on upgrade. Device-tested before tagging on the WiFi-only reference router: manual OTA; the switch off and on with a reboot in between (setting persists, LAN ping average drops from about 50 ms to under 10 ms and comes back); the web endpoints; an official client using the router as exit node; peers direct.

### Added
- **WiFi power save switch** (System card, on by default = unchanged behaviour). With modem sleep on, traffic sent to the router waits for the uplink AP's next beacon; the reference router answers a LAN ping in 1–135 ms (average about 50) with it on and in 1–35 ms (average about 8) with it off, with the same shift on tunnel round trips and no change in throughput. Off draws more current, so it is a choice.

## [0.1.32] — 2026-10-12

Fixes, one of them a throughput fix. Logging sat on the WireGuard data path: with the console at INFO it capped the tunnel at about 0.9 Mbit/s (which 0.1.31's notes reported as the bench figure), and a 10-second state dump at WARN stalled the WireGuard task for a third of a second on every build. A `0.0.0.0/0` typed into the additional routes — the pre-0.1.31 way to offer an exit node — now counts as the exit-node switch, so such a router keeps its DNS service and NAT after upgrading (#18). Two microlink guards found in the ESPHome port. Device-tested before tagging on the WiFi-only reference router: manual OTA; an official client (Tailscale 1.102 on Linux) using the router as exit node downloads 5 MB in 8.5 s (4.9 Mbit/s, 5.7 on four connections; 0.87 before); using an exit node with LAN bypass from an AP client; the web endpoints; peers direct.

### Fixed
- **Tunnel throughput: logging no longer sits on the WireGuard data path** (microlink). Two per-packet INFO lines (one per received packet in the WireGuard task, one per sent packet in the TCP/IP thread) went out through the console sink, synchronously, on a 115200-baud UART; with the console level at INFO every packet paid about 12 ms for its line while the processor sat idle, a ceiling of about 150 packets/s — the "about 0.9 Mbit/s whatever the number of connections" of the 0.1.31 notes was this, on a bench whose console had been left at INFO. Both lines are debug-only now. Independently of the console level, a 10-second WireGuard state dump at WARN held the WireGuard task for 300–450 ms each time it ran (3.5 KB of text for 14 peers), long enough for the 32-deep receive queue to overflow under a download; the dump is INFO now and still available through an INFO-level sink. Measured on the reference router with an official client downloading through it as exit node: 0.87 → 5.1 Mbit/s on one stream, 6.2 on four.
- **A default route typed in by hand now brings the exit-node DNS service with it** (#18, reported by [@5queezer](https://github.com/5queezer)). Before 0.1.31 the way to offer an exit node was to add `0.0.0.0/0` to the additional routes. A router configured like that kept offering the exit node after upgrading, but the DNS service and the automatic NAT hung on the new switch, so clients reached addresses and resolved nothing until the switch was found and the router restarted. A hand-listed `0.0.0.0/0` now counts as the switch being on.
- An out-of-memory start of the Tailscale instance no longer ends in an assert and a reboot, and a stop request arriving while the instance waits for its relay connection is noticed at once instead of after the 15 s wait (microlink; both found in the ESPHome port, neither reproducible on the reference router).

### Changed
- Exit-node throughput is described with the numbers above instead of 0.1.31's "about 1 Mbit/s": roughly 5–6 Mbit/s on the reference bench over a direct path, a contributor's 6.3 Mbit/s with a phone, less when relayed or when the WiFi link is poor. The documentation also says what the console log level costs: INFO on the console formats every line synchronously on the UART, so leave it at WARN unless you are reading the log.

## [0.1.31] — 2026-10-05

A new mode and a memory fix. The router can now offer its own uplink as an exit node to tailnet devices, with the DNS service official Tailscale clients expect (#18; the DNS service and the microlink change behind it are by @5queezer). And traffic through an exit node no longer drains internal RAM. Device-tested before tagging on the WiFi-only reference router with an official client (Tailscale 1.102 on Linux) using it as exit node: the client selects the router, leaves through its uplink address, resolves names and loads sites by name; 5 MB in about 45 s (roughly 0.9 Mbit/s); 80 name lookups four at a time with the admin UI still answering within a fifth of a second; the DNS service refuses callers from the uplink side and its port is closed when the mode is off. Regression: web endpoints, using an exit node with LAN bypass, a reconnect right after boot (heap back to normal), peers direct.

### Added
- **The router can offer itself as an exit node** (#18). One switch on the Tailscale page, off by default: it advertises the default routes, masquerades the clients' traffic behind the uplink address, and runs the DNS service official Tailscale clients expect from an exit node — without that last part a client could reach addresses but not resolve names, which is what #18 reported. The DNS service and the microlink change that advertises it are by [@5queezer](https://github.com/5queezer) (#16, microlink #3); the switch, the automatic NAT and the mutual exclusion with *using* an exit node follow the approach of [@Mattboxx](https://github.com/Mattboxx)'s fork. Changes on top of #16: the DNS service has its own small HTTP server on its own port and runs only in this mode (the admin web server handles one request at a time, so sharing it would stall the UI under a browsing client); lookups use UDP with TCP only for truncated answers; a resolver in 100.64.0.0/10 is no longer rejected (legitimate since the CGNAT-uplink fix in 0.1.30). IPv4 only. Measured with an official client (Tailscale 1.102 on Linux) on a direct path: 5 MB in 45 s, about 0.9 Mbit/s; name lookups 0.12–0.25 s; free internal RAM 2 KB lower while the mode is on.

### Fixed
- **Internal RAM no longer collapses while traffic flows through an exit node** (microlink). With an exit node selected, a download by an AP client pushed free internal RAM from about 38 KB down to 4.5–5.5 KB — the pool the WiFi driver's buffers come from — and it only recovered when the transfer ended. Packets arriving from the tunnel were copied into internal RAM before being queued for the WireGuard task, and under load the 32-deep queue held up to ~45 KB of them. The copies now come from PSRAM, as the relay path's already did. Measured on the reference router during a 5 MB download through an exit node: minimum free internal RAM 38.2 KB instead of 4.5–5.5 KB, same download time.

## [0.1.30] — 2026-10-05

Three fixes: a memory leak that hit any reconnect arriving shortly after a connect, uplinks that live in the CGNAT range (#17, reported by @5queezer), and a race between the route supervisor and a reconnect (#14, contributed by @gszigethy). Device-tested before tagging on the WiFi-only reference router: manual OTA; a reconnect requested right after the tunnel came up, twice, with the heap back at its normal level each time; the web endpoints and the favicon; the route table and an AP client's traffic with the exit node off and with exit node plus LAN bypass on; six peers direct. The CGNAT case was measured with the router's own AP moved into 100.64.4.0/24; a real CGNAT uplink was not available.

### Fixed
- **An uplink in the CGNAT range no longer has its own traffic captured by the tunnel** (#17, reported by [@5queezer](https://github.com/5queezer)). The route hook sent every destination in 100.64.0.0/10 into the WireGuard tunnel. Starlink, many LTE/5G routers and some ISPs put the uplink itself in that range or hand out a resolver from it; the router's DNS queries then went into the tunnel, the control plane and the relays stopped resolving, and the node dropped off the tailnet with a perfectly working uplink. A CGNAT destination that is not a tailnet peer now leaves through the real interface when it is on-link there, is one of the resolvers in use, or is the uplink's DHCP server. Tailnet peers still go to the tunnel even when the uplink's prefix covers them: the WireGuard interface knows each peer as a host route and is asked first. `/api/tools/route` explains the decision the same way. Measured on the reference router with its own AP moved into 100.64.4.0/24: before, the router could not reach its own AP client (ping 100% loss, port-map dead); after, ping, port-map, the client's internet access and DNS, and client-to-tailnet traffic all work, and tailnet peers are still routed to the tunnel.
- **A reconnect shortly after a connect leaked the whole Tailscale instance** (microlink). When a reconnect arrived within about half a minute of the previous connect — a WiFi flap soon after boot is enough — the old instance was never freed: about 650 KB of PSRAM and 7 KB of internal RAM gone until the next reboot, each time. Right after the first netmap the coordination task measures the relay regions (28 lookups and probes, up to 25 s) and did not notice a stop request while doing so; the stop gave up after 15 s and the instance was then left alone on purpose rather than freed under a running task. The measurement now stops within a quarter of a second, and an instance whose tasks have all exited by the time it is destroyed is freed after all. Measured on the reference router: heap back at its normal level after such a reconnect, and the tunnel returns 24 s sooner.
- **The route supervisor no longer works on a Tailscale instance that is being torn down.** Every two seconds it pins the tunnel's output, picks the default route and reads the peers' routes through pointers that a reconnect could free underneath it; the lifecycle lock so far only kept connect and disconnect apart. The supervisor now takes the same lock without waiting and skips a pass while a reconnect is running. Its interface lookup, default-route switch and accepted-routes update now run in the TCP/IP thread — the default-route switch used a core lock that is compiled out in this build, so it was not synchronised at all. Contributed by [@gszigethy](https://github.com/gszigethy) (#14).

## [0.1.29] — 2026-10-02

Four small hardening fixes, two of them contributed by @gszigethy (#12, #13). Device-tested before tagging on the WiFi-only reference router: manual OTA; the favicon served without a session and every one of the 48 web endpoints registered; the same 20 route lookups before and after with the exit node off and with exit node plus LAN bypass on; an AP client reaching the gateway, the uplink LAN, a tailnet peer and the internet in both modes; SNMP on and off; six peers direct. The CGNAT-uplink case itself could not be reproduced on the bench (no such uplink here), so that fix rests on the code and on unchanged behaviour on an ordinary uplink.

### Fixed
- **Web endpoints can no longer vanish silently.** The HTTP server's handler table was sized for exactly the 58 endpoints registered, and the result of each registration was ignored, so the next endpoint added would simply have answered 404 with nothing in the log. Registrations are now checked and logged, and the table has headroom (72).
- **No more `/favicon.ico` 404s.** Every open browser tab produced a 404 and a "URI not found" warning in the device log. The web UI now carries its icon inline, and `/favicon.ico` serves the same icon (no login needed) for clients that ask anyway. Both ideas from [@gszigethy](https://github.com/gszigethy)'s fork.
- **An uplink with a CGNAT address is no longer mistaken for the tunnel.** The route hook recognised the WireGuard interface by its 100.64.0.0/10 address, but an uplink can hold an address from that range too (Starlink, many LTE/5G routers, some ISPs). Until the tunnel had its own address — at boot and on every reconnect — the uplink itself was taken for the tunnel, so the exit-node supervisor could point the default route at it, and its subnet stayed excluded from the LAN bypass afterwards. The tunnel is now identified by its interface name (`wg`), as the MTU code and the SNMP agent already did. Contributed by [@gszigethy](https://github.com/gszigethy) (#13).
- **LAN bypass no longer routes into an interface that is down.** With an exit node and LAN bypass on, the route hook returned the first interface whose prefix contained the destination without checking that it was up, so an interface that had lost its link but still held its address silently swallowed traffic to its old subnet. It now skips interfaces that are not up and link-up; `/api/tools/route` mirrors the same check. Contributed by [@gszigethy](https://github.com/gszigethy) (#12).

## [0.1.28] — 2026-10-01

A read-only SNMP agent, contributed by @gszigethy (#11). Off by default, and it costs no internal RAM until it is switched on. Device-tested before tagging on the WiFi-only reference router: manual OTA, full walk (82 objects) over v2c and v1, wrong and empty communities ignored, malformed and oversized datagrams survived, interface counters checked against real traffic, three tunnel reconnects with the agent running, repeated rapid enable/disable, settings kept across a reboot, internal heap back to the never-enabled level after disable (about 4.7 KB lower while enabled), six peers direct, an AP client through the router.

### Fixed
- SNMP now identifies the WireGuard `wg` netif by name, preventing a CGNAT-addressed WiFi or Ethernet uplink from being hooked as both itself and `ts0`. The router's ACL hooks install before SNMP hooks, and disabling SNMP restores its netif pointers.
- A stored empty SNMP community disables the listener at boot until a valid community is saved. SNMP settings now use one NVS blob, with legacy keys read for migration; a failed save leaves the live agent unchanged.
- The SNMP settings endpoint accepts the full four-field form, validates the 255-byte field limit, and the BER varbind buffer can encode every accepted system string.
- The SNMP task leaves its receive loop as soon as a disable has taken its socket away, instead of going back to `recvfrom()` on a closed descriptor whose number lwIP may already have given to another socket.
- The radio debug endpoint rejects malformed BSSIDs and octets outside the MAC address format instead of truncating them or reporting a false success.

### Added
- **Read-only SNMPv1/v2c agent**, off by default, configured from a card in the System tab (`GET`/`POST /api/snmp`). One FreeRTOS task on a BSD socket bound to `0.0.0.0:161` with its own BER codec — not lwIP's agent, which cannot be enabled in ESP-IDF 5.5.3 (`CONFIG_LWIP_SNMP` is not a Kconfig symbol, so setting it in `sdkconfig.defaults` is silently ignored). GET and GETNEXT only; there is no SET, so nothing can be changed over SNMP. Everything lands on standard MIBs so LibreNMS/Zabbix/Observium discover it with no custom MIB file: MIB-II system and interfaces, HOST-RESOURCES-MIB for per-core CPU load, memory and task count, and ENTITY-SENSOR-MIB for the die temperature. Traffic counters cover all three interfaces including the Tailscale tunnel, collected by wrapping the netif function pointers because lwIP's own `mib2_counters` are compiled out without `LWIP_SNMP`. Interfaces are resolved at runtime through `esp_netif` ifkeys, so a board with no Ethernet reports `ifOperStatus down` on `eth0` and works unchanged. One private OID remains — `1.3.6.1.4.1.99999.1.1.4.0` (`heapMinFreeBytes`), the only reading with no standard home.

### Changed
- `CONFIG_LWIP_MAX_SOCKETS` 24 → 26 (+1 for the SNMP UDP socket, +1 headroom). Existing build trees keep their generated `sdkconfig.esp32-s3`; copy this setting there or run a clean reconfigure after updating.
- The web UI's CPU-temperature sampler reads through `snmp_agent_chip_temp_c()` instead of installing its own sensor handle. The chip has one thermal sensor and `temperature_sensor_install()` refuses a second owner, so with the agent claiming it at boot a second lazy-install would have failed and returned −999 forever.

## [0.1.27] — 2026-09-16

The router stops rebooting on uplink channel changes, and a tidy-up inside microlink. Device-tested before tagging: manual OTA, a forced roam of the uplink from channel 11 to channel 1 and back with the AP client watched from its own side (no reboot, client stayed associated, tunnel back within half a minute, heap flat across six roams), six peers direct, an AP client through the router.

### Fixed
- **The router no longer reboots when its uplink changes channel.** The old "ch-realign" logic rebooted on any mismatch between the softAP's configured channel and the channel the STA had just connected on, on the assumption that a single radio would otherwise time-share and collapse throughput. Measured on the reference router with a forced roam from a channel-11 to a channel-1 uplink: the WiFi driver moves the softAP to the STA's channel by itself, the AP client stayed associated with its address, the only gap was ~5 s of uplink DHCP, and throughput was unchanged. Behind an uplink that hops channels (band steering, auto-channel) the reboot fired on every hop — 27 times in six days on one device in the telemetry — dropping every AP client and the tunnel for 30–40 s each time, for nothing. Now: the learned channel is still saved so the next boot starts aligned, a warning is logged, and `/api/status` reports the channel the radio is actually on (`ap.channel`; the boot value is `ap.cfg_channel`). Re-applying the AP config live was measured too and is not an option: the netif restart clears NAPT and the ACL hooks, so AP clients lose the internet until a reboot.

### Changed
- **One Hostinfo builder** (microlink, internal). The four messages that carry a Hostinfo — RegisterRequest, the initial MapRequest, the long-poll MapRequest, the endpoint update — built it from four hand-copied blocks, which is how `IPNVersion` ended up in only two of them (fixed by hand in 0.5.10 / 0.1.23). They now share one `build_hostinfo()` and cannot drift. No change on the wire for the three map-family messages; the RegisterRequest's Hostinfo only has its keys in the same order as the others and carries the NAT flag when STUN already ran. Verified: admin API hostname / OS / routes unchanged, client version round trip and endpoint updates on both reference devices.

## [0.1.26] — 2026-09-10

One fix: the residual per-reconnect PSRAM leak left after 0.1.25. Device-tested before tagging: manual OTA, five bursts of three connect requests and three single reconnects with no reset and a flat heap, six peers direct, an AP client through the router, the exit node via a relay and back.

### Fixed
- **Every reconnect still leaked ~15 KB of PSRAM** (microlink). After the 650 KB fix each stop/start cycle lost a further 14.6–15.2 KB: the lwIP WireGuard device (`struct wireguard_device`, 14 664 bytes on this build — every peer's keypairs and handshake state) was never freed. `wireguardif_shutdown()` only cancels its timer, and the teardown freed the 260-byte netif around the device and nothing else. The device is now released on stop, key material zeroed first, and packets or peer updates still queued when the instance is destroyed are freed with it. Seven reconnects on the reference router: −656 B net (−94 B per cycle, noise), previously −14.6 KB each.

## [0.1.25] — 2026-09-10

A robustness release: three fixes ported from a community fork, and a microlink teardown bug they helped surface. Device-tested before tagging: manual OTA, five bursts of three connect requests and three single reconnects with no reset and a steady heap, six peers direct, an AP client through the router, the exit node via a relay and back.

Three fixes ported from [@gszigethy](https://github.com/gszigethy)'s fork ([gszigethy/esp32-tailscale-subnet-router](https://github.com/gszigethy/esp32-tailscale-subnet-router), commits `82aa72b`, `3919040`, `d1f81a6`), found while reviewing his Ethernet-uplink work; the Ethernet parts stay in the fork until there is hardware here to test them on.

### Fixed
- **Two Tailscale connect tasks could tear down and rebuild the same instance at once.** The connect task is spawned from the STA got-IP handler with nothing serialising it, so a WiFi flap inside the up-to-30 s SNTP wait started a second one; both end in `tailscale_connect()`, which destroys and re-creates the microlink instance — one destroying the handle the other was initialising through (use-after-free), or two instances with the first one's tasks and sockets leaked. A lifecycle mutex now makes connect and disconnect mutually exclusive, and redundant requests collapse to "one in flight, one queued". Reproduced and verified here with a deliberate burst of three connect requests (new test hook `POST /api/debug/ts-reconnect {"burst": N}`).
- **A reconnect could crash the device, and every reconnect leaked ~650 KB of PSRAM** (microlink). Reproduced with the new burst hook: `microlink_stop()` slept a fixed 3 s and then `microlink_destroy()` freed the instance under a coord task still inside the map long-poll (PANIC in `poll_map_update`); and `destroy` never released the long-poll accumulators nor the DERP TLS state — 5.12 → 4.27 → 3.62 → 2.97 MB free over three clean reconnects, about eight WiFi flaps from an out-of-memory router. Every microlink task now signs off before exiting, `stop` waits for all of them (bounded at 15 s, leaking the instance deliberately if one is stuck), and `destroy` frees the buffers and the TLS state. Five bursts of three and three single reconnects on the reference router: no reset, heap steady.
- **Long Cookie headers logged the operator out.** The session lookup read the header into 160 bytes and treated truncation as an error, so a browser that also held a couple of unrelated cookies for the same origin (reverse proxy, shared hostname) was silently unauthenticated. Now 512 bytes, truncation tolerated, and the token comparison is bounded to the cookie value and constant-time.

### Changed
- `ap_connect` / `connect_count` are `volatile`: written by WiFi event handlers, read from the web server and spin-waited on by the telemetry sender; it only worked because `vTaskDelay()` is opaque to the compiler.

## [0.1.24] — 2026-09-10

A subnet router that advertises its subnet out of the box, and a build-reproducibility fix. Device-tested before tagging: manual OTA, the route switch off and on with the advertised set read back from the admin API, six peers direct, an AP client through the router.

### Changed
- **The AP subnet is advertised by default.** A subnet router's reason to exist is its AP subnet, but the route list only ever held what the operator typed in — the UI merely *offered* the AP CIDR — so a freshly flashed device announced nothing until someone filled the field (the reference router itself had run that way for months, found while checking the renewed admin-API token). New *Advertise the AP subnet* switch on the Tailscale card, on by default: the AP CIDR is announced as a subnet route, computed live from the AP settings (changing the AP address needs no route edit any more), and the free-text list becomes *additional* routes. Advertising on its own moves no traffic — peers use the route only after it is approved in the admin console. Turn the switch off to announce only the listed routes.

### Build
- **`sdkconfig.defaults` now pins `CONFIG_LWIP_MAX_ACTIVE_TCP=24` and `CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS=4`.** Every release since 0.1.17 was built from a local sdkconfig that carried these two values; the tracked defaults never had them, so a fresh clone would have compiled IDF's 16 active PCBs and a derived out-of-order limit — a different firmware from the one measured on the reference router. Pinned with the rationale next to them; nothing changes for the published binaries.

## [0.1.23] — 2026-09-10

One microlink fix, found while checking the renewed admin-API token: the *Client version* setting added in 0.1.20 did not actually stick. Device-tested before tagging: manual OTA, the version visible in the admin console with the setting on and gone again with it cleared, six peers direct.

### Fixed
- **The admin console lost the client version after every reconnect.** `Hostinfo.IPNVersion` was only put into two of the four Hostinfo messages microlink sends (register, initial map); the long-poll MapRequest and the endpoint update carried a Hostinfo without it, and the control plane keeps the last Hostinfo it receives — so the value set under *Client version* showed up for a moment after registration and vanished with the first endpoint update, re-arming the console's "Device is too old" gate. All four now carry it.

## [0.1.22] — 2026-09-10

Two fixes from a morning of measuring the reference router: the exit-node download black-hole that had been on the list since the first exit-node tests, and two more places where microlink talked more than the reference client does. Device-tested before tagging: manual OTA, exit node via a peer with eight bulk downloads, an AP client through the router, six peers direct.

### Changed
- **Endpoint updates reach the control plane only when the endpoints changed** (microlink; reference client: `setEndpoints` gates the update with `endpointSetsEqual`). The 23 s re-STUN used to re-send an identical update every time — a fresh HTTP/2 stream for the node and a peer-change patch pushed to every peer on the tailnet — with nothing new in it. Still sent once per (re)connect.
- **One PONG per PING, back to where it came from** (microlink; reference client: `handlePingLocked`). The fan-out — the source, every LAN endpoint of the peer, plus always a copy via DERP — cost the pinger an unmatched PONG per extra copy and a DERP round trip per PING for nothing. DERP is used only when the direct send itself fails.

### Fixed
- **Exit-node bulk downloads no longer black-hole.** With an exit node on a direct UDP path the automatic tunnel MTU was 1420, so AP clients were MSS-clamped to 1380 and servers sent 1368-byte segments — which the exit node cannot forward into its own tunnel (every Tailscale peer's tun device is 1280). The exit node answered with ICMP "fragmentation needed"; servers that honour it recovered, servers that ignore it retransmitted the same oversized segment until the client gave up: measured through the reference router, one 5 MB download in four never delivered a byte in 90 s, deterministically per server. Auto MTU is now 1280 unconditionally (the Tailscale tunnel MTU, direct or relayed alike), so the MSS clamp is 1240 and nothing on the return path ever needs fragmenting. The *Fixed* MTU mode is unchanged.

## [0.1.21] — 2026-09-10

microlink brought up to the esphome-tailscale line again ([esphome-tailscale#46](https://github.com/Csontikka/esphome-tailscale/issues/46), the protocol direction): the DISCO manager backs off the way `tailscaled` does, the per-packet crypto cost is gone, and a dual-homed peer no longer re-handshakes every 3 s. Device-tested on the reference router before tagging: manual OTA, exit node via a peer, an AP client through the router, six peers direct in every phase, and the night's soak on this code.

### Changed
- **DISCO probing backs off the way `tailscaled` does.** A CallMeMaybe is no longer answered with a CallMeMaybe — the reference client never does that; the echo kept two microlink nodes without a WireGuard session bouncing CallMeMaybe → ping burst → CallMeMaybe indefinitely, the storm behind esphome-tailscale#46. The 3 s heartbeat runs only behind a live WireGuard session (a session-less peer is re-probed once a minute); peers the netmap marks offline get neither the 15 s upgrade probe nor the 30 s DERP handshake retry; CallMeMaybe-triggered bursts are spaced at least 2.5 s apart per peer. On this router (13 peers, 8 of them offline) the probes to offline peers alone had kept every 1 s manager tick above its 30 ms `SLOW` mark.
- **One X25519 per peer, not per DISCO packet.** Every DISCO ping, pong and CallMeMaybe — sent or received — recomputed the NaCl box shared secret, ~16 ms each on an ESP32-S3. It is now derived once per peer and cached (reference `discoInfo.sharedKey`), and packets from an unknown disco key are dropped before any crypto. `disco_periodic_probes SLOW` warnings on the reference router: 46–62 per minute → 0.

### Fixed
- **A dual-homed peer no longer forces a WireGuard handshake every 3 s.** A peer reachable both on its LAN address and through a NAT port-forward had DISCO's best path on one address while its WireGuard packets arrived from the other; wireguardif roamed the endpoint back on every reply, the next heartbeat "switched" it again and, with no recent data, forced a handshake — one per 3 s, indefinitely (13 switches per 45 s measured with the console at INFO). The best is now kept while it answered within the last 6.5 s (`trustUDPAddrDuration`), and an endpoint change never forces a handshake: WireGuard authenticates by key and roams by design. After the fix: 0 switches, only the normal 120 s rekeys remain.

## [0.1.20] — 2026-09-10

microlink brought up to the esphome-tailscale line (four ports plus this
week's fixes), the standalone firmware's own diagnostics tightened, and a
long-standing exit-node foot-gun closed. Device-tested on the reference
router before tagging: manual OTA, an AP client through the router, exit
node via a peer, and a same-window A/B against 0.1.19.

### Added
- **Client version (`Hostinfo.IPNVersion`)** — new *Client version* field on the Tailscale card (NVS `ts_ipn_ver`, API `settings.ipn_version`). The Tailscale admin console gates some device operations on the reported client version and shows "Device is too old" when it is empty; set e.g. `1.98.9` to clear that (the `version.Long()` hash suffix is appended automatically). Empty by default — a public client should not claim a version it is not. Port of esphome-tailscale#39 by @timmills.
- **Netmap-buffer allocation failures are explicit.** All four control-plane allocation sites log the requested size against free PSRAM/internal memory and the largest free block instead of failing silently into "MapRequest failed, will retry" (found via esphome-tailscale#45 on a 2 MB-PSRAM board).
- **One-line DISCO summary** every 10 s while inbound discovery traffic flows (`DISCO: N packets in 10 s, M iterations budget-capped`), replacing per-packet chatter.

### Changed
- **The DISCO/WireGuard manager budgets its work per iteration** (8 DISCO / 40 ms; each WireGuard drain 64 packets / 30 ms in its own window) and always reaches its 10 ms sleep, so a peer that keeps probing can no longer monopolise the core. Per-packet DISCO lines moved to DEBUG; `DISCO PONG unmatched` / `probe table full` rate-limited to one line per 10 s. In the same-window A/B under a live DISCO loop this gave a 3× better on-device download and half the AP-client latency versus 0.1.19 (esphome-tailscale#46).
- **`/key` sends the real capability version** (`ML_CTRL_PROTOCOL_VER`, 131) instead of a hardcoded 88. Headscale ≥ 0.29 rejects 88 as an unsupported client at the very first step; SaaS accepted both.

### Fixed
- **Refused registrations now say why** — `RegisterResponse.Error`, `NodeKeyExpired` and `AuthURL` are acted on like the reference client does; `User.ID`/`DisplayName` are display-only (auth-key and tag-owned nodes legitimately have no user). Port of esphome-tailscale#38 by @timmills.
- **Peers removed by the control plane disappear immediately** — `PeersRemoved` carries NodeIDs; the handler expected nodekey strings, so a deleted node lingered (probed, DISCO-pinged) until the next full netmap. Port of esphome-tailscale#42.
- **Selecting an exit node no longer black-holes AP clients until the next restart.** Saving `exit_node_ip` flipped the live default route to the tunnel within seconds, while microlink only learns the exit node when it (re)starts — so every AP client lost the internet until the operator restarted (measured on 0.1.19: public IP unreachable, a 5 MB download stuck at 0 bytes for 90 s). The save now persists the choice only, as its `restart_required` response always implied; *Settings* shows the saved value (plus `exit_node_restart_pending`), *Status* the live one, and the route follows on restart.
- **Stale crash signatures are no longer re-sent.** A BROWNOUT or watchdog reset produces no coredump, yet the telemetry gate treated it as a crash and re-sent the *previous* panic's signature from NVS, so the fleet view showed phantom repeat crashes. The signature is now erased on any boot without a fresh coredump — it lives for exactly the one boot after the panic.

## [0.1.19] — 2026-08-15

Stable release. Promotes the 0.1.19-beta1 DERP-liveness work to a stable
build after an eight-day beta bake; **no functional changes versus
0.1.19-beta1** (the only delta is the version string).

Bake evidence: the reference device ran 168 hours without a single reboot
or crash, during which the new control-plane map-stream watchdog caught and
self-healed **eight** silently dead map sessions — roughly one per day, each
one an outage that earlier firmware would have ridden out as a wedged
control plane until someone power-cycled the board. A second device on a
different continent ran the same build with no faults reported.

## [0.1.19-beta1] — 2026-08-07

**Beta pre-release** — DERP relay liveness. Ports the esphome-tailscale
v0.5.5 fix bundle and the HTTP/2 reassembly series into the microlink
submodule (reported and analyzed by timmills in esphome-tailscale#31/#32/#33,
bench-verified there), plus two earlier fixes those trees had and ours
didn't.

### Fixed

- **A dead DERP relay connection now recovers on its own.** Previously 3
  failed connect attempts parked the relay task forever with nothing left to
  re-arm it — the device stayed "connected" while relay-only peers could
  never reach it again. Now: endless exponential backoff (5 s → 60 s cap),
  a 90 s RX-liveness watchdog on a "connected" relay, and every connect
  failure path tears the TLS context down completely (each leaked ~17 KB
  before, eventually killing all later handshakes). (microlink submodule.)
- **ACL revocation reaches the device.** A full `Peers` list in a
  MapResponse is now authoritative — table entries omitted from it are
  swept, and peer removal also drops the NVS boot-cache entry, so revoked
  peers stay gone across reboots instead of resurrecting.
- **Large MapResponses no longer corrupt the long-poll stream.** HTTP/2
  frames that span a read boundary are reassembled instead of dropped
  (a big netmap deterministically desynced the stream parser).
- **Control-plane map-stream watchdog** (silent mapSession death behind a
  live HTTP/2 front end → automatic re-register within ~5 min) and the
  register-after-stream-read ordering fix — catch-up ports of
  esphome-tailscale v0.5.4/v0.5.2 fixes that predate this repo's submodule
  pin.
- `DISCO decrypt failed` now names the claimed sender and arrival path.

### Added

- **Per-cause reconnect counters in telemetry** (`rcs`/`rct`/`rcd`/`rcr`):
  map-stream watchdog fires, coord transport deaths, DERP RX-watchdog
  fires, and failed DERP connect attempts — so the fleet can distinguish
  watchdog saves from ordinary transport flaps (a single combined connect
  count overcounts).

### Known limitation

- The opt-in netcheck home-DERP override (`tailscale_netcheck_override`,
  default OFF) still announces the *configured* region in
  `NetInfo.PreferredDERP` while connecting to the measured one — peers
  would dial the announced region. Leave the override OFF (the default)
  until the announce-before-move rework (esphome-tailscale#36) lands
  upstream and gets ported.

## [0.1.18] — 2026-08-06

Stable release. Promotes the 0.1.18-beta1 changes (end-to-end Headscale
support, netmap via the streaming long-poll, discoverable first-boot AP) to a
stable build after a five-week beta bake with no regressions reported; no
functional changes versus 0.1.18-beta1. Also folds in the GCC 14 build fix
(#10): the false-positive `-Wmaybe-uninitialized` in ESP-IDF's
`esp_driver_i2c` is downgraded to non-fatal for that one component, so fresh
builds succeed on hosts whose toolchain trips it.

## [0.1.18-beta1] — 2026-07-03

### Added

- **Headscale support works end-to-end.** (#7) The login-server field now
  accepts `host`, `host:port`, `http://host[:port]` and `https://host[:port]`
  (TLS via the ESP-IDF public-CA bundle — Let's Encrypt works, self-signed
  does not), and the device fetches the control plane's Noise public key from
  `/key?v=88` instead of assuming the hosted-Tailscale key, so the ts2021
  machine-key handshake succeeds against Headscale. Validated live against
  Headscale v0.28.0 over both plain HTTP (`http://host:8080`) and HTTPS
  behind a Let's Encrypt proxy; the hosted-Tailscale path re-validated over
  both plain TCP and `https://controlplane.tailscale.com`. (microlink
  submodule; ports esphome-tailscale `5ecc5ee` + `9be7d81`.)

### Fixed

- **Netmap arrives via the streaming long-poll (Headscale ≥ 0.26).**
  Headscale only delivers the full netmap on a streaming map request — the
  old one-shot fetch got an empty response and reconnect-looped ("Empty
  MapResponse"). The initial netmap is now consumed from the long-poll
  stream; the hosted-Tailscale flow is unchanged.
- **First-boot AP is discoverable.** (#9) Default SSID renamed `myssid` →
  `ESP32-TSR-Setup`, the README now documents the default credentials and
  `http://192.168.4.1`, and boot prints the AP name + web-UI URL on serial
  at the default log level.

## [0.1.17] — 2026-06-11

Stable release. Promotes the 0.1.16 fixes (exit-node TAI64N handshake timestamps,
DNS-relay task-stack hardening, OTA beta-channel JSON buffer) to a stable build;
no functional changes versus 0.1.16.

## [0.1.16] — 2026-06-11

This release folds in the fixes that had only been serial-flashed since 0.1.12
(0.1.13–0.1.15 were test builds, never published).

### Fixed

- **Exit node now establishes itself reliably (WireGuard handshake timestamps).**
  The handshake's TAI64N timestamp is now sampled from the SNTP wall clock on every
  emit, instead of a per-boot counter that could fall behind the value a peer had
  already stored and get every initiation silently dropped as a replay. The ESP now
  brings up an exit-node tunnel on its own and self-heals across reboots, so AP
  clients keep their internet through the exit node. (microlink submodule.)
- **DNS relay no longer crash-loops at boot under verbose logging.** The relay
  listener/worker task stacks were enlarged (to 8 KB) so enabling INFO-level SD
  recording at boot can no longer overflow them into a panic loop.
- **Firmware-update check on the beta channel no longer fails to parse.** The
  `/releases` JSON the beta channel scans had grown past the 32 KB download buffer
  and was being truncated, so "Check now" reported `parse failed (no firmware.bin
  asset?)` even though every release ships the asset. The buffer is now 128 KB.

## [0.1.9] — 2026-06-04

### Added

- **Source-NAT advertised routes** — an opt-in toggle (Tailscale settings, off by
  default) that masquerades tunnel→LAN forwarded traffic to this device's uplink
  IP, the way Tailscale's `--snat-subnet-routes` does. With it on, advertising the
  uplink subnet makes that LAN reachable from the tailnet out of the box (the
  upstream router no longer needs a route back to the tailnet). Enabling it offers
  to add the live uplink subnet to the advertised routes.
- **Subnet prefix in the Status cards** — the Uplink and Access Point cards now
  show the address with its CIDR prefix (e.g. `192.168.4.1/24`, `192.168.32.1/24`).
- **Factory-reset dialog recommends a backup** — the confirmation now highlights
  that you should download an encrypted config backup first, with a one-click
  "Back up first" link into the backup flow.
- **Project logo in the header** — the web UI nav brand icon now uses an inline
  chip + WiFi mark (crisp vector, stays sharp at small sizes) instead of the
  generic placeholder icon.
- **Mascot in the Support card** — a small hand-drawn mascot next to the
  "Buy me a coffee" button, centred with it.

### Changed

- **OTA version compare is pre-release-aware** — the updater now follows SemVer
  pre-release precedence (`0.1.9-beta1 < 0.1.9-beta2 < … < 0.1.9`), so a device on
  one beta is offered the next beta and the final stable release supersedes every
  beta of that version. Beta builds carry the pre-release tag in their version
  string. Previously the suffix was ignored, so successive betas of the same
  `x.y.z` were never offered.

## [0.1.8] — 2026-06-03

### Added

- **OTA beta channel** — an opt-in toggle (System → Firmware update) that makes
  the updater also offer GitHub **pre-releases** (highest semver wins), so test
  devices can pull beta builds before they go stable. Off by default, so
  production devices keep tracking only stable releases (`/releases/latest`).
  Promote a beta by publishing it as a full (non-pre-release) release.

## [0.1.7] — 2026-06-03

Reliability-focused early-access update: over-the-air updates are now
dependable, crash reports are actionable, and the Tailscale client (microlink)
is consolidated. No breaking changes — settings and tailnet identity are
preserved across the update.

### Fixed

- **OTA updates are now durable** — the running image marks itself valid after a
  healthy boot, so the bootloader rollback no longer reverts a fresh update on
  the next reboot.
- **OTA downloads from GitHub Releases succeed** — the updater's HTTP buffer was
  too small to hold the release-asset redirect header (it failed with
  `ESP_FAIL`).
- **A failed OTA no longer crashes the device** — the install path used to panic
  and reboot on any download error (risking a loop with auto-install enabled); it
  now surfaces the error and keeps running.
- **Crash signatures are debuggable** — panic reports captured only the generic
  `abort()` frames; they now record the backtrace through to the real fault
  (Diagnostics → Reset history, and telemetry).

### Changed

- **AP channel is read-only**, auto-following the uplink channel (single radio).
  Removed the non-functional manual channel control and the dead "Disable web
  interface" placeholder.
- **microlink** consolidated onto a single maintained line.
- **Telemetry hardened** — the anonymous device hash now carries an integrity
  check so the collector can drop spoofed/garbage events; the collector keeps
  only coarse country/region and never stores a raw IP.

### Known limitations

- **Headscale does not currently work** — the ts2021 control-plane Noise
  handshake fails (tracked in
  [#7](https://github.com/Csontikka/esp32-tailscale-subnet-router/issues/7));
  supersedes the "untested" note in 0.1.0. Hosted Tailscale is unaffected.
- Carried over from 0.1.0: single 2.4 GHz radio (channel realign after a roam),
  MCU-class throughput, tailnet lock unsupported.

## [0.1.0] — 2026-05-31

First public early-access release. The firmware turns one ESP32-S3 into
a WiFi NAT router and a Tailscale subnet router, configured entirely
from a built-in web UI.

### Added

- **Dual role**: simultaneous WiFi STA uplink + AP (NAPT, DHCP, DNS
  forwarder) + Tailscale subnet router.
- **Tailscale stack** via [microlink](https://github.com/Csontikka/microlink):
  DISCO discovery, direct paths with DERP relay fallback, NAT traversal,
  exit-node client and gateway, DERP-aware automatic MTU.
- **Exit-node aware routing** with fail-closed behaviour, and DERP
  re-handshake on the WireGuard data plane so an exit-node session
  survives a direct↔DERP transition.
- **ACL firewall**: four hook points (Internet↔ESP, Clients↔ESP),
  first-match-wins rules by protocol / CIDR / port / action, per-rule
  hit counters.
- **DNS forwarder** for AP clients with a PSRAM-backed response cache,
  worker pool, and cache stats.
- **Diagnostics**: on-device ping, traceroute, route-explain, a 1 MB
  download/upload speed test (cancellable), live WiFi scan, and a
  microSD "flight recorder" for control-plane stalls.
- **DHCP**: reservations, live lease table with per-client signal, MAC
  denylist; **port forwarding**.
- **Web UI**: responsive single-page admin served from the device —
  first-run password setup, WiFi join, tailnet enrolment, firewall,
  diagnostics, system.
- **Operations**: encrypted config backup/restore, OTA updates, per-sink
  (console + SD) log levels with an INFO ceiling, pre-crash log capture,
  auto AP-channel realign on STA roam.
- **Anonymous telemetry** (on by default, one-toggle opt-out): daily
  salted one-way device hash + boot/flash counters + reboot/crash cause +
  firmware/chip/uptime; no SSIDs/IPs/MACs/tailnet/peers. Fully inspectable
  in `main/telemetry.c`.
- **Project hardening**: SECURITY policy, CodeQL (C/C++ + Python),
  Dependabot, secret scanning, and a custom Sensitive Data Check.

### Known limitations

- Single 2.4 GHz radio shared by STA and AP (channel realign needed
  after an upstream roam).
- MCU-class throughput (a few Mbit/s through the tunnel).
- **Headscale is untested**; only hosted Tailscale has been validated.
- Tailnet lock is unsupported.

[Unreleased]: https://github.com/Csontikka/esp32-tailscale-subnet-router/compare/v0.1.9...HEAD
[0.1.9]: https://github.com/Csontikka/esp32-tailscale-subnet-router/releases/tag/v0.1.9
[0.1.8]: https://github.com/Csontikka/esp32-tailscale-subnet-router/releases/tag/v0.1.8
[0.1.7]: https://github.com/Csontikka/esp32-tailscale-subnet-router/releases/tag/v0.1.7
[0.1.0]: https://github.com/Csontikka/esp32-tailscale-subnet-router/releases/tag/v0.1.0
