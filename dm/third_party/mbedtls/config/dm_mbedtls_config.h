// mbedTLS 3.6 configuration for the host's nn::ssl engine on Linux and Android (dm/host/linux/tls_mbedtls.c), our own: it replaces include/mbedtls/mbedtls_config.h through
// MBEDTLS_CONFIG_FILE (dm/host/Makefile.linux passes -DMBEDTLS_CONFIG_FILE='"dm_mbedtls_config.h"' and -I this folder). What it holds, and why, is in ../README.md: a TLS 1.2
// and 1.3 client, AEAD suites with ECDHE only, X.509 verification with RSA and ECDSA certificates, x25519 / secp256r1 / secp384r1, ALPN, SNI, session tickets, the platform's
// entropy (getrandom, else /dev/urandom) behind PSA crypto, and the Armv8 crypto extensions where the CPU has them (detected at run time). Nothing below TLS 1.2: mbedTLS 3
// has no TLS 1.0 or 1.1 code. dm/host/tests builds the same library once more with the server and certificate-writing parts added for its loopback server
// (dm/host/tests/tls_mbedtls_test_config.h, MBEDTLS_USER_CONFIG_FILE); the host's library is client-only.
#ifndef DM_MBEDTLS_CONFIG_H
#define DM_MBEDTLS_CONFIG_H

// ---- system ----
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE              // certificate validity periods are checked (gmtime_r)
#define MBEDTLS_FS_IO                       // system roots: mbedtls_x509_crt_parse_file / _path
#define MBEDTLS_THREADING_C                 // guest threads run connections at once: PSA's global state, the shared random generator
#define MBEDTLS_THREADING_PTHREAD
#define MBEDTLS_DEPRECATED_REMOVED
#define MBEDTLS_ERROR_C                     // mbedtls_strerror for the host's log lines

// ---- randomness: PSA's own DRBG (CTR_DRBG on AES) seeded from the platform entropy source (getrandom, else /dev/urandom) ----
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_KEY_STORE_DYNAMIC       // TLS 1.3 holds its record keys in PSA slots: as many as there are connections

// ---- symmetric crypto: AES-GCM and ChaCha20-Poly1305 (the AEAD suites), AES-CBC only for PKCS #12 bags (no CBC suite is offered) ----
#define MBEDTLS_AES_C
#define MBEDTLS_AESCE_C                     // Armv8-A AES and PMULL, used when the CPU reports them (getauxval), else the C code
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_CIPHER_PADDING_PKCS7

// ---- hashes: SHA-256/384 for the suites and signatures (SHA-512 for the few certificates signed with it), SHA-1 only to parse old roots (the default X.509 profile refuses it
// in a chain) and for PKCS #12 MACs ----
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT
#define MBEDTLS_HKDF_C                      // TLS 1.3's key schedule (PSA HKDF)

// ---- public keys: RSA (PKCS #1 v1.5 and PSS) and ECDSA / ECDH on x25519, P-256, P-384 ----
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PKCS5_C                     // PBES2 in PKCS #12 bags
#define MBEDTLS_PKCS12_C                    // the PKCS #12 key derivation (MAC, PBE)

// ---- encodings and X.509 ----
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT

// ---- TLS: a client, 1.2 and 1.3 ----
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE   // middlebox compatibility (RFC 8446 D.4), as browsers send it
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_PSK_EPHEMERAL_ENABLED   // TLS 1.3 resumption (tickets), with a fresh ECDHE
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ALL_ALERT_MESSAGES        // tell the server why a handshake ends
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_SESSION_TICKETS
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE      // the peer's chain for GetServerCertChain (and TLS 1.3 needs it)
// The suites offered: ECDHE with AES-GCM or ChaCha20-Poly1305 for TLS 1.2, and TLS 1.3's three; no CBC, no static RSA, no finite-field DH
#define MBEDTLS_SSL_CIPHERSUITES \
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256, MBEDTLS_TLS1_3_AES_256_GCM_SHA384, MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256, \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, \
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256

#endif
