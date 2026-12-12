// nn::ssl on Linux / Android (linux/hle_ssl_linux.c): context setup in every network mode (Create, GetContextId, ImportServerPki in PEM and DER, RemovePki, ImportClientPki,
// Destroy), connections in DM_NETWORK=online on a real loopback TCP socket of the network-mode transport (hle_net_backend.c), the handshake's [RED] failure without a TLS engine,
// and, over a stand-in engine that passes bytes through unencrypted, everything hle_ssl_linux.c does around an engine: blocking and non-blocking Read / Write / Peek /
// Pending / Poll, the pending-record rule of a write that would block, the certificate buffer and GetServerCertDetail, ALPN, CipherInfo, Destroy closing the guest's socket
// (or not, with DoNotCloseSocket). The test certificate and identity are a throwaway self-signed P-256 pair made for this test (CN nxnative.test; PKCS #12 password "secret").
#include "../linux/hle_ssl_linux.c"
#include "net_socket.h"
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>

__thread _Atomic int dm_host_work;
void dm_thread_native_wait(int entering) { (void)entering; }
void dm_guest_write_prepare(void *addr, size_t len) { (void)addr; (void)len; }
static __thread int t_errno;
void dm_sk_set_errno(int error) { t_errno = error; }
void *guest_sym(const char *name) { (void)name; return NULL; }

static int checks, failed;
#define CHECK(c, what) do { checks++; if (!(c)) { failed++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, what); } } while (0)

static const char g_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBhTCCASugAwIBAgIUSt3XLumuYiR2vKQMwrZI/IdaIBUwCgYIKoZIzj0EAwIw\n"
    "GDEWMBQGA1UEAwwNbnhuYXRpdmUudGVzdDAeFw0yNjEyMTIxMTQ2NTdaFw0zNjEy\n"
    "MDkxMTQ2NTdaMBgxFjAUBgNVBAMMDW54bmF0aXZlLnRlc3QwWTATBgcqhkjOPQIB\n"
    "BggqhkjOPQMBBwNCAAR8+dKO0tr/T1IYViPFOw9gLT/Io0sJhtaX2wVG/2HaeNhg\n"
    "301F4UlGBHgrac+9YMUd/P1OcigVITvSm9fZYOnno1MwUTAdBgNVHQ4EFgQUYqJc\n"
    "E9HsvjtwTPj2dyySO5B3g4AwHwYDVR0jBBgwFoAUYqJcE9HsvjtwTPj2dyySO5B3\n"
    "g4AwDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNIADBFAiADtnbCw+3swbVK\n"
    "4mQJJ8hVM0HcYnOSSjif1BED9+W6nQIhALdp6G8NBwS7xhJtzB7aUgZK85WLOyn1\n"
    "mCRgAtKojRpX\n"
    "-----END CERTIFICATE-----\n";
static const char g_p12_base64[] =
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

// ---------- the stand-in engine: plaintext over the socket, with the engine contract's results ----------
struct dm_tls_session { int fd; size_t anchors; char host[256]; bool sni; unsigned min, max; int closed_notify; };
static _Atomic int g_opened, g_closed, g_notified, g_verify_fail, g_write_block;
static dm_tls_session *pt_open(const dm_tls_config *config) {
    dm_tls_session *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fd = config->fd; s->anchors = config->anchor_count; s->sni = config->sni; s->min = config->min_version; s->max = config->max_version;
    snprintf(s->host, sizeof s->host, "%s", config->hostname);
    atomic_fetch_add(&g_opened, 1);
    return s;
}
static int pt_handshake(dm_tls_session *s) { (void)s; return atomic_load(&g_verify_fail) ? DM_TLS_VERIFY_FAIL : DM_TLS_OK; }
static int pt_read(dm_tls_session *s, void *buffer, size_t size, size_t *done) {
    ssize_t n = recv(s->fd, buffer, size, MSG_DONTWAIT);
    if (n > 0) { *done = (size_t)n; return DM_TLS_OK; }
    if (!n) return DM_TLS_FAIL;   // a bare TCP EOF is truncation, not close_notify
    return errno == EAGAIN ? DM_TLS_WANT_READ : DM_TLS_FAIL;
}
static int pt_write(dm_tls_session *s, const void *buffer, size_t size, size_t *done) {
    if (atomic_load(&g_write_block)) { atomic_fetch_sub(&g_write_block, 1); return DM_TLS_WANT_WRITE; }
    ssize_t n = send(s->fd, buffer, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n >= 0) { *done = (size_t)n; return DM_TLS_OK; }
    return errno == EAGAIN ? DM_TLS_WANT_WRITE : DM_TLS_FAIL;
}
static size_t pt_pending(dm_tls_session *s) { (void)s; return 0; }
static void pt_close(dm_tls_session *s, bool notify) { atomic_fetch_add(&g_closed, 1); if (notify) atomic_fetch_add(&g_notified, 1); free(s); }
static uint8_t g_der[1024]; static long g_der_size;
static size_t pt_peer(dm_tls_session *s, dm_tls_cert *out, size_t capacity) {
    (void)s;
    for (size_t i = 0; i < 2 && i < capacity; i++) out[i] = (dm_tls_cert){g_der, (size_t)g_der_size};
    return 2;
}
static int pt_cipher(dm_tls_session *s, uint16_t *suite, unsigned *version) { (void)s; *suite = 0xc02b; *version = 0x0303; return DM_TLS_OK; }
static size_t pt_alpn(dm_tls_session *s, char *out, size_t capacity) { (void)s; if (capacity < 2) return 0; memcpy(out, "h2", 2); return 2; }
static const dm_tls_engine g_plaintext = {"plaintext", pt_open, pt_handshake, pt_read, pt_write, pt_pending, pt_close, pt_peer, pt_cipher, pt_alpn, NULL};

