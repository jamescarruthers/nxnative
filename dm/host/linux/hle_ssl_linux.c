// Linux / Android nn::ssl client (ssl_backend.h, as hle_ssl_apple.m on Apple). Everything that is not TLS itself is here and behaves as the Apple build: the registry of the
// guest's Context and Connection objects (keyed by their addresses; the SDK's private fields are never touched), server certificates imported into a context (PEM or DER,
// parsed and kept as anchors), client identities (PKCS #12), the connection's socket (a duplicate of the guest's network-mode descriptor, dm_net_dup_native), host name,
// IoMode, VerifyOption, session cache mode, timeout, options, ALPN offer, the certificate buffer and GetServerCertDetail, blocking and non-blocking Read / Write / Peek /
// Pending / Poll with the guest core released while waiting, and Destroy's close_notify and socket close. The TLS protocol and certificate verification are an engine's
// (linux/tls_engine.h): the host links linux/tls_mbedtls.c, mbedTLS 3.6 from dm/third_party/mbedtls, which registers itself. A program without an engine (t_ssl_linux's
// first half) fails DoHandshake with a [RED] line, and Read / Write / GetCipherInfo / GetNextAlpnProto then fail as on a connection that never shook hands. Context setup
// (Create, ImportServerPki, GetContextId, Destroy) works in every network mode, as hle_ssl.c expects; connections only under DM_NETWORK=online (hle_ssl.c's gate).
// Certificates: SecCertificateCreateWithData's acceptance is matched by a DER check of the X.509 frame (Certificate ::= SEQUENCE { tbsCertificate SEQUENCE, signatureAlgorithm
// SEQUENCE, signature BIT STRING }, definite lengths, nothing after it); the engine parses them fully at handshake. ImportClientPki needs the engine to open the PKCS #12 with
// its password (SecPKCS12Import; the mbedTLS engine checks the MAC and opens the bags); without one the PFX frame is checked, the identity is registered with a [RED] line
// that the password was not checked, and nothing uses it: the Apple build too keeps it for offline context setup only (client authentication is not offered online).
#include "ssl_backend.h"
#include "hle.h"
#include "net_socket.h"
#include "tls_engine.h"
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { SSL_CONTEXTS = 64, SSL_CONNECTIONS = 512, SSL_PER_CONTEXT = 8, SSL_ANCHORS = 71, SSL_IMPORT_MAX = 4 * 1024 * 1024, SSL_PEEK_MAX = 16384, SSL_RECORD = 16384,
       SSL_CHAIN_MAX = 64 };

static _Atomic(const dm_tls_engine *) g_engine;
void dm_ssl_set_engine(const dm_tls_engine *engine) { atomic_store(&g_engine, engine); }
static const dm_tls_engine *engine(void) { return atomic_load(&g_engine); }

typedef struct { uint64_t id; size_t count; dm_tls_cert *certs; uint8_t *data; } ssl_anchor;
typedef struct ssl_context {
    _Atomic unsigned refs;
    pthread_mutex_t lock;
    void *object;
    uint64_t identifier;
    unsigned version;
    ssl_anchor anchors[SSL_ANCHORS];
    size_t nanchors;
    uint64_t client_identifier;   // 0: no client identity
} ssl_context;
typedef struct ssl_connection {
    _Atomic unsigned refs;
    pthread_mutex_t lock;
    void *object;
    uint64_t identifier;
    ssl_context *context;
    _Atomic bool closed, do_not_close;
    _Atomic int descriptor, guest_descriptor;
    _Atomic uint64_t socket_generation;
    _Atomic uint32_t last_error, verify_error;
    dm_tls_session *tls;
    bool close_sent, certificate_chain, enable_alpn, handshaking, established, rejected;
    char hostname[256];
    unsigned io_mode, verify_options, session_cache, timeout;
    uint8_t *lookahead, *pending_write, alpn[4096];
    size_t lookahead_size, pending_size, alpn_size;
    void *certificate_buffer;
    unsigned certificate_capacity;
} ssl_connection;

static ssl_context *g_contexts[SSL_CONTEXTS];
static ssl_connection *g_connections[SSL_CONNECTIONS];
static pthread_mutex_t g_registry = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_next_identifier;
static uint64_t clock_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void red_once(_Atomic int *said, const char *what) { if (!atomic_exchange(said, 1)) LOG("[RED] ssl: %s", what); }

// ---------- object lifetimes: the registry holds one reference, each call another while it works ----------
static void context_put(ssl_context *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    for (size_t i = 0; i < c->nanchors; i++) { free(c->anchors[i].certs); free(c->anchors[i].data); }
    pthread_mutex_destroy(&c->lock);
    free(c);
}
static void connection_put(ssl_connection *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    // As the Apple build's dealloc: a Destroy that raced an operation in flight while DoNotCloseSocket was set sends close_notify now, once that last holder let go
    if (c->tls) {
        const dm_tls_engine *e = engine();
        bool notify = !c->close_sent && c->established && !c->rejected && atomic_load(&c->do_not_close) && atomic_load(&c->descriptor) >= 0;
        if (e) e->close(c->tls, notify);
    }
    int fd = atomic_load(&c->descriptor);
    if (fd >= 0) close(fd);
    free(c->lookahead); free(c->pending_write);
    context_put(c->context);
    pthread_mutex_destroy(&c->lock);
    free(c);
}
static ssl_context *get_context(void *object) {
    dm_host_mutex_lock(&g_registry);
    ssl_context *found = NULL;
    for (int i = 0; i < SSL_CONTEXTS && !found; i++) if (g_contexts[i] && g_contexts[i]->object == object) found = g_contexts[i];
    if (found) atomic_fetch_add(&found->refs, 1);
    pthread_mutex_unlock(&g_registry);
    return found;
}
static ssl_connection *get_connection(void *object) {
    dm_host_mutex_lock(&g_registry);
    ssl_connection *found = NULL;
    for (int i = 0; i < SSL_CONNECTIONS && !found; i++) if (g_connections[i] && g_connections[i]->object == object) found = g_connections[i];
    if (found) atomic_fetch_add(&found->refs, 1);
    pthread_mutex_unlock(&g_registry);
    return found;
}
static uint64_t next_identifier(void) { dm_host_mutex_lock(&g_registry); uint64_t id = ++g_next_identifier; pthread_mutex_unlock(&g_registry); return id; }
static uint32_t set_error(ssl_connection *c, uint32_t value) { atomic_store(&c->last_error, value); return value; }
static uint32_t put_result(ssl_connection *c, uint32_t result) { connection_put(c); return result; }

