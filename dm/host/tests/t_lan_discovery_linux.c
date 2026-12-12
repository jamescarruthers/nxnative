// Linux LAN discovery (linux/lan_discovery_linux.c): the roster, TXT rules, the HTTP endpoint and the validation of a found service, over loopback.
// The interfaces are faked (a Wi-Fi "wlan0" at 10.77.0.5/24, index 7); bind, accept and connect map 10.77.0.x to 127.0.0.1, so the endpoint and the validation
// run on real sockets while route_for and on_wifi see the LAN addresses. The DNS-SD front end is a recorder (linux/lan_nsd.h).
#include "../linux/net_compat.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#define LAN_WIFI_ADDR 0x0a4d0005u   // 10.77.0.5, host order
#define LAN_PEER_ADDR 0x0a4d0009u   // 10.77.0.9
static int fake_bind_if(int fd, unsigned index) { (void)fd; return index == 7 || !index ? 0 : -1; }
static unsigned fake_nametoindex(const char *name) { return !strcmp(name, "wlan0") ? 7 : !strcmp(name, "lo") ? 1 : 0; }
static void to_loopback(struct sockaddr_in *a) { if ((ntohl(a->sin_addr.s_addr) & 0xffffff00u) == 0x0a4d0000u) a->sin_addr.s_addr = htonl(INADDR_LOOPBACK); }
static int fake_bind(int fd, const struct sockaddr *sa, socklen_t n) {
    struct sockaddr_in a;
    if (n != sizeof a || sa->sa_family != AF_INET) return bind(fd, sa, n);
    memcpy(&a, sa, sizeof a);
    to_loopback(&a);
    return bind(fd, (struct sockaddr *)&a, sizeof a);
}
static int fake_connect(int fd, const struct sockaddr *sa, socklen_t n) {
    struct sockaddr_in a;
    if (n != sizeof a || sa->sa_family != AF_INET) return connect(fd, sa, n);
    memcpy(&a, sa, sizeof a);
    to_loopback(&a);
    return connect(fd, (struct sockaddr *)&a, sizeof a);
}
static uint32_t g_accept_from = 0;   // the address accept reports (network order); 0 leaves it
static int fake_accept4(int fd, struct sockaddr *sa, socklen_t *n, int flags) {
    int c = accept4(fd, sa, n, flags);
    if (c >= 0 && g_accept_from && sa && *n == sizeof(struct sockaddr_in)) ((struct sockaddr_in *)sa)->sin_addr.s_addr = g_accept_from;
    return c;
}
static struct sockaddr_in g_fa[4], g_fm[4];
static struct ifaddrs g_fi[2];
static int fake_getifaddrs(struct ifaddrs **out) {
    memset(g_fi, 0, sizeof g_fi);
    g_fa[0] = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    g_fm[0] = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(0xff000000u)};
    g_fa[1] = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(LAN_WIFI_ADDR)};
    g_fm[1] = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(0xffffff00u)};
    g_fi[0] = (struct ifaddrs){.ifa_next = &g_fi[1], .ifa_name = "lo", .ifa_flags = IFF_UP | IFF_RUNNING | IFF_LOOPBACK,
                               .ifa_addr = (struct sockaddr *)&g_fa[0], .ifa_netmask = (struct sockaddr *)&g_fm[0]};
    g_fi[1] = (struct ifaddrs){.ifa_name = "wlan0", .ifa_flags = IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST,
                               .ifa_addr = (struct sockaddr *)&g_fa[1], .ifa_netmask = (struct sockaddr *)&g_fm[1]};
    *out = g_fi;
    return 0;
}
static void fake_freeifaddrs(struct ifaddrs *p) { (void)p; }
#define dm_net_bind_interface fake_bind_if
#define if_nametoindex fake_nametoindex
#define bind fake_bind
#define connect fake_connect
#define accept4 fake_accept4
#define getifaddrs fake_getifaddrs
#define freeifaddrs fake_freeifaddrs
#include "../linux/lan_discovery_linux.c"
#undef bind
#undef connect
#undef accept4

