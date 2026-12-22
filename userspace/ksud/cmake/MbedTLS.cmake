include_guard(GLOBAL)

# Build only the minimal Mbed TLS crypto + X.509 subset used by ksud and
# MagiskbootAlone with -O2 and LTO enabled, skipping the unused TLS stack,
# PSA Crypto dispatch tables, and unreferenced symmetric ciphers/curves.
set(mbedtls_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party/mbedtls")
set(KSUD_MBEDTLS_CONFIG "${CMAKE_CURRENT_LIST_DIR}/ksud_mbedtls_config.h")

if(NOT EXISTS "${mbedtls_SOURCE_DIR}/library/sha256.c")
    message(FATAL_ERROR
        "Missing mbedtls submodule source at ${mbedtls_SOURCE_DIR}. "
        "Run git submodule update --init -- userspace/ksud/third_party/mbedtls")
endif()

set(KSUD_MBEDTLS_SOURCES
    ${mbedtls_SOURCE_DIR}/library/aes.c
    ${mbedtls_SOURCE_DIR}/library/aesce.c
    ${mbedtls_SOURCE_DIR}/library/asn1parse.c
    ${mbedtls_SOURCE_DIR}/library/asn1write.c
    ${mbedtls_SOURCE_DIR}/library/base64.c
    ${mbedtls_SOURCE_DIR}/library/bignum.c
    ${mbedtls_SOURCE_DIR}/library/bignum_core.c
    ${mbedtls_SOURCE_DIR}/library/bignum_mod.c
    ${mbedtls_SOURCE_DIR}/library/bignum_mod_raw.c
    ${mbedtls_SOURCE_DIR}/library/block_cipher.c
    ${mbedtls_SOURCE_DIR}/library/constant_time.c
    ${mbedtls_SOURCE_DIR}/library/ctr_drbg.c
    ${mbedtls_SOURCE_DIR}/library/ecdsa.c
    ${mbedtls_SOURCE_DIR}/library/ecp.c
    ${mbedtls_SOURCE_DIR}/library/ecp_curves.c
    ${mbedtls_SOURCE_DIR}/library/entropy.c
    ${mbedtls_SOURCE_DIR}/library/entropy_poll.c
    ${mbedtls_SOURCE_DIR}/library/md.c
    ${mbedtls_SOURCE_DIR}/library/oid.c
    ${mbedtls_SOURCE_DIR}/library/pem.c
    ${mbedtls_SOURCE_DIR}/library/pk.c
    ${mbedtls_SOURCE_DIR}/library/pk_ecc.c
    ${mbedtls_SOURCE_DIR}/library/pk_wrap.c
    ${mbedtls_SOURCE_DIR}/library/pkparse.c
    ${mbedtls_SOURCE_DIR}/library/platform.c
    ${mbedtls_SOURCE_DIR}/library/platform_util.c
    ${mbedtls_SOURCE_DIR}/library/rsa.c
    ${mbedtls_SOURCE_DIR}/library/rsa_alt_helpers.c
    ${mbedtls_SOURCE_DIR}/library/sha1.c
    ${mbedtls_SOURCE_DIR}/library/sha256.c
    ${mbedtls_SOURCE_DIR}/library/sha512.c
    ${mbedtls_SOURCE_DIR}/library/x509.c
    ${mbedtls_SOURCE_DIR}/library/x509_crt.c
)

add_library(mbedcrypto STATIC ${KSUD_MBEDTLS_SOURCES})
target_include_directories(mbedcrypto
    PUBLIC "${mbedtls_SOURCE_DIR}/include"
    PRIVATE "${mbedtls_SOURCE_DIR}/library"
)
target_compile_definitions(mbedcrypto
    PUBLIC "MBEDTLS_CONFIG_FILE=\"${KSUD_MBEDTLS_CONFIG}\""
)
target_compile_options(mbedcrypto PRIVATE
    -O2
    -fno-unwind-tables
    -fno-asynchronous-unwind-tables
)
if(NOT KSUD_DISABLE_LTO AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(mbedcrypto PRIVATE -flto=full)
endif()

add_library(mbedx509 INTERFACE)
target_link_libraries(mbedx509 INTERFACE mbedcrypto)
