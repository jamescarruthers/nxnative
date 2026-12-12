// Linux / Android LAN peers for DM_NETWORK=lan (dm_lan_peers.h), as lan_discovery.m on Apple: the same roster rules, the same HTTP endpoint and validation, the same TXT,
// the same log lines, so a game here and one on a Mac or iPhone on the same Wi-Fi find each other. What differs:
//   - DNS-SD (advertising and browsing _http._tcp) is a front end's (linux/lan_nsd.h: NsdManager on Android). Without one, a [RED] line says so; the HTTP endpoint still
//     answers, typed addresses (DM_LAN_PEERS) still work, and so does everything that needs no roster: the socket transport's real IPv4 broadcasts and nn::ldn's broadcast
//     scans (hle_net_backend.c, hle_ldn.c) reach a Mac or Switch on the subnet by themselves.
//   - Interfaces: getifaddrs and Linux's names, rescanned when the kernel reports an address or link change (a NETLINK_ROUTE socket), else every LAN_RESCAN_MS. Wi-Fi is an
//     interface with /sys/class/net/<name>/wireless (or, where /sys is closed to the app, a wlan* name); wired are the other LAN interfaces (linux/net_compat.h's names).
//   - No local network privacy prompt to ask for on Linux, so dm_lan_request_access has nothing to do (Android 16+ asks with a runtime permission, the front end's).
//   - The saved launcher.DM_LAN_PEERS is the front end's to put in the environment (there are no CFPreferences): dm_lan_apply_saved_peers rereads the variable.
// One worker thread owns the session: the HTTP listener, the requests it serves, the validations it makes, the interface watch. Public calls take g_lock briefly.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "dm_lan_peers.h"
#include "lan_nsd.h"
#include "net_compat.h"
#if __has_include("game_profile.h")
#include "game_profile.h"   // the game host has a profile (DM_GAME_ID)
#include "hle.h"            // dm_control_read: the game's control data
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    LAN_IF_MAX = 8,
    LAN_LOCAL_MAX = 32,
    LAN_SVC_MAX = 2 * DM_LAN_PEER_CAP,   // matching services tracked at once, as lan_discovery.m
    LAN_OUT_MAX = 4,                     // validations in flight
    LAN_IN_MAX = 8,                      // requests served at once; more are refused
    LAN_REQ_MAX = 2048,                  // request head read by the server
    LAN_RESP_MAX = 4096,                 // response read by the client
    LAN_IO_MS = 3000,                    // one validation, connect to answer; one served request
    LAN_RETRY_MS = 5000,                 // a failed validation waits this long times its failures in a row (at most 6)
    LAN_RECHECK_MS = 15000,              // a validated peer is asked again after this long
    LAN_FAILS = 2,                       // rechecks in a row that fail before a validated peer leaves the roster
    LAN_RESCAN_MS = 10000,               // interface rescan without netlink
    LAN_LCID_MAX = 8,                    // nn::ns::ApplicationControlProperty's u64 LocalCommunicationId[8]
    LAN_NACP_LCID = 0x30b0,              // ... at this offset of control.nacp
};
typedef struct { uint32_t index, addr, mask; int wifi; char name[IF_NAMESIZE]; } lan_if;
typedef struct { lan_if ifs[LAN_IF_MAX]; uint32_t local[LAN_LOCAL_MAX]; uint32_t wifi_index; int nif, nlocal; } lan_routes;
typedef struct {
    char name[64], id[17], title[17];
    uint32_t addr, seen_addr;   // validated address (0 until it answered); the address the browse resolved
    uint16_t port;              // network order
    int fails, fd, phase;       // fd >= 0 while a validation runs: phase 0 connecting, 1 sending, 2 reading
    int64_t due_ms;             // the next validation, or the running one's deadline
    char buf[LAN_RESP_MAX + 1];
    size_t have, sent;
} lan_svc;
typedef struct { int fd; int64_t due; size_t have; char buf[LAN_REQ_MAX]; } lan_in;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_running, g_advertise, g_wake[2] = {-1, -1};
static char g_instance[64], g_id[24], g_title[24], g_lcid_text[LAN_LCID_MAX * 17];
static uint64_t g_lcid[LAN_LCID_MAX];
static int g_nlcid;
static lan_routes g_routes;
static uint32_t g_explicit[DM_LAN_PEER_CAP], g_cached[DM_LAN_PEER_CAP];
static int g_nexplicit, g_ncached, g_logged_peer, g_explicit_said, g_logged_fail;
static char g_explicit_logged[256];
static _Atomic uint64_t g_wifi_config;   // address << 32 | mask, network order; 0 when there is no Wi-Fi
static uint32_t g_wifi_index, g_wifi_addr, g_wifi_mask;
static char g_wifi_name[IF_NAMESIZE];
static int g_listener = -1, g_advertised;
static uint16_t g_port;
static lan_svc g_svc[LAN_SVC_MAX];
static lan_in g_in[LAN_IN_MAX];
static _Atomic(const dm_lan_nsd_t *) g_nsd;
static const dm_lan_nsd_t *g_nsd_used;   // the hooks the session advertised and browsed with

static int lan_wanted(void) { const char *s = getenv("DM_NETWORK"); return s && !strcmp(s, "lan"); }
static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static const char *ip_text(uint32_t addr_be, char *buf) { struct in_addr a = {addr_be}; return inet_ntop(AF_INET, &a, buf, INET_ADDRSTRLEN) ? buf : "?"; }
static int prefix_of(uint32_t mask_be) { return __builtin_popcount(mask_be); }
static void wake(void) { if (g_wake[1] >= 0) { char b = 1; (void)!write(g_wake[1], &b, 1); } }

