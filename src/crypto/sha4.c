/*
 *  FIPS-180-2 compliant SHA-384/512 implementation
 *
 *  Copyright (C) 2006-2007  Christophe Devine
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *  
 *    * Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *    * Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *    * Neither the name of XySSL nor the names of its contributors may be
 *      used to endorse or promote products derived from this software
 *      without specific prior written permission.
 *  
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 *  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 *  FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 *  OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 *  SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
 *  TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 *  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 *  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 *  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 *  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
/*
 *  The SHA-512 Secure Hash Standard was published by NIST in 2002.
 *
 *  http://csrc.nist.gov/publications/fips/fips180-2/fips180-2.pdf
 */

#include <lib-common/hash.h>

/* {{{ SHA-512 */

/*
 * 64-bit integer manipulation macros (big endian)
 */
#ifndef GET_UINT64_BE
#define GET_UINT64_BE(n,b,i)                            \
{                                                       \
    (n) = ( (uint64_t) (b)[(i)    ] << 56 )       \
        | ( (uint64_t) (b)[(i) + 1] << 48 )       \
        | ( (uint64_t) (b)[(i) + 2] << 40 )       \
        | ( (uint64_t) (b)[(i) + 3] << 32 )       \
        | ( (uint64_t) (b)[(i) + 4] << 24 )       \
        | ( (uint64_t) (b)[(i) + 5] << 16 )       \
        | ( (uint64_t) (b)[(i) + 6] <<  8 )       \
        | ( (uint64_t) (b)[(i) + 7]       );      \
}
#endif

#ifndef PUT_UINT64_BE
#define PUT_UINT64_BE(n,b,i)                            \
{                                                       \
    (b)[(i)    ] = (byte) ( (n) >> 56 );       \
    (b)[(i) + 1] = (byte) ( (n) >> 48 );       \
    (b)[(i) + 2] = (byte) ( (n) >> 40 );       \
    (b)[(i) + 3] = (byte) ( (n) >> 32 );       \
    (b)[(i) + 4] = (byte) ( (n) >> 24 );       \
    (b)[(i) + 5] = (byte) ( (n) >> 16 );       \
    (b)[(i) + 6] = (byte) ( (n) >>  8 );       \
    (b)[(i) + 7] = (byte) ( (n)       );       \
}
#endif

/*
 * Round constants
 */
static const uint64_t K[80] =
{
    UL64(0x428A2F98D728AE22),  UL64(0x7137449123EF65CD),
    UL64(0xB5C0FBCFEC4D3B2F),  UL64(0xE9B5DBA58189DBBC),
    UL64(0x3956C25BF348B538),  UL64(0x59F111F1B605D019),
    UL64(0x923F82A4AF194F9B),  UL64(0xAB1C5ED5DA6D8118),
    UL64(0xD807AA98A3030242),  UL64(0x12835B0145706FBE),
    UL64(0x243185BE4EE4B28C),  UL64(0x550C7DC3D5FFB4E2),
    UL64(0x72BE5D74F27B896F),  UL64(0x80DEB1FE3B1696B1),
    UL64(0x9BDC06A725C71235),  UL64(0xC19BF174CF692694),
    UL64(0xE49B69C19EF14AD2),  UL64(0xEFBE4786384F25E3),
    UL64(0x0FC19DC68B8CD5B5),  UL64(0x240CA1CC77AC9C65),
    UL64(0x2DE92C6F592B0275),  UL64(0x4A7484AA6EA6E483),
    UL64(0x5CB0A9DCBD41FBD4),  UL64(0x76F988DA831153B5),
    UL64(0x983E5152EE66DFAB),  UL64(0xA831C66D2DB43210),
    UL64(0xB00327C898FB213F),  UL64(0xBF597FC7BEEF0EE4),
    UL64(0xC6E00BF33DA88FC2),  UL64(0xD5A79147930AA725),
    UL64(0x06CA6351E003826F),  UL64(0x142929670A0E6E70),
    UL64(0x27B70A8546D22FFC),  UL64(0x2E1B21385C26C926),
    UL64(0x4D2C6DFC5AC42AED),  UL64(0x53380D139D95B3DF),
    UL64(0x650A73548BAF63DE),  UL64(0x766A0ABB3C77B2A8),
    UL64(0x81C2C92E47EDAEE6),  UL64(0x92722C851482353B),
    UL64(0xA2BFE8A14CF10364),  UL64(0xA81A664BBC423001),
    UL64(0xC24B8B70D0F89791),  UL64(0xC76C51A30654BE30),
    UL64(0xD192E819D6EF5218),  UL64(0xD69906245565A910),
    UL64(0xF40E35855771202A),  UL64(0x106AA07032BBD1B8),
    UL64(0x19A4C116B8D2D0C8),  UL64(0x1E376C085141AB53),
    UL64(0x2748774CDF8EEB99),  UL64(0x34B0BCB5E19B48A8),
    UL64(0x391C0CB3C5C95A63),  UL64(0x4ED8AA4AE3418ACB),
    UL64(0x5B9CCA4F7763E373),  UL64(0x682E6FF3D6B2B8A3),
    UL64(0x748F82EE5DEFB2FC),  UL64(0x78A5636F43172F60),
    UL64(0x84C87814A1F0AB72),  UL64(0x8CC702081A6439EC),
    UL64(0x90BEFFFA23631E28),  UL64(0xA4506CEBDE82BDE9),
    UL64(0xBEF9A3F7B2C67915),  UL64(0xC67178F2E372532B),
    UL64(0xCA273ECEEA26619C),  UL64(0xD186B8C721C0C207),
    UL64(0xEADA7DD6CDE0EB1E),  UL64(0xF57D4F7FEE6ED178),
    UL64(0x06F067AA72176FBA),  UL64(0x0A637DC5A2C898A6),
    UL64(0x113F9804BEF90DAE),  UL64(0x1B710B35131C471B),
    UL64(0x28DB77F523047D84),  UL64(0x32CAAB7B40C72493),
    UL64(0x3C9EBE0A15C9BEBC),  UL64(0x431D67C49C100D4C),
    UL64(0x4CC5D4BECB3E42B6),  UL64(0x597F299CFC657E2A),
    UL64(0x5FCB6FAB3AD6FAEC),  UL64(0x6C44198C4A475817)
};

