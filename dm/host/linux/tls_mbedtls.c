// Linux / Android compat (dm/host/linux): the TLS engine of hle_ssl_linux.c (linux/tls_engine.h, which is its specification) on mbedTLS 3.6, vendored in dm/third_party/mbedtls
// and configured there (config/dm_mbedtls_config.h: a TLS 1.2 and 1.3 client, ECDHE with AES-GCM or ChaCha20-Poly1305, RSA and ECDSA certificates, x25519 / P-256 /
// P-384, ALPN, SNI, session tickets). It registers itself from a constructor, so linking this file is what gives the host TLS.
//   - I/O: send(MSG_NOSIGNAL | MSG_DONTWAIT) and recv(MSG_DONTWAIT) on the connection's descriptor, which is never closed here. EAGAIN is mbedTLS's WANT_READ / WANT_WRITE,
//     which are DM_TLS_WANT_*; a write that would block keeps its record inside mbedTLS, and the caller writes the same bytes again (tls_engine.h's rule, mbedTLS's own).
//     A received close_notify is DM_TLS_CLOSED; a TCP EOF without one (mbedtls_ssl_read's 0) is truncation, DM_TLS_FAIL.
//   - Versions: mbedTLS 3 has no TLS 1.0 or 1.1. A range that reaches 1.2 is offered from 1.2 (a [RED] line says 1.0 / 1.1 were dropped from it); a range below 1.2 fails
//     open with a [RED] line. Nothing is upgraded or downgraded silently.
//   - Verification is always on (MBEDTLS_SSL_VERIFY_REQUIRED, mbedTLS's default X.509 profile: SHA-256 and up, RSA from 2048 bits): the chain against the system's roots
//     plus the context's imported certificates, and the name. A DNS name is mbedTLS's own check (DNS SANs, the CN without SANs) and goes out as SNI; an IP literal is sent
//     without SNI (RFC 6066), so mbedTLS has no expected name, and the leaf must carry the address as an IP SAN (verify_name below; no CN fallback for addresses, as
//     mbedTLS's own rule). No network fetch: mbedTLS has no AIA chasing or OCSP.
//   - System roots, loaded once at the first handshake, never at open (the guest core is released during the handshake, not during open): Android's
//     /apex/com.android.conscrypt/cacerts (Android 14+), else /system/etc/security/cacerts (the user's added CAs in /data/misc/user/0/cacerts-added are not read: an app
//     trusts them only by its network security config, and the host's app does not); desktop Linux the first distribution bundle that holds a certificate, else the
//     /etc/ssl/certs folder. None found: a [RED] line, and only the context's imported certificates verify.
//   - Resumption: sessions are kept in a small cache keyed by session_key and a digest of the context's anchors (a session is resumed only under the trust it was verified
//     with, docs/architecture/authentication-and-resumption.md in mbedTLS). TLS 1.2 sessions (ticket or ID) are saved after the handshake; TLS 1.3 tickets as they arrive
//     after it (mbedTLS signals each one), each used once.
//   - pkcs12_open: the PFX's MAC is checked with the password (PKCS #12's key derivation, SHA-1 or SHA-2), then its bags are opened for a private key and a certificate
//     (PBES2 with AES; PKCS #12's own PBE ciphers, 3DES and RC2, are not compiled in: such bags are skipped with a [RED] line, and the MAC alone answers).
#include "tls_engine.h"
#include "dm.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "mbedtls/asn1.h"
#include "mbedtls/error.h"
#include "mbedtls/md.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/pkcs12.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/psa_util.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

enum { MT_CACHE = 32, MT_KEY = 32, MT_CHAIN = 16, MT_PKCS12_ITERATIONS = 1 << 20 };

static void mt_red_once(_Atomic int *said, const char *what, const char *detail) {
    if (!atomic_exchange(said, 1)) LOG("[RED] ssl (mbedTLS): %s%s", what, detail ? detail : "");
}
static const char *mt_error(int code, char *buffer, size_t size) { mbedtls_strerror(code, buffer, size); return buffer; }

// ---------- process-wide state: PSA crypto, the system roots, the session cache ----------
static pthread_once_t mt_init_once = PTHREAD_ONCE_INIT;
static int mt_init_status = -1;
static void mt_init(void) {
    psa_status_t status = psa_crypto_init();   // TLS 1.3 and the random generator (mbedtls_psa_get_random) need it
    mt_init_status = status == PSA_SUCCESS ? 0 : (int)status;
    if (mt_init_status) LOG("[RED] ssl (mbedTLS): psa_crypto_init failed (%d): no TLS", (int)status);
}
static bool mt_ready(void) { pthread_once(&mt_init_once, mt_init); return mt_init_status == 0; }