// ---------- routes: as lan_discovery.m's route_for (with g_lock held) ----------
static unsigned route_for(uint32_t addr) {
    unsigned octet = ntohl(addr) >> 24;
    if (!octet || octet == 127 || octet >= 224) return 0;
    for (int i = 0; i < g_routes.nlocal; i++) if (addr == g_routes.local[i]) return 0;
    const lan_if *best = NULL;
    for (int i = 0; i < g_routes.nif; i++) {
        const lan_if *iface = &g_routes.ifs[i];
        uint32_t net = iface->addr & iface->mask;
        if ((addr & iface->mask) != net) continue;
        if (ntohl(~iface->mask) > 1 && (addr == net || addr == (net | ~iface->mask))) return 0;
        if (!best || (iface->wifi && !best->wifi) ||
            (iface->wifi == best->wifi && best->index != g_routes.wifi_index && prefix_of(iface->mask) > prefix_of(best->mask))) best = iface;
    }
    return best ? best->index : 0;
}
static int on_wifi(uint32_t addr) {
    return g_wifi_index && (addr & g_wifi_mask) == (g_wifi_addr & g_wifi_mask) && route_for(addr) == g_wifi_index;
}
unsigned dm_lan_peer_interface(uint32_t addr) {
    if (!lan_wanted()) return 0;
    pthread_mutex_lock(&g_lock);
    unsigned index = g_running ? route_for(addr) : 0;
    pthread_mutex_unlock(&g_lock);
    return index;
}
static int is_wifi(const char *name) {
    char path[64 + IF_NAMESIZE];
    struct stat st;
    snprintf(path, sizeof path, "/sys/class/net/%s/wireless", name);
    if (!stat(path, &st)) return 1;
    snprintf(path, sizeof path, "/sys/class/net/%s/phy80211", name);
    if (!stat(path, &st)) return 1;
    return !strncmp(name, "wlan", 4) || !strncmp(name, "wl", 2);   // where /sys/class/net is not readable (an Android app's SELinux domain)
}
static void scan_interfaces(lan_routes *out) {
    memset(out, 0, sizeof *out);
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list)) return;
    for (const struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        uint32_t ip = ((const struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
        if (out->nlocal < LAN_LOCAL_MAX) out->local[out->nlocal++] = ip;
        unsigned need = IFF_UP | IFF_RUNNING | IFF_BROADCAST;
        if ((p->ifa_flags & need) != need || (p->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) || !dm_net_linux_lan_name(p->ifa_name)) continue;
        if (!p->ifa_netmask || p->ifa_netmask->sa_family != AF_INET || out->nif == LAN_IF_MAX) continue;
        lan_if *i = &out->ifs[out->nif];
        *i = (lan_if){.index = if_nametoindex(p->ifa_name), .addr = ip, .mask = ((const struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr, .wifi = is_wifi(p->ifa_name)};
        snprintf(i->name, sizeof i->name, "%s", p->ifa_name);
        if (!i->index || !i->mask) continue;
        if (i->wifi && !out->wifi_index) out->wifi_index = i->index;
        out->nif++;
    }
    freeifaddrs(list);
}

// ---------- the roster ----------
static void republish(void) {
    g_ncached = 0;
    for (int i = 0; i < g_nexplicit + LAN_SVC_MAX && g_ncached < DM_LAN_PEER_CAP; i++) {
        uint32_t addr = i < g_nexplicit ? g_explicit[i] : g_svc[i - g_nexplicit].addr;
        int seen = !addr;
        for (int j = 0; j < g_ncached && !seen; j++) seen = g_cached[j] == addr;
        if (!seen) g_cached[g_ncached++] = addr;
    }
}
static void lcid_set(const uint64_t *ids, int n) {
    g_nlcid = 0;
    g_lcid_text[0] = 0;
    for (int i = 0; i < n && g_nlcid < LAN_LCID_MAX; i++) {
        int seen = !ids[i] || ids[i] == UINT64_MAX;
        for (int j = 0; j < g_nlcid && !seen; j++) seen = g_lcid[j] == ids[i];
        if (seen) continue;
        size_t len = strlen(g_lcid_text);
        snprintf(g_lcid_text + len, sizeof g_lcid_text - len, "%s%016llX", g_nlcid ? "," : "", (unsigned long long)ids[i]);
        g_lcid[g_nlcid++] = ids[i];
    }
}
// The instance name and TXT values, as lan_discovery.m's ensure_instance
static void ensure_instance(void) {
    if (g_instance[0]) return;
    uint32_t r[2] = {0, 0};
    if (getrandom(r, sizeof r, 0) != (ssize_t)sizeof r) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); r[0] = (uint32_t)t.tv_nsec ^ (uint32_t)getpid(); r[1] = (uint32_t)t.tv_sec; }
    snprintf(g_id, sizeof g_id, "%08x%08x", r[0], r[1]);
    snprintf(g_instance, sizeof g_instance, "nxnative-%s", g_id);
    uint64_t ids[LAN_LCID_MAX] = {0};
#ifdef DM_GAME_ID
    snprintf(g_title, sizeof g_title, "%s", DM_GAME_ID);
    if (dm_control_read(LAN_NACP_LCID, ids, sizeof ids, NULL, 0)) memset(ids, 0, sizeof ids);
    if (!ids[0]) ids[0] = DM_GAME_PROGRAM_ID;
#endif
    lcid_set(ids, LAN_LCID_MAX);
    if (strlen(g_title) != 16 || strspn(g_title, "0123456789abcdefABCDEF") != 16) g_title[0] = 0;
    for (char *p = g_title; *p; p++) if (*p >= 'a' && *p <= 'f') *p -= 'a' - 'A';
}
static void parse_explicit(void) {   // with g_lock held
    g_nexplicit = 0;
    const char *s = getenv("DM_LAN_PEERS");
    if (s && *s) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s", s);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",; \t", &save); tok && g_nexplicit < DM_LAN_PEER_CAP; tok = strtok_r(NULL, ",; \t", &save)) {
            struct in_addr a;
            if (inet_pton(AF_INET, tok, &a) != 1 || !route_for(a.s_addr)) {
                if (!g_logged_peer) fprintf(stderr, "lan: %s is not an address on this Wi-Fi or Ethernet\n", tok);
                g_logged_peer = 1;
                continue;
            }
            int seen = 0;
            for (int i = 0; i < g_nexplicit; i++) if (g_explicit[i] == a.s_addr) seen = 1;
            if (!seen) g_explicit[g_nexplicit++] = a.s_addr;
        }
    }
    char line[256];
    int n = snprintf(line, sizeof line, "%d", g_nexplicit);
    for (int i = 0; i < g_nexplicit && n > 0 && n < (int)sizeof line; i++) {
        char ip[INET_ADDRSTRLEN];
        n += snprintf(line + n, sizeof line - (size_t)n, "%s%s", i ? " " : ": ", ip_text(g_explicit[i], ip));
    }
    if (!g_explicit_said || strcmp(line, g_explicit_logged)) {
        fprintf(stderr, "lan: explicit peers %s\n", line);
        snprintf(g_explicit_logged, sizeof g_explicit_logged, "%s", line);
        g_explicit_said = 1;
    }
    republish();
}
static void svc_publish(lan_svc *k, uint32_t addr, const char *why) {   // with g_lock held
    if (k->addr == addr) return;
    char ip[INET_ADDRSTRLEN];
    if (addr) fprintf(stderr, "lan: http peer %s instance=%s title=%s iface=%s%s\n", ip_text(addr, ip), k->id, k->title, g_wifi_name, k->addr ? " (address changed)" : "");
    else if (why) fprintf(stderr, "lan: http removed %s reason=%s\n", ip_text(k->addr, ip), why);
    k->addr = addr;
    republish();
}
static void svc_release(lan_svc *k) { if (k->fd >= 0) { close(k->fd); k->fd = -1; } k->phase = 0; k->have = k->sent = 0; }
static void svc_clear(lan_svc *k, const char *why) { svc_release(k); svc_publish(k, 0, why); *k = (lan_svc){.fd = -1}; }