/*
 * SHA-512 context setup
 */
void sha4_starts( sha4_ctx *ctx, int is384 )
{
    ctx->total[0] = 0;
    ctx->total[1] = 0;

    if( is384 == 0 )
    {
        /* SHA-512 */
        ctx->state[0] = UL64(0x6A09E667F3BCC908);
        ctx->state[1] = UL64(0xBB67AE8584CAA73B);
        ctx->state[2] = UL64(0x3C6EF372FE94F82B);
        ctx->state[3] = UL64(0xA54FF53A5F1D36F1);
        ctx->state[4] = UL64(0x510E527FADE682D1);
        ctx->state[5] = UL64(0x9B05688C2B3E6C1F);
        ctx->state[6] = UL64(0x1F83D9ABFB41BD6B);
        ctx->state[7] = UL64(0x5BE0CD19137E2179);
    }
    else
    {
        /* SHA-384 */
        ctx->state[0] = UL64(0xCBBB9D5DC1059ED8);
        ctx->state[1] = UL64(0x629A292A367CD507);
        ctx->state[2] = UL64(0x9159015A3070DD17);
        ctx->state[3] = UL64(0x152FECD8F70E5939);
        ctx->state[4] = UL64(0x67332667FFC00B31);
        ctx->state[5] = UL64(0x8EB44A8768581511);
        ctx->state[6] = UL64(0xDB0C2E0D64F98FA7);
        ctx->state[7] = UL64(0x47B5481DBEFA4FA4);
    }

    ctx->is384 = is384;
}

