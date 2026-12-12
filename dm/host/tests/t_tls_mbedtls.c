// The mbedTLS engine of nn::ssl on Linux / Android (linux/tls_mbedtls.c) against a real TLS server on loopback, with no network: mbedTLS's own server, built for this test
// only (tls_mbedtls_test_config.h adds it to the host's configuration), in a thread of this process. Every key and certificate is made when the test runs (a throwaway CA,
// a second CA nothing trusts, leaves for each case); nothing secret is committed. The PKCS #12 files are throwaway test identities (password "secret"), the first the one
// t_ssl_linux.c uses.
// The engine directly, on a non-blocking socket: TLS 1.2 and 1.3 handshakes with the CA imported as an anchor, ECDSA and RSA leaves; read and write with WANT_READ,
// WANT_WRITE and the same-bytes retry of a write that would block, a partial write of more than one record; ALPN; resumption (TLS 1.2 tickets, TLS 1.3 tickets) keyed
// as tls_engine.h says; DM_TLS_VERIFY_FAIL for an unknown CA, a wrong host name, an expired leaf, an IP literal without an IP SAN (and success with one, without SNI);
// truncation (a TCP FIN without close_notify) against an orderly close; versions the server refuses, and the context ranges the engine narrows or refuses. Then the
// service itself (hle_ssl_linux.c) over the engine, on a guest socket in DM_NETWORK=online. Three runs (Makefile.linux's CMD_t_tls_mbedtls): the machine's own roots,
// --roots-file (the system roots replaced by a bundle holding the test CA: it verifies with no anchor) and --no-roots (none found: a [RED] line, and only anchors verify).
#include "../linux/hle_ssl_linux.c"
#include "../linux/tls_mbedtls.c"
#include "net_socket.h"
#include "mbedtls/ecp.h"
#include "mbedtls/pem.h"
#include "mbedtls/rsa.h"
#include "mbedtls/ssl_ticket.h"
#include <fcntl.h>
#include <netinet/in.h>
#include <semaphore.h>

__thread _Atomic int dm_host_work;
void dm_thread_native_wait(int entering) { (void)entering; }
void dm_guest_write_prepare(void *addr, size_t len) { (void)addr; (void)len; }
static __thread int t_errno;
void dm_sk_set_errno(int error) { t_errno = error; }
void *guest_sym(const char *name) { (void)name; return NULL; }

static int checks, failed;
#define CHECK(c, what) do { checks++; if (!(c)) { failed++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, what); } } while (0)
static int rng(void *p, unsigned char *out, size_t size) { return mbedtls_psa_get_random(p, out, size); }

// ---------- throwaway identities ----------
typedef struct { mbedtls_pk_context key; mbedtls_x509_crt chain; uint8_t der[2048]; size_t der_size; char subject[128]; } identity;
static void stamp(char out[15], long days) {
    time_t t = time(NULL) + days * 86400;
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 15, "%Y%m%d%H%M%S", &tm);
}
// A certificate for a new key (P-256, or RSA-2048), signed by issuer (NULL: itself), valid from..to (YYYYMMDDhhmmss), with a DNS and an IP SAN when given
static int make_identity(identity *out, bool rsa, const char *cn, identity *issuer, bool ca, const char *from, const char *to, const char *dns, const uint8_t *ip, size_t ip_len) {
    static uint8_t serial;
    mbedtls_pk_init(&out->key);
    mbedtls_x509_crt_init(&out->chain);
    int ret = mbedtls_pk_setup(&out->key, mbedtls_pk_info_from_type(rsa ? MBEDTLS_PK_RSA : MBEDTLS_PK_ECKEY));
    if (!ret) ret = rsa ? mbedtls_rsa_gen_key(mbedtls_pk_rsa(out->key), rng, NULL, 2048, 65537) : mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(out->key), rng, NULL);
    if (ret) return ret;
    snprintf(out->subject, sizeof out->subject, "CN=%s,O=nxnative throwaway test", cn);
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &out->key);
    mbedtls_x509write_crt_set_issuer_key(&w, issuer ? &issuer->key : &out->key);
    uint8_t number[2] = {0x10, ++serial};
    mbedtls_x509_san_list san[2] = {{{0}, NULL}, {{0}, NULL}};
    int nsan = 0;
    if (dns) { san[nsan].node.type = MBEDTLS_X509_SAN_DNS_NAME; san[nsan].node.san.unstructured_name = (mbedtls_x509_buf){0, strlen(dns), (unsigned char *)(uintptr_t)dns}; nsan++; }
    if (ip) { san[nsan].node.type = MBEDTLS_X509_SAN_IP_ADDRESS; san[nsan].node.san.unstructured_name = (mbedtls_x509_buf){0, ip_len, (unsigned char *)(uintptr_t)ip}; nsan++; }
    if (nsan == 2) san[0].next = &san[1];
    uint8_t buffer[2048];
    if ((ret = mbedtls_x509write_crt_set_subject_name(&w, out->subject)) || (ret = mbedtls_x509write_crt_set_issuer_name(&w, issuer ? issuer->subject : out->subject)) ||
        (ret = mbedtls_x509write_crt_set_serial_raw(&w, number, sizeof number)) || (ret = mbedtls_x509write_crt_set_validity(&w, from, to)) ||
        (ret = mbedtls_x509write_crt_set_basic_constraints(&w, ca, ca ? -1 : 0)) ||
        (ca && (ret = mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_KEY_CERT_SIGN | MBEDTLS_X509_KU_CRL_SIGN))) ||
        (nsan && (ret = mbedtls_x509write_crt_set_subject_alternative_name(&w, san))))
        { mbedtls_x509write_crt_free(&w); return ret; }
    ret = mbedtls_x509write_crt_der(&w, buffer, sizeof buffer, rng, NULL);   // written at the buffer's end
    mbedtls_x509write_crt_free(&w);
    if (ret <= 0) return ret ? ret : -1;
    out->der_size = (size_t)ret;
    memcpy(out->der, buffer + sizeof buffer - out->der_size, out->der_size);
    if ((ret = mbedtls_x509_crt_parse_der(&out->chain, out->der, out->der_size))) return ret;
    return issuer ? mbedtls_x509_crt_parse_der(&out->chain, issuer->der, issuer->der_size) : 0;   // the server sends its leaf and the CA
}