#ifdef __ANDROID__
static const char *const mt_default_files[] = {NULL};
static const char *const mt_default_dirs[] = {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts", NULL};
#else
// The distributions' bundles, in the order Go's crypto/x509 tries them (root_linux.go), then the hashed folder
static const char *const mt_default_files[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem",
                                               "/etc/pki/tls/cacert.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/cert.pem", NULL};
static const char *const mt_default_dirs[] = {"/etc/ssl/certs", NULL};
#endif
static const char *const *mt_root_files = mt_default_files;   // t_tls_mbedtls points these elsewhere before its first handshake
static const char *const *mt_root_dirs = mt_default_dirs;
static pthread_once_t mt_roots_once = PTHREAD_ONCE_INIT;
static mbedtls_x509_crt mt_roots;
static int mt_root_count;
static int mt_count(const mbedtls_x509_crt *c) { int n = 0; for (; c && c->version; c = c->next) n++; return n; }
static void mt_load_roots(void) {
    static _Atomic int said;
    mbedtls_x509_crt_init(&mt_roots);
    const char *from = NULL;
    for (size_t i = 0; mt_root_files[i] && !mt_count(&mt_roots); i++) {
        struct stat st;
        if (stat(mt_root_files[i], &st) || !S_ISREG(st.st_mode)) continue;
        (void)mbedtls_x509_crt_parse_file(&mt_roots, mt_root_files[i]);   // > 0: some blocks did not parse (unsupported algorithms); the others are kept
        from = mt_root_files[i];
    }
    for (size_t i = 0; mt_root_dirs[i] && !mt_count(&mt_roots); i++) {
        struct stat st;
        if (stat(mt_root_dirs[i], &st) || !S_ISDIR(st.st_mode)) continue;
        (void)mbedtls_x509_crt_parse_path(&mt_roots, mt_root_dirs[i]);
        from = mt_root_dirs[i];
    }
    mt_root_count = mt_count(&mt_roots);
    if (mt_root_count) LOG("ssl (mbedTLS): %d system root certificates from %s", mt_root_count, from);
    else mt_red_once(&said, "no system root certificates found (linux/tls_mbedtls.c lists the places looked in): only certificates the game imports verify", NULL);
}

// A verified chain kept with a cached session: mbedTLS keeps only the leaf in a session it copies, so a resumed connection would report a chain of one
typedef struct { uint8_t *data; size_t count; dm_tls_cert certs[MT_CHAIN]; } mt_chain;
static void mt_chain_free(mt_chain *c) { free(c->data); memset(c, 0, sizeof *c); }
static void mt_chain_copy(mt_chain *to, const dm_tls_cert *certs, size_t count) {
    mt_chain_free(to);
    size_t total = 0;
    if (count > MT_CHAIN) count = MT_CHAIN;
    for (size_t i = 0; i < count; i++) total += certs[i].size;
    if (!count || !(to->data = malloc(total))) return;
    for (size_t i = 0, at = 0; i < count; at += certs[i].size, i++) {
        memcpy(to->data + at, certs[i].der, certs[i].size);
        to->certs[i] = (dm_tls_cert){to->data + at, certs[i].size};
    }
    to->count = count;
}
typedef struct { bool used; uint8_t key[MT_KEY]; unsigned version; uint64_t stamp; mbedtls_ssl_session session; mt_chain chain; } mt_cached;
static mt_cached mt_cache[MT_CACHE];
static pthread_mutex_t mt_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mt_cache_clock;

// ---------- the session ----------
struct dm_tls_session {
    int fd;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt anchors, *anchors_tail;   // the context's certificates; at the handshake the tail links to the system roots (unlinked before they are freed)
    char *alpn_names;
    const char **alpn;
    bool started, established, closed, resume, sni;
    int failure;                               // once a handshake failed: its DM_TLS_* result, returned again
    uint8_t key[MT_KEY], ip[16];
    size_t ip_len;
    mt_chain resumed;                          // the chain saved with the session offered for resumption
};

static int mt_send(void *context, const unsigned char *buffer, size_t size) {
    dm_tls_session *s = context;
    for (;;) {
        ssize_t n = send(s->fd, buffer, size, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) return (int)n;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
}
static int mt_recv(void *context, unsigned char *buffer, size_t size) {
    dm_tls_session *s = context;
    for (;;) {
        ssize_t n = recv(s->fd, buffer, size, MSG_DONTWAIT);
        if (n >= 0) return (int)n;   // 0: the peer's FIN; mbedTLS reports it as EOF, which is truncation unless close_notify came first
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
}

// An IP literal's name check on the leaf (depth 0): one of its IP SANs is the address. mbedTLS checks the rest of the chain, and its own flags stay
static int mt_verify_address(void *context, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    dm_tls_session *s = context;
    if (depth) return 0;
    bool found = false;
    if (mbedtls_x509_crt_has_ext_type(crt, MBEDTLS_X509_EXT_SUBJECT_ALT_NAME))
        for (const mbedtls_x509_sequence *san = &crt->subject_alt_names; san && !found; san = san->next)
            found = san->buf.tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_IP_ADDRESS) && san->buf.len == s->ip_len && !memcmp(san->buf.p, s->ip, s->ip_len);
    if (!found) *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
    return 0;
}

// The cache key: SHA-256 of the caller's key and every anchor's DER, so a session resumes only under the trust it was verified with
static void mt_cache_key(const dm_tls_config *config, uint8_t out[MT_KEY]) {
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    const char *key = config->session_key ? config->session_key : "";
    mbedtls_sha256_update(&h, (const unsigned char *)key, strlen(key) + 1);
    for (size_t i = 0; i < config->anchor_count; i++) {
        uint8_t size[8];
        for (int b = 0; b < 8; b++) size[b] = (uint8_t)((uint64_t)config->anchors[i].size >> (8 * b));
        mbedtls_sha256_update(&h, size, sizeof size);
        mbedtls_sha256_update(&h, config->anchors[i].der, config->anchors[i].size);
    }
    mbedtls_sha256_finish(&h, out);
    mbedtls_sha256_free(&h);
}
// The peer's chain, leaf first: what mbedTLS holds, or on a resumed connection (mbedTLS has the leaf alone, or none in a TLS 1.3 resumption) the one saved with the session
static size_t mt_chain_now(dm_tls_session *s, dm_tls_cert *out, size_t capacity) {
    const mbedtls_x509_crt *c = mbedtls_ssl_get_peer_cert(&s->ssl);
    size_t n = 0;
    for (const mbedtls_x509_crt *p = c; p && p->version; p = p->next, n++) if (n < capacity) out[n] = (dm_tls_cert){p->raw.p, p->raw.len};
    bool same_leaf = n == 1 && s->resumed.count && c->raw.len == s->resumed.certs[0].size && !memcmp(c->raw.p, s->resumed.certs[0].der, c->raw.len);
    if (s->resumed.count && (n == 0 || same_leaf)) {
        for (size_t i = 0; i < s->resumed.count && i < capacity; i++) out[i] = s->resumed.certs[i];
        n = s->resumed.count;
    }
    return n;
}
static void mt_cache_take(dm_tls_session *s) {
    pthread_mutex_lock(&mt_cache_lock);
    for (int i = 0; i < MT_CACHE; i++) {
        mt_cached *e = &mt_cache[i];
        if (!e->used || memcmp(e->key, s->key, MT_KEY)) continue;
        if (!mbedtls_ssl_set_session(&s->ssl, &e->session)) mt_chain_copy(&s->resumed, e->chain.certs, e->chain.count);   // a copy; one that cannot be offered: a full handshake
        if (e->version == MBEDTLS_SSL_VERSION_TLS1_3) { mbedtls_ssl_session_free(&e->session); mt_chain_free(&e->chain); e->used = false; }   // a TLS 1.3 ticket is used once (RFC 8446 C.4)
        else e->stamp = ++mt_cache_clock;
        break;
    }
    pthread_mutex_unlock(&mt_cache_lock);
}
static void mt_cache_save(dm_tls_session *s) {
    mbedtls_ssl_session session;
    mbedtls_ssl_session_init(&session);
    if (mbedtls_ssl_get_session(&s->ssl, &session)) { mbedtls_ssl_session_free(&session); return; }
    dm_tls_cert chain[MT_CHAIN];
    size_t count = mt_chain_now(s, chain, MT_CHAIN);
    pthread_mutex_lock(&mt_cache_lock);
    mt_cached *slot = NULL;
    for (int i = 0; i < MT_CACHE && !slot; i++) if (mt_cache[i].used && !memcmp(mt_cache[i].key, s->key, MT_KEY)) slot = &mt_cache[i];
    for (int i = 0; i < MT_CACHE && !slot; i++) if (!mt_cache[i].used) slot = &mt_cache[i];
    if (!slot) { slot = &mt_cache[0]; for (int i = 1; i < MT_CACHE; i++) if (mt_cache[i].stamp < slot->stamp) slot = &mt_cache[i]; }
    if (slot->used) mbedtls_ssl_session_free(&slot->session);
    slot->session = session;   // the cache owns what the copy points to now
    mt_chain_copy(&slot->chain, chain, count < MT_CHAIN ? count : MT_CHAIN);
    slot->used = true;
    memcpy(slot->key, s->key, MT_KEY);
    slot->version = (unsigned)mbedtls_ssl_get_version_number(&s->ssl);
    slot->stamp = ++mt_cache_clock;
    pthread_mutex_unlock(&mt_cache_lock);
}

static void mt_free(dm_tls_session *s) {
    if (s->anchors_tail) s->anchors_tail->next = NULL;   // the system roots are not this session's
    mbedtls_ssl_free(&s->ssl);
    mbedtls_ssl_config_free(&s->conf);
    mbedtls_x509_crt_free(&s->anchors);
    free(s->alpn_names); free(s->alpn);
    mt_chain_free(&s->resumed);
    free(s);
}

static const uint16_t mt_groups[] = {MBEDTLS_SSL_IANA_TLS_GROUP_X25519, MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1, MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1,
                                     MBEDTLS_SSL_IANA_TLS_GROUP_NONE};

static dm_tls_session *mt_open(const dm_tls_config *config) {
    static _Atomic int said_old, said_range, said_alpn, said_anchor;
    if (!config || config->fd < 0 || !config->hostname || !config->hostname[0] || !mt_ready()) return NULL;
    unsigned min = config->min_version, max = config->max_version;
    if (max > 0x0304) max = 0x0304;
    if (max < 0x0303 || min > max) {
        char detail[96];
        snprintf(detail, sizeof detail, " (0x%04x..0x%04x)", config->min_version, config->max_version);
        mt_red_once(&said_range, "the context allows only TLS 1.0 / 1.1, which mbedTLS 3 does not have: the connection fails", detail);
        return NULL;
    }
    if (min < 0x0303) {
        mt_red_once(&said_old, "TLS 1.0 / 1.1 are not offered (mbedTLS 3 has neither; RFC 8996): the context's range is offered from TLS 1.2", NULL);
        min = 0x0303;
    }
    dm_tls_session *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fd = config->fd;
    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->conf);
    mbedtls_x509_crt_init(&s->anchors);
    char error[160];
    int ret = mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret) { LOG("[RED] ssl (mbedTLS): configuration: %s", mt_error(ret, error, sizeof error)); mt_free(s); return NULL; }
    mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_cert_profile(&s->conf, &mbedtls_x509_crt_profile_default);
    mbedtls_ssl_conf_rng(&s->conf, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
    mbedtls_ssl_conf_min_tls_version(&s->conf, (mbedtls_ssl_protocol_version)min);
    mbedtls_ssl_conf_max_tls_version(&s->conf, (mbedtls_ssl_protocol_version)max);
    mbedtls_ssl_conf_groups(&s->conf, mt_groups);
    s->resume = config->resume;
    mbedtls_ssl_conf_session_tickets(&s->conf, s->resume ? MBEDTLS_SSL_SESSION_TICKETS_ENABLED : MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
    mbedtls_ssl_conf_tls13_enable_signal_new_session_tickets(&s->conf, s->resume ? MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_ENABLED
                                                                                  : MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_DISABLED);
    // ALPN: the wire form's names as C strings (a name with a NUL byte cannot be offered: the connection fails)
    if (config->alpn && config->alpn_size) {
        size_t count = 0;
        for (size_t pos = 0; pos < config->alpn_size; pos += 1 + config->alpn[pos]) count++;
        s->alpn_names = malloc(config->alpn_size + 1);
        s->alpn = calloc(count + 1, sizeof *s->alpn);
        if (!s->alpn_names || !s->alpn) { mt_free(s); return NULL; }
        char *out = s->alpn_names;
        size_t n = 0;
        for (size_t pos = 0; pos < config->alpn_size;) {
            size_t length = config->alpn[pos++];
            if (!length || length > config->alpn_size - pos || memchr(config->alpn + pos, 0, length)) {
                mt_red_once(&said_alpn, "an ALPN name that is empty, cut or holds a NUL byte cannot be offered: the connection fails", NULL);
                mt_free(s); return NULL;
            }
            memcpy(out, config->alpn + pos, length); out[length] = 0;
            s->alpn[n++] = out;
            out += length + 1; pos += length;
        }
        if ((ret = mbedtls_ssl_conf_alpn_protocols(&s->conf, s->alpn))) { LOG("[RED] ssl (mbedTLS): ALPN: %s", mt_error(ret, error, sizeof error)); mt_free(s); return NULL; }
    }
    // The context's certificates, copied (the caller's bytes live only during open). One mbedTLS cannot parse is left out, with a [RED] line
    for (size_t i = 0; i < config->anchor_count; i++) {
        ret = mbedtls_x509_crt_parse_der(&s->anchors, config->anchors[i].der, config->anchors[i].size);
        if (ret) mt_red_once(&said_anchor, "an imported certificate that mbedTLS cannot parse is not trusted: ", mt_error(ret, error, sizeof error));
    }
    for (mbedtls_x509_crt *c = &s->anchors; c && c->version; c = c->next) s->anchors_tail = c;
    if ((ret = mbedtls_ssl_setup(&s->ssl, &s->conf))) { LOG("[RED] ssl (mbedTLS): setup: %s", mt_error(ret, error, sizeof error)); mt_free(s); return NULL; }
    // The name: a DNS name is SNI and mbedTLS's check; an address is no SNI (RFC 6066) and this file's check of its IP SANs
    s->sni = config->sni;
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, config->hostname, &v4) == 1) { memcpy(s->ip, &v4, 4); s->ip_len = 4; }
    else if (inet_pton(AF_INET6, config->hostname, &v6) == 1) { memcpy(s->ip, &v6, 16); s->ip_len = 16; }
    if (s->ip_len && !s->sni) {
        ret = mbedtls_ssl_set_hostname(&s->ssl, NULL);   // explicitly no expected name for mbedTLS (no SNI); mt_verify_address checks it
        mbedtls_ssl_set_verify(&s->ssl, mt_verify_address, s);
    } else {
        ret = mbedtls_ssl_set_hostname(&s->ssl, config->hostname);   // with sni false for a name that is no address, SNI still goes out: the name must be checked
    }
    if (ret) { LOG("[RED] ssl (mbedTLS): host name: %s", mt_error(ret, error, sizeof error)); mt_free(s); return NULL; }
    mbedtls_ssl_set_bio(&s->ssl, s, mt_send, mt_recv, NULL);
    mt_cache_key(config, s->key);
    if (s->resume) mt_cache_take(s);
    return s;
}