static void sha4_process( sha4_ctx *ctx, const byte data[128] )
{
    int i;
    uint64_t temp1, temp2, W[80];
    uint64_t A, B, C, D, E, F, G, H;

#define  SHR(x,n) (x >> n)
#define ROTR(x,n) (SHR(x,n) | (x << (64 - n)))

#define S0(x) (ROTR(x, 1) ^ ROTR(x, 8) ^  SHR(x, 7))
#define S1(x) (ROTR(x,19) ^ ROTR(x,61) ^  SHR(x, 6))

#define S2(x) (ROTR(x,28) ^ ROTR(x,34) ^ ROTR(x,39))
#define S3(x) (ROTR(x,14) ^ ROTR(x,18) ^ ROTR(x,41))

#define F0(x,y,z) ((x & y) | (z & (x | y)))
#define F1(x,y,z) (z ^ (x & (y ^ z)))

#define P(a,b,c,d,e,f,g,h,x,K)                  \
{                                               \
    temp1 = h + S3(e) + F1(e,f,g) + K + x;      \
    temp2 = S2(a) + F0(a,b,c);                  \
    d += temp1; h = temp1 + temp2;              \
}

    for( i = 0; i < 16; i++ )
    {
        GET_UINT64_BE( W[i], data, i << 3 );
    }

    for( ; i < 80; i++ )
    {
        W[i] = S1(W[i -  2]) + W[i -  7] +
               S0(W[i - 15]) + W[i - 16];
    }

    A = ctx->state[0];
    B = ctx->state[1];
    C = ctx->state[2];
    D = ctx->state[3];
    E = ctx->state[4];
    F = ctx->state[5];
    G = ctx->state[6];
    H = ctx->state[7];
    i = 0;

    do
    {
        P( A, B, C, D, E, F, G, H, W[i], K[i] ); i++;
        P( H, A, B, C, D, E, F, G, W[i], K[i] ); i++;
        P( G, H, A, B, C, D, E, F, W[i], K[i] ); i++;
        P( F, G, H, A, B, C, D, E, W[i], K[i] ); i++;
        P( E, F, G, H, A, B, C, D, W[i], K[i] ); i++;
        P( D, E, F, G, H, A, B, C, W[i], K[i] ); i++;
        P( C, D, E, F, G, H, A, B, W[i], K[i] ); i++;
        P( B, C, D, E, F, G, H, A, W[i], K[i] ); i++;
    }
    while( i < 80 );

    ctx->state[0] += A;
    ctx->state[1] += B;
    ctx->state[2] += C;
    ctx->state[3] += D;
    ctx->state[4] += E;
    ctx->state[5] += F;
    ctx->state[6] += G;
    ctx->state[7] += H;
}

/*
 * SHA-512 process buffer
 */
void sha4_update( sha4_ctx *ctx, const void *_input, ssize_t ilen )
{
    const byte *input = _input;
    int fill;
    uint64_t left;

    if( ilen <= 0 )
        return;

    left = ctx->total[0] & 0x7F;
    fill = (int)( 128 - left );

    ctx->total[0] += ilen;

    if( ctx->total[0] < (uint64_t) ilen )
        ctx->total[1]++;

    if( left && ilen >= fill )
    {
        memcpy( (void *) (ctx->buffer + left),
                (void *) input, fill );
        sha4_process( ctx, ctx->buffer );
        input += fill;
        ilen  -= fill;
        left = 0;
    }

    while( ilen >= 128 )
    {
        sha4_process( ctx, input );
        input += 128;
        ilen  -= 128;
    }

    if( ilen > 0 )
    {
        memcpy( (void *) (ctx->buffer + left),
                (void *) input, ilen );
    }
}