// Waits for the socket in slices, so a Destroy on another thread ends the wait within one; the guest core is released meanwhile
static uint32_t wait_socket(ssl_connection *c, short events, uint64_t deadline) {
    for (;;) {
        if (atomic_load(&c->closed)) return set_error(c, DM_SSL_BAD_SOCKET);
        uint64_t now = clock_ms();
        if (now >= deadline) return set_error(c, DM_SSL_TIMEOUT);
        uint64_t left = deadline - now;
        struct pollfd p = {.fd = atomic_load(&c->descriptor), .events = events};
        dm_thread_native_wait(1);
        int n = poll(&p, 1, left > 100 ? 100 : (int)left), e = errno;
        dm_thread_native_wait(0);
        if (n < 0 && e == EINTR) continue;
        if (n < 0 || atomic_load(&c->closed)) return set_error(c, DM_SSL_BAD_SOCKET);
        if (n) return 0;
    }
}

static void teardown_connection(ssl_connection *c) {
    // As the Apple build: with no operation holding the connection, close_notify before the guest's socket closes; otherwise mark it closed at once so a blocked Read wakes
    if (pthread_mutex_trylock(&c->lock) == 0) {
        const dm_tls_engine *e = engine();
        if (c->tls && e && !c->close_sent && c->established && !c->rejected && atomic_load(&c->descriptor) >= 0) {
            e->close(c->tls, true);
            c->tls = NULL;
            c->close_sent = true;
        }
        atomic_store(&c->closed, true);
        pthread_mutex_unlock(&c->lock);
    } else {
        atomic_store(&c->closed, true);
    }
    if (atomic_load(&c->descriptor) >= 0 && !atomic_load(&c->do_not_close)) {
        int guest = atomic_load(&c->guest_descriptor);
        if (guest >= 0) (void)dm_net_close_generation(guest, atomic_load(&c->socket_generation));
    }
}

uint32_t dm_ssl_finalize(void) {
    ssl_connection *closing[SSL_CONNECTIONS];
    size_t n = 0;
    dm_host_mutex_lock(&g_registry);
    for (int i = 0; i < SSL_CONNECTIONS; i++) if (g_connections[i]) { closing[n++] = g_connections[i]; g_connections[i] = NULL; }
    ssl_context *contexts[SSL_CONTEXTS];
    size_t m = 0;
    for (int i = 0; i < SSL_CONTEXTS; i++) if (g_contexts[i]) { contexts[m++] = g_contexts[i]; g_contexts[i] = NULL; }
    pthread_mutex_unlock(&g_registry);
    for (size_t i = 0; i < n; i++) { teardown_connection(closing[i]); connection_put(closing[i]); }
    for (size_t i = 0; i < m; i++) context_put(contexts[i]);
    return 0;
}

// ---------- contexts ----------
uint32_t dm_ssl_context_create(void *object, unsigned version) {
    if (!object) return DM_SSL_BAD_POINTER;
    // SslVersion: Auto (1), TlsV10 (8), TlsV11 (16), TlsV12 (32), TlsV13 (64) in the low 16 bits, the SDK's API version tag above (hle_ssl_apple.m). TLS 1.3 alone is refused,
    // as on Apple (SecureTransport ends at 1.2): the same game sees the same answer on every platform
    unsigned flags = version & 0xffffu;
    if ((flags & ~(1u | 8u | 16u | 32u | 64u)) || !(flags & (1u | 8u | 16u | 32u))) return DM_SSL_FAIL;
    ssl_context *c = calloc(1, sizeof *c);
    if (!c) return DM_SSL_FAIL;
    if (pthread_mutex_init(&c->lock, NULL)) { free(c); return DM_SSL_FAIL; }
    atomic_init(&c->refs, 1);
    c->object = object; c->version = flags;
    dm_host_mutex_lock(&g_registry);
    int slot = -1;
    for (int i = 0; i < SSL_CONTEXTS; i++) {
        if (g_contexts[i] && g_contexts[i]->object == object) { slot = -2; break; }
        if (!g_contexts[i] && slot == -1) slot = i;
    }
    if (slot >= 0) { c->identifier = ++g_next_identifier; g_contexts[slot] = c; }
    pthread_mutex_unlock(&g_registry);
    if (slot < 0) { pthread_mutex_destroy(&c->lock); free(c); return DM_SSL_FAIL; }
    return 0;
}
uint32_t dm_ssl_context_destroy(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    dm_host_mutex_lock(&g_registry);
    int slot = -1;
    for (int i = 0; i < SSL_CONTEXTS; i++) if (g_contexts[i] && g_contexts[i]->object == object) { slot = i; break; }
    bool used = false;
    for (int i = 0; slot >= 0 && i < SSL_CONNECTIONS && !used; i++) used = g_connections[i] && g_connections[i]->context == g_contexts[slot];
    ssl_context *c = slot >= 0 && !used ? g_contexts[slot] : NULL;
    if (c) g_contexts[slot] = NULL;
    pthread_mutex_unlock(&g_registry);
    if (!c) return DM_SSL_FAIL;
    context_put(c);
    return 0;
}
uint32_t dm_ssl_context_id(void *object, uint64_t *out) {
    if (!out || !object) return DM_SSL_BAD_POINTER;
    ssl_context *c = get_context(object);   // the SDK's getter succeeds before Create and after Destroy, with ID 0
    *out = c ? c->identifier : 0;
    context_put(c);
    return 0;
}