static bool mt_is_verify_failure(dm_tls_session *s, int ret) {
    uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
    return ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || ret == MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED || (flags && flags != (uint32_t)-1);
}
static int mt_handshake(dm_tls_session *s) {
    if (s->established) return DM_TLS_OK;
    if (s->failure) return s->failure;
    if (!s->started) {
        pthread_once(&mt_roots_once, mt_load_roots);   // the first handshake reads the system's roots, once per process
        mbedtls_x509_crt *chain = mt_root_count ? &mt_roots : NULL;
        if (s->anchors_tail) { s->anchors_tail->next = chain; chain = &s->anchors; }
        mbedtls_ssl_conf_ca_chain(&s->conf, chain, NULL);   // none at all: mbedTLS fails the handshake (CA_CHAIN_REQUIRED), a verify failure
        s->started = true;
    }
    for (;;) {
        int ret = mbedtls_ssl_handshake(&s->ssl);
        if (!ret) {
            s->established = true;
            if (s->resume && mbedtls_ssl_get_version_number(&s->ssl) == MBEDTLS_SSL_VERSION_TLS1_2) mt_cache_save(s);
            return DM_TLS_OK;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) return DM_TLS_WANT_READ;
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return DM_TLS_WANT_WRITE;
        if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) { mt_cache_save(s); continue; }
        char error[160], why[512] = "";
        if (mt_is_verify_failure(s, ret)) {
            uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
            if (flags && flags != (uint32_t)-1) mbedtls_x509_crt_verify_info(why, sizeof why, " ", flags);
            for (char *p = why; *p; p++) if (*p == '\n') *p = ';';
            LOG("ssl (mbedTLS): the server's certificate does not verify: %s%s", mt_error(ret, error, sizeof error), why);
            s->failure = DM_TLS_VERIFY_FAIL;
        } else {
            LOG("ssl (mbedTLS): handshake failed: %s (-0x%04x)", mt_error(ret, error, sizeof error), (unsigned)-ret);
            s->failure = DM_TLS_FAIL;
        }
        return s->failure;
    }
}