// ---------- TXT rules, as lan_discovery.m's txt_match ----------
static const char *txt_value(const char *const *keys, const char *const *values, int count, const char *key) {
    for (int i = 0; i < count; i++) if (keys[i] && values[i] && values[i][0] && !strcmp(keys[i], key)) return values[i];
    return NULL;
}
static int lcid_shared(const char *list) {
    if (!g_nlcid || !list || strlen(list) >= LAN_LCID_MAX * 17) return 0;
    int shared = 0;
    for (const char *p = list;; p += 17) {
        if (strspn(p, "0123456789ABCDEF") != 16 || (p[16] && p[16] != ',')) return 0;
        uint64_t v = strtoull(p, NULL, 16);
        for (int j = 0; j < g_nlcid; j++) shared |= g_lcid[j] == v;
        if (!p[16]) return shared;
    }
}
static int txt_match(const char *const *keys, const char *const *values, int count, const char *name, char *id_out, char *title_out) {
    const char *proto = txt_value(keys, values, count, "nxproto"), *ver = txt_value(keys, values, count, "nxver"), *id = txt_value(keys, values, count, "nxid");
    const char *title = txt_value(keys, values, count, "nxtitle"), *path = txt_value(keys, values, count, "path");
    char want_ver[8];
    snprintf(want_ver, sizeof want_ver, "%d", DM_LAN_VERSION);
    if (!proto || strcmp(proto, DM_LAN_PROTO) || !ver || strcmp(ver, want_ver)) return 0;
    if (!id || strlen(id) != 16 || strspn(id, "0123456789abcdef") != 16) return 0;
    if (!g_title[0] || !title || strlen(title) != 16 || strspn(title, "0123456789ABCDEF") != 16 || !strcmp(id, g_id)) return 0;
    if (strcmp(title, g_title) && !lcid_shared(txt_value(keys, values, count, "nxlcid"))) return 0;
    if (!path || strcmp(path, DM_LAN_HTTP_PATH)) return 0;
    char expect[32];
    snprintf(expect, sizeof expect, "nxnative-%s", id);
    size_t prefix = strlen(expect);
    if (!name || strncmp(name, expect, prefix)) return 0;
    const char *suffix = name + prefix;
    if (*suffix) {   // " (2)" on a name clash
        if (strncmp(suffix, " (", 2)) return 0;
        size_t n = strspn(suffix + 2, "0123456789");
        if (!n || strcmp(suffix + 2 + n, ")")) return 0;
    }
    memcpy(id_out, id, 17);
    memcpy(title_out, title, 17);
    return 1;
}