static int g_checks, g_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---------- the recording front end ----------
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_adv_name[64], g_adv_txt[512];
static unsigned g_adv_if, g_browse_if;
static uint16_t g_adv_port;
static int g_adv_count, g_browsing, g_withdrawn;
static void rec_advertise(const char *name, unsigned ifindex, uint16_t port, const char *const *keys, const char *const *values, int count) {
    pthread_mutex_lock(&g_rec_lock);
    snprintf(g_adv_name, sizeof g_adv_name, "%s", name);
    g_adv_if = ifindex; g_adv_port = port; g_adv_count = count; g_adv_txt[0] = 0;
    for (int i = 0; i < count; i++) { size_t n = strlen(g_adv_txt); snprintf(g_adv_txt + n, sizeof g_adv_txt - n, "%s=%s;", keys[i], values[i]); }
    pthread_mutex_unlock(&g_rec_lock);
}
static void rec_withdraw(void) { pthread_mutex_lock(&g_rec_lock); g_withdrawn++; pthread_mutex_unlock(&g_rec_lock); }
static void rec_browse(unsigned ifindex, int on) { pthread_mutex_lock(&g_rec_lock); g_browse_if = ifindex; g_browsing = on; pthread_mutex_unlock(&g_rec_lock); }
static const dm_lan_nsd_t g_rec = {rec_advertise, rec_withdraw, rec_browse};

// ---------- a peer's HTTP endpoint on loopback, answering like lan_discovery.m (NSJSONSerialization escapes '/') ----------
static int g_peer_fd = -1;
static uint16_t g_peer_port;
static char g_peer_body[512];
static void *peer_thread(void *arg) {
    (void)arg;
    for (;;) {
        int c = accept(g_peer_fd, NULL, NULL);
        if (c < 0) return NULL;
        char req[2048]; size_t have = 0;
        while (have < sizeof req - 1) { ssize_t n = recv(c, req + have, sizeof req - 1 - have, 0); if (n <= 0) break; have += (size_t)n; req[have] = 0; if (strstr(req, "\r\n\r\n")) break; }
        char resp[1024];
        int n = snprintf(resp, sizeof resp, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(g_peer_body), g_peer_body);
        (void)!send(c, resp, (size_t)n, MSG_NOSIGNAL);
        close(c);
    }
}
static void peer_start(void) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    g_peer_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(g_peer_fd >= 0 && !bind(g_peer_fd, (struct sockaddr *)&a, sizeof a) && !listen(g_peer_fd, 4) && !getsockname(g_peer_fd, (struct sockaddr *)&a, &n));
    g_peer_port = a.sin_port;
    pthread_t t;
    pthread_create(&t, NULL, peer_thread, NULL);
    pthread_detach(t);
}

static int roster_has(uint32_t host_order) {
    uint32_t out[DM_LAN_PEER_CAP];
    size_t n = dm_lan_peer_addresses(out, DM_LAN_PEER_CAP);
    for (size_t i = 0; i < n; i++) if (out[i] == htonl(host_order)) return 1;
    return 0;
}
static int wait_for(int (*cond)(void), int ms) { for (int i = 0; i < ms / 20; i++) { if (cond()) return 1; usleep(20000); } return cond(); }
static int peer_listed(void) { return roster_has(LAN_PEER_ADDR); }
static int peer_gone(void) { return !roster_has(LAN_PEER_ADDR); }
static int advertised(void) { pthread_mutex_lock(&g_rec_lock); int r = g_adv_port && g_browsing; pthread_mutex_unlock(&g_rec_lock); return r; }

static void test_http_whole(void) {
    const char *body; size_t len;
    const char *a = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}";
    CHECK(http_whole(a, strlen(a), 0, &body, &len) == 1 && body && len == 2);
    const char *b = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n{}";
    CHECK(http_whole(b, strlen(b), 0, &body, &len) == 0);
    CHECK(http_whole(b, strlen(b), 1, &body, &len) == 1 && !body);
    const char *c = "HTTP/1.0 200 OK\r\nServer: x\r\n\r\n{\"a\":1}";
    CHECK(http_whole(c, strlen(c), 0, &body, &len) == 0);
    CHECK(http_whole(c, strlen(c), 1, &body, &len) == 1 && body && len == 7);
    const char *d = "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\n{}";
    CHECK(http_whole(d, strlen(d), 0, &body, &len) == 1 && !body);
    const char *e = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}";
    CHECK(http_whole(e, strlen(e), 0, &body, &len) == 1 && !body);
    const char *f = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
    CHECK(http_whole(f, strlen(f), 0, &body, &len) == 1 && !body);
    const char *g = "HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\n{}";
    CHECK(http_whole(g, strlen(g), 0, &body, &len) == 1 && !body);
    CHECK(http_whole("HTTP/1.1 200", 12, 0, &body, &len) == 0);
}