static int mt_read(dm_tls_session *s, void *buffer, size_t size, size_t *done) {
    *done = 0;
    if (!s->established) return DM_TLS_FAIL;
    if (s->closed) return DM_TLS_CLOSED;
    for (;;) {
        int ret = mbedtls_ssl_read(&s->ssl, buffer, size);
        if (ret > 0) { *done = (size_t)ret; return DM_TLS_OK; }
        if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { s->closed = true; return DM_TLS_CLOSED; }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) return DM_TLS_WANT_READ;
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return DM_TLS_WANT_WRITE;
        if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) { mt_cache_save(s); continue; }
        if (!ret) LOG("ssl (mbedTLS): the server closed the connection without close_notify (truncation)");
        else { char error[160]; LOG("ssl (mbedTLS): read: %s (-0x%04x)", mt_error(ret, error, sizeof error), (unsigned)-ret); }
        return DM_TLS_FAIL;
    }
}
static int mt_write(dm_tls_session *s, const void *buffer, size_t size, size_t *done) {
    *done = 0;
    if (!s->established || s->closed) return DM_TLS_FAIL;
    for (;;) {
        int ret = mbedtls_ssl_write(&s->ssl, buffer, size);   // after WANT_*, the same bytes again: mbedTLS sends the record it kept, nothing is encrypted twice
        if (ret >= 0) { *done = (size_t)ret; return DM_TLS_OK; }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) return DM_TLS_WANT_READ;
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return DM_TLS_WANT_WRITE;
        if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) { mt_cache_save(s); continue; }
        char error[160];
        LOG("ssl (mbedTLS): write: %s (-0x%04x)", mt_error(ret, error, sizeof error), (unsigned)-ret);
        return DM_TLS_FAIL;
    }
}
static size_t mt_pending(dm_tls_session *s) { return s->established ? mbedtls_ssl_get_bytes_avail(&s->ssl) : 0; }
static void mt_close(dm_tls_session *s, bool notify) {
    if (!s) return;
    // close_notify on a non-blocking socket: a full send buffer gets a short wait (at most about 100 ms), then the session goes without it
    for (int i = 0; notify && s->established && i < 5; i++) {
        int ret = mbedtls_ssl_close_notify(&s->ssl);
        if (ret != MBEDTLS_ERR_SSL_WANT_WRITE && ret != MBEDTLS_ERR_SSL_WANT_READ) break;
        struct pollfd p = {.fd = s->fd, .events = POLLOUT};
        (void)poll(&p, 1, 20);
    }
    mt_free(s);
}
static size_t mt_peer_certificates(dm_tls_session *s, dm_tls_cert *out, size_t capacity) {
    return s->established ? mt_chain_now(s, out, capacity) : 0;
}
static int mt_cipher(dm_tls_session *s, uint16_t *suite, unsigned *version) {
    if (!s->established) return DM_TLS_FAIL;
    int id = mbedtls_ssl_get_ciphersuite_id_from_ssl(&s->ssl);
    if (id <= 0) return DM_TLS_FAIL;
    *suite = (uint16_t)id;
    *version = (unsigned)mbedtls_ssl_get_version_number(&s->ssl);
    return DM_TLS_OK;
}
static size_t mt_alpn_selected(dm_tls_session *s, char *out, size_t capacity) {
    const char *name = s->established ? mbedtls_ssl_get_alpn_protocol(&s->ssl) : NULL;
    size_t length = name ? strlen(name) : 0;
    if (length && length <= capacity) memcpy(out, name, length);
    return length;
}