// ---------- the browse's results (the front end's threads) ----------
void dm_lan_nsd_found(const char *name, const char *const *keys, const char *const *values, int count, uint32_t ipv4, uint16_t port) {
    char id[17], title[17];
    pthread_mutex_lock(&g_lock);
    if (!g_running || !g_advertise || !name || strlen(name) >= sizeof g_svc[0].name) { pthread_mutex_unlock(&g_lock); return; }
    lan_svc *k = NULL, *room = NULL;
    for (int i = 0; i < LAN_SVC_MAX && !k; i++) {
        if (g_svc[i].name[0] && !strcmp(g_svc[i].name, name)) k = &g_svc[i];
        else if (!g_svc[i].name[0] && !room) room = &g_svc[i];
    }
    if (!txt_match(keys, values, count, name, id, title)) {
        if (k) svc_clear(k, "txt");
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (k && (strcmp(k->id, id) || strcmp(k->title, title))) svc_clear(k, "txt"), k = NULL;
    if (!k) {
        if (!room) for (int i = 0; i < LAN_SVC_MAX && !room; i++) if (g_svc[i].name[0] && !g_svc[i].addr && g_svc[i].fails >= LAN_FAILS && g_svc[i].fd < 0) { svc_clear(&g_svc[i], NULL); room = &g_svc[i]; }
        if (!room) { pthread_mutex_unlock(&g_lock); return; }   // full: the browse reports it again later
        k = room;
        *k = (lan_svc){.fd = -1};
        snprintf(k->name, sizeof k->name, "%s", name);
        memcpy(k->id, id, sizeof k->id); memcpy(k->title, title, sizeof k->title);
    }
    if (k->seen_addr != ipv4 || k->port != port) { k->seen_addr = ipv4; k->port = port; if (k->fd < 0) k->due_ms = 0; }
    pthread_mutex_unlock(&g_lock);
    wake();
}
void dm_lan_nsd_lost(const char *name) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; name && i < LAN_SVC_MAX; i++) if (g_svc[i].name[0] && !strcmp(g_svc[i].name, name)) svc_clear(&g_svc[i], "gone");
    pthread_mutex_unlock(&g_lock);
}
void dm_lan_nsd_register(const dm_lan_nsd_t *nsd) { atomic_store(&g_nsd, nsd); wake(); }

// ---------- HTTP: the endpoint this game answers ----------
static int capabilities_body(char *out, size_t n) {
#ifdef __ANDROID__
    const char *platform = "Android";
#else
    const char *platform = "Linux";
#endif
    return snprintf(out, n, "{\"capabilities\":[\"udp-roster/1\"],\"instance\":\"%s\",\"platform\":\"%s\",\"proto\":\"%s\",\"title\":\"%s\",\"version\":%d}",
                    g_id, platform, DM_LAN_PROTO, g_title, DM_LAN_VERSION);
}
static void serve_reply(lan_in *in) {
    char *end = memmem(in->buf, in->have, "\r\n\r\n", 4), *eol = memmem(in->buf, (size_t)(end - in->buf), "\r\n", 2);
    size_t line_len = eol ? (size_t)(eol - in->buf) : (size_t)(end - in->buf);
    char line[LAN_REQ_MAX + 1];
    memcpy(line, in->buf, line_len); line[line_len] = 0;
    char *save = NULL, *method = strtok_r(line, " ", &save), *path = strtok_r(NULL, " ", &save), *version = strtok_r(NULL, " ", &save), *extra = strtok_r(NULL, " ", &save);
    int words = !method ? 0 : !path ? 1 : !version ? 2 : extra ? 4 : 3;
    int ok = words == 3 && !strcmp(method, "GET") && !strcmp(path, DM_LAN_HTTP_PATH) && !strncmp(version, "HTTP/1.", 7);
    char body[512], resp[768];
    int blen = ok ? capabilities_body(body, sizeof body) : snprintf(body, sizeof body, "{}");
    int rlen = snprintf(resp, sizeof resp, "HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                        ok ? "200 OK" : words == 3 ? "404 Not Found" : "400 Bad Request", blen, body);
    (void)!send(in->fd, resp, (size_t)rlen, MSG_DONTWAIT | MSG_NOSIGNAL);   // a few hundred bytes: one send fits an empty socket buffer
}
static void in_close(lan_in *in) { if (in->fd >= 0) close(in->fd); in->fd = -1; in->have = 0; }
static void serve_accept(void) {
    for (;;) {
        struct sockaddr_in from;
        socklen_t n = sizeof from;
        int fd = accept4(g_listener, (struct sockaddr *)&from, &n, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        pthread_mutex_lock(&g_lock);
        int allowed = n == sizeof from && from.sin_family == AF_INET && on_wifi(from.sin_addr.s_addr);
        pthread_mutex_unlock(&g_lock);
        lan_in *slot = NULL;
        for (int i = 0; i < LAN_IN_MAX && !slot; i++) if (g_in[i].fd < 0) slot = &g_in[i];
        if (!allowed || !slot) { close(fd); continue; }
        *slot = (lan_in){.fd = fd, .due = now_ms() + LAN_IO_MS};
    }
}
static void serve_read(lan_in *in) {
    ssize_t got = recv(in->fd, in->buf + in->have, sizeof in->buf - in->have, MSG_DONTWAIT);
    if (got < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (got > 0) in->have += (size_t)got;
    if (got > 0 && memmem(in->buf, in->have, "\r\n\r\n", 4)) { serve_reply(in); in_close(in); return; }
    if (got <= 0 || in->have >= sizeof in->buf) in_close(in);
}
static void http_stop(void) {   // on the worker
    const dm_lan_nsd_t *nsd = g_nsd_used;
    if (nsd && g_advertised) { if (nsd->withdraw) nsd->withdraw(); if (nsd->browse) nsd->browse(g_wifi_index, 0); }
    g_advertised = 0;
    g_nsd_used = NULL;
    if (g_listener >= 0) { close(g_listener); g_listener = -1; }
    for (int i = 0; i < LAN_IN_MAX; i++) in_close(&g_in[i]);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < LAN_SVC_MAX; i++) if (g_svc[i].name[0]) svc_clear(&g_svc[i], g_svc[i].addr ? "interface" : NULL);
    pthread_mutex_unlock(&g_lock);
}
static void http_start(void) {   // on the worker, with a Wi-Fi interface
    static _Atomic int said;
    if (!g_advertise || g_listener >= 0 || !g_wifi_index || !g_title[0]) return;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = g_wifi_addr};
    socklen_t n = sizeof a;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, LAN_IN_MAX) ||
        getsockname(fd, (struct sockaddr *)&a, &n)) {
        fprintf(stderr, "lan: http endpoint failed on %s (errno %d)\n", g_wifi_name, errno);
        if (fd >= 0) close(fd);
        return;
    }
    g_listener = fd;
    g_port = ntohs(a.sin_port);
    const dm_lan_nsd_t *nsd = atomic_load(&g_nsd);
    if (!nsd || !nsd->advertise || !nsd->browse) {
        if (!atomic_exchange(&said, 1))
            fprintf(stderr, "[RED] lan: no DNS-SD front end (linux/lan_nsd.h): this game neither advertises nor browses %s; typed addresses (DM_LAN_PEERS) and broadcasts still work\n",
                    DM_LAN_SERVICE);
        return;
    }
    char ver[8];
    snprintf(ver, sizeof ver, "%d", DM_LAN_VERSION);
    // The TXT lan_discovery.m's advert_txt sets, in its order; nxlcid only when the control data lists an ID
    const char *all[][2] = {{"txtvers", "1"}, {"nxproto", DM_LAN_PROTO}, {"nxver", ver}, {"nxid", g_id}, {"nxtitle", g_title},
                            {"path", DM_LAN_HTTP_PATH}, {"nxlcid", g_lcid_text}};
    const char *keys[7], *values[7];
    int count = 0;
    for (int k = 0; k < 7; k++) if (all[k][1][0]) { keys[count] = all[k][0]; values[count++] = all[k][1]; }
    nsd->advertise(g_instance, g_wifi_index, g_port, keys, values, count);
    nsd->browse(g_wifi_index, 1);
    g_nsd_used = nsd;
    g_advertised = 1;
}