// ---------- the server: one connection per run, blocking, in a thread ----------
enum { S_ECHO, S_BYE, S_CUT, S_SINK };
typedef struct {
    int listener, port, mode;
    unsigned min, max;
    identity *id;
    const char **alpn;
    pthread_t thread;
    sem_t go;
    int handshake, peer_notified, pattern_ok;
    bool sni_seen;
    char sni[256];
    size_t received;
} server;
static mbedtls_ssl_ticket_context g_tickets;
static _Atomic int g_resumed;   // tickets the server accepted: each is a resumed handshake
static int ticket_parse(void *p, mbedtls_ssl_session *session, unsigned char *buffer, size_t size) {
    int ret = mbedtls_ssl_ticket_parse(p, session, buffer, size);
    if (!ret) atomic_fetch_add(&g_resumed, 1);
    return ret;
}
static int server_sni(void *p, mbedtls_ssl_context *ssl, const unsigned char *name, size_t size) {
    (void)ssl;
    server *sv = p;
    sv->sni_seen = true;
    if (size > 255) size = 255;
    memcpy(sv->sni, name, size); sv->sni[size] = 0;
    return 0;
}
static int blocking_send(void *c, const unsigned char *b, size_t n) { ssize_t r = send(*(int *)c, b, n, MSG_NOSIGNAL); return r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : (int)r; }
static int blocking_recv(void *c, unsigned char *b, size_t n) { ssize_t r = recv(*(int *)c, b, n, 0); return r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : (int)r; }
static int write_all(mbedtls_ssl_context *ssl, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        int n = mbedtls_ssl_write(ssl, (const unsigned char *)data + done, size - done);
        if (n < 0) return n;
        done += (size_t)n;
    }
    return 0;
}
static void *server_main(void *arg) {
    server *sv = arg;
    int fd = accept(sv->listener, NULL, NULL);
    if (sv->mode == S_SINK) { int small = 4096; setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small); }
    mbedtls_ssl_config conf;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_rng(&conf, rng, NULL);
    mbedtls_ssl_conf_own_cert(&conf, &sv->id->chain, &sv->id->key);
    mbedtls_ssl_conf_min_tls_version(&conf, (mbedtls_ssl_protocol_version)sv->min);
    mbedtls_ssl_conf_max_tls_version(&conf, (mbedtls_ssl_protocol_version)sv->max);
    if (sv->alpn) mbedtls_ssl_conf_alpn_protocols(&conf, sv->alpn);
    mbedtls_ssl_conf_session_tickets_cb(&conf, mbedtls_ssl_ticket_write, ticket_parse, &g_tickets);
    mbedtls_ssl_conf_sni(&conf, server_sni, sv);
    mbedtls_ssl_setup(&ssl, &conf);
    mbedtls_ssl_set_bio(&ssl, &fd, blocking_send, blocking_recv, NULL);
    sv->handshake = fd < 0 ? -1 : mbedtls_ssl_handshake(&ssl);
    uint8_t buffer[16384];
    int n;
    if (!sv->handshake) switch (sv->mode) {
        case S_ECHO:
            while ((n = mbedtls_ssl_read(&ssl, buffer, sizeof buffer)) > 0) if (write_all(&ssl, buffer, (size_t)n)) break;
            if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { sv->peer_notified = 1; mbedtls_ssl_close_notify(&ssl); }
            break;
        case S_BYE:
        case S_CUT:
            if (mbedtls_ssl_read(&ssl, buffer, sizeof buffer) > 0 && !write_all(&ssl, sv->mode == S_BYE ? "bye" : "cut", 3) && sv->mode == S_BYE)
                mbedtls_ssl_close_notify(&ssl);
            break;   // S_CUT: the socket closes with no close_notify
        case S_SINK:
            sem_wait(&sv->go);
            sv->pattern_ok = 1;
            while ((n = mbedtls_ssl_read(&ssl, buffer, sizeof buffer)) > 0) {
                for (int i = 0; i < n; i++) if (buffer[i] != (uint8_t)((sv->received + (size_t)i) % 251)) sv->pattern_ok = 0;
                sv->received += (size_t)n;
            }
            if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { sv->peer_notified = 1; mbedtls_ssl_close_notify(&ssl); }
            break;
    }
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    if (fd >= 0) close(fd);
    return NULL;
}
static void server_start(server *sv, identity *id, unsigned min, unsigned max, int mode, const char **alpn) {
    memset(sv, 0, sizeof *sv);
    sv->id = id; sv->min = min; sv->max = max; sv->mode = mode; sv->alpn = alpn; sv->handshake = 1;
    sem_init(&sv->go, 0, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof a;
    sv->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (sv->listener < 0 || bind(sv->listener, (struct sockaddr *)&a, sizeof a) || listen(sv->listener, 1) || getsockname(sv->listener, (struct sockaddr *)&a, &size)) abort();
    sv->port = ntohs(a.sin_port);
    pthread_create(&sv->thread, NULL, server_main, sv);
}
static void server_join(server *sv) { pthread_join(sv->thread, NULL); close(sv->listener); sem_destroy(&sv->go); }

// ---------- the client: the engine on a non-blocking socket ----------
static identity g_ca, g_other_ca, g_leaf, g_rsa, g_foreign, g_expired, g_dns_only;
typedef struct { const char *host; unsigned min, max; bool anchor; const char *alpn; size_t alpn_size; bool resume; const char *key; } options;
static int connect_to(server *sv, int sndbuf) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sndbuf) setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)sv->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) abort();
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}
static dm_tls_session *client_open(int fd, const options *o) {
    dm_tls_cert anchor = {g_ca.der, g_ca.der_size};
    struct in_addr ip4;
    dm_tls_config config = {.fd = fd, .hostname = o->host, .sni = inet_pton(AF_INET, o->host, &ip4) != 1, .min_version = o->min ? o->min : 0x0303,
                            .max_version = o->max ? o->max : 0x0303, .anchors = o->anchor ? &anchor : NULL, .anchor_count = o->anchor ? 1 : 0,
                            .alpn = (const uint8_t *)o->alpn, .alpn_size = o->alpn_size, .resume = o->resume, .session_key = o->key ? o->key : "t"};
    return mt_engine.open(&config);
}
// Repeats a call while it answers WANT_*, waiting for the socket as hle_ssl_linux.c does; counts the waits
static int g_waits;
static bool wait_for(int fd, int status) {
    struct pollfd p = {.fd = fd, .events = status == DM_TLS_WANT_READ ? POLLIN : POLLOUT};
    g_waits++;
    return poll(&p, 1, 20000) == 1;
}
static int handshake(dm_tls_session *s, int fd) {
    int r;
    while ((r = mt_engine.handshake(s)) == DM_TLS_WANT_READ || r == DM_TLS_WANT_WRITE) if (!wait_for(fd, r)) return -99;
    return r;
}
static int read_some(dm_tls_session *s, int fd, void *buffer, size_t size, size_t *done) {
    int r;
    while ((r = mt_engine.read(s, buffer, size, done)) == DM_TLS_WANT_READ || r == DM_TLS_WANT_WRITE) if (!wait_for(fd, r)) return -99;
    return r;
}
static int write_some(dm_tls_session *s, int fd, const void *buffer, size_t size, size_t *done) {
    int r;
    while ((r = mt_engine.write(s, buffer, size, done)) == DM_TLS_WANT_READ || r == DM_TLS_WANT_WRITE) if (!wait_for(fd, r)) return -99;
    return r;
}
// One connection: handshake, then ping / pong. The handshake's result; *pong set when the echo came back
typedef struct { int handshake; bool pong; uint16_t suite; unsigned version; size_t certs; char alpn[32]; } outcome;
static outcome run(identity *id, unsigned smin, unsigned smax, const char **server_alpn, const options *o, server *out) {
    outcome r = {0};
    server sv;
    server_start(&sv, id, smin, smax, S_ECHO, server_alpn);
    int fd = connect_to(&sv, 0);
    dm_tls_session *s = client_open(fd, o);
    r.handshake = s ? handshake(s, fd) : -98;
    if (r.handshake == DM_TLS_OK) {
        size_t n = 0;
        char buffer[16];
        r.pong = write_some(s, fd, "ping", 4, &n) == DM_TLS_OK && n == 4 && read_some(s, fd, buffer, sizeof buffer, &n) == DM_TLS_OK && n == 4 && !memcmp(buffer, "ping", 4);
        mt_engine.cipher(s, &r.suite, &r.version);
        dm_tls_cert certs[4];
        r.certs = mt_engine.peer_certificates(s, certs, 4);
        r.alpn[mt_engine.alpn_selected(s, r.alpn, sizeof r.alpn - 1)] = 0;
    }
    if (s) mt_engine.close(s, r.handshake == DM_TLS_OK);
    shutdown(fd, SHUT_RDWR);   // a server still waiting in its handshake (the client gave up) sees the end
    close(fd);
    server_join(&sv);
    if (out) *out = sv;
    return r;
}