// DER: one element's tag, content and the whole element's end. 0 on a well-formed definite-length element inside [p, end)
static int der_element(const uint8_t *p, const uint8_t *end, uint8_t *tag, const uint8_t **content, const uint8_t **next) {
    if (end - p < 2) return -1;
    *tag = p[0];
    if ((p[0] & 0x1f) == 0x1f) return -1;   // multi-byte tags do not occur in the frames checked here
    size_t length = p[1], header = 2;
    if (length & 0x80) {
        size_t bytes = length & 0x7f;
        if (!bytes || bytes > 4 || (size_t)(end - p) < 2 + bytes) return -1;   // 0x80: indefinite length, not DER
        length = 0;
        for (size_t i = 0; i < bytes; i++) length = length << 8 | p[2 + i];
        header += bytes;
    }
    if ((size_t)(end - p) - header < length) return -1;
    *content = p + header; *next = p + header + length;
    return 0;
}
// An X.509 certificate's frame: SEQUENCE { SEQUENCE, SEQUENCE, BIT STRING } filling exactly the given bytes
static int der_certificate(const uint8_t *der, size_t size) {
    uint8_t tag; const uint8_t *body, *end;
    if (der_element(der, der + size, &tag, &body, &end) || tag != 0x30 || end != der + size) return 0;
    static const uint8_t want[3] = {0x30, 0x30, 0x03};
    const uint8_t *p = body, *content, *next;
    for (int i = 0; i < 3; i++) {
        if (der_element(p, end, &tag, &content, &next) || tag != want[i] || next == content) return 0;
        p = next;
    }
    return p == end;
}
static int base64_value(int ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    return ch == '+' ? 62 : ch == '/' ? 63 : -1;
}
// Base64 between PEM markers, every character outside the alphabet ignored (NSDataBase64DecodingIgnoreUnknownCharacters); '=' ends it. The output's length, or -1
static long base64_decode(const char *in, size_t size, uint8_t *out) {
    uint32_t acc = 0; int bits = 0; long n = 0;
    for (size_t i = 0; i < size && in[i] != '='; i++) {
        int v = base64_value((unsigned char)in[i]);
        if (v < 0) continue;
        acc = acc << 6 | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; out[n++] = (uint8_t)(acc >> bits); }
    }
    return n;
}
static const char *find_text(const char *p, const char *end, const char *what) {
    size_t n = strlen(what);
    for (; (size_t)(end - p) >= n; p++) if (!memcmp(p, what, n)) return p;
    return NULL;
}
// Certificates in PEM (format 1: every CERTIFICATE block) or DER (format 2: one). Fills a with a copy of their bytes; 0 on success
static int parse_certificates(const void *bytes, unsigned size, int format, ssl_anchor *a) {
    memset(a, 0, sizeof *a);
    if (!bytes || !size || size > SSL_IMPORT_MAX || (format != 1 && format != 2)) return -1;
    a->data = malloc(size);
    if (!a->data) return -1;
    size_t used = 0, cap = 0;
    if (format == 2) {
        if (!der_certificate(bytes, size)) goto fail;
        memcpy(a->data, bytes, size);
        a->certs = malloc(sizeof *a->certs);
        if (!a->certs) goto fail;
        a->certs[0] = (dm_tls_cert){a->data, size};
        a->count = 1;
        return 0;
    }
    const char *text = bytes, *end = text + size, *p = text;
    static const char begin[] = "-----BEGIN CERTIFICATE-----", finish[] = "-----END CERTIFICATE-----";
    while (p < end) {
        const char *b = find_text(p, end, begin);
        if (!b) break;
        b += sizeof begin - 1;
        const char *e = find_text(b, end, finish);
        if (!e) goto fail;
        long got = base64_decode(b, (size_t)(e - b), a->data + used);   // decoded bytes are fewer than the text: the copy fits in size
        if (got <= 0 || !der_certificate(a->data + used, (size_t)got)) goto fail;
        if (a->count == cap) {
            cap = cap ? 2 * cap : 4;
            dm_tls_cert *grown = realloc(a->certs, cap * sizeof *grown);
            if (!grown) goto fail;
            a->certs = grown;
        }
        a->certs[a->count++] = (dm_tls_cert){(const uint8_t *)(uintptr_t)used, (size_t)got};   // an offset until the data stops moving
        used += (size_t)got;
        p = e + sizeof finish - 1;
    }
    if (!a->count) goto fail;
    for (size_t i = 0; i < a->count; i++) a->certs[i].der = a->data + (uintptr_t)a->certs[i].der;
    return 0;
fail:
    free(a->data); free(a->certs); memset(a, 0, sizeof *a);
    return -1;
}

