// Linux / Android compat (dm/host/linux): the TLS engine hle_ssl_linux.c runs nn::ssl connections on. hle_ssl_linux.c keeps everything that is not TLS itself (the
// registry of the guest's Context and Connection objects, imported certificates, the socket, options, blocking and non-blocking I/O, timeouts, peeking, partial writes, Poll),
// as hle_ssl_apple.m does around SecureTransport; an engine supplies the protocol and the certificate checks. The host's engine is linux/tls_mbedtls.c, on mbedTLS 3.6
// (dm/third_party/mbedtls; Android's platform BoringSSL is not part of the NDK's stable API). An engine registers itself with dm_ssl_set_engine before the first handshake
// (from its own constructor, as tls_mbedtls.c does, or the front end's start-up). Without one, a handshake fails with a [RED] line and every other call keeps its Apple
// meaning.
//
// What an engine must do, to match the Apple build (hle_ssl_apple.m, ssl_backend.h):
//   - TLS client on a connected, non-blocking TCP descriptor it does not own (never close it); I/O with send(..., MSG_NOSIGNAL) / recv, so a closed peer is EPIPE, not
//     SIGPIPE (Linux has no SO_NOSIGPIPE). A bare TCP EOF before close_notify is a failure, not an orderly end (truncation).
//   - Versions min_version..max_version (TLS record numbers, 0x0301 TLS 1.0 .. 0x0304 TLS 1.3). The Apple build caps at TLS 1.2 (SecureTransport); an engine may offer 1.3
//     when max_version says so. One that lacks a version in the range says so in a [RED] line and offers the rest (mbedTLS 3 has no 1.0 / 1.1), or fails open when
//     nothing of the range is left: never a version outside it, never silently.
//   - SNI with the host name unless it is an IP literal (RFC 6066); verification of the chain against the system's roots plus the context's imported certificates (anchors,
//     added, never instead of the system's), and of the name (DNS SANs, or IP SANs for a literal). No callback or option turns verification off: the guest's VerifyOption
//     bits (always at least PeerCa | HostName, as hle_ssl_linux.c enforces) and its SkipDefaultVerify option are not obeyed, as on Apple.
//     System roots on Android are the files of /apex/com.android.conscrypt/cacerts (Android 14+) or /system/etc/security/cacerts (one PEM per file, OpenSSL subject-hash
//     names), plus the user's added ones in /data/misc/user/0/cacerts-added only if the app's network security config trusts user CAs; on desktop Linux the distribution's
//     bundle (/etc/ssl/certs/ca-certificates.crt and the like). No network fetch during verification (no AIA chasing, no OCSP): a non-blocking handshake must not block.
//   - ALPN offer (protocols in order) and the server's choice; session resumption keyed by session_key when session_tickets or the cache mode allows (the Apple build
//     keys its peer ID by context, host name and, with the cache off, the connection).
//   - Results: DM_TLS_WANT_READ / DM_TLS_WANT_WRITE when the socket would block (hle_ssl_linux.c waits or returns WouldBlock by the guest's IoMode), DM_TLS_CLOSED for a
//     received close_notify, DM_TLS_VERIFY_FAIL when the peer does not verify, DM_TLS_FAIL for anything else.
//   - write: when it returns WANT_*, it keeps the record it built, and the caller calls it again with the same bytes (mbedTLS's and OpenSSL's rule): plaintext is never
//     encrypted twice.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { DM_TLS_OK = 0, DM_TLS_WANT_READ = 1, DM_TLS_WANT_WRITE = 2, DM_TLS_CLOSED = 3, DM_TLS_FAIL = -1, DM_TLS_VERIFY_FAIL = -2 };
typedef struct { const uint8_t *der; size_t size; } dm_tls_cert;
typedef struct {
    int fd;                                   // connected non-blocking TCP socket, the session's to use and never to close
    const char *hostname;                     // the name to verify (DNS SANs, or IP SANs for an address literal)
    bool sni;                                 // send hostname as SNI: false for an IP literal (RFC 6066)
    unsigned min_version, max_version;        // 0x0301 .. 0x0304
    const dm_tls_cert *anchors;               // the context's imported certificates (DER), trusted beside the system's roots; valid during open only: copy them
    size_t anchor_count;
    const uint8_t *alpn;                      // ALPN offer in wire form (length-prefixed names), NULL for none; valid during open only
    size_t alpn_size;
    bool resume;                              // session resumption allowed (the guest's session cache mode is not None)
    const char *session_key;                  // resumption key: the same key may resume the same session
} dm_tls_config;
typedef struct dm_tls_session dm_tls_session;
typedef struct dm_tls_engine {
    const char *name;
    dm_tls_session *(*open)(const dm_tls_config *config);                       // NULL on failure; no I/O yet
    int (*handshake)(dm_tls_session *s);                                         // OK once the peer verified and the handshake finished
    int (*read)(dm_tls_session *s, void *buffer, size_t size, size_t *done);     // OK with *done > 0, CLOSED with 0, or WANT_* / FAIL
    int (*write)(dm_tls_session *s, const void *buffer, size_t size, size_t *done);
    size_t (*pending)(dm_tls_session *s);                                        // decrypted bytes buffered, readable without the socket
    void (*close)(dm_tls_session *s, bool notify);                               // send close_notify first when notify; then free the session
    size_t (*peer_certificates)(dm_tls_session *s, dm_tls_cert *out, size_t capacity);   // the peer's chain, leaf first; pointers valid until close
    int (*cipher)(dm_tls_session *s, uint16_t *suite, unsigned *version);        // the negotiated IANA suite and record version
    size_t (*alpn_selected)(dm_tls_session *s, char *out, size_t capacity);      // the server's choice, its length (0 for none)
    int (*pkcs12_open)(const void *bytes, size_t size, const char *password, size_t password_size);   // 1 when the password opens a key and certificate in it
                                                                                                      // (or, for bags in a cipher the engine lacks, its MAC: with a [RED] line)
} dm_tls_engine;
void dm_ssl_set_engine(const dm_tls_engine *engine);