// ---------- the service (hle_ssl_linux.c) over the engine ----------
static int guest_connect(server *sv) {
    int guest = dm_net_socket(2, 1, 0);
    uint8_t to[16] = {16, 2};
    uint16_t port = htons((uint16_t)sv->port);
    uint32_t address = htonl(INADDR_LOOPBACK);
    memcpy(to + 2, &port, 2); memcpy(to + 4, &address, 4);
    return guest >= 0 && !dm_net_connect(guest, to, sizeof to) ? guest : -1;
}
static void service_checks(void) {
    setenv("DM_NETWORK", "online", 1);
    uint8_t ctx[16], conn[16], conn2[16];
    uint64_t anchor_id = 0;
    CHECK(dm_ssl_context_create(ctx, 32 | 64) == 0, "service: a context for TLS 1.2 and 1.3");
    CHECK(dm_ssl_import_server(ctx, &anchor_id, g_ca.der, (unsigned)g_ca.der_size, 2) == 0, "service: ImportServerPki of the test CA");
    server sv;
    server_start(&sv, &g_leaf, 0x0303, 0x0304, S_ECHO, NULL);
    int guest = guest_connect(&sv);
    CHECK(guest >= 0 && dm_ssl_connection_create(conn, ctx) == 0 && dm_ssl_set_hostname(conn, "nxnative.test", 14) == 0 && dm_ssl_set_socket(conn, guest) == 0 &&
          dm_ssl_set_option(conn, 1, 1) == 0, "service: a connection on a guest socket");
    CHECK(dm_ssl_handshake(conn) == 0, "service: DoHandshake on mbedTLS");
    int n = 0;
    char buffer[16];
    CHECK(dm_ssl_write(conn, "hello", &n, 5) == 0 && n == 5 && dm_ssl_read(conn, buffer, &n, sizeof buffer, false) == 0 && n == 5 && !memcmp(buffer, "hello", 5),
          "service: Write and Read through TLS");
    struct { char cipher[64], protocol[8]; } info;
    CHECK(dm_ssl_cipher_info(conn, &info) == 0 && !strcmp(info.protocol, "TLSv1.3") && !strncmp(info.cipher, "0x130", 5), "service: GetCipherInfo names TLS 1.3");
    unsigned need = 0, size = 0, count = 0;
    uint8_t chain[4096];
    CHECK(dm_ssl_needed_cert_size(conn, &need) == 0 && need == 16 + 16 + g_leaf.der_size + g_ca.der_size, "service: the server's chain, leaf and CA");
    CHECK(dm_ssl_handshake_certs(conn, &size, &count, chain, sizeof chain, false) == 0 && count == 2 && size == need, "service: DoHandshake's certificate buffer");
    CHECK(dm_ssl_set_value(conn, DM_SSL_IO_MODE, 2) == 0 && dm_ssl_read(conn, buffer, &n, sizeof buffer, false) == DM_SSL_WOULD_BLOCK, "service: non-blocking Read: WouldBlock");
    CHECK(dm_ssl_connection_destroy(conn) == 0, "service: Destroy");
    server_join(&sv);
    CHECK(sv.peer_notified, "service: Destroy sent close_notify");

    // No anchor for this leaf's CA in a second context: the handshake fails as a verify error
    uint8_t ctx2[16];
    CHECK(dm_ssl_context_create(ctx2, 1) == 0, "service: a context with Auto");
    server_start(&sv, &g_leaf, 0x0303, 0x0304, S_ECHO, NULL);
    guest = guest_connect(&sv);
    uint32_t verify = 0;
    CHECK(guest >= 0 && dm_ssl_connection_create(conn2, ctx2) == 0 && dm_ssl_set_hostname(conn2, "nxnative.test", 13) == 0 && dm_ssl_set_socket(conn2, guest) == 0,
          "service: a connection without the CA");
    CHECK(dm_ssl_handshake(conn2) == DM_SSL_FAIL && dm_ssl_last_error(conn2, &verify, true) == 0 && verify == DM_SSL_FAIL, "service: an unknown CA is GetVerifyCertError");
    CHECK(dm_ssl_connection_destroy(conn2) == 0, "service: Destroy after a rejection");
    server_join(&sv);
    CHECK(dm_ssl_context_destroy(ctx) == 0 && dm_ssl_context_destroy(ctx2) == 0, "service: Context::Destroy");
    dm_ssl_finalize();
}