uint32_t dm_ssl_import_server(void *object, uint64_t *id, const void *bytes, unsigned size, int format) {
    if (!object || !id || !bytes) return DM_SSL_BAD_POINTER;
    *id = 0;
    ssl_context *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    ssl_anchor a;
    if (parse_certificates(bytes, size, format, &a)) { context_put(c); return DM_SSL_FAIL; }
    a.id = next_identifier();
    dm_host_mutex_lock(&c->lock);
    bool full = c->nanchors >= SSL_ANCHORS;
    if (!full) c->anchors[c->nanchors++] = a;
    pthread_mutex_unlock(&c->lock);
    if (full) { free(a.certs); free(a.data); context_put(c); return DM_SSL_FAIL; }
    *id = a.id;
    context_put(c);
    return 0;
}
uint32_t dm_ssl_remove_pki(void *object, uint64_t identifier) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_context *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    bool found = false;
    ssl_anchor gone = {0};
    if (c->client_identifier && c->client_identifier == identifier) { c->client_identifier = 0; found = true; }
    else for (size_t i = 0; i < c->nanchors; i++) if (c->anchors[i].id == identifier) {
        gone = c->anchors[i];
        memmove(&c->anchors[i], &c->anchors[i + 1], (c->nanchors - i - 1) * sizeof c->anchors[0]);
        c->nanchors--; found = true; break;
    }
    pthread_mutex_unlock(&c->lock);
    free(gone.certs); free(gone.data);
    context_put(c);
    return found ? 0 : DM_SSL_FAIL;
}
// A PKCS #12 PFX's frame: SEQUENCE { INTEGER 3, ContentInfo SEQUENCE, [MacData SEQUENCE] } filling the bytes
static int der_pfx(const uint8_t *der, size_t size) {
    uint8_t tag; const uint8_t *body, *end, *content, *next;
    if (der_element(der, der + size, &tag, &body, &end) || tag != 0x30 || end != der + size) return 0;
    if (der_element(body, end, &tag, &content, &next) || tag != 0x02 || next - content != 1 || content[0] != 3) return 0;
    if (der_element(next, end, &tag, &content, &next) || tag != 0x30) return 0;
    if (next != end && (der_element(next, end, &tag, &content, &next) || tag != 0x30)) return 0;
    return next == end;
}
uint32_t dm_ssl_import_client(void *object, uint64_t *out, const void *bytes, unsigned size, const char *password, unsigned password_size) {
    static _Atomic int said;
    if (out) *out = 0;
    if (!object || !bytes || (!password && password_size)) return DM_SSL_BAD_POINTER;
    // Only offline context setup uses this identity. Client authentication is unsupported by the online transport (as on Apple)
    if (dm_net_online_enabled() || !size || size > SSL_IMPORT_MAX || password_size > 4096) return DM_SSL_FAIL;
    for (unsigned i = 0; i < password_size; i++) if ((unsigned char)password[i] >= 0x80) return DM_SSL_FAIL;   // the Apple build reads it as ASCII
    ssl_context *c = get_context(object);
    if (!c) return DM_SSL_FAIL;
    const dm_tls_engine *e = engine();
    int opened = e && e->pkcs12_open ? e->pkcs12_open(bytes, size, password, password_size) : der_pfx(bytes, size);
    if (!e || !e->pkcs12_open) red_once(&said, "ImportClientPki: no TLS engine to open the PKCS #12, so its password is not checked (the frame is; linux/tls_engine.h)");
    if (opened != 1) { context_put(c); return DM_SSL_FAIL; }
    uint64_t identifier = next_identifier();
    dm_host_mutex_lock(&c->lock);
    bool taken = c->client_identifier != 0;
    if (!taken) c->client_identifier = identifier;
    pthread_mutex_unlock(&c->lock);
    context_put(c);
    if (taken) return DM_SSL_FAIL;
    if (out) *out = identifier;
    return 0;
}