static void test_answer(void) {
    lan_svc k = {.id = "0123456789abcdef", .title = "010015100B514000"};
    const char *good = "{\"capabilities\":[\"udp-roster\\/1\"],\"instance\":\"0123456789abcdef\",\"platform\":\"macOS\",\"proto\":\"nxnative-lan\",\"title\":\"010015100B514000\",\"version\":1}";
    CHECK(answer_ok(good, strlen(good), &k));
    const char *spaced = " { \"version\" : 1.0 , \"proto\":\"nxnative-lan\", \"instance\":\"0123456789abcdef\", \"title\":\"010015100B514000\", \"x\":{\"y\":[1,true,null]} } ";
    CHECK(answer_ok(spaced, strlen(spaced), &k));
    const char *boolean = "{\"version\":true,\"proto\":\"nxnative-lan\",\"instance\":\"0123456789abcdef\",\"title\":\"010015100B514000\"}";
    CHECK(!answer_ok(boolean, strlen(boolean), &k));
    const char *string = "{\"version\":\"1\",\"proto\":\"nxnative-lan\",\"instance\":\"0123456789abcdef\",\"title\":\"010015100B514000\"}";
    CHECK(!answer_ok(string, strlen(string), &k));
    const char *other = "{\"version\":1,\"proto\":\"nxnative-lan\",\"instance\":\"fedcba9876543210\",\"title\":\"010015100B514000\"}";
    CHECK(!answer_ok(other, strlen(other), &k));
    const char *missing = "{\"version\":1,\"proto\":\"nxnative-lan\",\"instance\":\"0123456789abcdef\"}";
    CHECK(!answer_ok(missing, strlen(missing), &k));
    const char *v2 = "{\"version\":2,\"proto\":\"nxnative-lan\",\"instance\":\"0123456789abcdef\",\"title\":\"010015100B514000\"}";
    CHECK(!answer_ok(v2, strlen(v2), &k));
    const char *broken = "{\"version\":1,\"proto\":\"nxnative-lan\",\"instance\":\"0123456789abcdef\",\"title\":\"010015100B514000\"";
    CHECK(!answer_ok(broken, strlen(broken), &k));
    CHECK(!answer_ok("[]", 2, &k));
}

static void test_txt(void) {
    char id[17], title[17];
    const char *keys[] = {"txtvers", "nxproto", "nxver", "nxid", "nxtitle", "path", "nxlcid"};
    const char *v[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "010015100B514000", "/nxnative/lan", ""};
    snprintf(g_title, sizeof g_title, "010015100B514000");
    snprintf(g_id, sizeof g_id, "aaaaaaaaaaaaaaaa");
    uint64_t mine[2] = {0x0100AAAA00000000ull, 0x0100BBBB00000000ull};
    lcid_set(mine, 2);
    CHECK(txt_match(keys, v, 7, "nxnative-0123456789abcdef", id, title) && !strcmp(id, "0123456789abcdef") && !strcmp(title, "010015100B514000"));
    CHECK(txt_match(keys, v, 7, "nxnative-0123456789abcdef (2)", id, title));
    CHECK(!txt_match(keys, v, 7, "nxnative-0123456789abcdef (x)", id, title));
    CHECK(!txt_match(keys, v, 7, "nxnative-0123456789abcdeg", id, title));
    const char *v_self[] = {"1", "nxnative-lan", "1", "aaaaaaaaaaaaaaaa", "010015100B514000", "/nxnative/lan", ""};
    CHECK(!txt_match(keys, v_self, 7, "nxnative-aaaaaaaaaaaaaaaa", id, title));   // this game's own advertisement
    const char *v_other[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "0100000000001000", "/nxnative/lan", ""};
    CHECK(!txt_match(keys, v_other, 7, "nxnative-0123456789abcdef", id, title));
    const char *v_shared[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "0100000000001000", "/nxnative/lan", "0100CCCC00000000,0100BBBB00000000"};
    CHECK(txt_match(keys, v_shared, 7, "nxnative-0123456789abcdef", id, title));   // another title that shares a LocalCommunicationId
    const char *v_badlcid[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "0100000000001000", "/nxnative/lan", "0100bbbb00000000"};
    CHECK(!txt_match(keys, v_badlcid, 7, "nxnative-0123456789abcdef", id, title));
    const char *v_ver[] = {"1", "nxnative-lan", "2", "0123456789abcdef", "010015100B514000", "/nxnative/lan", ""};
    CHECK(!txt_match(keys, v_ver, 7, "nxnative-0123456789abcdef", id, title));
    const char *v_path[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "010015100B514000", "/", ""};
    CHECK(!txt_match(keys, v_path, 7, "nxnative-0123456789abcdef", id, title));
    const char *v_upper[] = {"1", "nxnative-lan", "1", "0123456789ABCDEF", "010015100B514000", "/nxnative/lan", ""};
    CHECK(!txt_match(keys, v_upper, 7, "nxnative-0123456789ABCDEF", id, title));
    g_title[0] = g_id[0] = 0;
    lcid_set(NULL, 0);
}

