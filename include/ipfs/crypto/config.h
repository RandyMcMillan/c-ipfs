/* Checked-in replacement for the configurator-generated config.h that
 * endian.h/compiler.h expect, scoped to the sha256/hex/random primitives
 * that moved from nostril/ into crypto/. Values mirror what nostril's
 * ./configurator probes on the platforms c-ipfs builds on (macOS and
 * Linux, x86_64 + arm64). Quoted includes in endian.h/compiler.h resolve
 * here because this file sits next to them. */
#ifndef C_IPFS_CRYPTO_CONFIG_H
#define C_IPFS_CRYPTO_CONFIG_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* Always use GNU extensions. */
#endif

#if defined(__GNUC__) || defined(__clang__)
#define HAVE_TYPEOF 1
#define HAVE_UNALIGNED_ACCESS 1
#else
#define HAVE_TYPEOF 0
#define HAVE_UNALIGNED_ACCESS 0
#endif

#if defined(__APPLE__)
#define HAVE_OSBYTEORDER_H 1
#define HAVE_BYTESWAP_H 0
#define HAVE_BSWAP_64 0
#elif defined(__linux__)
#define HAVE_OSBYTEORDER_H 0
#define HAVE_BYTESWAP_H 1
#define HAVE_BSWAP_64 1
#else
#define HAVE_OSBYTEORDER_H 0
#define HAVE_BYTESWAP_H 0
#define HAVE_BSWAP_64 0
#endif

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
        __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define HAVE_BIG_ENDIAN 1
#define HAVE_LITTLE_ENDIAN 0
#else
#define HAVE_BIG_ENDIAN 0
#define HAVE_LITTLE_ENDIAN 1
#endif

#endif /* C_IPFS_CRYPTO_CONFIG_H */