// ---------- connections ----------
uint32_t dm_ssl_connection_create(void *object, void *context) {
    if (!object || !context) return DM_SSL_BAD_POINTER;
    if (!dm_net_online_enabled()) return DM_SSL_FAIL;
    ssl_context *parent = get_context(context);
    if (!parent) return DM_SSL_FAIL;
    ssl_connection *c = calloc(1, sizeof *c);
    if (!c || pthread_mutex_init(&c->lock, NULL)) { free(c); context_put(parent); return DM_SSL_FAIL; }
    atomic_init(&c->refs, 1);
    atomic_init(&c->descriptor, -1); atomic_init(&c->guest_descriptor, -1);
    c->object = object; c->context = parent;   // the connection keeps the reference get_context took
    c->io_mode = 1; c->verify_options = 3; c->timeout = 300000;
    dm_host_mutex_lock(&g_registry);
    int slot = -1, count = 0, used = 0;
    bool live = false;
    for (int i = 0; i < SSL_CONTEXTS; i++) live |= g_contexts[i] == parent;
    for (int i = 0; i < SSL_CONNECTIONS; i++) {
        ssl_connection *o = g_connections[i];
        if (!o) { if (slot < 0) slot = i; continue; }
        used++;
        if (o->object == object) live = false;
        if (o->context == parent) count++;
    }
    bool ok = live && slot >= 0 && count < SSL_PER_CONTEXT && used < SSL_CONNECTIONS;
    if (ok) { c->identifier = ++g_next_identifier; g_connections[slot] = c; }
    pthread_mutex_unlock(&g_registry);
    if (!ok) { connection_put(c); return DM_SSL_FAIL; }
    return 0;
}
uint32_t dm_ssl_connection_destroy(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    dm_host_mutex_lock(&g_registry);
    ssl_connection *c = NULL;
    for (int i = 0; i < SSL_CONNECTIONS; i++) if (g_connections[i] && g_connections[i]->object == object) { c = g_connections[i]; g_connections[i] = NULL; break; }
    pthread_mutex_unlock(&g_registry);
    if (!c) return DM_SSL_FAIL;
    teardown_connection(c);
    connection_put(c);
    return 0;
}
uint32_t dm_ssl_connection_id(void *object, uint64_t *out, bool context) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    *out = c ? (context ? c->context->identifier : c->identifier) : 0;
    connection_put(c);
    return 0;
}
uint32_t dm_ssl_set_socket(void *object, int guest) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (atomic_load(&c->closed) || atomic_load(&c->descriptor) >= 0) { pthread_mutex_unlock(&c->lock); return put_result(c, set_error(c, DM_SSL_FAIL)); }
    uint64_t generation = 0;
    int fd = dm_net_dup_native(guest, &generation);
    struct sockaddr_storage address;
    socklen_t size = sizeof address;
    int type = 0;
    socklen_t type_size = sizeof type;
    if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) || type != SOCK_STREAM || getpeername(fd, (struct sockaddr *)&address, &size)) {
        if (fd >= 0) close(fd);
        pthread_mutex_unlock(&c->lock);
        return put_result(c, set_error(c, DM_SSL_BAD_SOCKET));
    }
    atomic_store(&c->guest_descriptor, guest);
    atomic_store(&c->socket_generation, generation);
    atomic_store(&c->descriptor, fd);
    if (atomic_load(&c->closed)) {
        if (!atomic_load(&c->do_not_close)) (void)dm_net_close_generation(guest, generation);
        pthread_mutex_unlock(&c->lock);
        return put_result(c, set_error(c, DM_SSL_BAD_SOCKET));
    }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, 0);
}
uint32_t dm_ssl_get_socket(void *object, int *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    if (atomic_load(&c->descriptor) < 0) return put_result(c, set_error(c, DM_SSL_NO_SOCKET));
    *out = atomic_load(&c->guest_descriptor);
    return put_result(c, 0);
}
uint32_t dm_ssl_set_hostname(void *object, const char *name, unsigned size) {
    if (!object || !name) return DM_SSL_BAD_POINTER;
    if (!size || size > 255) return DM_SSL_FAIL;
    if (!name[size - 1]) size--;
    if (!size) return DM_SSL_FAIL;
    for (unsigned i = 0; i < size; i++) { unsigned char ch = (unsigned char)name[i]; if (ch < 0x20 || ch >= 0x7f) return DM_SSL_FAIL; }
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (c->handshaking) { pthread_mutex_unlock(&c->lock); return put_result(c, set_error(c, DM_SSL_FAIL)); }
    memcpy(c->hostname, name, size); c->hostname[size] = 0;
    pthread_mutex_unlock(&c->lock);
    return put_result(c, 0);
}
uint32_t dm_ssl_get_hostname(void *object, char *out, unsigned *size, unsigned capacity) {
    if (!object || !out || !size) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    size_t length = strlen(c->hostname);
    *size = (unsigned)length;
    uint32_t result = DM_SSL_FAIL;
    if (capacity > length) { dm_guest_write_prepare(out, length + 1); memcpy(out, c->hostname, length + 1); result = 0; }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_set_value(void *object, int property, unsigned value) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (property == DM_SSL_IO_MODE && (value == 1 || value == 2)) c->io_mode = value;
    else if (property == DM_SSL_VERIFY_OPTIONS && !c->handshaking && (value & 3) == 3 && !(value & ~7u)) c->verify_options = value;   // PeerCa and HostName stay on
    else if (property == DM_SSL_SESSION_CACHE && !c->handshaking && value <= 2) c->session_cache = value;
    else if (property == DM_SSL_IO_TIMEOUT && value) c->timeout = value;
    else result = set_error(c, DM_SSL_FAIL);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_get_value(void *object, int property, unsigned *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    switch (property) {
        case DM_SSL_IO_MODE: *out = c->io_mode; break;
        case DM_SSL_VERIFY_OPTIONS: *out = c->verify_options; break;
        case DM_SSL_SESSION_CACHE: *out = c->session_cache; break;
        case DM_SSL_IO_TIMEOUT: *out = c->timeout; break;
        default: result = DM_SSL_FAIL;
    }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
// OptionType: 0 DoNotCloseSocket, 1 GetServerCertChain, 2 SkipDefaultVerify (only false is accepted: verification stays on), 3 EnableAlpn
uint32_t dm_ssl_set_option(void *object, int option, unsigned value) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    value &= 1;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (option == 0 && atomic_load(&c->descriptor) < 0) atomic_store(&c->do_not_close, value != 0);
    else if (option == 1) c->certificate_chain = value;
    else if (option == 2 && !value) { /* verification stays enabled */ }
    else if (option == 3 && !c->handshaking) c->enable_alpn = value;
    else result = DM_SSL_FAIL;
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_get_option(void *object, void *out, int option) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint8_t value = 0;
    uint32_t result = 0;
    switch (option) {
        case 0: value = atomic_load(&c->do_not_close) ? 1 : 0; break;
        case 1: value = c->certificate_chain ? 1 : 0; break;
        case 2: value = 0; break;
        case 3: value = c->enable_alpn ? 1 : 0; break;
        default: result = DM_SSL_FAIL;
    }
    if (!result) memcpy(out, &value, 1);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}

// ---------- the handshake and I/O, on the engine ----------
static bool is_ip_literal(const char *host) {
    struct in_addr v4;
    struct in6_addr v6;
    return inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1;
}
static uint32_t engine_result(ssl_connection *c, int status) {
    if (status == DM_TLS_OK) return set_error(c, 0);
    if (status == DM_TLS_WANT_READ || status == DM_TLS_WANT_WRITE) return set_error(c, DM_SSL_WOULD_BLOCK);
    return set_error(c, DM_SSL_FAIL);
}
static uint32_t prepare(ssl_connection *c) {
    static _Atomic int said;
    if (atomic_load(&c->closed)) return set_error(c, DM_SSL_BAD_SOCKET);
    if (c->rejected) return set_error(c, DM_SSL_FAIL);
    if (atomic_load(&c->descriptor) < 0) return set_error(c, DM_SSL_NO_SOCKET);
    if (!c->hostname[0]) return set_error(c, DM_SSL_FAIL);
    if (c->tls) return 0;
    const dm_tls_engine *e = engine();
    if (!e) {
        red_once(&said, "DoHandshake: no TLS engine on this platform (linux/tls_engine.h: mbedTLS or BoringSSL), so TLS connections fail");
        return set_error(c, DM_SSL_FAIL);
    }
    // Auto: TLS 1.2 only (no silent downgrade); explicit bits select their range, as on Apple. TLS 1.3 is offered when the context asks for it (Apple caps at 1.2). The
    // mbedTLS engine has no TLS 1.0 / 1.1: it narrows a range to 1.2 or refuses one below it, with a [RED] line (linux/tls_mbedtls.c)
    unsigned v = c->context->version, min = 0x0303, max = 0x0303;
    if (!(v & 1)) {
        min = (v & 8) ? 0x0301 : (v & 16) ? 0x0302 : 0x0303;
        max = (v & 64) ? 0x0304 : (v & 32) ? 0x0303 : (v & 16) ? 0x0302 : 0x0301;
    }
    char key[320];
    snprintf(key, sizeof key, "nxnative:%llu:%s:%llu", (unsigned long long)c->context->identifier, c->hostname,
             c->session_cache ? 0ull : (unsigned long long)c->identifier);
    dm_host_mutex_lock(&c->context->lock);
    size_t count = 0;
    for (size_t i = 0; i < c->context->nanchors; i++) count += c->context->anchors[i].count;
    dm_tls_cert *anchors = count ? malloc(count * sizeof *anchors) : NULL;
    size_t n = 0;
    for (size_t i = 0; anchors && i < c->context->nanchors; i++)
        for (size_t j = 0; j < c->context->anchors[i].count; j++) anchors[n++] = c->context->anchors[i].certs[j];
    dm_tls_config config = {.fd = atomic_load(&c->descriptor), .hostname = c->hostname, .min_version = min, .max_version = max, .anchors = anchors, .anchor_count = n,
                            .alpn = c->enable_alpn && c->alpn_size ? c->alpn : NULL, .alpn_size = c->enable_alpn ? c->alpn_size : 0,
                            .sni = !is_ip_literal(c->hostname), .resume = c->session_cache != 0, .session_key = key};
    c->tls = count && !anchors ? NULL : e->open(&config);   // under the context's lock: the anchors' bytes cannot go away while the engine copies them
    pthread_mutex_unlock(&c->context->lock);
    free(anchors);
    if (!c->tls) return set_error(c, DM_SSL_FAIL);
    c->handshaking = true;
    return set_error(c, 0);
}
static uint32_t handshake_locked(ssl_connection *c) {
    if (c->established) return 0;
    uint32_t result = prepare(c);
    if (result) return result;
    const dm_tls_engine *e = engine();
    uint64_t deadline = clock_ms() + c->timeout;
    for (;;) {
        if (atomic_load(&c->closed)) return set_error(c, DM_SSL_BAD_SOCKET);
        dm_thread_native_wait(1);   // the engine's certificate checks may take a while
        int status = e->handshake(c->tls);
        dm_thread_native_wait(0);
        if (status == DM_TLS_OK) { c->established = true; return set_error(c, 0); }
        if (status == DM_TLS_VERIFY_FAIL) { c->rejected = true; atomic_store(&c->verify_error, DM_SSL_FAIL); return set_error(c, DM_SSL_FAIL); }
        if ((status != DM_TLS_WANT_READ && status != DM_TLS_WANT_WRITE) || c->io_mode == 2) return engine_result(c, status);
        result = wait_socket(c, status == DM_TLS_WANT_READ ? POLLIN : POLLOUT, deadline);
        if (result) return result;
    }
}
uint32_t dm_ssl_handshake(void *object) {
    if (!object) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = handshake_locked(c);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
// The peer's certificates as the guest's buffer holds them: the leaf's DER alone, or with GetServerCertChain the "CertChMN" table (u64 magic, u32 count, u32 0, then count
// {u32 size, u32 offset} entries) followed by every certificate's DER
static uint32_t copy_certificates(ssl_connection *c, unsigned *size, unsigned *count, void *buffer, unsigned capacity) {
    const dm_tls_engine *e = engine();
    dm_tls_cert certs[SSL_CHAIN_MAX];
    size_t n = c->tls && e && c->established ? e->peer_certificates(c->tls, certs, SSL_CHAIN_MAX) : 0;
    if (!n) return DM_SSL_FAIL;
    if (n > SSL_CHAIN_MAX) n = SSL_CHAIN_MAX;
    if (!c->certificate_chain) n = 1;
    size_t needed = c->certificate_chain ? 16 + 8 * n : 0;
    for (size_t i = 0; i < n; i++) needed += certs[i].size;
    if (needed > UINT32_MAX) return DM_SSL_FAIL;
    *size = (unsigned)needed;
    *count = (unsigned)n;
    if (!buffer || capacity < needed) return DM_SSL_FAIL;
    dm_guest_write_prepare(buffer, needed);
    if (!c->certificate_chain) { memcpy(buffer, certs[0].der, needed); return 0; }
    uint64_t magic = 0x4e4d684374726543ull;   // "CertChMN"
    uint32_t total = (uint32_t)n;
    memset(buffer, 0, 16);
    memcpy(buffer, &magic, 8);
    memcpy((char *)buffer + 8, &total, 4);
    size_t offset = 16 + 8 * n;
    for (size_t i = 0; i < n; i++) {
        uint32_t entry[2] = {(uint32_t)certs[i].size, (uint32_t)offset};
        memcpy((char *)buffer + 16 + i * 8, entry, 8);
        memcpy((char *)buffer + offset, certs[i].der, certs[i].size);
        offset += certs[i].size;
    }
    return 0;
}
uint32_t dm_ssl_handshake_certs(void *object, unsigned *size, unsigned *count, void *buffer, unsigned capacity, bool registered_buffer) {
    if (!object) return DM_SSL_BAD_POINTER;
    unsigned ignored_size = 0, ignored_count = 0;
    if (!size) size = &ignored_size;
    if (!count) count = &ignored_count;
    *size = *count = 0;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = handshake_locked(c);
    void *output = registered_buffer ? c->certificate_buffer : buffer;
    unsigned available = registered_buffer ? c->certificate_capacity : capacity;
    // The SDK overload is a plain DoHandshake when the buffer or its capacity is zero; peer verification stays mandatory
    if (!result && output && available) result = copy_certificates(c, size, count, output, available);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, set_error(c, result));
}
uint32_t dm_ssl_set_cert_buffer(void *object, void *buffer, unsigned capacity) {
    if (!object || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    c->certificate_buffer = buffer;
    c->certificate_capacity = capacity;
    pthread_mutex_unlock(&c->lock);
    return put_result(c, 0);
}
uint32_t dm_ssl_needed_cert_size(void *object, unsigned *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    *out = 0;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    unsigned count = 0;
    dm_host_mutex_lock(&c->lock);
    copy_certificates(c, out, &count, NULL, 0);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, *out ? 0 : DM_SSL_FAIL);
}
uint32_t dm_ssl_cipher_info(void *object, void *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    const dm_tls_engine *e = engine();
    uint16_t suite = 0;
    unsigned version = 0;
    int status = c->established && e && c->tls ? e->cipher(c->tls, &suite, &version) : DM_TLS_FAIL;
    if (status == DM_TLS_OK) {
        struct { char cipher[64], protocol[8]; } info = {{0}, {0}};   // CipherInfo: the suite (as the Apple build writes it, in hex) and the version name
        snprintf(info.cipher, sizeof info.cipher, "0x%04x", suite);
        snprintf(info.protocol, sizeof info.protocol, "%s", version == 0x0304 ? "TLSv1.3" : version == 0x0303 ? "TLSv1.2" : version == 0x0302 ? "TLSv1.1" : "TLSv1.0");
        dm_guest_write_prepare(out, sizeof info);
        memcpy(out, &info, sizeof info);
    }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, engine_result(c, status));
}
uint32_t dm_ssl_read(void *object, void *buffer, int *out, unsigned capacity, bool peek) {
    if (!object || !out || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    *out = 0;
    if (capacity > INT_MAX) return DM_SSL_FAIL;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    const dm_tls_engine *e = engine();
    uint32_t result = !c->established || !e ? DM_SSL_FAIL : 0;
    if (!result && c->lookahead_size) {   // what an earlier Peek read stays first in line
        size_t n = c->lookahead_size < capacity ? c->lookahead_size : capacity;
        if (n) { dm_guest_write_prepare(buffer, n); memcpy(buffer, c->lookahead, n); }
        *out = (int)n;
        if (!peek && n) { memmove(c->lookahead, c->lookahead + n, c->lookahead_size - n); c->lookahead_size -= n; }
    } else if (!result && capacity) {
        unsigned request = peek ? (capacity < SSL_PEEK_MAX ? capacity : SSL_PEEK_MAX) : capacity;   // a peek reads at most one record's worth
        uint8_t *temporary = peek ? malloc(request) : NULL;
        void *destination = peek ? (void *)temporary : buffer;
        if (peek && !temporary) result = DM_SSL_FAIL;
        uint64_t deadline = clock_ms() + c->timeout;
        while (!result) {
            if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
            if (!peek) dm_guest_write_prepare(buffer, request);
            size_t n = 0;
            int status = e->read(c->tls, destination, request, &n);
            if (status == DM_TLS_OK || status == DM_TLS_CLOSED) {
                *out = (int)n;
                if (peek && n) {
                    uint8_t *grown = realloc(c->lookahead, c->lookahead_size + n);
                    if (!grown) { result = DM_SSL_FAIL; break; }
                    c->lookahead = grown;
                    memcpy(c->lookahead + c->lookahead_size, destination, n);
                    c->lookahead_size += n;
                    dm_guest_write_prepare(buffer, n);
                    memcpy(buffer, destination, n);
                }
                break;
            }
            if ((status != DM_TLS_WANT_READ && status != DM_TLS_WANT_WRITE) || c->io_mode == 2) { result = engine_result(c, status); break; }
            result = wait_socket(c, status == DM_TLS_WANT_READ ? POLLIN : POLLOUT, deadline);
        }
        free(temporary);
    }
    set_error(c, result);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_write(void *object, const void *buffer, int *out, unsigned size) {
    if (!object || !out || (!buffer && size)) return DM_SSL_BAD_POINTER;
    *out = 0;
    if (size > INT_MAX) return DM_SSL_FAIL;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    const dm_tls_engine *e = engine();
    uint32_t result = !c->established || !e ? DM_SSL_FAIL : 0;
    uint64_t deadline = clock_ms() + c->timeout;
    // A record the engine could not send at once stays pending (even across a timeout); the guest must write the same bytes again, which then finish that record
    if (!result && c->pending_size && (size < c->pending_size || !buffer || memcmp(buffer, c->pending_write, c->pending_size))) result = DM_SSL_FAIL;
    while (!result && size) {
        if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
        bool flushing = c->pending_size != 0;
        size_t request = flushing ? c->pending_size : (size < SSL_RECORD ? size : SSL_RECORD);
        size_t n = 0;
        int status = e->write(c->tls, flushing ? c->pending_write : buffer, request, &n);
        if (status == DM_TLS_OK) {
            *out = (int)(flushing ? request : n);
            free(c->pending_write); c->pending_write = NULL; c->pending_size = 0;
            break;
        }
        if (status != DM_TLS_WANT_READ && status != DM_TLS_WANT_WRITE) {
            free(c->pending_write); c->pending_write = NULL; c->pending_size = 0;
            result = engine_result(c, status);
            break;
        }
        if (!flushing) {
            c->pending_write = malloc(request);
            if (!c->pending_write) { result = DM_SSL_FAIL; break; }
            memcpy(c->pending_write, buffer, request);
            c->pending_size = request;
        }
        if (c->io_mode == 2) { result = DM_SSL_WOULD_BLOCK; break; }
        result = wait_socket(c, status == DM_TLS_WANT_READ ? POLLIN : POLLOUT, deadline);
    }
    set_error(c, result);
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_pending(void *object, int *out) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    *out = 0;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    const dm_tls_engine *e = engine();
    size_t pending = (c->tls && e ? e->pending(c->tls) : 0) + c->lookahead_size;
    *out = pending > INT_MAX ? INT_MAX : (int)pending;
    pthread_mutex_unlock(&c->lock);
    return put_result(c, set_error(c, 0));
}
// PollEvent: 1 Read, 2 Write, 4 Except. Linux's poll reports no POLLPRI at a TCP EOF (Darwin's does, which the Apple build avoids by not asking): neither build asks for it
uint32_t dm_ssl_poll(void *object, unsigned *out, const unsigned *events, unsigned timeout_ms) {
    if (!object || !out || !events) return DM_SSL_BAD_POINTER;
    *out = 0;
    unsigned requested = *events;
    if (requested & ~7u) return DM_SSL_FAIL;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    if (atomic_load(&c->descriptor) < 0) { pthread_mutex_unlock(&c->lock); return put_result(c, set_error(c, DM_SSL_NO_SOCKET)); }
    const dm_tls_engine *e = engine();
    size_t pending = c->tls && e ? e->pending(c->tls) : 0;
    if ((requested & 1) && (pending || c->lookahead_size)) *out |= 1;
    uint64_t deadline = clock_ms() + timeout_ms;
    uint32_t result = 0;
    for (;;) {
        if (atomic_load(&c->closed)) { result = DM_SSL_BAD_SOCKET; break; }
        uint64_t now = clock_ms(), remaining = deadline > now ? deadline - now : 0;
        int ms = *out ? 0 : (int)(remaining < 100 ? remaining : 100);
        struct pollfd p = {.fd = atomic_load(&c->descriptor), .events = (short)(((requested & 1) ? POLLIN : 0) | ((requested & 2) ? POLLOUT : 0))};
        dm_thread_native_wait(1);
        int n = poll(&p, 1, ms), err = errno;
        dm_thread_native_wait(0);
        if (n < 0 && err == EINTR) continue;
        if (n < 0) { result = DM_SSL_BAD_SOCKET; break; }
        if ((requested & 1) && (p.revents & (POLLIN | POLLHUP))) *out |= 1;
        if ((requested & 2) && (p.revents & POLLOUT)) *out |= 2;
        if (p.revents & (POLLERR | POLLNVAL)) *out |= 4;
        if (*out || clock_ms() >= deadline) break;
    }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, set_error(c, result));
}
uint32_t dm_ssl_last_error(void *object, uint32_t *out, bool verify) {
    if (!object || !out) return DM_SSL_BAD_POINTER;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    *out = verify ? atomic_exchange(&c->verify_error, 0) : atomic_load(&c->last_error);
    return put_result(c, 0);
}
uint32_t dm_ssl_set_alpn(void *object, const uint8_t *data, unsigned size) {
    if (!object || !data) return DM_SSL_BAD_POINTER;
    if (size < 2 || size > 4096) return DM_SSL_FAIL;
    for (unsigned pos = 0; pos < size;) {   // length-prefixed names, none empty, all ASCII
        unsigned n = data[pos++];
        if (!n || n > size - pos) return DM_SSL_FAIL;
        for (unsigned i = 0; i < n; i++) if (data[pos + i] >= 0x80) return DM_SSL_FAIL;
        pos += n;
    }
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    uint32_t result = 0;
    if (c->handshaking || atomic_load(&c->descriptor) < 0) result = DM_SSL_FAIL;
    else { memcpy(c->alpn, data, size); c->alpn_size = size; }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, result);
}
uint32_t dm_ssl_get_alpn(void *object, unsigned *state, uint8_t *buffer, unsigned *size, unsigned capacity) {
    if (!object || !state || !size || (!buffer && capacity)) return DM_SSL_BAD_POINTER;
    *state = *size = 0;
    ssl_connection *c = get_connection(object);
    if (!c) return DM_SSL_FAIL;
    dm_host_mutex_lock(&c->lock);
    const dm_tls_engine *e = engine();
    char selected[256];
    size_t length = c->tls && e && c->established ? e->alpn_selected(c->tls, selected, sizeof selected) : 0;
    uint32_t result = 0;
    if (length && length <= sizeof selected) {   // AlpnProtoState 1: Negotiated
        *size = (unsigned)length;
        *state = 1;
        if (capacity < length || !buffer) result = DM_SSL_FAIL;
        else { dm_guest_write_prepare(buffer, length); memcpy(buffer, selected, length); }
    }
    pthread_mutex_unlock(&c->lock);
    return put_result(c, set_error(c, result));
}
uint32_t dm_ssl_cert_detail(void *out, const void *buffer, unsigned index) {
    if (!out || !buffer) return DM_SSL_BAD_POINTER;
    uint64_t magic;
    uint32_t count;
    memcpy(&magic, buffer, 8);
    memcpy(&count, (const char *)buffer + 8, 4);
    if (magic != 0x4e4d684374726543ull || index >= count || count > 64) return DM_SSL_FAIL;
    uint32_t entry[2];
    memcpy(entry, (const char *)buffer + 16 + index * 8, 8);
    if (entry[1] < 16 + count * 8 || entry[1] > UINT32_MAX - entry[0]) return DM_SSL_FAIL;
    struct { uint32_t size, pad; const void *data; } detail = {entry[0], 0, (const char *)buffer + entry[1]};
    dm_guest_write_prepare(out, sizeof detail);
    memcpy(out, &detail, sizeof detail);
    return 0;
}
