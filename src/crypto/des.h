/**
 * \file des.h
 */
#ifndef XYSSL_DES_H
#define XYSSL_DES_H

/**
 * \brief          Triple-DES context structure
 */
typedef struct {
    int mode;              /*!<  encrypt/decrypt   */
    uint32_t sk[96];       /*!<  3DES subkeys      */
} des3_ctx;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \brief          Triple-DES key schedule (168-bit, encryption)
 *
 * \param ctx      3DES context to be initialized
 * \param key      24-byte secret key
 */
void des3_set3key_enc(des3_ctx * nonnull ctx, const byte key[24])
    __attr_leaf__;

/**
 * \brief          Triple-DES key schedule (168-bit, decryption)
 *
 * \param ctx      3DES context to be initialized
 * \param key      24-byte secret key
 */
void des3_set3key_dec(des3_ctx * nonnull ctx, const byte key[24])
    __attr_leaf__;

/**
 * \brief          3DES-ECB block encryption/decryption
 *
 * \param ctx      3DES context
 * \param input    64-bit input block
 * \param output   64-bit output block
 */
void des3_crypt_ecb(des3_ctx * nonnull ctx, const byte input[8],
                    byte output[8])
    __attr_leaf__;

#ifdef __cplusplus
}
#endif

#endif /* des.h */