// ---------- PKCS #12 (RFC 7292): the password opens the MAC, and a private key and a certificate are in the bags ----------
typedef struct { const uint8_t *password; size_t password_size; bool key, certificate, unsupported; } mt_pfx;
#define MT_OID(buf, literal) ((buf).len == sizeof(literal) - 1 && !memcmp((buf).p, literal, sizeof(literal) - 1))
static const char mt_oid_key_bag[] = MBEDTLS_OID_PKCS12 "\x0a\x01\x01", mt_oid_shrouded_bag[] = MBEDTLS_OID_PKCS12 "\x0a\x01\x02",
                  mt_oid_cert_bag[] = MBEDTLS_OID_PKCS12 "\x0a\x01\x03", mt_oid_x509[] = MBEDTLS_OID_PKCS9 "\x16\x01";

// Content [0] EXPLICIT OCTET STRING of a ContentInfo of type data
static int mt_octets(unsigned char **p, const unsigned char *end, mbedtls_asn1_buf *out) {
    size_t length;
    if (mbedtls_asn1_get_tag(p, end, &length, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0)) return -1;
    const unsigned char *inner = *p + length;
    if (mbedtls_asn1_get_tag(p, inner, &out->len, MBEDTLS_ASN1_OCTET_STRING) || *p + out->len != inner) return -1;
    out->p = *p;
    *p += out->len;
    return 0;
}
// A bag's encrypted bytes: PBES2 (the password's bytes) or a PKCS #12 PBE (mbedTLS widens the password itself); 1 decrypted, 0 cipher not built in, -1 wrong
static int mt_decrypt(mt_pfx *pfx, const mbedtls_asn1_buf *oid, mbedtls_asn1_buf *params, const uint8_t *data, size_t size, uint8_t **out, size_t *out_size) {
    *out = malloc(size ? size : 1);
    if (!*out) return -1;
    int ret;
    mbedtls_md_type_t md;
    mbedtls_cipher_type_t cipher;
    if (MT_OID(*oid, MBEDTLS_OID_PKCS5_PBES2))
        ret = mbedtls_pkcs5_pbes2_ext(params, MBEDTLS_PKCS5_DECRYPT, pfx->password, pfx->password_size, data, size, *out, size, out_size);
    else if (!mbedtls_oid_get_pkcs12_pbe_alg(oid, &md, &cipher))
        ret = mbedtls_pkcs12_pbe_ext(params, MBEDTLS_PKCS12_PBE_DECRYPT, cipher, md, pfx->password, pfx->password_size, data, size, *out, size, out_size);
    else
        ret = MBEDTLS_ERR_PKCS5_FEATURE_UNAVAILABLE;
    if (!ret) return 1;
    free(*out); *out = NULL;
    return ret == MBEDTLS_ERR_PKCS5_FEATURE_UNAVAILABLE || ret == MBEDTLS_ERR_PKCS12_FEATURE_UNAVAILABLE || ret == MBEDTLS_ERR_CIPHER_FEATURE_UNAVAILABLE ? 0 : -1;
}
// SafeContents ::= SEQUENCE OF SafeBag { bagId, [0] EXPLICIT bagValue, bagAttributes SET OPTIONAL }
static int mt_safe_contents(mt_pfx *pfx, unsigned char *p, const unsigned char *end) {
    size_t length;
    if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || p + length != end) return -1;
    while (p < end) {
        if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return -1;
        unsigned char *bag_end = p + length;
        mbedtls_asn1_buf id = {.tag = MBEDTLS_ASN1_OID};
        if (mbedtls_asn1_get_tag(&p, bag_end, &id.len, MBEDTLS_ASN1_OID)) return -1;
        id.p = p; p += id.len;
        if (mbedtls_asn1_get_tag(&p, bag_end, &length, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0)) return -1;
        unsigned char *value = p, *value_end = p + length;
        if (MT_OID(id, mt_oid_key_bag) || MT_OID(id, mt_oid_shrouded_bag)) {
            // A plain PrivateKeyInfo, or an EncryptedPrivateKeyInfo that mbedTLS decrypts with the password (PBES2 or PKCS #12 PBE)
            bool shrouded = MT_OID(id, mt_oid_shrouded_bag);
            mbedtls_pk_context pk;
            mbedtls_pk_init(&pk);
            int ret = mbedtls_pk_parse_key(&pk, value, length, shrouded ? pfx->password : NULL, shrouded ? pfx->password_size : 0, mbedtls_psa_get_random,
                                           MBEDTLS_PSA_RANDOM_STATE);
            mbedtls_pk_free(&pk);
            if (!ret) pfx->key = true;
            else if (ret == MBEDTLS_ERR_PK_FEATURE_UNAVAILABLE || ret == MBEDTLS_ERR_PKCS5_FEATURE_UNAVAILABLE || ret == MBEDTLS_ERR_PKCS12_FEATURE_UNAVAILABLE ||
                     ret == MBEDTLS_ERR_CIPHER_FEATURE_UNAVAILABLE || ret == MBEDTLS_ERR_PK_UNKNOWN_PK_ALG) pfx->unsupported = true;
            else if (ret == MBEDTLS_ERR_PK_PASSWORD_MISMATCH) return -1;
        } else if (MT_OID(id, mt_oid_cert_bag)) {
            // CertBag ::= SEQUENCE { certId, [0] EXPLICIT certValue }: an X.509 certificate's DER in an OCTET STRING
            unsigned char *q = value;
            mbedtls_asn1_buf cert_id;
            if (!mbedtls_asn1_get_tag(&q, value_end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) &&
                !mbedtls_asn1_get_tag(&q, value_end, &cert_id.len, MBEDTLS_ASN1_OID)) {
                cert_id.p = q; q += cert_id.len;
                mbedtls_asn1_buf der;
                if (MT_OID(cert_id, mt_oid_x509) && !mt_octets(&q, value_end, &der)) {
                    mbedtls_x509_crt crt;
                    mbedtls_x509_crt_init(&crt);
                    if (!mbedtls_x509_crt_parse_der(&crt, der.p, der.len)) pfx->certificate = true;
                    mbedtls_x509_crt_free(&crt);
                }
            }
        }
        p = bag_end;
    }
    return 0;
}
// AuthenticatedSafe ::= SEQUENCE OF ContentInfo, each data (SafeContents) or encryptedData
static int mt_authenticated_safe(mt_pfx *pfx, unsigned char *p, const unsigned char *end) {
    size_t length;
    if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || p + length != end) return -1;
    while (p < end) {
        if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return -1;
        unsigned char *info_end = p + length;
        mbedtls_asn1_buf type;
        if (mbedtls_asn1_get_tag(&p, info_end, &type.len, MBEDTLS_ASN1_OID)) return -1;
        type.p = p; p += type.len;
        if (MT_OID(type, MBEDTLS_OID_PKCS7_DATA)) {
            mbedtls_asn1_buf octets;
            if (mt_octets(&p, info_end, &octets) || mt_safe_contents(pfx, octets.p, octets.p + octets.len)) return -1;
        } else if (MT_OID(type, MBEDTLS_OID_PKCS7_ENCRYPTED_DATA)) {
            // [0] EXPLICIT EncryptedData { version, EncryptedContentInfo { contentType, contentEncryptionAlgorithm, [0] IMPLICIT encryptedContent } }
            int version;
            mbedtls_asn1_buf oid, params;
            if (mbedtls_asn1_get_tag(&p, info_end, &length, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0) ||
                mbedtls_asn1_get_tag(&p, info_end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || mbedtls_asn1_get_int(&p, info_end, &version) ||
                mbedtls_asn1_get_tag(&p, info_end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) ||
                mbedtls_asn1_get_tag(&p, info_end, &length, MBEDTLS_ASN1_OID))
                return -1;
            p += length;
            if (mbedtls_asn1_get_alg(&p, info_end, &oid, &params) || mbedtls_asn1_get_tag(&p, info_end, &length, MBEDTLS_ASN1_CONTEXT_SPECIFIC | 0)) return -1;
            uint8_t *plain = NULL;
            size_t plain_size = 0;
            int got = mt_decrypt(pfx, &oid, &params, p, length, &plain, &plain_size);
            if (got < 0) return -1;
            if (!got) pfx->unsupported = true;
            else {
                int ret = mt_safe_contents(pfx, plain, plain + plain_size);
                mbedtls_platform_zeroize(plain, plain_size);
                free(plain);
                if (ret) return -1;
            }
        }   // other content types (enveloped data: public-key encryption) hold nothing a password opens
        p = info_end;
    }
    return 0;
}
// MacData ::= SEQUENCE { DigestInfo { AlgorithmIdentifier, OCTET STRING }, macSalt OCTET STRING, iterations INTEGER DEFAULT 1 }: 1 the password opens it, 0 it does not,
// -1 malformed or unsupported. The password as a BMPString with its two-byte terminator (RFC 7292 B.1); an empty one is also tried as no bytes at all, as OpenSSL does
static int mt_check_mac(const mt_pfx *pfx, unsigned char *p, const unsigned char *end, const mbedtls_asn1_buf *content) {
    size_t length;
    mbedtls_asn1_buf oid, params, digest, salt;
    mbedtls_md_type_t md;
    int iterations = 1;
    if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || p + length != end ||
        mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || mbedtls_asn1_get_alg(&p, end, &oid, &params) ||
        mbedtls_oid_get_md_alg(&oid, &md) || mbedtls_asn1_get_tag(&p, end, &digest.len, MBEDTLS_ASN1_OCTET_STRING))
        return -1;
    digest.p = p; p += digest.len;
    if (mbedtls_asn1_get_tag(&p, end, &salt.len, MBEDTLS_ASN1_OCTET_STRING)) return -1;
    salt.p = p; p += salt.len;
    if (p < end && mbedtls_asn1_get_int(&p, end, &iterations)) return -1;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md);
    if (!info || iterations < 1 || iterations > MT_PKCS12_ITERATIONS || digest.len != mbedtls_md_get_size(info) || pfx->password_size > 4096) return -1;
    uint8_t bmp[2 * 4096 + 2], key[MBEDTLS_MD_MAX_SIZE], mac[MBEDTLS_MD_MAX_SIZE];
    for (size_t i = 0; i < pfx->password_size; i++) { bmp[2 * i] = 0; bmp[2 * i + 1] = pfx->password[i]; }
    bmp[2 * pfx->password_size] = bmp[2 * pfx->password_size + 1] = 0;
    int opened = 0;
    for (int attempt = 0; attempt < (pfx->password_size ? 1 : 2) && !opened; attempt++) {
        size_t bmp_size = attempt ? 0 : 2 * pfx->password_size + 2;
        if (mbedtls_pkcs12_derivation(key, digest.len, bmp_size ? bmp : NULL, bmp_size, salt.p, salt.len, md, MBEDTLS_PKCS12_DERIVE_MAC_KEY, iterations) ||
            mbedtls_md_hmac(info, key, digest.len, content->p, content->len, mac))
            { opened = -1; break; }
        uint8_t diff = 0;
        for (size_t i = 0; i < digest.len; i++) diff |= mac[i] ^ digest.p[i];
        opened = !diff;
    }
    mbedtls_platform_zeroize(bmp, sizeof bmp);
    mbedtls_platform_zeroize(key, sizeof key);
    return opened;
}
static int mt_pkcs12_open(const void *bytes, size_t size, const char *password, size_t password_size) {
    static _Atomic int said_cipher, said_mac;
    if (!bytes || !size || (!password && password_size) || !mt_ready()) return 0;
    unsigned char *p = (unsigned char *)(uintptr_t)bytes, *end = p + size;   // mbedtls_asn1_* take non-const pointers; nothing writes through them
    size_t length;
    int version;
    mbedtls_asn1_buf type, content;
    if (mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || p + length != end ||
        mbedtls_asn1_get_int(&p, end, &version) || version != 3 ||
        mbedtls_asn1_get_tag(&p, end, &length, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE))
        return 0;
    unsigned char *auth_end = p + length;
    if (mbedtls_asn1_get_tag(&p, auth_end, &type.len, MBEDTLS_ASN1_OID)) return 0;
    type.p = p; p += type.len;
    if (!MT_OID(type, MBEDTLS_OID_PKCS7_DATA) || mt_octets(&p, auth_end, &content) || p != auth_end) return 0;   // public-key integrity mode: not a password's
    mt_pfx pfx = {(const uint8_t *)password, password_size, false, false, false};
    int mac = p < end ? mt_check_mac(&pfx, p, end, &content) : -2;
    if (mac == 0 || mac == -1) return 0;   // the password does not open it (SecPKCS12Import's errSecAuthFailed), or a MAC this build cannot check
    if (mac == -2) mt_red_once(&said_mac, "ImportClientPki: a PKCS #12 without a MAC: only its bags check the password", NULL);
    if (mt_authenticated_safe(&pfx, content.p, content.p + content.len)) return 0;
    if (pfx.key && pfx.certificate) return 1;
    if (pfx.unsupported && mac == 1) {
        mt_red_once(&said_cipher, "ImportClientPki: the PKCS #12 encrypts its bags with a cipher this build lacks (3DES, RC2): its MAC opened with the password, its key and "
                    "certificate were not read", NULL);
        return 1;
    }
    return 0;
}

static const dm_tls_engine mt_engine = {"mbedTLS " MBEDTLS_VERSION_STRING, mt_open, mt_handshake, mt_read, mt_write, mt_pending, mt_close, mt_peer_certificates,
                                        mt_cipher, mt_alpn_selected, mt_pkcs12_open};
__attribute__((constructor)) static void mt_register(void) { dm_ssl_set_engine(&mt_engine); }