// A connected loopback TCP pair: the guest's network-mode socket and a plain host socket for the far end
static int connected_pair(int *far) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    if (listener < 0 || bind(listener, (struct sockaddr *)&a, sizeof a) || listen(listener, 1) || getsockname(listener, (struct sockaddr *)&a, &n)) return -1;
    int guest = dm_net_socket(2, 1, 0);
    uint8_t to[16] = {16, 2};
    memcpy(to + 2, &a.sin_port, 2); memcpy(to + 4, &a.sin_addr.s_addr, 4);
    if (guest < 0 || dm_net_connect(guest, to, sizeof to)) return -1;
    *far = accept(listener, NULL, NULL);
    close(listener);
    return *far < 0 ? -1 : guest;
}
static int guest_open(int guest) { uint8_t a[16]; unsigned n = sizeof a; return !dm_net_name(guest, a, &n, 0); }

// DM_NETWORK is read once per process (net_socket.h): the test runs once offline (--offline: context setup, client identities) and once online (the rest)
int main(int argc, char **argv) {
    int offline = argc > 1 && !strcmp(argv[1], "--offline");
    uint8_t ctx[16], ctx2[16], conn[16], conn2[16];   // the guest's objects: only their addresses matter
    uint64_t id = 0, id2 = 0;
    const char *b = strstr(g_pem, "-----\n") + 6, *e = strstr(g_pem, "-----END");   // the PEM's one block: the base64 between its markers
    g_der_size = base64_decode(b, (size_t)(e - b), g_der);
    CHECK(g_der_size > 0 && der_certificate(g_der, (size_t)g_der_size), "the test certificate is a DER X.509 frame");

    // Context setup works in every mode
    if (offline) unsetenv("DM_NETWORK");
    else setenv("DM_NETWORK", "online", 1);
    CHECK(dm_ssl_context_id(ctx, &id) == 0 && id == 0, "GetContextId before Create: 0, success");
    CHECK(dm_ssl_context_create(ctx, 0x05000001) == 0, "Create with Auto and an SDK version tag");
    CHECK(dm_ssl_context_create(ctx, 1) == DM_SSL_FAIL, "a second Create of the same object fails");
    CHECK(dm_ssl_context_create(ctx2, 64) == DM_SSL_FAIL && dm_ssl_context_create(ctx2, 0x80) == DM_SSL_FAIL, "TLS 1.3 alone and unknown bits are refused, as on Apple");
    CHECK(dm_ssl_context_id(ctx, &id) == 0 && id != 0, "GetContextId after Create");
    uint64_t pem_id = 0, der_id = 0, bad_id = 1;
    CHECK(dm_ssl_import_server(ctx, &pem_id, g_pem, sizeof g_pem - 1, 1) == 0 && pem_id, "ImportServerPki PEM");
    CHECK(dm_ssl_import_server(ctx, &der_id, g_der, (unsigned)g_der_size, 2) == 0 && der_id && der_id != pem_id, "ImportServerPki DER");
    CHECK(dm_ssl_import_server(ctx, &bad_id, g_der, (unsigned)g_der_size - 1, 2) == DM_SSL_FAIL && !bad_id, "a cut DER certificate is refused");
    CHECK(dm_ssl_import_server(ctx, &bad_id, "not a certificate", 17, 1) == DM_SSL_FAIL, "PEM without a certificate block is refused");
    CHECK(dm_ssl_import_server(ctx, &bad_id, g_pem, sizeof g_pem - 1, 3) == DM_SSL_FAIL, "an unknown format is refused");
    char two[2 * sizeof g_pem + 16];
    snprintf(two, sizeof two, "comment\n%s%s", g_pem, g_pem);
    uint64_t two_id = 0;
    CHECK(dm_ssl_import_server(ctx, &two_id, two, (unsigned)strlen(two), 1) == 0, "PEM with two blocks and text around them");
    ssl_context *c = get_context(ctx);
    CHECK(c && c->nanchors == 3 && c->anchors[2].count == 2 && c->anchors[2].certs[1].size == (size_t)g_der_size && !memcmp(c->anchors[2].certs[1].der, g_der, (size_t)g_der_size),
          "each block is kept as its DER");
    context_put(c);
    CHECK(dm_ssl_remove_pki(ctx, der_id) == 0 && dm_ssl_remove_pki(ctx, der_id) == DM_SSL_FAIL, "RemovePki once");
    uint8_t p12[2048]; long p12_size = base64_decode(g_p12_base64, sizeof g_p12_base64 - 1, p12);
    uint64_t client = 0;
    CHECK(p12_size > 0 && der_pfx(p12, (size_t)p12_size), "the test identity is a PFX frame");
    if (offline) {
        CHECK(dm_ssl_import_client(ctx, &client, p12, (unsigned)p12_size - 1, "secret", 6) == DM_SSL_FAIL && !client, "a cut PKCS #12 is refused");
        CHECK(dm_ssl_import_client(ctx, &client, p12, (unsigned)p12_size, "secret", 6) == 0 && client, "ImportClientPki without an engine: registered, [RED] password unchecked");
        CHECK(dm_ssl_import_client(ctx, &id2, p12, (unsigned)p12_size, "secret", 6) == DM_SSL_FAIL, "one client identity per context");
        CHECK(dm_ssl_remove_pki(ctx, client) == 0, "RemovePki of the client identity");
        CHECK(dm_ssl_connection_create(conn, ctx) == DM_SSL_FAIL, "no connection offline");
        CHECK(dm_ssl_context_destroy(ctx) == 0, "Context::Destroy");
        printf("t_ssl_linux (--offline): %d checks, %d failed\n", checks, failed);
        return failed != 0;
    }

    // Online: connections on the guest's sockets
    CHECK(dm_ssl_import_client(ctx, &client, p12, (unsigned)p12_size, "secret", 6) == DM_SSL_FAIL, "no client identity online (no client authentication), as on Apple");
    CHECK(dm_ssl_connection_create(conn, ctx) == 0 && dm_ssl_connection_create(conn, ctx) == DM_SSL_FAIL, "Connection::Create once");
    uint64_t cid = 0, cctx = 0;
    CHECK(dm_ssl_connection_id(conn, &cid, false) == 0 && cid && dm_ssl_connection_id(conn, &cctx, true) == 0 && cctx == id, "connection and context IDs");
    CHECK(dm_ssl_context_destroy(ctx) == DM_SSL_FAIL, "a context with a connection is not destroyed");
    int far = -1, guest = connected_pair(&far), out = -1;
    CHECK(guest >= 0, "a connected guest socket");
    CHECK(dm_ssl_get_socket(conn, &out) == DM_SSL_NO_SOCKET, "no socket yet");
    CHECK(dm_ssl_set_hostname(conn, "nxnative.test", 14) == 0, "SetHostName (with its NUL)");
    char host[64]; unsigned hs = 0;
    CHECK(dm_ssl_get_hostname(conn, host, &hs, sizeof host) == 0 && hs == 13 && !strcmp(host, "nxnative.test"), "GetHostName");
    CHECK(dm_ssl_get_hostname(conn, host, &hs, 13) == DM_SSL_FAIL && hs == 13, "GetHostName into a buffer without room for the NUL");
    CHECK(dm_ssl_set_value(conn, DM_SSL_VERIFY_OPTIONS, 1) == DM_SSL_FAIL, "verification cannot drop HostName");
    CHECK(dm_ssl_set_option(conn, 2, 1) == DM_SSL_FAIL && dm_ssl_set_option(conn, 2, 0) == 0, "SkipDefaultVerify cannot be turned on");
    CHECK(dm_ssl_set_alpn(conn, (const uint8_t *)"\x02h2\x08http/1.1", 12) == DM_SSL_FAIL, "SetNextAlpnProto before a socket fails, as on Apple");
    CHECK(dm_ssl_set_socket(conn, guest) == 0 && dm_ssl_get_socket(conn, &out) == 0 && out == guest, "SetSocketDescriptor");
    CHECK(dm_ssl_set_socket(conn, guest) == DM_SSL_FAIL, "a second SetSocketDescriptor fails");
    CHECK(dm_ssl_set_alpn(conn, (const uint8_t *)"\x02h2\x08http/1.1", 12) == 0 && dm_ssl_set_option(conn, 3, 1) == 0, "ALPN offer");

    // No engine: the handshake fails ([RED]) and I/O fails as on a connection that never shook hands
    int n = 0; char buf[64];
    CHECK(dm_ssl_handshake(conn) == DM_SSL_FAIL, "DoHandshake without a TLS engine fails");
    uint32_t last = 0;
    CHECK(dm_ssl_last_error(conn, &last, false) == 0 && last == DM_SSL_FAIL, "GetLastError keeps the failure");
    CHECK(dm_ssl_read(conn, buf, &n, sizeof buf, false) == DM_SSL_FAIL && dm_ssl_write(conn, "x", &n, 1) == DM_SSL_FAIL, "no Read or Write before a handshake");
    unsigned ev = 2, got = 0;
    CHECK(dm_ssl_poll(conn, &got, &ev, 0) == 0 && got == 2, "Poll works on the socket itself");

    // The stand-in engine
    dm_ssl_set_engine(&g_plaintext);
    CHECK(dm_ssl_handshake(conn) == 0 && atomic_load(&g_opened) == 1, "DoHandshake on the engine");
    ssl_connection *cc = get_connection(conn);
    CHECK(cc && cc->tls && cc->tls->anchors == 3 && cc->tls->sni && cc->tls->min == 0x0303 && cc->tls->max == 0x0303 && !strcmp(cc->tls->host, "nxnative.test"),
          "the engine gets the anchors, SNI, Auto's TLS 1.2 and the host name");
    connection_put(cc);
    CHECK(dm_ssl_write(conn, "hello", &n, 5) == 0 && n == 5, "Write");
    CHECK(recv(far, buf, sizeof buf, 0) == 5 && !memcmp(buf, "hello", 5), "the far end reads it");
    CHECK(send(far, "world!", 6, 0) == 6, "the far end answers");
    ev = 1; got = 0;
    CHECK(dm_ssl_poll(conn, &got, &ev, 1000) == 0 && got == 1, "Poll: readable");
    CHECK(dm_ssl_read(conn, buf, &n, 3, true) == 0 && n == 3 && !memcmp(buf, "wor", 3), "Peek");
    int pending = 0;
    CHECK(dm_ssl_pending(conn, &pending) == 0 && pending == 3, "Pending counts what Peek holds");
    CHECK(dm_ssl_read(conn, buf, &n, 2, false) == 0 && n == 2 && !memcmp(buf, "wo", 2), "Read takes the peeked bytes first");
    CHECK(dm_ssl_read(conn, buf, &n, sizeof buf, false) == 0 && n == 1 && buf[0] == 'r', "then the rest of the peek");
    CHECK(dm_ssl_read(conn, buf, &n, sizeof buf, false) == 0 && n == 3 && !memcmp(buf, "ld!", 3), "then the socket");
    CHECK(dm_ssl_set_value(conn, DM_SSL_IO_MODE, 2) == 0, "non-blocking IoMode");
    CHECK(dm_ssl_read(conn, buf, &n, sizeof buf, false) == DM_SSL_WOULD_BLOCK && n == 0, "a non-blocking Read with nothing: WouldBlock");
    atomic_store(&g_write_block, 1);
    CHECK(dm_ssl_write(conn, "abc", &n, 3) == DM_SSL_WOULD_BLOCK, "a non-blocking Write that would block: WouldBlock, the record kept");
    CHECK(dm_ssl_write(conn, "xyz", &n, 3) == DM_SSL_FAIL, "other bytes while a record is pending fail");
    CHECK(dm_ssl_write(conn, "abc", &n, 3) == 0 && n == 3 && recv(far, buf, sizeof buf, 0) == 3 && !memcmp(buf, "abc", 3), "the same bytes again finish it, once");
    CHECK(dm_ssl_set_value(conn, DM_SSL_IO_MODE, 1) == 0 && dm_ssl_set_value(conn, DM_SSL_IO_TIMEOUT, 50) == 0, "blocking, 50 ms timeout");
    uint64_t t0 = clock_ms();
    CHECK(dm_ssl_read(conn, buf, &n, sizeof buf, false) == DM_SSL_TIMEOUT && clock_ms() - t0 >= 50, "a blocking Read times out");
    uint8_t chain[2048]; unsigned size = 0, count = 0, need = 0;
    CHECK(dm_ssl_needed_cert_size(conn, &need) == 0 && need == (unsigned)g_der_size, "the leaf's size");
    CHECK(dm_ssl_set_option(conn, 1, 1) == 0 && dm_ssl_needed_cert_size(conn, &need) == 0 && need == 16 + 16 + 2 * (unsigned)g_der_size, "the chain table's size");
    CHECK(dm_ssl_handshake_certs(conn, &size, &count, chain, sizeof chain, false) == 0 && size == need && count == 2, "DoHandshake with a certificate buffer");
    struct { uint32_t size, pad; const void *data; } detail;
    CHECK(dm_ssl_cert_detail(&detail, chain, 1) == 0 && detail.size == (unsigned)g_der_size && !memcmp(detail.data, g_der, detail.size), "GetServerCertDetail");
    CHECK(dm_ssl_cert_detail(&detail, chain, 2) == DM_SSL_FAIL, "past the chain");
    unsigned state = 0, alpn_size = 0; uint8_t alpn[16];
    CHECK(dm_ssl_get_alpn(conn, &state, alpn, &alpn_size, sizeof alpn) == 0 && state == 1 && alpn_size == 2 && !memcmp(alpn, "h2", 2), "GetNextAlpnProto");
    struct { char cipher[64], protocol[8]; } info;
    CHECK(dm_ssl_cipher_info(conn, &info) == 0 && !strcmp(info.cipher, "0xc02b") && !strcmp(info.protocol, "TLSv1.2"), "GetCipherInfo");
    CHECK(dm_ssl_connection_destroy(conn) == 0 && atomic_load(&g_notified) == 1, "Destroy sends close_notify");
    CHECK(!guest_open(guest), "and closes the guest's socket");
    CHECK(dm_ssl_connection_destroy(conn) == DM_SSL_FAIL, "Destroy once");
    close(far);

    // DoNotCloseSocket keeps the guest's socket; a rejected peer is a verify error
    far = -1; guest = connected_pair(&far);
    CHECK(dm_ssl_connection_create(conn2, ctx) == 0 && dm_ssl_set_option(conn2, 0, 1) == 0 && dm_ssl_set_hostname(conn2, "127.0.0.1", 9) == 0 &&
          dm_ssl_set_socket(conn2, guest) == 0, "a second connection, DoNotCloseSocket");
    atomic_store(&g_verify_fail, 1);
    uint32_t verify = 0;
    CHECK(dm_ssl_handshake(conn2) == DM_SSL_FAIL && dm_ssl_last_error(conn2, &verify, true) == 0 && verify == DM_SSL_FAIL, "a peer that does not verify: GetVerifyCertError");
    cc = get_connection(conn2);
    CHECK(cc && cc->tls && !cc->tls->sni, "no SNI for an IP literal");
    connection_put(cc);
    CHECK(dm_ssl_handshake(conn2) == DM_SSL_FAIL, "a rejected connection stays rejected");
    CHECK(dm_ssl_connection_destroy(conn2) == 0 && guest_open(guest) && atomic_load(&g_notified) == 1, "Destroy with DoNotCloseSocket: the socket stays, no close_notify after a rejection");
    CHECK(dm_net_close(guest) == 0, "the guest closes it itself");
    close(far);
    CHECK(dm_ssl_context_destroy(ctx) == 0 && dm_ssl_context_id(ctx, &id) == 0 && id == 0, "Context::Destroy");
    CHECK(atomic_load(&g_opened) == atomic_load(&g_closed), "every engine session closed");
    dm_ssl_finalize();
    printf("t_ssl_linux: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