static void test_routes(void) {
    scan_interfaces(&g_routes);
    CHECK(g_routes.nif == 1 && g_routes.wifi_index == 7 && g_routes.nlocal == 2);
    CHECK(route_for(htonl(LAN_PEER_ADDR)) == 7);
    CHECK(route_for(htonl(LAN_WIFI_ADDR)) == 0);   // this host
    CHECK(route_for(htonl(0x0a4d0000u)) == 0 && route_for(htonl(0x0a4d00ffu)) == 0);   // network and broadcast
    CHECK(route_for(htonl(0x0a4e0009u)) == 0);   // off-link
    CHECK(route_for(htonl(0x7f000002u)) == 0 && route_for(htonl(0xe0000001u)) == 0);
    g_routes = (lan_routes){0};
}

// GET from this game's own endpoint; accept reports the peer address so on_wifi lets it in
static int fetch(const char *request, char *out, size_t cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(g_port), .sin_addr.s_addr = htonl(LAN_WIFI_ADDR)};
    if (fd < 0 || fake_connect(fd, (struct sockaddr *)&a, sizeof a)) { if (fd >= 0) close(fd); return -1; }
    (void)!send(fd, request, strlen(request), MSG_NOSIGNAL);
    size_t have = 0;
    for (;;) { ssize_t n = recv(fd, out + have, cap - 1 - have, 0); if (n <= 0) break; have += (size_t)n; if (have == cap - 1) break; }
    out[have] = 0;
    close(fd);
    return (int)have;
}