// ---------- HTTP: validating a discovered service ----------
// Whole once Content-Length bytes arrived, or at the close without one. 0 while more is needed; else 1 with *body (NULL for anything but a 200)
static int http_whole(const char *acc, size_t have, int closed, const char **body, size_t *body_len) {
    *body = NULL;
    const char *end = memmem(acc, have, "\r\n\r\n", 4);
    if (!end) return closed;
    if (strncmp(acc, "HTTP/1.1 200 ", 13) && strncmp(acc, "HTTP/1.0 200 ", 13)) return 1;
    long long length = -1;
    for (const char *line = memmem(acc, (size_t)(end - acc), "\r\n", 2); line && line < end;) {
        line += 2;
        const char *eol = memmem(line, (size_t)(end + 2 - line), "\r\n", 2);
        if (!eol || line == eol) break;
        const char *colon = memchr(line, ':', (size_t)(eol - line));
        if (!colon) return 1;
        size_t nlen = (size_t)(colon - line);
        if (nlen == 17 && !strncasecmp(line, "Transfer-Encoding", 17)) return 1;   // this protocol's answers are never chunked
        if (nlen == 14 && !strncasecmp(line, "Content-Length", 14)) {
            const char *p = colon + 1;
            while (p < eol && (*p == ' ' || *p == '\t')) p++;
            long long n = 0;
            if (length >= 0 || p == eol) return 1;
            for (; p < eol; p++) {
                if (*p == ' ' || *p == '\t') { while (p < eol && (*p == ' ' || *p == '\t')) p++; if (p != eol) return 1; break; }
                if (*p < '0' || *p > '9' || n > (long long)LAN_RESP_MAX * 10) return 1;
                n = n * 10 + (*p - '0');
            }
            length = n;
        }
        line = eol;
    }
    size_t start = (size_t)(end + 4 - acc), rest = have - start;
    if (length >= 0 && rest >= (size_t)length) { *body = acc + start; *body_len = (size_t)length; return 1; }
    if (!closed) return 0;
    if (length < 0) { *body = acc + start; *body_len = rest; }
    return 1;
}
// A small JSON reader for the answer: a top-level object whose string and number members are compared, other values skipped. -1 on malformed input
static const char *json_ws(const char *p, const char *e) { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++; return p; }
static const char *json_string(const char *p, const char *e, char *out, size_t cap) {   // p at the quote; the value unescaped into out (truncated past cap)
    size_t n = 0;
    if (p >= e || *p++ != '"') return NULL;
    while (p < e && *p != '"') {
        char ch = *p++;
        if ((unsigned char)ch < 0x20) return NULL;
        if (ch == '\\') {
            if (p >= e) return NULL;
            char esc = *p++;
            if (esc == 'u') { if (e - p < 4) return NULL; for (int i = 0; i < 4; i++) if (!strchr("0123456789abcdefABCDEF", p[i])) return NULL; p += 4; ch = '?'; }
            else if (strchr("\"\\/", esc)) ch = esc;
            else if (strchr("bfnrt", esc)) ch = ' ';
            else return NULL;
        }
        if (n + 1 < cap) out[n++] = ch;
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return p < e ? p + 1 : NULL;
}
static const char *json_skip(const char *p, const char *e, int depth) {
    p = json_ws(p, e);
    if (p >= e || depth > 8) return NULL;
    if (*p == '"') { char sink[1]; return json_string(p, e, sink, sizeof sink); }
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = json_ws(p + 1, e);
        if (p < e && *p == close) return p + 1;
        for (;;) {
            if (close == '}') { char sink[1]; p = json_string(json_ws(p, e), e, sink, sizeof sink); if (!p) return NULL; p = json_ws(p, e); if (p >= e || *p++ != ':') return NULL; }
            p = json_skip(p, e, depth + 1);
            if (!p) return NULL;
            p = json_ws(p, e);
            if (p < e && *p == ',') { p++; continue; }
            return p < e && *p == close ? p + 1 : NULL;
        }
    }
    const char *start = p;
    while (p < e && (strchr("+-.eE", *p) || (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z'))) p++;
    return p > start ? p : NULL;
}
static int answer_ok(const char *body, size_t len, const lan_svc *k) {
    const char *p = json_ws(body, body + len), *e = body + len;
    char proto[32] = "", instance[24] = "", title[24] = "";
    int version = -1, have = 0;
    if (p >= e || *p++ != '{') return 0;
    p = json_ws(p, e);
    if (p < e && *p == '}') return 0;
    for (;;) {
        char key[32];
        p = json_string(json_ws(p, e), e, key, sizeof key);
        if (!p) return 0;
        p = json_ws(p, e);
        if (p >= e || *p++ != ':') return 0;
        p = json_ws(p, e);
        char *target = !strcmp(key, "proto") ? proto : !strcmp(key, "instance") ? instance : !strcmp(key, "title") ? title : NULL;
        if (target) {
            if (p >= e || *p != '"') return 0;
            p = json_string(p, e, target, 24);
            have |= target == proto ? 1 : target == instance ? 2 : 4;
        } else if (!strcmp(key, "version")) {   // a JSON number equal to DM_LAN_VERSION (not a boolean, not a string)
            const char *start = p, *q = json_skip(p, e, 0);
            if (!q || *start < '0' || *start > '9') return 0;
            char num[16]; size_t n = (size_t)(q - start);
            if (n >= sizeof num) return 0;
            memcpy(num, start, n); num[n] = 0;
            char *rest; double v = strtod(num, &rest);
            if (*rest) return 0;
            version = v == (double)DM_LAN_VERSION ? DM_LAN_VERSION : -2;
            p = q; have |= 8;
        } else p = json_skip(p, e, 0);
        if (!p) return 0;
        p = json_ws(p, e);
        if (p < e && *p == ',') { p++; continue; }
        if (p >= e || *p != '}') return 0;
        break;
    }
    return have == 15 && !strcmp(proto, DM_LAN_PROTO) && version == DM_LAN_VERSION && !strcmp(instance, k->id) && !strcmp(title, k->title);
}
static void svc_done(lan_svc *k, uint32_t addr, const char *why) {   // with g_lock held
    svc_release(k);
    int64_t now = now_ms();
    if (addr) { k->fails = 0; svc_publish(k, addr, NULL); k->due_ms = now + LAN_RECHECK_MS; return; }
    if (!k->fails && !k->addr && g_logged_fail < LAN_SVC_MAX) {
        g_logged_fail++;
        fprintf(stderr, "lan: found %s on %s but HTTP validation failed (%s)\n", k->name, g_wifi_name, why);
    }
    if (k->fails < 6) k->fails++;
    if (k->fails >= LAN_FAILS && k->addr) svc_publish(k, 0, why);
    k->due_ms = now + (int64_t)LAN_RETRY_MS * (k->addr ? 1 : k->fails);
}
static void svc_start(lan_svc *k) {   // with g_lock held: TCP to the resolved address, on the Wi-Fi interface only
    if (!k->seen_addr || !k->port || !on_wifi(k->seen_addr)) { svc_done(k, 0, "off-subnet"); return; }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = k->port, .sin_addr.s_addr = k->seen_addr};
    if (fd < 0 || dm_net_bind_interface(fd, g_wifi_index) || (connect(fd, (struct sockaddr *)&to, sizeof to) && errno != EINPROGRESS)) {
        if (fd >= 0) close(fd);
        svc_done(k, 0, "unreachable");
        return;
    }
    k->fd = fd; k->phase = 0; k->have = k->sent = 0;
    k->due_ms = now_ms() + LAN_IO_MS;
}
static void svc_io(lan_svc *k, short revents) {   // with g_lock held
    if (k->phase == 0) {
        int err = 0; socklen_t n = sizeof err;
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
        if (getsockopt(k->fd, SOL_SOCKET, SO_ERROR, &err, &n) || err) { svc_done(k, 0, "unreachable"); return; }
        k->phase = 1;
    }
    if (k->phase == 1) {
        char ip[INET_ADDRSTRLEN], req[256];
        int len = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%u\r\nAccept: application/json\r\nUser-Agent: nxnative-lan/%d\r\nConnection: close\r\n\r\n",
                           DM_LAN_HTTP_PATH, ip_text(k->seen_addr, ip), (unsigned)ntohs(k->port), DM_LAN_VERSION);
        ssize_t sent = send(k->fd, req + k->sent, (size_t)len - k->sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0) { if (errno != EAGAIN) svc_done(k, 0, "unreachable"); return; }
        k->sent += (size_t)sent;
        if (k->sent < (size_t)len) return;
        k->phase = 2;
        return;
    }
    if (!(revents & (POLLIN | POLLERR | POLLHUP))) return;
    ssize_t got = recv(k->fd, k->buf + k->have, sizeof k->buf - k->have, MSG_DONTWAIT);
    if (got < 0 && errno == EAGAIN) return;
    if (got > 0) k->have += (size_t)got;
    const char *body = NULL; size_t blen = 0, have = k->have;
    uint32_t addr = k->seen_addr;
    if (have > LAN_RESP_MAX) svc_done(k, 0, "oversized");
    else if (http_whole(k->buf, have, got == 0, &body, &blen)) svc_done(k, body && answer_ok(body, blen, k) && on_wifi(addr) ? addr : 0, "invalid");
    else if (got <= 0) svc_done(k, 0, "unreachable");
}

// ---------- interfaces ----------
static int netlink_open(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    struct sockaddr_nl a = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR};
    if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); fd = -1; }
    return fd;   // -1: rescans on a timer instead (an Android app's SELinux domain may refuse netlink route groups)
}
static void take_interfaces(void) {   // on the worker
    lan_routes next;
    scan_interfaces(&next);
    const lan_if *wifi = NULL;
    for (int i = 0; i < next.nif; i++) if (next.ifs[i].index == next.wifi_index) wifi = &next.ifs[i];
    uint32_t index = wifi ? wifi->index : 0, addr = wifi ? wifi->addr : 0, mask = wifi ? wifi->mask : 0;
    int changed = index != g_wifi_index || addr != g_wifi_addr || mask != g_wifi_mask;
    if (changed) http_stop();
    pthread_mutex_lock(&g_lock);
    g_routes = next;
    if (changed) {
        g_wifi_index = index; g_wifi_addr = addr; g_wifi_mask = mask;
        snprintf(g_wifi_name, sizeof g_wifi_name, "%s", wifi ? wifi->name : "");
        atomic_store(&g_wifi_config, index ? (uint64_t)addr << 32 | mask : 0);
        char ip[INET_ADDRSTRLEN];
        if (wifi && g_advertise) fprintf(stderr, "lan: on-link %s %s/%d wifi\n", g_wifi_name, ip_text(addr, ip), prefix_of(mask));
    }
    for (int i = 0; i < LAN_SVC_MAX; i++) if (g_svc[i].addr && !on_wifi(g_svc[i].addr)) svc_publish(&g_svc[i], 0, "interface");
    parse_explicit();
    pthread_mutex_unlock(&g_lock);
    if (changed || (g_listener < 0 && g_wifi_index)) http_start();
}

