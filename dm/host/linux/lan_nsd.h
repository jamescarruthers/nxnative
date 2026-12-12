// Linux / Android compat (dm/host/linux): the DNS-SD half of LAN discovery (dm_lan_peers.h), which a front end supplies. The Apple build advertises and browses its HTTP
// discovery service with Network.framework and dns_sd (Bonjour). Linux has no system DNS-SD client the host can count on (Avahi on a desktop, none in an Android app), and
// Android's own is NsdManager (Java), so lan_discovery_linux.c does everything else (the HTTP endpoint, TXT and answer checks, the roster, DM_LAN_PEERS) and asks a front end
// to register and browse the service with these hooks. With no front end registered, discovery serves its HTTP endpoint but neither advertises nor browses (a [RED] line
// says so), and peers come from DM_LAN_PEERS only.
//
// What goes on the wire, so another implementation interoperates with the Mac and iOS builds (lan_discovery.m):
//   DNS-SD service: type "_http._tcp" (DM_LAN_SERVICE), domain "local.", on the Wi-Fi interface only (IPv4), instance name "nxnative-<nxid>" (Bonjour may append " (2)"
//   on a clash), port: the HTTP endpoint's. TXT keys, every value plain ASCII:
//     nxproto=nxnative-lan   nxver=1   nxid=<16 lowercase hex digits, random per process>   nxtitle=<16 uppercase hex digits: the base game's title ID>
//     nxlcid=<the game's LocalCommunicationIds: 16 uppercase hex digits each, comma separated>   path=/nxnative/lan
//   HTTP: GET /nxnative/lan HTTP/1.1 (Host, Accept: application/json, Connection: close) answered by "HTTP/1.1 200 OK", Content-Type: application/json,
//   Content-Length, Connection: close, and the JSON object {"capabilities":["udp-roster/1"],"instance":<nxid>,"platform":<"Android" | "Linux" | "iOS" | "macOS">,
//   "proto":"nxnative-lan","title":<nxtitle>,"version":1}. Any other request line gets 404 (or 400 when it is not three words) with the body {}.
//   A peer is admitted only after its answer repeats the TXT's protocol, version, instance and title, from an address on the Wi-Fi subnet that is not this device's.
//
// An Android front end maps these hooks onto NsdManager: advertise -> registerService(NsdServiceInfo with the name, "_http._tcp", port and TXT attributes; on Android 14+
// setNetwork to the Wi-Fi network), withdraw -> unregisterService, browse(on) -> discoverServices("_http._tcp", PROTOCOL_DNS_SD) / stopServiceDiscovery; each service found
// is resolved (resolveService, or registerServiceInfoCallback on Android 14+) and handed to dm_lan_nsd_found with its TXT, IPv4 address and port; onServiceLost ->
// dm_lan_nsd_lost. The app needs INTERNET and ACCESS_NETWORK_STATE, CHANGE_WIFI_MULTICAST_STATE with a WifiManager.MulticastLock held while discovery runs (many Wi-Fi drivers
// drop multicast without it), and on Android 16+ the local network permission (NEARBY_WIFI_DEVICES / ACCESS_LOCAL_NETWORK, as the platform requires at that version).
#pragma once
#include <stdint.h>

typedef struct {
    // Register the service: name, the Wi-Fi interface's index, the HTTP port (host order) and count TXT key / value pairs. Called again after a withdraw (a Wi-Fi change)
    void (*advertise)(const char *name, unsigned ifindex, uint16_t port, const char *const *keys, const char *const *values, int count);
    void (*withdraw)(void);
    void (*browse)(unsigned ifindex, int on);   // browse DM_LAN_SERVICE on that interface, or stop
} dm_lan_nsd_t;
// Static or process-lifetime storage; NULL clears. Call before dm_lan_discovery_start, or discovery picks it up at its next interface change
void dm_lan_nsd_register(const dm_lan_nsd_t *nsd);
// Results of the browse, from any thread: a resolved service (name, TXT, IPv4 and port in network byte order), and one that went away
void dm_lan_nsd_found(const char *name, const char *const *keys, const char *const *values, int count, uint32_t ipv4, uint16_t port);
void dm_lan_nsd_lost(const char *name);