static void test_session(void) {
    setenv("DM_NETWORK", "lan", 1);
    setenv("DM_LAN_PEERS", "10.77.0.8, 10.78.0.1;127.0.0.1 10.77.0.8", 1);
    dm_lan_nsd_register(&g_rec);
    dm_lan_discovery_start();
    CHECK(wait_for(advertised, 3000));
    uint32_t addr = 0, mask = 0;
    CHECK(!dm_lan_wifi_ipconfig(&addr, &mask) && addr == htonl(LAN_WIFI_ADDR) && mask == htonl(0xffffff00u));
    CHECK(dm_lan_peer_interface(htonl(LAN_PEER_ADDR)) == 7);
    CHECK(roster_has(0x0a4d0008u) && dm_lan_peer_addresses(NULL, 0) == 1);   // typed peers: off-link, loopback and the duplicate dropped
    pthread_mutex_lock(&g_rec_lock);
    char expect[128];
    snprintf(expect, sizeof expect, "nxnative-%s", g_id);
    CHECK(!strcmp(g_adv_name, expect) && g_adv_if == 7 && g_browse_if == 7);
    CHECK(strstr(g_adv_txt, "txtvers=1;nxproto=nxnative-lan;nxver=1;nxid=") && strstr(g_adv_txt, "nxtitle=010015100B514000;path=/nxnative/lan;nxlcid="));
    pthread_mutex_unlock(&g_rec_lock);

    // This game's endpoint, as a peer on the Wi-Fi sees it
    char resp[1024];
    g_accept_from = htonl(LAN_PEER_ADDR);
    CHECK(fetch("GET /nxnative/lan HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 200 OK\r\n", 17));
    char *body = strstr(resp, "\r\n\r\n");
    lan_svc self = {0};
    memcpy(self.id, g_id, 17); memcpy(self.title, g_title, 17);
    CHECK(body && answer_ok(body + 4, strlen(body + 4), &self));
    CHECK(body && strstr(body, "\"platform\":\"Linux\"") && strstr(body, "\"capabilities\":[\"udp-roster/1\"]"));
    CHECK(fetch("GET /other HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 404 Not Found\r\n", 24) && strstr(resp, "\r\n\r\n{}"));
    CHECK(fetch("BREW\r\n\r\n", resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 400 Bad Request\r\n", 26));
    g_accept_from = htonl(0x0a4e0009u);   // not on the Wi-Fi: closed without an answer
    CHECK(fetch("GET /nxnative/lan HTTP/1.1\r\n\r\n", resp, sizeof resp) == 0);
    g_accept_from = 0;

    // A peer found by the browse: validated over HTTP, then listed; a wrong answer takes it out after LAN_FAILS rechecks
    peer_start();
    snprintf(g_peer_body, sizeof g_peer_body, "{\"capabilities\":[\"udp-roster\\/1\"],\"instance\":\"0123456789abcdef\",\"platform\":\"iOS\",\"proto\":\"nxnative-lan\",\"title\":\"%s\",\"version\":1}", g_title);
    const char *keys[] = {"txtvers", "nxproto", "nxver", "nxid", "nxtitle", "path"};
    const char *values[] = {"1", "nxnative-lan", "1", "0123456789abcdef", g_title, "/nxnative/lan"};
    dm_lan_nsd_found("nxnative-0123456789abcdef", keys, values, 6, htonl(LAN_PEER_ADDR), g_peer_port);
    CHECK(wait_for(peer_listed, 4000));
    CHECK(dm_lan_peer_addresses(NULL, 0) == 2);
    dm_lan_nsd_lost("nxnative-0123456789abcdef");
    CHECK(peer_gone());
    const char *values_other[] = {"1", "nxnative-lan", "1", "0123456789abcdef", "0100000000001000", "/nxnative/lan"};
    dm_lan_nsd_found("nxnative-0123456789abcdef", keys, values_other, 6, htonl(LAN_PEER_ADDR), g_peer_port);   // another game: ignored
    usleep(300000);
    CHECK(peer_gone());
    snprintf(g_peer_body, sizeof g_peer_body, "{\"instance\":\"0123456789abcdef\",\"proto\":\"nxnative-lan\",\"title\":\"%s\",\"version\":\"1\"}", g_title);
    dm_lan_nsd_found("nxnative-0123456789abcdef", keys, values, 6, htonl(LAN_PEER_ADDR), g_peer_port);   // answers, but not this protocol's JSON
    usleep(500000);
    CHECK(peer_gone());

    setenv("DM_LAN_PEERS", "10.77.0.10", 1);
    dm_lan_apply_saved_peers();
    CHECK(roster_has(0x0a4d000au) && !roster_has(0x0a4d0008u));
    dm_lan_discovery_stop();
    CHECK(g_withdrawn >= 1 && !g_browsing);
    CHECK(dm_lan_wifi_ipconfig(&addr, &mask) == -1 && dm_lan_peer_addresses(NULL, 0) == 0 && dm_lan_peer_interface(htonl(LAN_PEER_ADDR)) == 0);
    dm_lan_discovery_stop();   // twice is harmless
    close(g_peer_fd);
}

int main(void) {
    test_http_whole();
    test_answer();
    test_txt();
    test_routes();
    unsetenv("DM_NETWORK");
    dm_lan_discovery_start();   // not lan: nothing starts
    CHECK(!g_running && dm_lan_peer_addresses(NULL, 0) == 0);
    test_session();
    printf("t_lan_discovery_linux: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