// ---------- the worker ----------
static void *worker(void *unused) {
    (void)unused;
    int nl = netlink_open();
    int64_t rescan = now_ms() + LAN_RESCAN_MS;
    take_interfaces();
    for (;;) {
        struct pollfd p[3 + LAN_IN_MAX + LAN_SVC_MAX];
        int who[3 + LAN_IN_MAX + LAN_SVC_MAX], n = 0;
        p[n] = (struct pollfd){.fd = g_wake[0], .events = POLLIN}; who[n++] = -1;
        if (nl >= 0) { p[n] = (struct pollfd){.fd = nl, .events = POLLIN}; who[n++] = -2; }
        if (g_listener >= 0) { p[n] = (struct pollfd){.fd = g_listener, .events = POLLIN}; who[n++] = -3; }
        int64_t now = now_ms(), due = nl >= 0 ? now + 3600000 : rescan;
        for (int i = 0; i < LAN_IN_MAX; i++) if (g_in[i].fd >= 0) {
            p[n] = (struct pollfd){.fd = g_in[i].fd, .events = POLLIN}; who[n++] = 1000 + i;
            if (g_in[i].due < due) due = g_in[i].due;
        }
        pthread_mutex_lock(&g_lock);
        if (!g_running) { pthread_mutex_unlock(&g_lock); break; }
        int busy = 0;
        for (int i = 0; i < LAN_SVC_MAX; i++) busy += g_svc[i].fd >= 0;
        for (int i = 0; i < LAN_SVC_MAX; i++) {
            lan_svc *k = &g_svc[i];
            if (!k->name[0]) continue;
            if (k->fd < 0 && k->due_ms <= now && busy < LAN_OUT_MAX && g_listener >= 0) { svc_start(k); busy += k->fd >= 0; }
            if (k->fd >= 0) { p[n] = (struct pollfd){.fd = k->fd, .events = k->phase == 2 ? POLLIN : POLLOUT}; who[n++] = 2000 + i; }
            if ((k->fd >= 0 || busy < LAN_OUT_MAX) && k->due_ms < due) due = k->due_ms;
        }
        pthread_mutex_unlock(&g_lock);
        int wait = due <= now ? 0 : due - now > 3600000 ? 3600000 : (int)(due - now);
        int r = poll(p, (nfds_t)n, wait);
        if (r < 0 && errno != EINTR) break;
        now = now_ms();
        for (int i = 0; r > 0 && i < n; i++) {
            if (!p[i].revents) continue;
            if (who[i] == -1) { char b[64]; while (read(g_wake[0], b, sizeof b) > 0) {} }
            else if (who[i] == -2) { char b[4096]; while (recv(nl, b, sizeof b, MSG_DONTWAIT) > 0) {} take_interfaces(); }
            else if (who[i] == -3) serve_accept();
            else if (who[i] >= 2000) { pthread_mutex_lock(&g_lock); lan_svc *k = &g_svc[who[i] - 2000]; if (k->fd == p[i].fd) svc_io(k, p[i].revents); pthread_mutex_unlock(&g_lock); }
            else if (who[i] >= 1000 && g_in[who[i] - 1000].fd == p[i].fd) serve_read(&g_in[who[i] - 1000]);
        }
        for (int i = 0; i < LAN_IN_MAX; i++) if (g_in[i].fd >= 0 && g_in[i].due <= now) in_close(&g_in[i]);
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < LAN_SVC_MAX; i++) if (g_svc[i].fd >= 0 && g_svc[i].due_ms <= now) svc_done(&g_svc[i], 0, "timeout");
        pthread_mutex_unlock(&g_lock);
        if (nl < 0 && now >= rescan) { take_interfaces(); rescan = now + LAN_RESCAN_MS; }
        if (g_listener < 0 && g_wifi_index && g_advertise) http_start();
        if (g_listener >= 0 && !g_advertised && atomic_load(&g_nsd)) { http_stop(); take_interfaces(); }   // a front end registered after the start
    }
    http_stop();
    if (nl >= 0) close(nl);
    return NULL;
}