static const char g_p12_base64[] =   // PBES2 / AES-256-CBC bags, SHA-256 MAC: t_ssl_linux.c's throwaway identity
    "MIIEHAIBAzCCA9IGCSqGSIb3DQEHAaCCA8MEggO/MIIDuzCCAnIGCSqGSIb3DQEHBqCCAmMwggJfAgEAMIICWAYJKoZIhvcNAQcBMFcGCSqGSIb3DQEFDTBKMCkGCSqGSIb3DQEFDDAcBAgLLtt0q6"
    "1IuQICCAAwDAYIKoZIhvcNAgkFADAdBglghkgBZQMEASoEEPoJdBMODa2RpUfskee+adeAggHwzKE4q+DLH0UdiwEWl1MZ5AEJWyFH4eAoFnMcB5vDJIS6VTb7hMJ20n7c2jpshBsp/AMcuCpWmYQG"
    "vbFd8PwfeUDI4UysIsS/7eGkFdTlNFL7TmJr9i3ajCRDJwu5e96GKhJoJmUYF6ElYT6chxthg+IhcllwsSq4QcB3Og3T1lV828/dPZVNgtB7HOTiLm99kP6XXzAfr7rBvRHHggaoHxxPM2J/tfPsj4"
    "yKqlBdaGdO/+x/XIC455MeM0NBCpJ1n2WC9YrZee78gKXMfmXEV64gDzeDFGNIZWK2ZkOrPUAgZ+kZIgaXxJAcjbEI+GwcRLQMJ/f/i3Q1VX0eBZz+OvqWY/jiP5y9X16UXY5Y6+XGl3IyZ+tmhQsE"
    "TjOZIT6ks7wsuGcftPVMTaSDzMq110JPUfmfTY6oyWQH5nIKhJD9FyI2zFyDnO1tzFzO0EVjsYPjHCrQB5YnMMgNpHzGjW+Cs0CCHKMyeXe34N9DTL6Z2YrTy+oGiWrvXnIpY4E8UrSn5zSw4Vzd0z"
    "xVWXa410tIvnp12ampvgWfPpmMEbUe78ZAjH0jJjXgviSAAmZycPi1oMTtlITYfjTAXuZvGfhhu1cOyiaMhpkubSA05yhcRlav2u3vjlsjys5YANwe4g1m1Thnfg3BPcumNL1HvjCCAUEGCSqGSIb3"
    "DQEHAaCCATIEggEuMIIBKjCCASYGCyqGSIb3DQEMCgECoIHvMIHsMFcGCSqGSIb3DQEFDTBKMCkGCSqGSIb3DQEFDDAcBAivGotwuQBiVgICCAAwDAYIKoZIhvcNAgkFADAdBglghkgBZQMEASoEEO"
    "duUwHbmQwBQr/0cpMLF68EgZCrxKyqnSRCRQRV+woE+ZViZBQcJ+b2suLtG5F5MmkumgQucCYZ5MjbOaThBE8RWTrd2Nsp9aRb67CRH/Ls4FND3Ma1mMn9s1KPfoFMvvGOnPyTGtcoq+RqX1kcL3FC"
    "0TQ5sbY/7acvljtwCIUg/7XvN7SSME8IE3bPJikS3nsxIjITpyF4AR/h4CfpNZ3OmJYxJTAjBgkqhkiG9w0BCRUxFgQU8nvHc7l9mBwSdvKJVDHIPHS0/FkwQTAxMA0GCWCGSAFlAwQCAQUABCB6WJ"
    "0Tn1jU/yPbM3cmt51m2qn8x9XnbE2vl7/CLj0x2gQIG+HuGmHVy2kCAggA";