static const byte sha4_padding[128] =
{
 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

/*
 * SHA-512 final digest
 */
void sha4_finish( sha4_ctx *ctx, byte output[64] )
{
    int last, padn;
    uint64_t high, low;
    byte msglen[16];

    high = ( ctx->total[0] >> 61 )
         | ( ctx->total[1] <<  3 );
    low  = ( ctx->total[0] <<  3 );

    PUT_UINT64_BE( high, msglen, 0 );
    PUT_UINT64_BE( low,  msglen, 8 );

    last = (int)( ctx->total[0] & 0x7F );
    padn = ( last < 112 ) ? ( 112 - last ) : ( 240 - last );

    sha4_update( ctx, (byte *) sha4_padding, padn );
    sha4_update( ctx, msglen, 16 );

    PUT_UINT64_BE( ctx->state[0], output,  0 );
    PUT_UINT64_BE( ctx->state[1], output,  8 );
    PUT_UINT64_BE( ctx->state[2], output, 16 );
    PUT_UINT64_BE( ctx->state[3], output, 24 );
    PUT_UINT64_BE( ctx->state[4], output, 32 );
    PUT_UINT64_BE( ctx->state[5], output, 40 );

    if( ctx->is384 == 0 )
    {
        PUT_UINT64_BE( ctx->state[6], output, 48 );
        PUT_UINT64_BE( ctx->state[7], output, 56 );
    }
}

/*
 * output = SHA-512( input buffer )
 */
void sha4( const void *input, ssize_t ilen, byte output[64], int is384 )
{
    sha4_ctx ctx;

    sha4_starts( &ctx, is384 );
    sha4_update( &ctx, input, ilen );
    sha4_finish( &ctx, output );

    memset( &ctx, 0, sizeof( sha4_ctx ) );
}

/*
 * output = SHA-512( file contents )
 */
int sha4_file(const char *path, byte output[64], int is384 )
{
    FILE *f;
    size_t n;
    sha4_ctx ctx;
    byte buf[1024];

    if( ( f = fopen( path, "rb" ) ) == NULL )
        return( 1 );

    sha4_starts( &ctx, is384 );

    while( ( n = fread( buf, 1, sizeof( buf ), f ) ) > 0 )
        sha4_update( &ctx, buf, (int) n );

    sha4_finish( &ctx, output );

    memset( &ctx, 0, sizeof( sha4_ctx ) );

    if( ferror( f ) != 0 )
    {
        fclose( f );
        return( 2 );
    }

    fclose( f );
    return( 0 );
}

/* }}} */
/* {{{ SHA-512 HMAC */

/*
 * SHA-512 HMAC context setup
 */
void sha4_hmac_starts( sha4_ctx *ctx, const void *_key, int keylen, int is384 )
{
    const byte *key = _key;
    int i;
    byte sum[64];

    if( keylen > 128 )
    {
        sha4( key, keylen, sum, is384 );
        keylen = ( is384 ) ? 48 : 64;
        key = sum;
    }

    memset( ctx->ipad, 0x36, 128 );
    memset( ctx->opad, 0x5C, 128 );

    for( i = 0; i < keylen; i++ )
    {
        ctx->ipad[i] = (byte)( ctx->ipad[i] ^ key[i] );
        ctx->opad[i] = (byte)( ctx->opad[i] ^ key[i] );
    }

    sha4_starts( ctx, is384 );
    sha4_update( ctx, ctx->ipad, 128 );

    memset( sum, 0, sizeof( sum ) );
}

/*
 * SHA-512 HMAC process buffer
 */
void sha4_hmac_update( sha4_ctx  *ctx, const void *input, ssize_t ilen )
{
    sha4_update( ctx, input, ilen );
}

/*
 * SHA-512 HMAC final digest
 */
void sha4_hmac_finish( sha4_ctx *ctx, byte output[64] )
{
    int is384, hlen;
    byte tmpbuf[64];

    is384 = ctx->is384;
    hlen = ( is384 == 0 ) ? 64 : 48;

    sha4_finish( ctx, tmpbuf );
    sha4_starts( ctx, is384 );
    sha4_update( ctx, ctx->opad, 128 );
    sha4_update( ctx, tmpbuf, hlen );
    sha4_finish( ctx, output );

    memset( tmpbuf, 0, sizeof( tmpbuf ) );
}

/*
 * output = HMAC-SHA-512( hmac key, input buffer )
 */
void sha4_hmac( const void *key, int keylen,
                const void *input, ssize_t ilen,
                byte output[64], int is384 )
{
    sha4_ctx ctx;

    sha4_hmac_starts( &ctx, key, keylen, is384 );
    sha4_hmac_update( &ctx, input, ilen );
    sha4_hmac_finish( &ctx, output );

    memset( &ctx, 0, sizeof( sha4_ctx ) );
}

/* }}} */
/* {{{ SHA-512 Crypt */

/* Based on Ulrich Drepper's Unix crypt with SHA512, version 0.4 2008-4-3,
 * released by Ulrich Drepper in public domain */

/* Table used for base64 transformation */
static const char sha4_crypt_base64char_g[] =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

/* r:46-57 r:65-90 r:97-122
 * ie: ./0-9A-Za-z, the characters of sha4_crypt_base64char_g
 */
static ctype_desc_t const sha4_crypt_ctype_g = {{
    0x00000000,
    0x03ffc000,
    0x07fffffe,
    0x07fffffe,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

void sha4_crypt(const void *input, size_t ilen, const void *salt,
                size_t slen, uint32_t rounds, sb_t *output)
{
    uint32_t i;
    unsigned char alt_result[64];
    unsigned char tmp_result[64];
    sha4_ctx ctx;
    sha4_ctx alt_ctx;
    SB_1k(buf);
    SB_1k(alt_buf);

    slen = MIN(slen, SHA512_CRYPT_SALT_LEN_MAX);
    rounds = (rounds > 0) ? rounds : SHA512_CRYPT_DEFAULT_ROUNDS;
    rounds = MAX(rounds, SHA512_CRYPT_MIN_ROUNDS);
    rounds = MIN(rounds, SHA512_CRYPT_MAX_ROUNDS);

    sha4_starts(&ctx, false);

    /* Add the input string */
    sha4_update(&ctx, input, ilen);

    /* Add the salt */
    sha4_update(&ctx, salt, slen);

    /* Alternate hash with INPUT-SALT-INPUT */
    sha4_starts(&alt_ctx, false);
    sha4_update(&alt_ctx, input, ilen);
    sha4_update(&alt_ctx, salt, slen);
    sha4_update(&alt_ctx, input, ilen);
    sha4_finish(&alt_ctx, alt_result);

    for (i = ilen; i > 64; i -= 64) {
        sha4_update(&ctx, alt_result, 64);
    }
    sha4_update(&ctx, alt_result, i);

    /* For every 1 in the binary representation of ilen add alt,
     * for every 0 add the input
     */
    for (i = ilen; i > 0; i >>= 1) {
        if ((i & 1) != 0) {
            sha4_update(&ctx, alt_result, 64);
        } else {
            sha4_update(&ctx, input, ilen);
        }
    }

    /* Intermediate result */
    sha4_finish(&ctx, alt_result);

    /* New alternate hash */
    sha4_starts(&alt_ctx, false);

    /* For every character in the input add the entire input */
    for (i = 0; i < ilen; i++) {
        sha4_update(&alt_ctx, input, ilen);
    }

    /* Get temp result */
    sha4_finish(&alt_ctx, tmp_result);

    /* Reserve the full size of buf before we fill it. If buf grows during
     * the fill, the old buffer keeps a copy of the secret. */
    sb_grow(&buf, ilen);
    for (i = ilen; i >= 64; i -= 64) {
        sb_add(&buf, tmp_result, 64);
    }
    sb_add(&buf, tmp_result, i);

    sha4_starts(&alt_ctx, false);

    /* Add the salt 16 + alt_result[0] times */
    for (i = 0; i < 16U + alt_result[0]; i++) {
        sha4_update(&alt_ctx, salt, slen);
    }

    sha4_finish(&alt_ctx, tmp_result);

    for (i = slen; i >= 64; i -= 64) {
        sb_add(&alt_buf, tmp_result, 64);
    }
    sb_add(&alt_buf, tmp_result, i);

    /* The loop */
    for (i = 0; i < rounds; i++) {
        sha4_starts(&ctx, false);

        /* Add input or last result */
        if ((i & 1) != 0) {
            sha4_update(&ctx, buf.data, buf.len);
        } else {
            sha4_update(&ctx, alt_result, 64);
        }

        /* Add salt for numbers not divisible by 3 */
        if (i % 3 != 0) {
            sha4_update(&ctx, alt_buf.data, alt_buf.len);
        }

        /* Add input for numbers not divisible by 7 */
        if (i % 7 != 0) {
            sha4_update(&ctx, buf.data, buf.len);
        }

        /* Add input or last result */
        if ((i & 1) != 0) {
            sha4_update(&ctx, alt_result, 64);
        } else {
            sha4_update(&ctx, buf.data, buf.len);
        }

        /* Create intermediate result */
        sha4_finish(&ctx, alt_result);
    }

    /* Construction of the result. Like sha2_crypt(), always write
     * "rounds=<n>$", even for the default count. */
    sb_reset(output);
    sb_addf(output, SHA512_PREFIX "$");
    sb_addf(output, SHA512_ROUNDS_PREFIX);
    sb_addf(output, "%u$", rounds);
    sb_add(output, salt, slen);
    sb_addf(output, "$");

#define b64_from_24bits(b2_, b1_, b0_, n_)                                  \
    do {                                                                    \
        unsigned int w = ((b2_) << 16) | ((b1_) << 8) | (b0_);              \
        for (int i_ = n_; i_-- > 0; w >>= 6) {                              \
            sb_add(output, &sha4_crypt_base64char_g[w & 0x3f], 1);          \
        }                                                                   \
    } while (0)

    b64_from_24bits(alt_result[0],   alt_result[21],  alt_result[42], 4);
    b64_from_24bits(alt_result[22],  alt_result[43],  alt_result[1],  4);
    b64_from_24bits(alt_result[44],  alt_result[2],   alt_result[23], 4);
    b64_from_24bits(alt_result[3],   alt_result[24],  alt_result[45], 4);
    b64_from_24bits(alt_result[25],  alt_result[46],  alt_result[4],  4);
    b64_from_24bits(alt_result[47],  alt_result[5],   alt_result[26], 4);
    b64_from_24bits(alt_result[6],   alt_result[27],  alt_result[48], 4);
    b64_from_24bits(alt_result[28],  alt_result[49],  alt_result[7],  4);
    b64_from_24bits(alt_result[50],  alt_result[8],   alt_result[29], 4);
    b64_from_24bits(alt_result[9],   alt_result[30],  alt_result[51], 4);
    b64_from_24bits(alt_result[31],  alt_result[52],  alt_result[10], 4);
    b64_from_24bits(alt_result[53],  alt_result[11],  alt_result[32], 4);
    b64_from_24bits(alt_result[12],  alt_result[33],  alt_result[54], 4);
    b64_from_24bits(alt_result[34],  alt_result[55],  alt_result[13], 4);
    b64_from_24bits(alt_result[56],  alt_result[14],  alt_result[35], 4);
    b64_from_24bits(alt_result[15],  alt_result[36],  alt_result[57], 4);
    b64_from_24bits(alt_result[37],  alt_result[58],  alt_result[16], 4);
    b64_from_24bits(alt_result[59],  alt_result[17],  alt_result[38], 4);
    b64_from_24bits(alt_result[18],  alt_result[39],  alt_result[60], 4);
    b64_from_24bits(alt_result[40],  alt_result[61],  alt_result[19], 4);
    b64_from_24bits(alt_result[62],  alt_result[20],  alt_result[41], 4);
    b64_from_24bits(0,               0,               alt_result[63], 2);

#undef b64_from_24bits

    /* These buffers hold data derived from the input, the password.
     * Common Criteria FDP_RIP.2 (residual information protection)
     * requires that their content is made unavailable when their memory
     * is released. */
    p_clear_secret(buf.data, buf.len);
    p_clear_secret(alt_buf.data, alt_buf.len);
    p_clear_secret(&alt_result, 1);
    p_clear_secret(&tmp_result, 1);
    p_clear_secret(&ctx, 1);
    p_clear_secret(&alt_ctx, 1);
}

int sha4_crypt_parse(lstr_t input, int *out_rounds, pstream_t *out_salt,
                     pstream_t *out_hash)
{
    /* Correct format for SHA512-Crypt is
     * $6$rounds=2000$salt$hash, or $6$salt$hash for the default count */

    pstream_t ps = ps_initlstr(&input);
    pstream_t salt;
    pstream_t hash;
    int rounds;

    out_salt = out_salt ?: &salt;
    out_hash = out_hash ?: &hash;
    out_rounds = out_rounds ?: &rounds;

    /* Check prefix */
    RETHROW(ps_skipstr(&ps, SHA512_PREFIX "$"));

    /* Check rounds. glibc and libxcrypt omit them for the default count. */
    if (ps_skipstr(&ps, SHA512_ROUNDS_PREFIX) >= 0) {
        errno = 0;
        *out_rounds = ps_geti(&ps);
        THROW_ERR_IF(errno != 0);
        THROW_ERR_IF(*out_rounds < SHA512_CRYPT_MIN_ROUNDS);
        THROW_ERR_IF(*out_rounds > SHA512_CRYPT_MAX_ROUNDS);
        RETHROW(ps_skipc(&ps, '$'));
    } else {
        *out_rounds = SHA512_CRYPT_DEFAULT_ROUNDS;
    }

    /* Check salt */
    RETHROW(ps_get_ps_chr_and_skip(&ps, '$', out_salt));
    THROW_ERR_IF(ps_done(out_salt));
    THROW_ERR_IF(ps_len(out_salt) > SHA512_CRYPT_SALT_LEN_MAX);

    /* Check hash-part */
    THROW_ERR_IF(ps_len(&ps) != SHA512_CRYPT_DIGEST_SIZE);
    *out_hash = ps;
    ps_skip_span(&ps, &sha4_crypt_ctype_g);
    THROW_ERR_IF(!ps_done(&ps));

    return 0;
}

/* }}} */
