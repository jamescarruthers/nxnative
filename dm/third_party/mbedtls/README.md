# mbedTLS (TLS 1.2 / 1.3 client subset)

Mbed TLS 3.6.8, the 3.6 long-term-support branch (release archive `mbedtls-3.6.8.tar.bz2`, SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`; upstream commit `82e69999f91126589a28b70dd75b69fbcabe2711`, tag `v3.6.8` / `mbedtls-3.6.8`), unmodified. Upstream: <https://github.com/Mbed-TLS/mbedtls>.
License: mbedTLS is offered under Apache-2.0 or GPL-2.0-or-later, at the user's choice (`LICENSE`); this repository takes it under **Apache-2.0**, the terms in that file.

The host's `nn::ssl` service on Linux and Android runs its connections on it: `dm/host/linux/tls_mbedtls.c` is the TLS engine of `dm/host/linux/hle_ssl_linux.c` (`linux/tls_engine.h`). `dm/host/Makefile.linux` builds every `.c` in `library/` into `gen/<TARGET>/mbedtls/libmbedtls.a` for both targets; the Apple builds do not use it (SecureTransport). `dm/host/tests/Makefile.linux` builds the same files once more for `t_tls_mbedtls`, with `dm/host/tests/tls_mbedtls_test_config.h` added (the TLS server, the certificate writer, key generation, tickets), so its loopback server is mbedTLS's own.

## What is kept

205 files, 6.6 MB: the 69 `library/*.c` files a build with this configuration and the test's compiles (the server, ticket and certificate-writing files among them compile to nothing for the host), the 53 private headers in `library/` and the 81 public headers in `include/mbedtls` and `include/psa` they include (from the compilers' dependency files of both builds), and `LICENSE`. Left out: the rest of `library/` (DTLS, the cookie and cache modules, ARIA, Camellia, CCM, CMAC, DES, DHM, EC J-PAKE, LMS, MD5, RIPEMD-160, SHA-3, NIST KW, PKCS #7, the CRL and CSR code, the network and timing modules, the memory allocator, self tests, and `mps_reader.c`, which nothing calls), `3rdparty/` (Everest, p256-m), `framework/`, `programs/`, `tests/`, `scripts/`, `docs/`, `configs/`, the CMake and make files, and `include/mbedtls/mbedtls_config.h`, which our own configuration replaces.

## Configuration

`config/dm_mbedtls_config.h` is ours. The build passes `-DMBEDTLS_CONFIG_FILE='"dm_mbedtls_config.h"'` and `-I config`; PSA's configuration is derived from it (no `MBEDTLS_PSA_CRYPTO_CONFIG`). What it enables, and why:

- **A TLS client, TLS 1.2 and 1.3** (`SSL_CLI_C`, `SSL_PROTO_TLS1_2`, `SSL_PROTO_TLS1_3` with middlebox compatibility mode). No server, no DTLS, no renegotiation, no TLS 1.0 / 1.1 (mbedTLS 3 has none; RFC 8996). A guest context that asks for 1.0 or 1.1 gets its range from 1.2 with a `[RED]` line, or a failed connection with one when its range ends below 1.2 (`tls_mbedtls.c`).
- **Suites** (`MBEDTLS_SSL_CIPHERSUITES`): TLS 1.3's AES-128-GCM, AES-256-GCM and ChaCha20-Poly1305; TLS 1.2's ECDHE-ECDSA and ECDHE-RSA with AES-128/256-GCM or ChaCha20-Poly1305. Forward secrecy and AEAD only: no CBC, no static RSA, no finite-field DH, no PSK suites.
- **Groups**: x25519, secp256r1, secp384r1 (the engine offers them in that order). One root of Ubuntu's bundle uses a P-521 key (e-Szigno TLS Root CA 2023) and is not parsed.
- **Certificates**: X.509 parsing and verification, PEM, RSA (PKCS #1 v1.5 and PSS, `X509_RSASSA_PSS_SUPPORT`) and ECDSA, SHA-224/256/384/512. SHA-1 is built only so that old roots in the system bundles parse and for PKCS #12 MACs; mbedTLS's default X.509 profile, which the engine sets, refuses SHA-1 and RSA keys under 2048 bits in a chain. `HAVE_TIME_DATE` checks validity dates.
- **Extensions**: SNI, ALPN, session tickets (TLS 1.2 and 1.3; TLS 1.3 resumption uses PSK with ECDHE), extended master secret, peer certificates kept (`SSL_KEEP_PEER_CERTIFICATE`, for `GetServerCertChain`), all alert messages.
- **Randomness and PSA**: `PSA_CRYPTO_C` (TLS 1.3 needs it) with its own CTR_DRBG seeded from the platform entropy source, which on Linux and Android is the `getrandom` system call, else `/dev/urandom`; `psa_crypto_init` runs once, before the first session. `PSA_KEY_STORE_DYNAMIC`, since TLS 1.3 keeps each connection's record keys in PSA key slots. `THREADING_C` with pthreads: guest threads run connections at once.
- **Armv8 crypto extensions**: `AESCE_C` (AES and PMULL for GCM) and `SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT`, each used when the CPU reports it (`getauxval`), with the C code otherwise. Both build cleanly with clang for aarch64 Linux and the NDK's clang for Android.
- **PKCS #12** (`PKCS5_C`, `PKCS12_C`, AES-CBC with PKCS #7 padding): only for `ImportClientPki`'s password check (`tls_mbedtls.c` parses the PFX itself; mbedTLS has no PFX parser). 3DES and RC2, the old PKCS #12 ciphers, are not built.
- `ERROR_C` (error strings in the host's log), `FS_IO` (the system roots are files), `DEPRECATED_REMOVED`.

The test adds `SSL_SRV_C`, `SSL_TICKET_C`, `PK_WRITE_C`, `X509_CREATE_C`, `X509_CRT_WRITE_C`, `PEM_WRITE_C`, `GENPRIME`, `HMAC_DRBG_C` and `ECDSA_DETERMINISTIC` through `MBEDTLS_USER_CONFIG_FILE`.

## Updating

Download the release archive of the newest 3.6.x (`https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-<version>/mbedtls-<version>.tar.bz2`; the git tags need the `framework` submodule for some files, the archive is complete), then compile every `library/*.c` of it twice with `-MD`, once with this configuration and once with the test's added, keep the sources whose objects define a symbol in either build (`llvm-nm --defined-only`) and the headers their dependency files name, and copy them over these. Record the version, archive hash and commit above.
