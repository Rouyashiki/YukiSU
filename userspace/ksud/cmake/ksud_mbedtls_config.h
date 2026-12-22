#pragma once

// Minimal Mbed TLS 3.6 configuration for ksud + MagiskbootAlone:
// - SHA-1 / SHA-256 / SHA-384 / SHA-512 (with ARMv8 Crypto Extension acceleration)
// - AVB1 BootSignature & ChromeOS kernel verification/signing (X.509 CRT, RSA PKCS#1 v1.5
//   & RSASSA-PSS certificate parsing, ECDSA P-256 / P-384 / P-521, unencrypted PEM/DER key &
//   certificate parsing including extended and compressed EC forms)
// - AES-CTR_DRBG + platform entropy (encrypt-only block cipher; omits unused SSL/TLS,
//   PSA Crypto subsystem, symmetric cipher dispatch tables, and unused curves/hashes)

#define MBEDTLS_HAVE_ASM
#define MBEDTLS_FS_IO
#define MBEDTLS_PLATFORM_C

#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_AES_C
#define MBEDTLS_AESCE_C
#define MBEDTLS_BLOCK_CIPHER_NO_DECRYPT

#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_SHA512_USE_A64_CRYPTO_IF_PRESENT

#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_OID_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PK_PARSE_EC_EXTENDED
#define MBEDTLS_PK_PARSE_EC_COMPRESSED
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT
