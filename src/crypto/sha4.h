/**
 * \file sha4.h
 */
#ifndef XYSSL_SHA4_H
#define XYSSL_SHA4_H

#if defined(_MSC_VER) || defined(__WATCOMC__)
  #define UL64(x) x##ui64
#else
  #define UL64(x) x##ULL
#endif

/**
 * \brief          SHA-512 context structure
 */
typedef struct {
    uint64_t total[2]; /*!< number of bytes processed  */
    uint64_t state[8]; /*!< intermediate digest state  */
    byte buffer[128];  /*!< data block being processed */

    byte ipad[128];    /*!< HMAC: inner padding        */
    byte opad[128];    /*!< HMAC: outer padding        */
    int is384;         /*!< 0 => SHA-512, else SHA-384 */
} sha4_ctx;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \brief          SHA-512 context setup
 *
 * \param ctx      context to be initialized
 * \param is384    0 = use SHA512, 1 = use SHA384
 */
void sha4_starts(sha4_ctx * nonnull ctx, int is384) __attr_leaf__;

/**
 * \brief          SHA-512 process buffer
 *
 * \param ctx      SHA-512 context
 * \param input    buffer holding the  data
 * \param ilen     length of the input data
 */
void sha4_update(sha4_ctx * nonnull ctx, const void * nonnull input,
                 ssize_t ilen) __attr_leaf__;

/**
 * \brief          SHA-512 final digest
 *
 * \param ctx      SHA-512 context
 * \param output   SHA-384/512 checksum result
 */
void sha4_finish(sha4_ctx * nonnull ctx, byte output[64]) __attr_leaf__;

/**
 * \brief          Output = SHA-512(input buffer)
 *
 * \param input    buffer holding the  data
 * \param ilen     length of the input data
 * \param output   SHA-384/512 checksum result
 * \param is384    0 = use SHA512, 1 = use SHA384
 */
void sha4(const void *nonnull input, ssize_t ilen, byte output[64],
          int is384) __attr_leaf__;

/**
 * \brief          Output = SHA-512(file contents)
 *
 * \param path     input file name
 * \param output   SHA-384/512 checksum result
 * \param is384    0 = use SHA512, 1 = use SHA384
 *
 * \return         0 if successful, 1 if fopen failed,
 *                 or 2 if fread failed
 */
int sha4_file(const char * nonnull path, byte output[64], int is384)
    __attr_leaf__;

/**
 * \brief          SHA-512 HMAC context setup
 *
 * \param ctx      HMAC context to be initialized
 * \param is384    0 = use SHA512, 1 = use SHA384
 * \param key      HMAC secret key
 * \param keylen   length of the HMAC key
 */
void sha4_hmac_starts(sha4_ctx * nonnull ctx, const void * nonnull key,
                      int keylen, int is384) __attr_leaf__;

/**
 * \brief          SHA-512 HMAC process buffer
 *
 * \param ctx      HMAC context
 * \param input    buffer holding the  data
 * \param ilen     length of the input data
 */
void sha4_hmac_update(sha4_ctx * nonnull ctx, const void * nonnull input,
                      ssize_t ilen) __attr_leaf__;

/**
 * \brief          SHA-512 HMAC final digest
 *
 * \param ctx      HMAC context
 * \param output   SHA-384/512 HMAC checksum result
 */
void sha4_hmac_finish(sha4_ctx * nonnull ctx, byte output[64]) __attr_leaf__;

/**
 * \brief          Output = HMAC-SHA-512(hmac key, input buffer)
 *
 * \param key      HMAC secret key
 * \param keylen   length of the HMAC key
 * \param input    buffer holding the  data
 * \param ilen     length of the input data
 * \param output   HMAC-SHA-384/512 result
 * \param is384    0 = use SHA512, 1 = use SHA384
 */
void sha4_hmac(const void * nonnull key, int keylen,
               const void * nonnull input, ssize_t ilen,
               byte output[64], int is384) __attr_leaf__;

#define SHA512_PREFIX                "$6"
#define SHA512_ROUNDS_PREFIX         "rounds="
#define SHA512_CRYPT_SALT_LEN_MAX    16
#define SHA512_CRYPT_DEFAULT_ROUNDS  5000
#define SHA512_CRYPT_MIN_ROUNDS      1000
#define SHA512_CRYPT_MAX_ROUNDS      999999999
#define SHA512_CRYPT_DIGEST_SIZE     86

/**
 * \brief          Implementation of Ulrich Drepper's SHA512-Crypt
 *
 * The result always contains "rounds=", even for the default count, where
 * glibc and libxcrypt omit it. To check a password against a stored hash,
 * compute it with the salt and the rounds that sha4_crypt_parse() gives,
 * then compare the hash parts, not the whole strings.
 *
 * \param input    buffer holding the data
 * \param ilen     length of the input data. The cost grows with the
 *                 square of ilen: a 64 KiB input hashes about 4 GiB.
 *                 Callers must refuse long inputs, for example 512 bytes
 *                 or more, as libxcrypt does.
 * \param salt     buffer holding the salt string. It must not be empty
 *                 and must not contain '$', because sha4_crypt_parse()
 *                 refuses such a result. Use the characters ./0-9A-Za-z.
 * \param slen     length of the salt string. The function uses only the
 *                 first SHA512_CRYPT_SALT_LEN_MAX bytes.
 * \param rounds   number of rounds, clamped to [SHA512_CRYPT_MIN_ROUNDS,
 *                 SHA512_CRYPT_MAX_ROUNDS]. 0 selects
 *                 SHA512_CRYPT_DEFAULT_ROUNDS.
 * \param output   reset, then receives the SHA512-Crypt string.
 */
void sha4_crypt(const void * nonnull input, size_t ilen,
                const void * nonnull salt, size_t slen,
                uint32_t rounds, sb_t * nonnull output);

/**
 * \brief          Parse a SHA512-Crypt result
 *
 * A result without "rounds=", as glibc writes it for the default count,
 * gives SHA512_CRYPT_DEFAULT_ROUNDS.
 *
 * \param input    the input to parse
 * \param rounds   receives the number of rounds. Can be NULL.
 * \param salt     receives the salt. Can be NULL.
 * \param hash     receives the hash part. Can be NULL.
 * \return         0 if successful, -1 if the hash has a bad format.
 */
int sha4_crypt_parse(lstr_t input, int * nullable rounds,
                     pstream_t * nullable salt, pstream_t * nullable hash);

#ifdef __cplusplus
}
#endif

#endif /* sha4.h */
