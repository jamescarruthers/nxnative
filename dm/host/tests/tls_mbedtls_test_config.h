// Added to dm/third_party/mbedtls/config/dm_mbedtls_config.h (MBEDTLS_USER_CONFIG_FILE) for t_tls_mbedtls only: the TLS server and the certificate writer its loopback
// server needs, and key generation for its throwaway keys. The host's own library stays a client (dm/host/Makefile.linux builds it without this file).
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_PK_WRITE_C
#define MBEDTLS_X509_CREATE_C
#define MBEDTLS_X509_CRT_WRITE_C
#define MBEDTLS_PEM_WRITE_C
#define MBEDTLS_GENPRIME
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#define MBEDTLS_SSL_TICKET_C
