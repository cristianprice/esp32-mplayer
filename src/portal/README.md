# portal: Wi-Fi setup from a phone (captive portal)

Started from the Wi-Fi screen ("Set up from phone", `src/ui/ui_portal.c`). While it runs:

1. Wi-Fi switches from STA to AP+STA and opens the network `mplayer-XXXX` (last two bytes of the soft-AP
   MAC), open, at most 2 clients, address `192.168.4.1`. The mode and AP settings are set with RAM storage,
   so they never reach the driver's NVS copy.
2. The DHCP server hands out the device as DNS server and the page URL as option 114 (RFC 8910).
3. A DNS server on UDP 53 answers every A query with the AP address and every other type with an empty
   NOERROR answer (`dns_build_reply()` in `portal_proto.c`).
4. An `esp_http_server` (4 sockets, LRU purge) serves `/` (network list from a scan made *before* the AP
   came up, typed name for hidden networks, password), `POST /connect`, `/rescan`, and redirects every other
   URL, including the OS probes, to `http://192.168.4.1/` so the phone pops the page up.
5. The submitted network goes to `net_connect()` (same NVS credential store as the keyboard). Success =
   `net_connected() && !net_connecting()`; failure = net gave up (about 5 retries) or 45 s passed.

It closes after success (+8 s), on Cancel/leaving the screen, or after 10 minutes without a client. One
task (`portal_task`) owns start-up, the DNS loop, connecting and teardown; HTTP handlers only set flags.
Everything (AP netif, sockets, HTTP server, scan lists, DNS buffers) is freed on close and Wi-Fi goes back
to STA only.

Files:

- `portal.c/.h`: lifetime, access point, DNS loop, HTTP handlers, the page.
- `portal_proto.c/.h`: pure C helpers (DNS reply, form decoding, HTML escaping), host-tested by
  `tests/portal_proto_test.c`:
  `cc -Wall -Wextra -Werror -Isrc/portal tests/portal_proto_test.c src/portal/portal_proto.c && ./a.out`

Limits: the AP follows the home network's channel once the station joins it, so the phone can drop off
for a moment (the device screen shows the result); passwords cross the open AP unencrypted; WPA2
passphrases only (8-63 characters, or empty for open networks).