static const char g_p12_legacy_base64[] =   // 3DES bags (pbeWithSHA1And3-KeyTripleDES-CBC), SHA-1 MAC: a throwaway identity (CN "nxnative.test throwaway legacy")
    "MIIDqgIBAzCCA3AGCSqGSIb3DQEHAaCCA2EEggNdMIIDWTCCAk8GCSqGSIb3DQEHBqCCAkAwggI8AgEAMIICNQYJKoZIhvcNAQcBMBwGCiqGSIb3DQEMAQMwDgQIrF9oMXQERtQCAggAgIICCGq6pl"
    "OdUeXabzGKl2BU1E0Gz9KxQgob6i4eOkh3VXSZ1MLUOMxTxp3r1fWjp0i7qbZTIVRWpn3LPBaHq1tzhmKWbBch0BiApHDmU3a2xoTrwRPP8FGWKH9w5TPjfE9Dnw2FEfQHBntRCdEx41a1yAFJIAQR"
    "Y0nIKuWybOamQpHKoRR8oypCoqVQ4FmCasCIuUTnnz4vY/5X62+tDGbqtd6y8+uQgRbf+lGaC7fcVGhReCPF9TcnU4Jv6RMcpa/ibE+uPYP39zuy5PMZrYWYLdbQJmOgpPCN5OUwG4oZ5Ptx4H4TpZ"
    "uC6czqwEh1qUvOSKeOI16O7S8iSOjsN6fffTC4RImhyzH2dVl68VmnprXSLt8BKCfP/OeoCSAUCdSGminRxzHOHmqE/kg+ybxWD4rLFOt4GTkoWKF8DNg7wRWY6nDrf90wcWxJj8Md2CwPFUv1Ve0k"
    "aUercUq41gW+iDJyXJ1IoIiSJYsjG4URLTGCYABItl2kzCMeeT5JprAYtN+c016gCeUFBDYO2QYX6/wgc911NTPhCwiEN0WC8cjhmNxfc/vY/I09dINRO+Gp8Ph8SMjAzGDZnjBqxxOFi/cbKP0qTH"
    "4lIL/mpi83l0BTMdCppB5nqaz8mqDc4TEOv0LGGD23DQpddfY+TO4OHyeAvnfoBrpgWhIpVrAYCQifoET7xSnaBCswggECBgkqhkiG9w0BBwGggfQEgfEwge4wgesGCyqGSIb3DQEMCgECoIG0MIGx"
    "MBwGCiqGSIb3DQEMAQMwDgQI5FZEW6yn77UCAggABIGQRvLhbBIxzA11zlPWWH6Lv5an3zrut84IPtDpSBBOVBAishDN5sZ8hxYnZELRlXoz3ZLOELCVAftXAw5qTqA+gG5JxSZHNYOhVR0b508J/1"
    "l1uRV7c9p0NUml1HDfylObqBYVRxmizh5wpdEV9EZdqn5+9a604O3UQTD0YvXi2tLPyplc3yNbQEy/0HXKPqy3MSUwIwYJKoZIhvcNAQkVMRYEFJiHoySobO4zxxu/SuDtqljsyfUcMDEwITAJBgUr"
    "DgMCGgUABBRBDIYFhhuTRPVOMs6XaS8JENIIoAQIQS9QaZOmmyoCAggA";

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    char from[15], to[15];
    stamp(from, -1); stamp(to, 30);
    static const uint8_t loopback[4] = {127, 0, 0, 1};
    CHECK(mt_ready(), "PSA crypto starts");
    CHECK(!make_identity(&g_ca, false, "nxnative test CA", NULL, true, from, to, NULL, NULL, 0), "a throwaway CA");
    CHECK(!make_identity(&g_leaf, false, "nxnative.test", &g_ca, false, from, to, "nxnative.test", loopback, 4), "an ECDSA leaf for nxnative.test and 127.0.0.1");
    CHECK(!mbedtls_ssl_ticket_setup(&g_tickets, rng, NULL, MBEDTLS_CIPHER_AES_256_GCM, 86400), "the server's ticket keys");
    options base = {.host = "nxnative.test", .anchor = true};
    outcome r;

    if (!strcmp(mode, "--roots-file") || !strcmp(mode, "--no-roots")) {
        // The system roots replaced: a bundle in TMPDIR holding the test CA as PEM, or nothing at all
        static char path[512];
        static const char *files[2], *dirs[1];
        const char *tmp = getenv("TMPDIR");
        snprintf(path, sizeof path, "%s/t_tls_mbedtls_roots.pem", tmp && *tmp ? tmp : "/tmp");
        bool have_file = !strcmp(mode, "--roots-file");
        if (have_file) {
            unsigned char pem[4096];
            size_t size = 0;
            FILE *f = fopen(path, "w");
            CHECK(f && !mbedtls_pem_write_buffer("-----BEGIN CERTIFICATE-----\n", "-----END CERTIFICATE-----\n", g_ca.der, g_ca.der_size, pem, sizeof pem, &size) &&
                  fwrite(pem, 1, strlen((char *)pem), f) == strlen((char *)pem), "the roots bundle is written");
            if (f) fclose(f);
        } else {
            snprintf(path, sizeof path, "/nonexistent/t_tls_mbedtls/roots.pem");
        }
        files[0] = path; files[1] = NULL; dirs[0] = NULL;
        mt_root_files = files; mt_root_dirs = dirs;
        options bare = base;
        bare.anchor = false;
        r = run(&g_leaf, 0x0303, 0x0304, NULL, &bare, NULL);
        if (have_file) CHECK(r.handshake == DM_TLS_OK && r.pong && mt_root_count == 1, "--roots-file: the system roots verify with no anchor");
        else CHECK(r.handshake == DM_TLS_VERIFY_FAIL && mt_root_count == 0, "--no-roots: no anchor and no system roots: a verify failure ([RED] above)");
        r = run(&g_leaf, 0x0303, 0x0304, NULL, &base, NULL);
        CHECK(r.handshake == DM_TLS_OK && r.pong, "an anchor verifies beside the system roots, or without them");
        if (have_file) unlink(path);
        printf("t_tls_mbedtls (%s): %d checks, %d failed\n", mode, checks, failed);
        return failed != 0;
    }

    char old_from[15] = "20200101000000", old_to[15] = "20210101000000";
    static const uint8_t other_ip[4] = {127, 0, 0, 2};
    CHECK(!make_identity(&g_other_ca, false, "nxnative other CA", NULL, true, from, to, NULL, NULL, 0), "a CA nothing trusts");
    CHECK(!make_identity(&g_foreign, false, "nxnative.test", &g_other_ca, false, from, to, "nxnative.test", loopback, 4), "a leaf from the other CA");
    CHECK(!make_identity(&g_expired, false, "nxnative.test", &g_ca, false, old_from, old_to, "nxnative.test", loopback, 4), "an expired leaf");
    CHECK(!make_identity(&g_dns_only, false, "nxnative.test", &g_ca, false, from, to, "nxnative.test", NULL, 0), "a leaf with a DNS SAN only");
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(!make_identity(&g_rsa, true, "nxnative.test", &g_ca, false, from, to, "nxnative.test", other_ip, 4), "an RSA-2048 leaf");
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("RSA-2048 key generation: %.1f s\n", (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);

    // Handshakes with the CA imported as the anchor
    server sv;
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &base, &sv);
    CHECK(r.handshake == DM_TLS_OK && r.pong && r.version == 0x0303 && r.suite == 0xc02b && r.certs == 2, "TLS 1.2, ECDSA leaf: ECDHE-ECDSA-AES128-GCM-SHA256, the chain");
    CHECK(sv.sni_seen && !strcmp(sv.sni, "nxnative.test"), "SNI carries the host name");
    if (mt_count(&mt_roots) == 0) printf("note: no system roots on this machine (default paths)\n");
    else printf("system roots loaded: %d\n", mt_root_count);
    bool bundle = false;
    for (size_t i = 0; mt_default_files[i]; i++) bundle |= access(mt_default_files[i], R_OK) == 0;
    CHECK(!bundle || mt_root_count > 0, "the machine's root bundle parses");
    options v13 = base;
    v13.max = 0x0304;
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &v13, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.pong && r.version == 0x0304 && (r.suite >> 8) == 0x13, "TLS 1.3, ECDSA leaf");
    r = run(&g_rsa, 0x0303, 0x0303, NULL, &base, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.pong && r.version == 0x0303 && r.suite == 0xc02f, "TLS 1.2, RSA leaf: ECDHE-RSA-AES128-GCM-SHA256");
    r = run(&g_rsa, 0x0304, 0x0304, NULL, &v13, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.pong && r.version == 0x0304, "TLS 1.3, RSA leaf (RSA-PSS)");

    // Versions: a range the server refuses fails; 1.0..1.2 is offered from 1.2 ([RED]); 1.0..1.1 alone cannot be opened ([RED])
    options only13 = base, old = base, ancient = base;
    only13.min = only13.max = 0x0304;
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &only13, NULL);
    CHECK(r.handshake == DM_TLS_FAIL, "TLS 1.3 only against a TLS 1.2 server: the handshake fails");
    r = run(&g_leaf, 0x0304, 0x0304, NULL, &base, NULL);
    CHECK(r.handshake == DM_TLS_FAIL, "TLS 1.2 only against a TLS 1.3 server: the handshake fails");
    old.min = 0x0301;
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &old, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.version == 0x0303, "TLS 1.0..1.2 is offered as 1.2 ([RED] once)");
    ancient.min = 0x0301; ancient.max = 0x0302;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client_open(fd, &ancient) == NULL, "TLS 1.0..1.1: the session does not open ([RED] once)");
    close(fd);

    // Verification failures, each DM_TLS_VERIFY_FAIL
    options wrong = base, ip = base, no_anchor = base;
    wrong.host = "other.test";
    ip.host = "127.0.0.1";
    no_anchor.anchor = false;
    r = run(&g_foreign, 0x0303, 0x0304, NULL, &base, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "an unknown CA");
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &no_anchor, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "the test CA is not among the system's roots");
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &wrong, &sv);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "a wrong host name");
    r = run(&g_expired, 0x0303, 0x0304, NULL, &base, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "an expired leaf");
    v13.host = "127.0.0.1";
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &v13, &sv);
    CHECK(r.handshake == DM_TLS_OK && r.pong && !sv.sni_seen, "an IP literal with its IP SAN verifies, and goes without SNI (TLS 1.3)");
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &ip, &sv);
    CHECK(r.handshake == DM_TLS_OK && r.pong && !sv.sni_seen, "the same over TLS 1.2");
    r = run(&g_dns_only, 0x0303, 0x0304, NULL, &ip, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "an IP literal without an IP SAN");
    r = run(&g_rsa, 0x0303, 0x0304, NULL, &ip, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL, "an IP literal that is another IP SAN than the leaf's");
    v13.host = "nxnative.test";

    // ALPN: the server's choice from the offer, or none
    static const char *http11[] = {"http/1.1", NULL}, *other[] = {"spdy/3", NULL};
    options alpn = base;
    alpn.alpn = "\x02h2\x08http/1.1"; alpn.alpn_size = 12;
    r = run(&g_leaf, 0x0303, 0x0304, http11, &alpn, NULL);
    CHECK(r.handshake == DM_TLS_OK && !strcmp(r.alpn, "http/1.1"), "ALPN: the server picks http/1.1");
    alpn.max = 0x0304;
    r = run(&g_leaf, 0x0303, 0x0304, http11, &alpn, NULL);
    CHECK(r.handshake == DM_TLS_OK && !strcmp(r.alpn, "http/1.1"), "ALPN over TLS 1.3");
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &alpn, NULL);
    CHECK(r.handshake == DM_TLS_OK && !r.alpn[0], "ALPN: a server without it chooses nothing");
    r = run(&g_leaf, 0x0303, 0x0304, other, &alpn, NULL);
    CHECK(r.handshake == DM_TLS_FAIL, "ALPN: no common protocol, the server ends the handshake");
    alpn.alpn = "\x02h2\x03" "a\0b"; alpn.alpn_size = 7;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client_open(fd, &alpn) == NULL, "ALPN: a name with a NUL byte is not offered ([RED] once)");
    close(fd);

    // Resumption: the same key resumes (TLS 1.2 ticket; TLS 1.3 ticket, which arrives after the handshake), another key or resume off does not
    options k1 = base, k2 = base, off = base, k3 = base;
    k1.resume = true; k1.key = "nxnative:1:nxnative.test:0";
    k2.resume = true; k2.key = "nxnative:2:nxnative.test:0";
    off.key = k1.key;
    k3.resume = true; k3.key = "nxnative:3:nxnative.test:0"; k3.max = 0x0304;
    int before = atomic_load(&g_resumed);
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &k1, NULL);
    CHECK(r.handshake == DM_TLS_OK && atomic_load(&g_resumed) == before, "TLS 1.2: a first connection is a full handshake");
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &k1, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.pong && atomic_load(&g_resumed) == before + 1 && r.certs == 2, "TLS 1.2: the same key resumes (the chain is still there)");
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &k2, NULL);
    CHECK(r.handshake == DM_TLS_OK && atomic_load(&g_resumed) == before + 1, "TLS 1.2: another key does not");
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &off, NULL);
    CHECK(r.handshake == DM_TLS_OK && atomic_load(&g_resumed) == before + 1, "TLS 1.2: resume off does not");
    options k1_no_anchor = k1;
    k1_no_anchor.anchor = false;
    r = run(&g_leaf, 0x0303, 0x0303, NULL, &k1_no_anchor, NULL);
    CHECK(r.handshake == DM_TLS_VERIFY_FAIL && atomic_load(&g_resumed) == before + 1, "TLS 1.2: the same key with other anchors neither resumes nor verifies");
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &k3, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.version == 0x0304 && r.pong && atomic_load(&g_resumed) == before + 1, "TLS 1.3: a full handshake, its ticket read after it");
    r = run(&g_leaf, 0x0303, 0x0304, NULL, &k3, NULL);
    CHECK(r.handshake == DM_TLS_OK && r.version == 0x0304 && r.pong && atomic_load(&g_resumed) == before + 2, "TLS 1.3: the same key resumes with the ticket");

    // I/O on the non-blocking socket: a partial write of more than a record; WANT_READ, WANT_WRITE and the same-bytes retry
    static uint8_t data[4 << 20];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i % 251);
    for (unsigned version = 0x0303; version <= 0x0304; version++) {
        server_start(&sv, &g_leaf, 0x0303, version, S_ECHO, NULL);
        fd = connect_to(&sv, 0);
        options o = base;
        o.max = version;
        dm_tls_session *s = client_open(fd, &o);
        size_t n = 0, got = 0;
        static uint8_t back[20000];
        // At most 2^14 bytes of plaintext per record: TLS 1.3's inner content type takes one of them in mbedTLS
        size_t record = version == 0x0304 ? 16383 : 16384;
        CHECK(s && handshake(s, fd) == DM_TLS_OK && write_some(s, fd, data, 20000, &n) == DM_TLS_OK && n == record, "a write of 20000 bytes sends one record");
        CHECK(write_some(s, fd, data + record, 20000 - record, &n) == DM_TLS_OK && n == 20000 - record, "the rest in a second write");
        while (got < sizeof back && read_some(s, fd, back + got, sizeof back - got, &n) == DM_TLS_OK) got += n;
        CHECK(got == sizeof back && !memcmp(back, data, sizeof back), "the echo comes back whole");
        mt_engine.close(s, true);
        close(fd);
        server_join(&sv);
    }
    for (unsigned version = 0x0303; version <= 0x0304; version++) {
        server_start(&sv, &g_leaf, 0x0303, version, S_SINK, NULL);
        fd = connect_to(&sv, 4096);
        options o = base;
        o.max = version;
        dm_tls_session *s = client_open(fd, &o);
        CHECK(s && handshake(s, fd) == DM_TLS_OK, "sink: handshake");
        size_t n = 0, sent = 0;
        uint8_t byte;
        CHECK(mt_engine.read(s, &byte, 1, &n) == DM_TLS_WANT_READ && n == 0, "read with nothing to read: WANT_READ");
        CHECK(mt_engine.pending(s) == 0, "nothing pending");
        // The server does not read yet: fill the socket until a write would block (a record does not fit in the 4 KB buffers: the first may already)
        int status;
        while ((status = mt_engine.write(s, data + sent, 16000, &n)) == DM_TLS_OK && sent < sizeof data - 32768) sent += n;
        CHECK(status == DM_TLS_WANT_WRITE && n == 0, "a full socket: WANT_WRITE, nothing written");
        sem_post(&sv.go);
        g_waits = 0;
        CHECK(write_some(s, fd, data + sent, 16000, &n) == DM_TLS_OK && n == 16000 && g_waits > 0, "the same bytes again finish the record once the server reads");
        sent += n;
        CHECK(write_some(s, fd, data + sent, 1000, &n) == DM_TLS_OK && n == 1000, "and the stream goes on");
        sent += n;
        // TLS 1.3's ticket is still unread: read it, or closing the socket with unread bytes would reset the connection before the server reads close_notify
        CHECK(mt_engine.read(s, &byte, 1, &n) == DM_TLS_WANT_READ, "nothing more to read");
        mt_engine.close(s, true);
        close(fd);
        server_join(&sv);
        CHECK(sv.received == sent && sv.pattern_ok && sv.peer_notified, "the server got every byte once, in order, then close_notify");
        if (version == 0x0303) printf("sink: %zu bytes before the socket filled (TLS 1.2)\n", sent);
    }

    // Orderly close against truncation
    for (int mode = S_BYE; mode <= S_CUT; mode++) {
        server_start(&sv, &g_leaf, 0x0303, 0x0304, mode, NULL);
        fd = connect_to(&sv, 0);
        options o = base;
        o.max = 0x0304;
        dm_tls_session *s = client_open(fd, &o);
        size_t n = 0;
        char buffer[16];
        CHECK(s && handshake(s, fd) == DM_TLS_OK && write_some(s, fd, "x", 1, &n) == DM_TLS_OK, "close: handshake, a request");
        CHECK(read_some(s, fd, buffer, sizeof buffer, &n) == DM_TLS_OK && n == 3, "close: the answer");
        int status = read_some(s, fd, buffer, sizeof buffer, &n);
        if (mode == S_BYE) CHECK(status == DM_TLS_CLOSED && n == 0 && read_some(s, fd, buffer, sizeof buffer, &n) == DM_TLS_CLOSED, "close_notify: DM_TLS_CLOSED, and again");
        else CHECK(status == DM_TLS_FAIL, "a TCP FIN without close_notify: truncation, DM_TLS_FAIL");
        mt_engine.close(s, false);
        close(fd);
        server_join(&sv);
    }
    // A closed peer: the next write is a failure (EPIPE or a reset), never SIGPIPE
    server_start(&sv, &g_leaf, 0x0303, 0x0304, S_CUT, NULL);
    fd = connect_to(&sv, 0);
    dm_tls_session *s = client_open(fd, &base);
    size_t n = 0;
    char buffer[16];
    CHECK(s && handshake(s, fd) == DM_TLS_OK && write_some(s, fd, "x", 1, &n) == DM_TLS_OK && read_some(s, fd, buffer, sizeof buffer, &n) == DM_TLS_OK, "cut: exchange");
    server_join(&sv);
    int status = DM_TLS_OK;
    for (int i = 0; i < 50 && status == DM_TLS_OK; i++) { status = write_some(s, fd, data, 16384, &n); usleep(1000); }
    CHECK(status == DM_TLS_FAIL, "writing to a closed peer fails without SIGPIPE");
    mt_engine.close(s, true);
    close(fd);

    // PKCS #12: the password opens the MAC and the bags
    uint8_t p12[2048], legacy[2048];
    long p12_size = base64_decode(g_p12_base64, sizeof g_p12_base64 - 1, p12), legacy_size = base64_decode(g_p12_legacy_base64, sizeof g_p12_legacy_base64 - 1, legacy);
    CHECK(mt_engine.pkcs12_open(p12, (size_t)p12_size, "secret", 6) == 1, "PKCS #12 (PBES2 / AES): the password opens a key and a certificate");
    CHECK(mt_engine.pkcs12_open(p12, (size_t)p12_size, "wrong", 5) == 0, "PKCS #12: a wrong password");
    CHECK(mt_engine.pkcs12_open(p12, (size_t)p12_size, "", 0) == 0, "PKCS #12: no password");
    CHECK(mt_engine.pkcs12_open(p12, (size_t)p12_size - 1, "secret", 6) == 0, "PKCS #12: a cut file");
    CHECK(mt_engine.pkcs12_open(legacy, (size_t)legacy_size, "secret", 6) == 1, "PKCS #12 (3DES): the MAC opens, the bags are not read ([RED] once)");
    CHECK(mt_engine.pkcs12_open(legacy, (size_t)legacy_size, "secreT", 6) == 0, "PKCS #12 (3DES): a wrong password");

    service_checks();
    mbedtls_ssl_ticket_free(&g_tickets);
    printf("t_tls_mbedtls: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