// ---------- session ----------
void dm_lan_discovery_start(void) {
    if (!lan_wanted()) return;
    pthread_mutex_lock(&g_lock);
    if (g_running) {   // a session that only asked for access takes over advertising
        if (!g_advertise) { g_advertise = 1; fprintf(stderr, "lan: discovery http\n"); }
        pthread_mutex_unlock(&g_lock);
        wake();
        return;
    }
    ensure_instance();
    for (int i = 0; i < LAN_SVC_MAX; i++) g_svc[i] = (lan_svc){.fd = -1};
    for (int i = 0; i < LAN_IN_MAX; i++) g_in[i] = (lan_in){.fd = -1};
    g_logged_peer = g_explicit_said = g_logged_fail = 0;
    g_advertise = 1;
    if (pipe2(g_wake, O_NONBLOCK | O_CLOEXEC)) { pthread_mutex_unlock(&g_lock); return; }
    g_running = 1;
    fprintf(stderr, "lan: discovery http\n");
    if (pthread_create(&g_thread, NULL, worker, NULL)) {
        g_running = 0;
        close(g_wake[0]); close(g_wake[1]); g_wake[0] = g_wake[1] = -1;
    }
    pthread_mutex_unlock(&g_lock);
}
// Linux has no local network privacy prompt for a process to trigger; an Android 16+ app asks with a runtime permission (the front end's), so there is nothing to start here
void dm_lan_request_access(void) {}
void dm_lan_discovery_stop(void) {
    pthread_mutex_lock(&g_lock);
    int running = g_running;
    g_running = 0;
    pthread_mutex_unlock(&g_lock);
    if (!running) return;
    wake();
    pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_lock);
    close(g_wake[0]); close(g_wake[1]); g_wake[0] = g_wake[1] = -1;
    g_advertise = 0;
    g_wifi_index = g_wifi_addr = g_wifi_mask = 0;
    g_wifi_name[0] = 0;
    atomic_store(&g_wifi_config, 0);
    g_nexplicit = g_ncached = 0;
    g_routes = (lan_routes){0};
    pthread_mutex_unlock(&g_lock);
}
int dm_lan_wifi_ipconfig(uint32_t *address, uint32_t *mask) {
    uint64_t config = atomic_load(&g_wifi_config);
    if (!config) return -1;
    if (address) *address = (uint32_t)(config >> 32);
    if (mask) *mask = (uint32_t)config;
    return 0;
}
size_t dm_lan_peer_addresses(uint32_t *out, size_t capacity) {
    if (capacity && !out) return 0;
    if (!lan_wanted()) return 0;
    pthread_mutex_lock(&g_lock);
    size_t n = 0;
    if (g_running) {
        size_t have = (size_t)g_ncached;
        n = capacity && capacity < have ? capacity : have;
        if (capacity) for (size_t i = 0; i < n; i++) out[i] = g_cached[i];
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}
void dm_lan_apply_saved_peers(void) {
    if (!lan_wanted()) return;
    pthread_mutex_lock(&g_lock);
    if (g_running) parse_explicit();
    pthread_mutex_unlock(&g_lock);
}
const dm_lan_hooks_t *dm_lan_hooks(void) {
    static const dm_lan_hooks_t hooks = {
        .start = dm_lan_discovery_start,
        .peer_interface = dm_lan_peer_interface,
        .peer_addresses = dm_lan_peer_addresses,
        .wifi_ipconfig = dm_lan_wifi_ipconfig,
    };
    return &hooks;
}
