/***************************************************************************/
/*                                                                         */
/* Copyright 2026 INTERSEC SA                                              */
/*                                                                         */
/* Licensed under the Apache License, Version 2.0 (the "License");         */
/* you may not use this file except in compliance with the License.        */
/* You may obtain a copy of the License at                                 */
/*                                                                         */
/*     http://www.apache.org/licenses/LICENSE-2.0                          */
/*                                                                         */
/* Unless required by applicable law or agreed to in writing, software     */
/* distributed under the License is distributed on an "AS IS" BASIS,       */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*/
/* See the License for the specific language governing permissions and     */
/* limitations under the License.                                          */
/*                                                                         */
/***************************************************************************/

/* LCOV_EXCL_START */

#include <lib-common/hash.h>
#include <lib-common/unix.h>
#include <lib-common/z.h>

/* {{{ hash */

static int z_test_murmur_hash3_x64_128(const lstr_t str)
{
    murmur_hash3_x64_128_ctx_t ctx;
    byte hash1[16];
    byte hash2[16];
    lstr_t hash1_str = LSTR_DATA(hash1, sizeof(hash1));
    lstr_t hash2_str = LSTR_DATA(hash2, sizeof(hash2));
    const uint32_t seed = rand32();

    murmur_hash3_x64_128(str.s, str.len, seed, hash1);

    /* Try all combination of splits so we have a maximum code
     * coverage when handling the “tail” block.
     */
    for (int i = 0; i < str.len; i++) {
        p_clear(&hash2, 1);
        murmur_hash3_x64_128_starts(&ctx, seed);

        murmur_hash3_x64_128_update(&ctx, str.s, i);
        murmur_hash3_x64_128_update(&ctx, str.s + i, str.len - i);

        murmur_hash3_x64_128_finish(&ctx, hash2);

        Z_ASSERT_DATAEQUAL(hash1_str, hash2_str);
    }

    Z_HELPER_END;
}

/* The MurmurHash3 functions with the signature of SMHasher. The 32-bit
 * hash is written in the CPU order, like the 128-bit ones. */
typedef void(z_murmur_hash3_f)(
    const void *key, size_t len, uint32_t seed, byte *out
);

static void
z_murmur_hash3_x86_32(const void *key, size_t len, uint32_t seed, byte *out)
{
    put_unaligned_cpu32(out, murmur_hash3_x86_32(key, len, seed));
}

/* Feed the key one byte at a time: the calls fill the pending tail, and
 * every fourth call completes it. */
static void z_murmur_hash3_x86_32_by_byte(
    const void *key, size_t len, uint32_t seed, byte *out
)
{
    murmur_hash3_x86_32_ctx ctx;

    murmur_hash3_x86_32_starts(&ctx, seed);
    for (size_t i = 0; i < len; i++) {
        murmur_hash3_x86_32_update(&ctx, (const byte *)key + i, 1);
    }
    murmur_hash3_x86_32_finish(&ctx, out);
}

static void
z_murmur_hash3_x64_128(const void *key, size_t len, uint32_t seed, byte *out)
{
    murmur_hash3_x64_128(key, len, seed, out);
}

static void z_murmur_hash3_x64_128_by_byte(
    const void *key, size_t len, uint32_t seed, byte *out
)
{
    murmur_hash3_x64_128_ctx_t ctx;

    murmur_hash3_x64_128_starts(&ctx, seed);
    for (size_t i = 0; i < len; i++) {
        murmur_hash3_x64_128_update(&ctx, (const byte *)key + i, 1);
    }
    murmur_hash3_x64_128_finish(&ctx, out);
}

/** Compute the verification value of SMHasher for a MurmurHash3 function.
 *
 * SMHasher hashes the keys {}, {0}, {0, 1}, ..., {0, 1, ..., 254}, each one
 * with the seed 256 minus its length. Then it hashes the concatenation of the
 * 256 hashes with the seed 0. The verification value is the first four bytes
 * of this hash, read as a little-endian integer. The reference implementation
 * gives this value, and the keys cross every length of the tail.
 */
static uint32_t z_murmur_hash3_verification(z_murmur_hash3_f *hash, int size)
{
    byte key[256];
    byte hashes[256 * 16];
    byte final[16];

    assert(size <= 16);
    for (int i = 0; i < 256; i++) {
        key[i] = i;
        (*hash)(key, i, 256 - i, &hashes[i * size]);
    }
    (*hash)(hashes, 256 * size, 0, final);

    return get_unaligned_le32(final);
}

Z_GROUP_EXPORT(hash) {
    Z_TEST(jenkins) {
        lstr_t s = LSTR("hakunamatata");
        lstr_t s_upper = LSTR("HAKUNAMATATA");

        Z_ASSERT_EQ(jenkins_hash(s.s, -1), 0xb536a6ee);
        Z_ASSERT_EQ(jenkins_hash(s.s, s.len), 0xb536a6ee);

        Z_ASSERT_EQ(jenkins_hash_ascii_lower(s.s, s.len), 0xb536a6ee);
        Z_ASSERT_EQ(
            jenkins_hash_ascii_lower(s_upper.s, s_upper.len), 0xb536a6ee
        );
        Z_ASSERT_EQ(jenkins_hash_ascii_lower(s_upper.s, -1), 0xb536a6ee);
    } Z_TEST_END;

    Z_TEST(murmur_hash3_x86_32) {
        lstr_t s = LSTR(
            "Est-ce que vous voulez etre ma femme ? "
            "Et apres on boira un cafe."
        );

        /* XXX murmur_hash3_x86_32 is aligned on 32bits words, avoid using a
         * string that fits on 32bits words so the test is complete.
         */
        assert(s.len % 4);

        Z_ASSERT_EQ(murmur_hash3_x86_32(s.s, s.len, 0xdeadc0de), 0x7455ebb5u);
    } Z_TEST_END;

    Z_TEST(murmur_hash3_x86_32_update) {
        lstr_t s;
        byte hash[4];
        murmur_hash3_x86_32_ctx ctx;

        murmur_hash3_x86_32_starts(&ctx, 0xdeadc0de);
        s = LSTR("Est-ce que vous voulez etre ma femme ? ");
        assert(s.len % 4);
        murmur_hash3_x86_32_update(&ctx, s.s, s.len);
        s = LSTR("Et apres on boira un cafe.");
        murmur_hash3_x86_32_update(&ctx, s.s, s.len);
        murmur_hash3_x86_32_finish(&ctx, hash);

        Z_ASSERT_EQ(get_unaligned_cpu32(hash), 0x7455ebb5u);
    } Z_TEST_END;

    Z_TEST(murmur_hash3_x64_128) {
        t_scope;
        const char *str = "Lorem ipsum dolor sit amet, "
                          "consectetur adipiscing elit. "
                          "Cras placerat lorem nec nulla aenean.";

        /* Skip [0, 15] characters to cover all the cases in the part where
         * we hash the tail. */
#define TEST(str, skip, res)                                                 \
    do {                                                                     \
        byte hash[16];                                                       \
        pstream_t ps = ps_initstr(str);                                      \
                                                                             \
        p_clear(&hash, 1);                                                   \
        __ps_skip(&ps, skip);                                                \
        murmur_hash3_x64_128(ps.s, ps_len(&ps), 0xdeadc0de, hash);           \
        Z_ASSERT_DATAEQUAL(                                                  \
            LSTR_DATA_V(hash, sizeof(hash)),                                 \
            t_lstr_human_hexdecode(LSTR(res))                                \
        );                                                                   \
    } while (0)

        TEST(str, 0, "ab 69 11 9b 82 a7 2e 91 7a 87 af 83 e2 18 45 02");
        TEST(str, 1, "e4 06 11 c5 c8 a3 18 8f 74 a0 09 a7 5f ca 02 ce");
        TEST(str, 2, "57 76 c8 20 ef 86 ce a4 87 fe d5 ba c7 e2 3b 61");
        TEST(str, 3, "13 e8 a6 a4 f0 e8 87 86 c8 81 af 7d 6e c8 1c 25");
        TEST(str, 4, "10 9b 64 72 b2 4f 82 6b 32 45 b2 9e ee 94 06 a5");
        TEST(str, 5, "c6 b3 83 d6 b5 d4 f6 83 17 3d 9d 92 5a 9e 73 a4");
        TEST(str, 6, "62 f3 80 89 35 8a 95 f5 b8 bb c1 2c a2 57 44 d7");
        TEST(str, 7, "f7 3b 24 66 fc 9b c7 ec ad 20 7e 35 23 d9 69 49");
        TEST(str, 8, "09 05 6a 71 e0 8a b1 c0 2a ff fc e2 73 c1 f3 c2");
        TEST(str, 9, "bc eb e5 ef 71 04 a2 c3 e7 9a c1 33 ff 33 ab 37");
        TEST(str, 10, "d7 79 cf 75 7a b9 d2 e5 99 db b7 af 3b d7 9d 5d");
        TEST(str, 11, "41 45 19 5c f1 4c 44 94 20 c8 66 bc e3 b9 f7 d8");
        TEST(str, 12, "c0 69 07 1f 44 c2 b5 47 8d 4b 5a ed 4b e3 0b dc");
        TEST(str, 13, "0d d9 18 bb 37 07 1d 41 37 f2 d4 7d 86 77 39 08");
        TEST(str, 14, "75 05 9d 6b 5e 08 18 59 e4 b5 bb b5 a4 78 c6 63");
        TEST(str, 15, "b7 89 a9 f2 95 b0 d7 44 f4 d1 04 16 dc 02 d3 93");

#undef TEST
    } Z_TEST_END;

    Z_TEST(murmur_hash3_x64_128_update) {
#define TEST(str) Z_HELPER_RUN(z_test_murmur_hash3_x64_128(LSTR(str)))

        /* Test a string smaller than a 64 bits. */
        TEST("short");

        /* Test a string larger than a 64 bits, but less than 2x64; */
        TEST("medium string");

        /* Test a string exceeding 128 bits. */
        TEST("A bigger string that fills more than one block");

        /* Test a string filling a few blocks. */
        TEST(
            "Lorem ipsum dolor sit amet, consectetur adipiscing elit. "
            "Cras placerat lorem nec nulla aenean."
        );

        /* Test a string that fills two blocks exactly: the first update
         * leaves a tail that the second one completes. */
        TEST("0123456789abcdef0123456789abcdef");

#undef TEST
    } Z_TEST_END;

    Z_TEST(murmur_hash3_smhasher, "verification values of SMHasher") {
        Z_ASSERT_EQ(
            z_murmur_hash3_verification(&z_murmur_hash3_x86_32, 4),
            0xb0f57ee3u
        );
        Z_ASSERT_EQ(
            z_murmur_hash3_verification(&z_murmur_hash3_x86_32_by_byte, 4),
            0xb0f57ee3u
        );
        Z_ASSERT_EQ(
            z_murmur_hash3_verification(&z_murmur_hash3_x64_128, 16),
            0x6384ba69u
        );
        Z_ASSERT_EQ(
            z_murmur_hash3_verification(&z_murmur_hash3_x64_128_by_byte, 16),
            0x6384ba69u
        );
    } Z_TEST_END;

    Z_TEST(jenkins_empty) {
        jenkins_ctx ctx;
        byte hash[4];

        /* An update with no data does not change the hash. */
        jenkins_starts(&ctx);
        jenkins_update(&ctx, "hakuna", 6);
        jenkins_update(&ctx, "", 0);
        jenkins_update_ascii_lower(&ctx, "", 0);
        jenkins_update(&ctx, "matata", 6);
        jenkins_finish(&ctx, hash);
        Z_ASSERT_EQ(get_unaligned_cpu32(hash), 0xb536a6eeu);

        Z_ASSERT_EQ(jenkins_hash("", 0), 0u);
    } Z_TEST_END;

    Z_TEST(hsieh) {
        /* The values of the reference SuperFastHash of Paul Hsieh, for every
         * length of the tail. The input is ASCII: the reference reads the
         * bytes of the tail as signed, hsieh_hash() as unsigned. */
        static const uint32_t prefix_hashes[] = {
            0x00000000, 0x48543605, 0x3beb028b, 0x80cfdef3, 0x626a961c,
            0xfe8216f9, 0x471ada79, 0x6f466d68, 0xf4caa9ee,
        };
        const char *s = "hakunamatata";

        for (int len = 0; len < countof(prefix_hashes); len++) {
            Z_ASSERT_EQ(
                hsieh_hash(s, len), prefix_hashes[len], "length %d", len
            );
        }
        Z_ASSERT_EQ(hsieh_hash(s, -1), 0x8a5ff5c2u);
        Z_ASSERT_EQ(hsieh_hash_64(s, -1), 0x8a5ff5c2u);
    } Z_TEST_END;

    Z_TEST(mem_hash32) {
        const char *s = "hakunamatata";

        /* A negative length hashes up to the NUL byte. */
        Z_ASSERT_EQ(mem_hash32(s, -1), mem_hash32(s, strlen(s)));
    } Z_TEST_END;

    Z_TEST(hashers_64) {
        const byte data[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
        byte murmur[16];

        /* identity_hash_64() reads the first eight bytes of the data, in
         * the CPU order, and pads shorter data with zeros. */
        Z_ASSERT_EQ(identity_hash_64(data, 9), get_unaligned_cpu64(data));
        Z_ASSERT_EQ(identity_hash_64(data, 8), get_unaligned_cpu64(data));
        Z_ASSERT_EQ(identity_hash_64(data, 2), get_unaligned_cpu16(data));
        Z_ASSERT_EQ(identity_hash_64(data, 0), 0u);

        /* murmur3_128_hash_64() folds the two halves of the 128-bit hash
         * with the seed 0. */
        murmur_hash3_x64_128(data, sizeof(data), 0, murmur);
        Z_ASSERT_EQ(
            murmur3_128_hash_64(data, sizeof(data)),
            get_unaligned_cpu64(murmur) ^ get_unaligned_cpu64(murmur + 8)
        );

        Z_ASSERT_EQ(
            crc64_hash_64(data, sizeof(data)), icrc64(0, data, sizeof(data))
        );
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ crc64 */

/* A fixed buffer, longer than the 64 bytes threshold of icrc64(). */
static uint8_t const crc64_test_buf[128] = {
    0x87, 0x15, 0x48, 0x81, 0x70, 0x29, 0x89, 0xc5, 0xd3, 0x3a, 0x69, 0x4e,
    0xfc, 0x35, 0x8c, 0xf6, 0xcd, 0xee, 0xe7, 0x40, 0x2d, 0xea, 0x29, 0xcf,
    0xf7, 0xf4, 0xac, 0xc1, 0xea, 0x4c, 0x0f, 0xf8, 0xc0, 0xcb, 0x97, 0x98,
    0x84, 0xcf, 0xe5, 0x7a, 0x68, 0xd7, 0x77, 0x44, 0x2c, 0x1c, 0x34, 0x28,
    0x68, 0x14, 0x96, 0xbe, 0x2d, 0x6f, 0x86, 0xc9, 0x78, 0xbe, 0x23, 0x6a,
    0xfd, 0xaf, 0xbd, 0x0e, 0x90, 0x6a, 0x74, 0x94, 0x21, 0x86, 0xe5, 0x95,
    0xa2, 0x7e, 0xec, 0x91, 0x7a, 0x8e, 0x96, 0x16, 0xce, 0xc2, 0x3d, 0x96,
    0x6b, 0x4d, 0xe6, 0x4e, 0x28, 0xec, 0x1e, 0x09, 0x70, 0x84, 0x4c, 0xfe,
    0xc4, 0xa0, 0x53, 0xc9, 0xc9, 0x0e, 0x32, 0xdd, 0x51, 0x9c, 0x3f, 0x48,
    0x4f, 0x02, 0x47, 0x8c, 0x8b, 0xc7, 0x99, 0x80, 0x47, 0x15, 0xc8, 0xc7,
    0x8d, 0xb0, 0x10, 0xce, 0xdf, 0x66, 0xcc, 0xf6,
};

/** Compute the CRC64 of the reflected ECMA-182 polynomial
 * 0xc96c5795d7870f42, one bit at a time.
 *
 * This is the definition of the CRC-64/XZ that the table computes.
 */
static uint64_t z_crc64_bitwise(uint64_t crc, const uint8_t *buf, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xc96c5795d7870f42ull & -(crc & 1));
        }
    }
    return ~crc;
}

Z_GROUP_EXPORT(crc64) {
    Z_TEST(check_value) {
        /* The check value of CRC-64/XZ, the CRC of "123456789". */
        Z_ASSERT_EQ(0x995dc9bbdf1939faull, icrc64(0, "123456789", 9));
        Z_ASSERT_EQ(0ull, icrc64(0, "", 0));
    } Z_TEST_END;

    Z_TEST(bitwise) {
        /* Every length at every alignment. Below 64 bytes, icrc64() reads
         * one byte at a time. From 64 bytes, it reads the head one byte at a
         * time until it is aligned, then four bytes at a time, then the
         * tail one byte at a time. */
        for (size_t off = 0; off < 8; off++) {
            for (size_t len = 0; off + len <= countof(crc64_test_buf); len++)
            {
                const uint8_t *buf = crc64_test_buf + off;

                Z_ASSERT_EQ(
                    z_crc64_bitwise(0, buf, len), icrc64(0, buf, len),
                    "offset %zu, length %zu", off, len
                );
            }
        }
    } Z_TEST_END;

    Z_TEST(chained) {
        /* Two calls on the two halves give the CRC of the whole buffer. */
        size_t len = countof(crc64_test_buf);
        uint64_t whole = icrc64(0, crc64_test_buf, len);

        for (size_t cut = 0; cut <= len; cut++) {
            uint64_t crc = icrc64(0, crc64_test_buf, cut);

            crc = icrc64(crc, crc64_test_buf + cut, len - cut);
            Z_ASSERT_EQ(whole, crc, "cut at %zu", cut);
        }
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ sha1 */

/*
 * FIPS-180-1 test vectors
 */
static byte sha1_test_buf[3][57] = {
    {"abc"},
    {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"},
    {""}
};

static const int sha1_test_buflen[3] = {3, 56, 1000};

static const byte sha1_test_sum[3][20] = {
    {0xA9, 0x99, 0x3E, 0x36, 0x47, 0x06, 0x81, 0x6A, 0xBA, 0x3E,
     0x25, 0x71, 0x78, 0x50, 0xC2, 0x6C, 0x9C, 0xD0, 0xD8, 0x9D},
    {0x84, 0x98, 0x3E, 0x44, 0x1C, 0x3B, 0xD2, 0x6E, 0xBA, 0xAE,
     0x4A, 0xA1, 0xF9, 0x51, 0x29, 0xE5, 0xE5, 0x46, 0x70, 0xF1},
    {0x34, 0xAA, 0x97, 0x3C, 0xD4, 0xC4, 0xDA, 0xA4, 0xF6, 0x1E,
     0xEB, 0x2B, 0xDB, 0xAD, 0x27, 0x31, 0x65, 0x34, 0x01, 0x6F}
};

/*
 * RFC 2202 test vectors
 */
static byte sha1_hmac_test_key[7][26] = {
    {("\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B"
      "\x0B\x0B\x0B\x0B")},
    {"Jefe"},
    {("\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA"
      "\xAA\xAA\xAA\xAA")},
    {("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A\x0B\x0C\x0D\x0E\x0F\x10"
      "\x11\x12\x13\x14\x15\x16\x17\x18\x19")},
    {("\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C"
      "\x0C\x0C\x0C\x0C")},
    {""}, /* 0xAA 80 times */
    {""}
};

static const int sha1_hmac_test_keylen[7] = {20, 4, 20, 25, 20, 80, 80};

static byte sha1_hmac_test_buf[7][74] = {
    {"Hi There"},
    {"what do ya want for nothing?"},
    {("\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD")},
    {("\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD")},
    {"Test With Truncation"},
    {"Test Using Larger Than Block-Size Key - Hash Key First"},
    {("Test Using Larger Than Block-Size Key and Larger"
      " Than One Block-Size Data")}
};

static const int sha1_hmac_test_buflen[7] = {8, 28, 50, 50, 20, 54, 73};

static const byte sha1_hmac_test_sum[7][20] = {
    {0xB6, 0x17, 0x31, 0x86, 0x55, 0x05, 0x72, 0x64, 0xE2, 0x8B,
     0xC0, 0xB6, 0xFB, 0x37, 0x8C, 0x8E, 0xF1, 0x46, 0xBE, 0x00},
    {0xEF, 0xFC, 0xDF, 0x6A, 0xE5, 0xEB, 0x2F, 0xA2, 0xD2, 0x74,
     0x16, 0xD5, 0xF1, 0x84, 0xDF, 0x9C, 0x25, 0x9A, 0x7C, 0x79},
    {0x12, 0x5D, 0x73, 0x42, 0xB9, 0xAC, 0x11, 0xCD, 0x91, 0xA3,
     0x9A, 0xF4, 0x8A, 0xA1, 0x7B, 0x4F, 0x63, 0xF1, 0x75, 0xD3},
    {0x4C, 0x90, 0x07, 0xF4, 0x02, 0x62, 0x50, 0xC6, 0xBC, 0x84,
     0x14, 0xF9, 0xBF, 0x50, 0xC8, 0x6C, 0x2D, 0x72, 0x35, 0xDA},
    {0x4C, 0x1A, 0x03, 0x42, 0x4B, 0x55, 0xE0, 0x7F, 0xE7, 0xF2, 0x7B, 0xE1},
    {0xAA, 0x4A, 0xE5, 0xE1, 0x52, 0x72, 0xD0, 0x0E, 0x95, 0x70,
     0x56, 0x37, 0xCE, 0x8A, 0x3B, 0x55, 0xED, 0x40, 0x21, 0x12},
    {0xE8, 0xE9, 0x9D, 0x0F, 0x45, 0x23, 0x7D, 0x78, 0x6D, 0x6B,
     0xBA, 0xA7, 0x96, 0x5C, 0x78, 0x08, 0xBB, 0xFF, 0x1A, 0x91}
};

Z_GROUP_EXPORT(sha1) {
    Z_TEST(hash) {
        byte buf[1024];
        byte sha1sum[20];
        sha1_ctx ctx;

        for (int i = 0; i < 3; i++) {
            sha1_starts(&ctx);
            if (i == 2) {
                memset(buf, 'a', 1000);
                for (int j = 0; j < 1000; j++) {
                    sha1_update(&ctx, buf, 1000);
                }
            } else {
                sha1_update(&ctx, sha1_test_buf[i], sha1_test_buflen[i]);
            }
            sha1_finish(&ctx, sha1sum);

            Z_ASSERT_EQUAL(sha1sum, 20, sha1_test_sum[i], 20);
        }
    } Z_TEST_END;

    Z_TEST(hmac) {
        byte buf[1024];
        byte sha1sum[20];
        sha1_ctx ctx;

        for (int i = 0; i < 7; i++) {
            if (i == 5 || i == 6) {
                memset(buf, '\xAA', 80);
                sha1_hmac_starts(&ctx, buf, 80);
            } else {
                sha1_hmac_starts(
                    &ctx, sha1_hmac_test_key[i], sha1_hmac_test_keylen[i]
                );
            }
            sha1_hmac_update(
                &ctx, sha1_hmac_test_buf[i], sha1_hmac_test_buflen[i]
            );
            sha1_hmac_finish(&ctx, sha1sum);

            if (i == 4) {
                Z_ASSERT_EQUAL(sha1sum, 12, sha1_hmac_test_sum[i], 12);
            } else {
                Z_ASSERT_EQUAL(sha1sum, 20, sha1_hmac_test_sum[i], 20);
            }
        }
    } Z_TEST_END;

    Z_TEST(variants, "hexadecimal, one-shot, 64-bit and file variants") {
        t_scope;
        const char *abc_hex = "a9993e364706816aba3e25717850c26c9cd0d89d";
        char *path = t_fmt("%*pM/abc", LSTR_FMT_ARG(z_tmpdir_g));
        char *missing = t_fmt("%*pM/missing", LSTR_FMT_ARG(z_tmpdir_g));
        sha1_ctx ctx;
        byte sum[SHA1_DIGEST_SIZE];
        char hex[SHA1_HEX_DIGEST_SIZE];

        /* An update with no data does not change the digest. */
        sha1_starts(&ctx);
        sha1_update(&ctx, "ab", 2);
        sha1_update(&ctx, "", 0);
        sha1_update(&ctx, "c", 1);
        sha1_finish_hex(&ctx, hex);
        Z_ASSERT_STREQUAL(hex, abc_hex);

        sha1_hex("abc", 3, hex);
        Z_ASSERT_STREQUAL(hex, abc_hex);

        sha1("abc", 3, sum);
        Z_ASSERT_EQUAL(sum, 20, sha1_test_sum[0], 20);
        Z_ASSERT_EQ(
            sha1_hash_64("abc", 3),
            get_unaligned_cpu64(sum) ^ get_unaligned_cpu64(sum + 8)
        );

        sha1_hmac(
            sha1_hmac_test_key[1], sha1_hmac_test_keylen[1],
            sha1_hmac_test_buf[1], sha1_hmac_test_buflen[1], sum
        );
        Z_ASSERT_EQUAL(sum, 20, sha1_hmac_test_sum[1], 20);

        Z_ASSERT_N(xwrite_file(path, "abc", 3));
        Z_ASSERT_ZERO(sha1_file(path, sum));
        Z_ASSERT_EQUAL(sum, 20, sha1_test_sum[0], 20);
        Z_ASSERT_EQ(sha1_file(missing, sum), 1, "missing file");
        Z_ASSERT_EQ(
            sha1_file(t_fmt("%*pM", LSTR_FMT_ARG(z_tmpdir_g)), sum), 2,
            "read error on a directory"
        );
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ sha2 */

/*
 * FIPS-180-2 test vectors
 */
static byte sha2_test_buf[3][57] = {
    {"abc"},
    {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"},
    {""}
};

static const int sha2_test_buflen[3] = {3, 56, 1000};

static const byte sha2_test_sum[6][32] = {
    /*
     * SHA-224 test vectors
     */
    {0x23, 0x09, 0x7D, 0x22, 0x34, 0x05, 0xD8, 0x22, 0x86, 0x42,
     0xA4, 0x77, 0xBD, 0xA2, 0x55, 0xB3, 0x2A, 0xAD, 0xBC, 0xE4,
     0xBD, 0xA0, 0xB3, 0xF7, 0xE3, 0x6C, 0x9D, 0xA7},
    {0x75, 0x38, 0x8B, 0x16, 0x51, 0x27, 0x76, 0xCC, 0x5D, 0xBA,
     0x5D, 0xA1, 0xFD, 0x89, 0x01, 0x50, 0xB0, 0xC6, 0x45, 0x5C,
     0xB4, 0xF5, 0x8B, 0x19, 0x52, 0x52, 0x25, 0x25},
    {0x20, 0x79, 0x46, 0x55, 0x98, 0x0C, 0x91, 0xD8, 0xBB, 0xB4,
     0xC1, 0xEA, 0x97, 0x61, 0x8A, 0x4B, 0xF0, 0x3F, 0x42, 0x58,
     0x19, 0x48, 0xB2, 0xEE, 0x4E, 0xE7, 0xAD, 0x67},

    /*
     * SHA-256 test vectors
     */
    {0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA, 0x41, 0x41, 0x40,
     0xDE, 0x5D, 0xAE, 0x22, 0x23, 0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17,
     0x7A, 0x9C, 0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD},
    {0x24, 0x8D, 0x6A, 0x61, 0xD2, 0x06, 0x38, 0xB8, 0xE5, 0xC0, 0x26,
     0x93, 0x0C, 0x3E, 0x60, 0x39, 0xA3, 0x3C, 0xE4, 0x59, 0x64, 0xFF,
     0x21, 0x67, 0xF6, 0xEC, 0xED, 0xD4, 0x19, 0xDB, 0x06, 0xC1},
    {0xCD, 0xC7, 0x6E, 0x5C, 0x99, 0x14, 0xFB, 0x92, 0x81, 0xA1, 0xC7,
     0xE2, 0x84, 0xD7, 0x3E, 0x67, 0xF1, 0x80, 0x9A, 0x48, 0xA4, 0x97,
     0x20, 0x0E, 0x04, 0x6D, 0x39, 0xCC, 0xC7, 0x11, 0x2C, 0xD0}
};

/*
 * RFC 4231 test vectors
 */
static byte sha2_hmac_test_key[7][26] = {
    {"\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B"
     "\x0B\x0B\x0B\x0B"},
    {"Jefe"},
    {"\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA"
     "\xAA\xAA\xAA\xAA"},
    {"\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A\x0B\x0C\x0D\x0E\x0F\x10"
     "\x11\x12\x13\x14\x15\x16\x17\x18\x19"},
    {"\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C"
     "\x0C\x0C\x0C\x0C"},
    {""}, /* 0xAA 131 times */
    {""}
};

static const int sha2_hmac_test_keylen[7] = {20, 4, 20, 25, 20, 131, 131};

static byte sha2_hmac_test_buf[7][153] = {
    {"Hi There"},
    {"what do ya want for nothing?"},
    {"\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
     "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
     "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
     "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
     "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"},
    {"\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
     "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
     "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
     "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
     "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"},
    {"Test With Truncation"},
    {"Test Using Larger Than Block-Size Key - Hash Key First"},
    {"This is a test using a larger than block-size key "
     "and a larger than block-size data. The key needs to "
     "be hashed before being used by the HMAC algorithm."}
};

static const int sha2_hmac_test_buflen[7] = {8, 28, 50, 50, 20, 54, 152};

static const byte sha2_hmac_test_sum[14][32] = {
    /*
     * HMAC-SHA-224 test vectors
     */
    {0x89, 0x6F, 0xB1, 0x12, 0x8A, 0xBB, 0xDF, 0x19, 0x68, 0x32,
     0x10, 0x7C, 0xD4, 0x9D, 0xF3, 0x3F, 0x47, 0xB4, 0xB1, 0x16,
     0x99, 0x12, 0xBA, 0x4F, 0x53, 0x68, 0x4B, 0x22},
    {0xA3, 0x0E, 0x01, 0x09, 0x8B, 0xC6, 0xDB, 0xBF, 0x45, 0x69,
     0x0F, 0x3A, 0x7E, 0x9E, 0x6D, 0x0F, 0x8B, 0xBE, 0xA2, 0xA3,
     0x9E, 0x61, 0x48, 0x00, 0x8F, 0xD0, 0x5E, 0x44},
    {0x7F, 0xB3, 0xCB, 0x35, 0x88, 0xC6, 0xC1, 0xF6, 0xFF, 0xA9,
     0x69, 0x4D, 0x7D, 0x6A, 0xD2, 0x64, 0x93, 0x65, 0xB0, 0xC1,
     0xF6, 0x5D, 0x69, 0xD1, 0xEC, 0x83, 0x33, 0xEA},
    {0x6C, 0x11, 0x50, 0x68, 0x74, 0x01, 0x3C, 0xAC, 0x6A, 0x2A,
     0xBC, 0x1B, 0xB3, 0x82, 0x62, 0x7C, 0xEC, 0x6A, 0x90, 0xD8,
     0x6E, 0xFC, 0x01, 0x2D, 0xE7, 0xAF, 0xEC, 0x5A},
    {0x0E, 0x2A, 0xEA, 0x68, 0xA9, 0x0C, 0x8D, 0x37, 0xC9, 0x88, 0xBC, 0xDB,
     0x9F, 0xCA, 0x6F, 0xA8},
    {0x95, 0xE9, 0xA0, 0xDB, 0x96, 0x20, 0x95, 0xAD, 0xAE, 0xBE,
     0x9B, 0x2D, 0x6F, 0x0D, 0xBC, 0xE2, 0xD4, 0x99, 0xF1, 0x12,
     0xF2, 0xD2, 0xB7, 0x27, 0x3F, 0xA6, 0x87, 0x0E},
    {0x3A, 0x85, 0x41, 0x66, 0xAC, 0x5D, 0x9F, 0x02, 0x3F, 0x54,
     0xD5, 0x17, 0xD0, 0xB3, 0x9D, 0xBD, 0x94, 0x67, 0x70, 0xDB,
     0x9C, 0x2B, 0x95, 0xC9, 0xF6, 0xF5, 0x65, 0xD1},

    /*
     * HMAC-SHA-256 test vectors
     */
    {0xB0, 0x34, 0x4C, 0x61, 0xD8, 0xDB, 0x38, 0x53, 0x5C, 0xA8, 0xAF,
     0xCE, 0xAF, 0x0B, 0xF1, 0x2B, 0x88, 0x1D, 0xC2, 0x00, 0xC9, 0x83,
     0x3D, 0xA7, 0x26, 0xE9, 0x37, 0x6C, 0x2E, 0x32, 0xCF, 0xF7},
    {0x5B, 0xDC, 0xC1, 0x46, 0xBF, 0x60, 0x75, 0x4E, 0x6A, 0x04, 0x24,
     0x26, 0x08, 0x95, 0x75, 0xC7, 0x5A, 0x00, 0x3F, 0x08, 0x9D, 0x27,
     0x39, 0x83, 0x9D, 0xEC, 0x58, 0xB9, 0x64, 0xEC, 0x38, 0x43},
    {0x77, 0x3E, 0xA9, 0x1E, 0x36, 0x80, 0x0E, 0x46, 0x85, 0x4D, 0xB8,
     0xEB, 0xD0, 0x91, 0x81, 0xA7, 0x29, 0x59, 0x09, 0x8B, 0x3E, 0xF8,
     0xC1, 0x22, 0xD9, 0x63, 0x55, 0x14, 0xCE, 0xD5, 0x65, 0xFE},
    {0x82, 0x55, 0x8A, 0x38, 0x9A, 0x44, 0x3C, 0x0E, 0xA4, 0xCC, 0x81,
     0x98, 0x99, 0xF2, 0x08, 0x3A, 0x85, 0xF0, 0xFA, 0xA3, 0xE5, 0x78,
     0xF8, 0x07, 0x7A, 0x2E, 0x3F, 0xF4, 0x67, 0x29, 0x66, 0x5B},
    {0xA3, 0xB6, 0x16, 0x74, 0x73, 0x10, 0x0E, 0xE0, 0x6E, 0x0C, 0x79, 0x6C,
     0x29, 0x55, 0x55, 0x2B},
    {0x60, 0xE4, 0x31, 0x59, 0x1E, 0xE0, 0xB6, 0x7F, 0x0D, 0x8A, 0x26,
     0xAA, 0xCB, 0xF5, 0xB7, 0x7F, 0x8E, 0x0B, 0xC6, 0x21, 0x37, 0x28,
     0xC5, 0x14, 0x05, 0x46, 0x04, 0x0F, 0x0E, 0xE3, 0x7F, 0x54},
    {0x9B, 0x09, 0xFF, 0xA7, 0x1B, 0x94, 0x2F, 0xCB, 0x27, 0x63, 0x5F,
     0xBC, 0xD5, 0xB0, 0xE9, 0x44, 0xBF, 0xDC, 0x63, 0x64, 0x4F, 0x07,
     0x13, 0x93, 0x8A, 0x7F, 0x51, 0x53, 0x5C, 0x3A, 0x35, 0xE2}
};

Z_GROUP_EXPORT(sha2) {
    Z_TEST(hash) {
        byte buf[1024];
        byte sha2sum[32];
        sha2_ctx ctx;
        int len;

        for (int i = 0; i < 6; i++) {
            int j = i % 3;
            int k = i < 3;

            sha2_starts(&ctx, k);

            if (j == 2) {
                memset(buf, 'a', 1000);
                for (int l = 0; l < 1000; l++) {
                    sha2_update(&ctx, buf, 1000);
                }
            } else {
                sha2_update(&ctx, sha2_test_buf[j], sha2_test_buflen[j]);
            }

            sha2_finish(&ctx, sha2sum);

            if (j == 4) {
                len = 16;
            } else {
                len = 32 - k * 4;
            }
            Z_ASSERT_EQUAL(sha2sum, len, sha2_test_sum[i], len);
        }
    } Z_TEST_END;

    Z_TEST(hmac) {
        byte buf[1024];
        byte sha2sum[32];
        sha2_ctx ctx;
        int len;

        for (int i = 0; i < 14; i++) {
            int j = i % 7;
            int k = i < 7;

            if (j == 5 || j == 6) {
                memset(buf, '\xAA', 131);
                sha2_hmac_starts(&ctx, buf, 131, k);
            } else {
                sha2_hmac_starts(
                    &ctx, sha2_hmac_test_key[j], sha2_hmac_test_keylen[j], k
                );
            }
            sha2_hmac_update(
                &ctx, sha2_hmac_test_buf[j], sha2_hmac_test_buflen[j]
            );

            sha2_hmac_finish(&ctx, sha2sum);
            if (j == 4) {
                len = 16;
            } else {
                len = 32 - k * 4;
            }
            Z_ASSERT_EQUAL(sha2sum, len, sha2_hmac_test_sum[i], len);
        }
    } Z_TEST_END;

    Z_TEST(crypt) {

        /* Those are extracted from Ulrich Drepper's
         * "Unix crypt using SHA-256" specifications v0.4 2008-4-3
         */
        static const struct {
            const char *input;
            const int rounds;
            const char *salt;
            const int expected_rounds;
            const char *expected_salt;
            const char *expected_hash;
        } tests_crypt[] = {
            {"Hello world!", 10000, "saltstringsaltstring", 10000,
             "saltstringsaltst",
             "3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"},
            {"This is just a test", 5000, "toolongsaltstring", 5000,
             "toolongsaltstrin",
             "Un/5jzAHMgOGZ5.mWJpuVolil07guHPvOW8mGRcvxa5"},
            {"a very much longer text to encrypt.  This one even stretche"
             "s over morethan one line.",
             1400, "anotherlongsaltstring", 1400, "anotherlongsalts",
             "Rx.j8H.h8HjEDGomFU8bDkXm3XIUnzyxf12oP84Bnq1"},
            {"we have a short salt string but not a short password", 77777,
             "short", 77777, "short",
             "JiO1O3ZpDAxGJeaDIuqCoEFysAe1mZNJRs3pw0KQRd/"},
            {"a short string", 123456, "asaltof16chars..", 123456,
             "asaltof16chars..",
             "gP3VQ/6X7UUEW3HkBn2w1/Ptq2jxPyzV/cZKmF/wJvD"},
            {"the minimum number is still observed", 10, "roundstoolow", 1000,
             "roundstoolow", "yfvwcWrQ8l/K0DAWyuPMDNHpIVlTQebY9l/gL972bIC"},
        };

        SB_1k(crypt_buf);

        for (int i = 0; i < countof(tests_crypt); ++i) {
            t_scope;
            lstr_t expected;
            int rounds;
            pstream_t salt;
            pstream_t hash;

            sha2_crypt(
                tests_crypt[i].input, strlen(tests_crypt[i].input),
                tests_crypt[i].salt, strlen(tests_crypt[i].salt),
                tests_crypt[i].rounds, &crypt_buf
            );

            expected = t_lstr_fmt(
                "$5$rounds=%d$%s$%s", tests_crypt[i].expected_rounds,
                tests_crypt[i].expected_salt, tests_crypt[i].expected_hash
            );
            Z_ASSERT_LSTREQUAL(LSTR_SB_V(&crypt_buf), expected);

            Z_ASSERT_N(
                sha2_crypt_parse(LSTR_SB_V(&crypt_buf), &rounds, &salt, &hash)
            );
            Z_ASSERT_EQ(rounds, tests_crypt[i].expected_rounds);
            Z_ASSERT_LSTREQUAL(
                LSTR_PS_V(&salt), LSTR(tests_crypt[i].expected_salt)
            );
            Z_ASSERT_LSTREQUAL(
                LSTR_PS_V(&hash), LSTR(tests_crypt[i].expected_hash)
            );
        }

        /* Check the parse function on bad cases */

#define CHECK_FAIL(str)                                                      \
    Z_ASSERT_NEG(sha2_crypt_parse(LSTR(str), NULL, NULL, NULL))

        /* Wrong algorithm code */
        CHECK_FAIL(
            "$6$rounds=10000$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Wrong rounds format */
        CHECK_FAIL(
            "$5$rounds=a10000$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Rounds count too low */
        CHECK_FAIL(
            "$5$rounds=999$salt$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Rounds count too high */
        CHECK_FAIL(
            "$5$rounds=1000000000$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Wrong rounds format */
        CHECK_FAIL(
            "$5$rounds=10000a$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* No separator between salt and hash */
        CHECK_FAIL(
            "$5$rounds=10000$salt"
            "3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Empty salt */
        CHECK_FAIL(
            "$5$rounds=10000$$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Salt string too long */
        CHECK_FAIL(
            "$5$rounds=10000$toolongsaltstring"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Bad character in hash */
        CHECK_FAIL(
            "$5$rounds=10000$salt"
            "$3xv.=bSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );
        /* Hash too long */
        CHECK_FAIL(
            "$5$rounds=10000$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcAa"
        );

#undef CHECK_FAIL
    } Z_TEST_END;

    Z_TEST(variants, "hexadecimal, one-shot, 64-bit and file variants") {
        t_scope;
        const char *abc224 =
            "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7";
        const char *abc256 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9"
                             "cb410ff61f20015ad";
        const char *path = t_fmt("%*pM/abc", LSTR_FMT_ARG(z_tmpdir_g));
        const char *missing = t_fmt("%*pM/missing", LSTR_FMT_ARG(z_tmpdir_g));
        sha2_ctx ctx;
        byte sum[SHA256_DIGEST_SIZE];
        char hex[SHA256_HEX_DIGEST_SIZE];

        /* An update with no data does not change the digest. */
        sha2_starts(&ctx, true);
        sha2_update(&ctx, "ab", 2);
        sha2_update(&ctx, "", 0);
        sha2_update(&ctx, "c", 1);
        sha2_finish_hex(&ctx, hex);
        Z_ASSERT_STREQUAL(hex, abc224);

        sha2_hex("abc", 3, hex, true);
        Z_ASSERT_STREQUAL(hex, abc224);
        sha2_hex("abc", 3, hex, false);
        Z_ASSERT_STREQUAL(hex, abc256);

        sha2("abc", 3, sum, false);
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA256_DIGEST_SIZE)),
            LSTR(abc256)
        );
        Z_ASSERT_EQ(
            sha2_hash_64("abc", 3),
            get_unaligned_cpu64(sum) ^ get_unaligned_cpu64(sum + 8) ^
                get_unaligned_cpu64(sum + 16) ^ get_unaligned_cpu64(sum + 24)
        );

        sha2_hmac(
            sha2_hmac_test_key[1], sha2_hmac_test_keylen[1],
            sha2_hmac_test_buf[1], sha2_hmac_test_buflen[1], sum, true
        );
        Z_ASSERT_EQUAL(
            sum, SHA224_DIGEST_SIZE, sha2_hmac_test_sum[1], SHA224_DIGEST_SIZE
        );
        sha2_hmac(
            sha2_hmac_test_key[1], sha2_hmac_test_keylen[1],
            sha2_hmac_test_buf[1], sha2_hmac_test_buflen[1], sum, false
        );
        Z_ASSERT_EQUAL(
            sum, SHA256_DIGEST_SIZE, sha2_hmac_test_sum[8], SHA256_DIGEST_SIZE
        );

        Z_ASSERT_N(xwrite_file(path, "abc", 3));
        Z_ASSERT_ZERO(sha2_file(path, sum, true));
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA224_DIGEST_SIZE)),
            LSTR(abc224)
        );
        Z_ASSERT_ZERO(sha2_file(path, sum, false));
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA256_DIGEST_SIZE)),
            LSTR(abc256)
        );
        Z_ASSERT_EQ(sha2_file(missing, sum, false), 1, "missing file");
        Z_ASSERT_EQ(
            sha2_file(t_fmt("%*pM", LSTR_FMT_ARG(z_tmpdir_g)), sum, false), 2,
            "read error on a directory"
        );
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ sha4 */

/*
 * FIPS-180-2 test vectors
 */
static byte sha4_test_buf[3][113] = {
    {"abc"},
    {("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
      "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu")},
    {""}
};

static const int sha4_test_buflen[3] = {3, 112, 1000};

static const byte sha4_test_sum[6][64] = {
    /*
     * SHA-384 test vectors
     */
    {0xCB, 0x00, 0x75, 0x3F, 0x45, 0xA3, 0x5E, 0x8B, 0xB5, 0xA0, 0x3D, 0x69,
     0x9A, 0xC6, 0x50, 0x07, 0x27, 0x2C, 0x32, 0xAB, 0x0E, 0xDE, 0xD1, 0x63,
     0x1A, 0x8B, 0x60, 0x5A, 0x43, 0xFF, 0x5B, 0xED, 0x80, 0x86, 0x07, 0x2B,
     0xA1, 0xE7, 0xCC, 0x23, 0x58, 0xBA, 0xEC, 0xA1, 0x34, 0xC8, 0x25, 0xA7},
    {0x09, 0x33, 0x0C, 0x33, 0xF7, 0x11, 0x47, 0xE8, 0x3D, 0x19, 0x2F, 0xC7,
     0x82, 0xCD, 0x1B, 0x47, 0x53, 0x11, 0x1B, 0x17, 0x3B, 0x3B, 0x05, 0xD2,
     0x2F, 0xA0, 0x80, 0x86, 0xE3, 0xB0, 0xF7, 0x12, 0xFC, 0xC7, 0xC7, 0x1A,
     0x55, 0x7E, 0x2D, 0xB9, 0x66, 0xC3, 0xE9, 0xFA, 0x91, 0x74, 0x60, 0x39},
    {0x9D, 0x0E, 0x18, 0x09, 0x71, 0x64, 0x74, 0xCB, 0x08, 0x6E, 0x83, 0x4E,
     0x31, 0x0A, 0x4A, 0x1C, 0xED, 0x14, 0x9E, 0x9C, 0x00, 0xF2, 0x48, 0x52,
     0x79, 0x72, 0xCE, 0xC5, 0x70, 0x4C, 0x2A, 0x5B, 0x07, 0xB8, 0xB3, 0xDC,
     0x38, 0xEC, 0xC4, 0xEB, 0xAE, 0x97, 0xDD, 0xD8, 0x7F, 0x3D, 0x89, 0x85},

    /*
     * SHA-512 test vectors
     */
    {0xDD, 0xAF, 0x35, 0xA1, 0x93, 0x61, 0x7A, 0xBA, 0xCC, 0x41, 0x73,
     0x49, 0xAE, 0x20, 0x41, 0x31, 0x12, 0xE6, 0xFA, 0x4E, 0x89, 0xA9,
     0x7E, 0xA2, 0x0A, 0x9E, 0xEE, 0xE6, 0x4B, 0x55, 0xD3, 0x9A, 0x21,
     0x92, 0x99, 0x2A, 0x27, 0x4F, 0xC1, 0xA8, 0x36, 0xBA, 0x3C, 0x23,
     0xA3, 0xFE, 0xEB, 0xBD, 0x45, 0x4D, 0x44, 0x23, 0x64, 0x3C, 0xE8,
     0x0E, 0x2A, 0x9A, 0xC9, 0x4F, 0xA5, 0x4C, 0xA4, 0x9F},
    {0x8E, 0x95, 0x9B, 0x75, 0xDA, 0xE3, 0x13, 0xDA, 0x8C, 0xF4, 0xF7,
     0x28, 0x14, 0xFC, 0x14, 0x3F, 0x8F, 0x77, 0x79, 0xC6, 0xEB, 0x9F,
     0x7F, 0xA1, 0x72, 0x99, 0xAE, 0xAD, 0xB6, 0x88, 0x90, 0x18, 0x50,
     0x1D, 0x28, 0x9E, 0x49, 0x00, 0xF7, 0xE4, 0x33, 0x1B, 0x99, 0xDE,
     0xC4, 0xB5, 0x43, 0x3A, 0xC7, 0xD3, 0x29, 0xEE, 0xB6, 0xDD, 0x26,
     0x54, 0x5E, 0x96, 0xE5, 0x5B, 0x87, 0x4B, 0xE9, 0x09},
    {0xE7, 0x18, 0x48, 0x3D, 0x0C, 0xE7, 0x69, 0x64, 0x4E, 0x2E, 0x42,
     0xC7, 0xBC, 0x15, 0xB4, 0x63, 0x8E, 0x1F, 0x98, 0xB1, 0x3B, 0x20,
     0x44, 0x28, 0x56, 0x32, 0xA8, 0x03, 0xAF, 0xA9, 0x73, 0xEB, 0xDE,
     0x0F, 0xF2, 0x44, 0x87, 0x7E, 0xA6, 0x0A, 0x4C, 0xB0, 0x43, 0x2C,
     0xE5, 0x77, 0xC3, 0x1B, 0xEB, 0x00, 0x9C, 0x5C, 0x2C, 0x49, 0xAA,
     0x2E, 0x4E, 0xAD, 0xB2, 0x17, 0xAD, 0x8C, 0xC0, 0x9B}
};

/*
 * RFC 4231 test vectors
 */
static byte sha4_hmac_test_key[7][26] = {
    {("\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B"
      "\x0B\x0B\x0B\x0B")},
    {"Jefe"},
    {("\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA"
      "\xAA\xAA\xAA\xAA")},
    {("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A\x0B\x0C\x0D\x0E\x0F\x10"
      "\x11\x12\x13\x14\x15\x16\x17\x18\x19")},
    {("\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C"
      "\x0C\x0C\x0C\x0C")},
    {""}, /* 0xAA 131 times */
    {""}
};

static const int sha4_hmac_test_keylen[7] = {20, 4, 20, 25, 20, 131, 131};

static byte sha4_hmac_test_buf[7][153] = {
    {"Hi There"},
    {"what do ya want for nothing?"},
    {("\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD")},
    {("\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD")},
    {"Test With Truncation"},
    {"Test Using Larger Than Block-Size Key - Hash Key First"},
    {("This is a test using a larger than block-size key "
      "and a larger than block-size data. The key needs to "
      "be hashed before being used by the HMAC algorithm.")}
};

static const int sha4_hmac_test_buflen[7] = {8, 28, 50, 50, 20, 54, 152};

static const byte sha4_hmac_test_sum[14][64] = {
    /*
     * HMAC-SHA-384 test vectors
     */
    {0xAF, 0xD0, 0x39, 0x44, 0xD8, 0x48, 0x95, 0x62, 0x6B, 0x08, 0x25, 0xF4,
     0xAB, 0x46, 0x90, 0x7F, 0x15, 0xF9, 0xDA, 0xDB, 0xE4, 0x10, 0x1E, 0xC6,
     0x82, 0xAA, 0x03, 0x4C, 0x7C, 0xEB, 0xC5, 0x9C, 0xFA, 0xEA, 0x9E, 0xA9,
     0x07, 0x6E, 0xDE, 0x7F, 0x4A, 0xF1, 0x52, 0xE8, 0xB2, 0xFA, 0x9C, 0xB6},
    {0xAF, 0x45, 0xD2, 0xE3, 0x76, 0x48, 0x40, 0x31, 0x61, 0x7F, 0x78, 0xD2,
     0xB5, 0x8A, 0x6B, 0x1B, 0x9C, 0x7E, 0xF4, 0x64, 0xF5, 0xA0, 0x1B, 0x47,
     0xE4, 0x2E, 0xC3, 0x73, 0x63, 0x22, 0x44, 0x5E, 0x8E, 0x22, 0x40, 0xCA,
     0x5E, 0x69, 0xE2, 0xC7, 0x8B, 0x32, 0x39, 0xEC, 0xFA, 0xB2, 0x16, 0x49},
    {0x88, 0x06, 0x26, 0x08, 0xD3, 0xE6, 0xAD, 0x8A, 0x0A, 0xA2, 0xAC, 0xE0,
     0x14, 0xC8, 0xA8, 0x6F, 0x0A, 0xA6, 0x35, 0xD9, 0x47, 0xAC, 0x9F, 0xEB,
     0xE8, 0x3E, 0xF4, 0xE5, 0x59, 0x66, 0x14, 0x4B, 0x2A, 0x5A, 0xB3, 0x9D,
     0xC1, 0x38, 0x14, 0xB9, 0x4E, 0x3A, 0xB6, 0xE1, 0x01, 0xA3, 0x4F, 0x27},
    {0x3E, 0x8A, 0x69, 0xB7, 0x78, 0x3C, 0x25, 0x85, 0x19, 0x33, 0xAB, 0x62,
     0x90, 0xAF, 0x6C, 0xA7, 0x7A, 0x99, 0x81, 0x48, 0x08, 0x50, 0x00, 0x9C,
     0xC5, 0x57, 0x7C, 0x6E, 0x1F, 0x57, 0x3B, 0x4E, 0x68, 0x01, 0xDD, 0x23,
     0xC4, 0xA7, 0xD6, 0x79, 0xCC, 0xF8, 0xA3, 0x86, 0xC6, 0x74, 0xCF, 0xFB},
    {0x3A, 0xBF, 0x34, 0xC3, 0x50, 0x3B, 0x2A, 0x23, 0xA4, 0x6E, 0xFC, 0x61,
     0x9B, 0xAE, 0xF8, 0x97},
    {0x4E, 0xCE, 0x08, 0x44, 0x85, 0x81, 0x3E, 0x90, 0x88, 0xD2, 0xC6, 0x3A,
     0x04, 0x1B, 0xC5, 0xB4, 0x4F, 0x9E, 0xF1, 0x01, 0x2A, 0x2B, 0x58, 0x8F,
     0x3C, 0xD1, 0x1F, 0x05, 0x03, 0x3A, 0xC4, 0xC6, 0x0C, 0x2E, 0xF6, 0xAB,
     0x40, 0x30, 0xFE, 0x82, 0x96, 0x24, 0x8D, 0xF1, 0x63, 0xF4, 0x49, 0x52},
    {0x66, 0x17, 0x17, 0x8E, 0x94, 0x1F, 0x02, 0x0D, 0x35, 0x1E, 0x2F, 0x25,
     0x4E, 0x8F, 0xD3, 0x2C, 0x60, 0x24, 0x20, 0xFE, 0xB0, 0xB8, 0xFB, 0x9A,
     0xDC, 0xCE, 0xBB, 0x82, 0x46, 0x1E, 0x99, 0xC5, 0xA6, 0x78, 0xCC, 0x31,
     0xE7, 0x99, 0x17, 0x6D, 0x38, 0x60, 0xE6, 0x11, 0x0C, 0x46, 0x52, 0x3E},

    /*
     * HMAC-SHA-512 test vectors
     */
    {0x87, 0xAA, 0x7C, 0xDE, 0xA5, 0xEF, 0x61, 0x9D, 0x4F, 0xF0, 0xB4,
     0x24, 0x1A, 0x1D, 0x6C, 0xB0, 0x23, 0x79, 0xF4, 0xE2, 0xCE, 0x4E,
     0xC2, 0x78, 0x7A, 0xD0, 0xB3, 0x05, 0x45, 0xE1, 0x7C, 0xDE, 0xDA,
     0xA8, 0x33, 0xB7, 0xD6, 0xB8, 0xA7, 0x02, 0x03, 0x8B, 0x27, 0x4E,
     0xAE, 0xA3, 0xF4, 0xE4, 0xBE, 0x9D, 0x91, 0x4E, 0xEB, 0x61, 0xF1,
     0x70, 0x2E, 0x69, 0x6C, 0x20, 0x3A, 0x12, 0x68, 0x54},
    {0x16, 0x4B, 0x7A, 0x7B, 0xFC, 0xF8, 0x19, 0xE2, 0xE3, 0x95, 0xFB,
     0xE7, 0x3B, 0x56, 0xE0, 0xA3, 0x87, 0xBD, 0x64, 0x22, 0x2E, 0x83,
     0x1F, 0xD6, 0x10, 0x27, 0x0C, 0xD7, 0xEA, 0x25, 0x05, 0x54, 0x97,
     0x58, 0xBF, 0x75, 0xC0, 0x5A, 0x99, 0x4A, 0x6D, 0x03, 0x4F, 0x65,
     0xF8, 0xF0, 0xE6, 0xFD, 0xCA, 0xEA, 0xB1, 0xA3, 0x4D, 0x4A, 0x6B,
     0x4B, 0x63, 0x6E, 0x07, 0x0A, 0x38, 0xBC, 0xE7, 0x37},
    {0xFA, 0x73, 0xB0, 0x08, 0x9D, 0x56, 0xA2, 0x84, 0xEF, 0xB0, 0xF0,
     0x75, 0x6C, 0x89, 0x0B, 0xE9, 0xB1, 0xB5, 0xDB, 0xDD, 0x8E, 0xE8,
     0x1A, 0x36, 0x55, 0xF8, 0x3E, 0x33, 0xB2, 0x27, 0x9D, 0x39, 0xBF,
     0x3E, 0x84, 0x82, 0x79, 0xA7, 0x22, 0xC8, 0x06, 0xB4, 0x85, 0xA4,
     0x7E, 0x67, 0xC8, 0x07, 0xB9, 0x46, 0xA3, 0x37, 0xBE, 0xE8, 0x94,
     0x26, 0x74, 0x27, 0x88, 0x59, 0xE1, 0x32, 0x92, 0xFB},
    {0xB0, 0xBA, 0x46, 0x56, 0x37, 0x45, 0x8C, 0x69, 0x90, 0xE5, 0xA8,
     0xC5, 0xF6, 0x1D, 0x4A, 0xF7, 0xE5, 0x76, 0xD9, 0x7F, 0xF9, 0x4B,
     0x87, 0x2D, 0xE7, 0x6F, 0x80, 0x50, 0x36, 0x1E, 0xE3, 0xDB, 0xA9,
     0x1C, 0xA5, 0xC1, 0x1A, 0xA2, 0x5E, 0xB4, 0xD6, 0x79, 0x27, 0x5C,
     0xC5, 0x78, 0x80, 0x63, 0xA5, 0xF1, 0x97, 0x41, 0x12, 0x0C, 0x4F,
     0x2D, 0xE2, 0xAD, 0xEB, 0xEB, 0x10, 0xA2, 0x98, 0xDD},
    {0x41, 0x5F, 0xAD, 0x62, 0x71, 0x58, 0x0A, 0x53, 0x1D, 0x41, 0x79, 0xBC,
     0x89, 0x1D, 0x87, 0xA6},
    {0x80, 0xB2, 0x42, 0x63, 0xC7, 0xC1, 0xA3, 0xEB, 0xB7, 0x14, 0x93,
     0xC1, 0xDD, 0x7B, 0xE8, 0xB4, 0x9B, 0x46, 0xD1, 0xF4, 0x1B, 0x4A,
     0xEE, 0xC1, 0x12, 0x1B, 0x01, 0x37, 0x83, 0xF8, 0xF3, 0x52, 0x6B,
     0x56, 0xD0, 0x37, 0xE0, 0x5F, 0x25, 0x98, 0xBD, 0x0F, 0xD2, 0x21,
     0x5D, 0x6A, 0x1E, 0x52, 0x95, 0xE6, 0x4F, 0x73, 0xF6, 0x3F, 0x0A,
     0xEC, 0x8B, 0x91, 0x5A, 0x98, 0x5D, 0x78, 0x65, 0x98},
    {0xE3, 0x7B, 0x6A, 0x77, 0x5D, 0xC8, 0x7D, 0xBA, 0xA4, 0xDF, 0xA9,
     0xF9, 0x6E, 0x5E, 0x3F, 0xFD, 0xDE, 0xBD, 0x71, 0xF8, 0x86, 0x72,
     0x89, 0x86, 0x5D, 0xF5, 0xA3, 0x2D, 0x20, 0xCD, 0xC9, 0x44, 0xB6,
     0x02, 0x2C, 0xAC, 0x3C, 0x49, 0x82, 0xB1, 0x0D, 0x5E, 0xEB, 0x55,
     0xC3, 0xE4, 0xDE, 0x15, 0x13, 0x46, 0x76, 0xFB, 0x6D, 0xE0, 0x44,
     0x60, 0x65, 0xC9, 0x74, 0x40, 0xFA, 0x8C, 0x6A, 0x58}
};

Z_GROUP_EXPORT(sha4) {
    Z_TEST(hash) {
        byte buf[1024];
        byte sha4sum[64];
        sha4_ctx ctx;
        int len;

        for (int i = 0; i < 6; i++) {
            int j = i % 3;
            int k = i < 3;

            sha4_starts(&ctx, k);
            if (j == 2) {
                memset(buf, 'a', 1000);

                for (int l = 0; l < 1000; l++) {
                    sha4_update(&ctx, buf, 1000);
                }
            } else {
                sha4_update(&ctx, sha4_test_buf[j], sha4_test_buflen[j]);
            }
            sha4_finish(&ctx, sha4sum);

            len = 64 - k * 16;
            Z_ASSERT_EQUAL(sha4sum, len, sha4_test_sum[i], len);
        }
    } Z_TEST_END;

    Z_TEST(hmac) {
        byte buf[1024];
        byte sha4sum[64];
        sha4_ctx ctx;
        int len;

        for (int i = 0; i < 14; i++) {
            int j = i % 7;
            int k = i < 7;

            if (j == 5 || j == 6) {
                memset(buf, '\xAA', 131);
                sha4_hmac_starts(&ctx, buf, 131, k);
            } else {
                sha4_hmac_starts(
                    &ctx, sha4_hmac_test_key[j], sha4_hmac_test_keylen[j], k
                );
            }
            sha4_hmac_update(
                &ctx, sha4_hmac_test_buf[j], sha4_hmac_test_buflen[j]
            );
            sha4_hmac_finish(&ctx, sha4sum);

            len = (j == 4) ? 16 : 64 - k * 16;
            Z_ASSERT_EQUAL(sha4sum, len, sha4_hmac_test_sum[i], len);
        }
    } Z_TEST_END;

    Z_TEST(crypt) {

        /* These vectors come from Ulrich Drepper's "Unix crypt using
         * SHA-512" specification, v0.4, 2008-04-03.
         */
        static const struct {
            const char *input;
            const int rounds;
            const char *salt;
            const int expected_rounds;
            const char *expected_salt;
            const char *expected_hash;
        } tests_crypt[] = {
            {"Hello world!", 5000, "saltstring", 5000, "saltstring",
             "svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3uBnIFNjnQJuesI68u4OTL"
             "iBFdcbYEdFCoEOfaS35inz1"},
            {"Hello world!", 10000, "saltstringsaltstring", 10000,
             "saltstringsaltst",
             "OW1/O6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZeHBy"
             "/YTBmSK6H9qs/y3RnOaw5v."},
            {"This is just a test", 5000, "toolongsaltstring", 5000,
             "toolongsaltstrin",
             "lQ8jolhgVRVhY4b5pZKaysCLi0QBxGoNeKQzQ3glMhwllF7oGDZxUhx1yxdYcz/"
             "e1JSbq3y6JMxxl8audkUEm0"},
            {"a very much longer text to encrypt.  This one even stretche"
             "s over morethan one line.",
             1400, "anotherlongsaltstring", 1400, "anotherlongsalts",
             "POfYwTEok97VWcjxIiSOjiykti.o/pQs.wPvMxQ6Fm7I6IoYN3CmLs66x9t0oSw"
             "btEW7o7UmJEiDwGqd8p4ur1"},
            {"we have a short salt string but not a short password", 77777,
             "short", 77777, "short",
             "WuQyW2YR.hBNpjjRhpYD/ifIw05xdfeEyQoMxIXbkvr0gge1a1x3yRULJ5CCaUe"
             "OxFmtlcGZelFl5CxtgfiAc0"},
            {"a short string", 123456, "asaltof16chars..", 123456,
             "asaltof16chars..",
             "BtCwjqMJGx5hrJhZywWvt0RLE8uZ4oPwcelCjmw2kSYu.Ec6ycULevoBK25fs2x"
             "XgMNrCzIMVcgEJAstJeonj1"},
            {"the minimum number is still observed", 10, "roundstoolow", 1000,
             "roundstoolow",
             "kUMsbe306n21p9R.FRkW3IGn.S9NPN0x50YhH1xhLsPuWGsUSklZt58jaTfF4ZE"
             "QpyUNGc0dqbpBYYBaHHrsX."},
        };

        SB_1k(crypt_buf);

        for (int i = 0; i < countof(tests_crypt); ++i) {
            t_scope;
            lstr_t expected;
            int rounds;
            pstream_t salt;
            pstream_t hash;

            sha4_crypt(
                tests_crypt[i].input, strlen(tests_crypt[i].input),
                tests_crypt[i].salt, strlen(tests_crypt[i].salt),
                tests_crypt[i].rounds, &crypt_buf
            );

            expected = t_lstr_fmt(
                "$6$rounds=%d$%s$%s", tests_crypt[i].expected_rounds,
                tests_crypt[i].expected_salt, tests_crypt[i].expected_hash
            );
            Z_ASSERT_LSTREQUAL(LSTR_SB_V(&crypt_buf), expected);

            Z_ASSERT_N(
                sha4_crypt_parse(LSTR_SB_V(&crypt_buf), &rounds, &salt, &hash)
            );
            Z_ASSERT_EQ(rounds, tests_crypt[i].expected_rounds);
            Z_ASSERT_LSTREQUAL(
                LSTR_PS_V(&salt), LSTR(tests_crypt[i].expected_salt)
            );
            Z_ASSERT_LSTREQUAL(
                LSTR_PS_V(&hash), LSTR(tests_crypt[i].expected_hash)
            );
        }

        /* libxcrypt hashes for inputs at the 64-byte boundaries of the
         * input loops. The input is len times 'p', the salt is "saltstring"
         * and the count is 5000.
         */
        {
            static const struct {
                int len;
                const char *hash;
            } tests_boundary[] = {
                {64,
                 "ZmX6nr8Zq.2AgXm2.0XN3Q1BgwxzYMMYCVt1KZnceG4slhT9tXtc1t4dWt4"
                 "eQ9azhoXoDvOepUeSvsXm1SvQM0"},
                {128,
                 "GIHXVk5HX75/Ra26ye7zYaOqnz8imeWU4dyrNsD7IL.zWVkJwM8Ammr256K"
                 "AjSf5VJjs5Zk.ek1hFBoouUIpX/"},
            };
            char input[128];

            memset(input, 'p', sizeof(input));
            for (int i = 0; i < countof(tests_boundary); i++) {
                t_scope;

                sha4_crypt(
                    input, tests_boundary[i].len, "saltstring", 10, 5000,
                    &crypt_buf
                );
                Z_ASSERT_LSTREQUAL(
                    LSTR_SB_V(&crypt_buf),
                    t_lstr_fmt(
                        "$6$rounds=5000$saltstring$%s", tests_boundary[i].hash
                    )
                );
            }
        }

        /* glibc and libxcrypt omit the rounds for the default count */
        {
            int rounds;
            pstream_t salt;
            pstream_t hash;

            Z_ASSERT_N(sha4_crypt_parse(
                LSTR(
                    "$6$saltstring$svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3"
                    "uBnIFNjnQJuesI68u4OTLiBFdcbYEdFCoEOfaS35inz1"
                ),
                &rounds, &salt, &hash
            ));
            Z_ASSERT_EQ(rounds, SHA512_CRYPT_DEFAULT_ROUNDS);
            Z_ASSERT_LSTREQUAL(LSTR_PS_V(&salt), LSTR("saltstring"));
            Z_ASSERT_EQ(ps_len(&hash), (size_t)SHA512_CRYPT_DIGEST_SIZE);
        }

        /* Check the parse function on bad cases */

#define HASH                                                                 \
    "OW1/O6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZeHBy"        \
    "/YTBmSK6H9qs/y3RnOaw5v."
#define CHECK_FAIL(str)                                                      \
    Z_ASSERT_NEG(sha4_crypt_parse(LSTR(str), NULL, NULL, NULL))

        /* Wrong algorithm code */
        CHECK_FAIL("$5$rounds=10000$salt$" HASH);
        /* Wrong rounds format */
        CHECK_FAIL("$6$rounds=a10000$salt$" HASH);
        /* Rounds count too low */
        CHECK_FAIL("$6$rounds=999$salt$" HASH);
        /* Rounds count too high */
        CHECK_FAIL("$6$rounds=1000000000$salt$" HASH);
        /* No separator between salt and hash */
        CHECK_FAIL("$6$rounds=10000$salt" HASH);
        /* Empty salt */
        CHECK_FAIL("$6$rounds=10000$$" HASH);
        /* Salt string too long */
        CHECK_FAIL("$6$rounds=10000$toolongsaltstring$" HASH);
        /* Bad character in hash */
        CHECK_FAIL(
            "$6$rounds=10000$salt"
            "$OW1/=6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZeHBy"
            "/YTBmSK6H9qs/y3RnOaw5v."
        );
        /* Hash too long */
        CHECK_FAIL("$6$rounds=10000$salt$" HASH "a");
        /* Empty salt without rounds */
        CHECK_FAIL("$6$$" HASH);
        /* Hash too short (SHA256-Crypt length) */
        CHECK_FAIL(
            "$6$rounds=10000$salt"
            "$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA"
        );

#undef CHECK_FAIL
#undef HASH
    } Z_TEST_END;

    Z_TEST(variants, "one-shot and file variants") {
        t_scope;
        const char *abc384 =
            "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded163"
            "1a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7";
        const char *abc512 =
            "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea2"
            "0a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
            "454d4423643ce80e2a9ac94fa54ca49f";
        const char *path = t_fmt("%*pM/abc", LSTR_FMT_ARG(z_tmpdir_g));
        const char *missing = t_fmt("%*pM/missing", LSTR_FMT_ARG(z_tmpdir_g));
        sha4_ctx ctx;
        byte sum[SHA512_DIGEST_SIZE];

        /* An update with no data does not change the digest. */
        sha4_starts(&ctx, false);
        sha4_update(&ctx, "ab", 2);
        sha4_update(&ctx, "", 0);
        sha4_update(&ctx, "c", 1);
        sha4_finish(&ctx, sum);
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA512_DIGEST_SIZE)),
            LSTR(abc512)
        );

        sha4_hmac(
            sha4_hmac_test_key[1], sha4_hmac_test_keylen[1],
            sha4_hmac_test_buf[1], sha4_hmac_test_buflen[1], sum, true
        );
        Z_ASSERT_EQUAL(
            sum, SHA384_DIGEST_SIZE, sha4_hmac_test_sum[1], SHA384_DIGEST_SIZE
        );
        sha4_hmac(
            sha4_hmac_test_key[1], sha4_hmac_test_keylen[1],
            sha4_hmac_test_buf[1], sha4_hmac_test_buflen[1], sum, false
        );
        Z_ASSERT_EQUAL(
            sum, SHA512_DIGEST_SIZE, sha4_hmac_test_sum[8], SHA512_DIGEST_SIZE
        );

        Z_ASSERT_N(xwrite_file(path, "abc", 3));
        Z_ASSERT_ZERO(sha4_file(path, sum, true));
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA384_DIGEST_SIZE)),
            LSTR(abc384)
        );
        Z_ASSERT_ZERO(sha4_file(path, sum, false));
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, SHA512_DIGEST_SIZE)),
            LSTR(abc512)
        );
        Z_ASSERT_EQ(sha4_file(missing, sum, false), 1, "missing file");
        Z_ASSERT_EQ(
            sha4_file(t_fmt("%*pM", LSTR_FMT_ARG(z_tmpdir_g)), sum, false), 2,
            "read error on a directory"
        );
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ aes */

/*
 * AES test vectors from:
 *
 * http://csrc.nist.gov/archive/aes/rijndael/rijndael-vals.zip
 */
static const byte aes_test_ecb_dec[3][16] = {
    {0x44, 0x41, 0x6A, 0xC2, 0xD1, 0xF5, 0x3C, 0x58, 0x33, 0x03, 0x91, 0x7E,
     0x6B, 0xE9, 0xEB, 0xE0},
    {0x48, 0xE3, 0x1E, 0x9E, 0x25, 0x67, 0x18, 0xF2, 0x92, 0x29, 0x31, 0x9C,
     0x19, 0xF1, 0x5B, 0xA4},
    {0x05, 0x8C, 0xCF, 0xFD, 0xBB, 0xCB, 0x38, 0x2D, 0x1F, 0x6F, 0x56, 0x58,
     0x5D, 0x8A, 0x4A, 0xDE}
};

static const byte aes_test_ecb_enc[3][16] = {
    {0xC3, 0x4C, 0x05, 0x2C, 0xC0, 0xDA, 0x8D, 0x73, 0x45, 0x1A, 0xFE, 0x5F,
     0x03, 0xBE, 0x29, 0x7F},
    {0xF3, 0xF6, 0x75, 0x2A, 0xE8, 0xD7, 0x83, 0x11, 0x38, 0xF0, 0x41, 0x56,
     0x06, 0x31, 0xB1, 0x14},
    {0x8B, 0x79, 0xEE, 0xCC, 0x93, 0xA0, 0xEE, 0x5D, 0xFF, 0x30, 0xB4, 0xEA,
     0x21, 0x63, 0x6D, 0xA4}
};

Z_GROUP_EXPORT(aes) {
    Z_TEST(ECB) {
        byte key[32];
        byte buf[16];
        aes_ctx ctx;

        memset(key, 0, 32);

        for (int i = 0; i < 6; i++) {
            int u = i >> 1;
            int v = i & 1;

            memset(buf, 0, 16);
            if (v == AES_DECRYPT) {
                aes_setkey_dec(&ctx, key, 128 + u * 64);

                for (int j = 0; j < 10000; j++) {
                    aes_crypt_ecb(&ctx, v, buf, buf);
                }

                Z_ASSERT_EQUAL(buf, 16, aes_test_ecb_dec[u], 16);
            } else {
                aes_setkey_enc(&ctx, key, 128 + u * 64);

                for (int j = 0; j < 10000; j++) {
                    aes_crypt_ecb(&ctx, v, buf, buf);
                }

                Z_ASSERT_EQUAL(buf, 16, aes_test_ecb_enc[u], 16);
            }
        }
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ des */

/*
 * 3DES test vectors from:
 *
 * http://csrc.nist.gov/groups/STM/cavp/documents/des/tripledes-vectors.zip
 */
static const byte des3_test_keys[24] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB,
                                        0xCD, 0xEF, 0x23, 0x45, 0x67, 0x89,
                                        0xAB, 0xCD, 0xEF, 0x01, 0x45, 0x67,
                                        0x89, 0xAB, 0xCD, 0xEF, 0x01, 0x23};

static const byte des3_test_buf[8] = {0x4E, 0x6F, 0x77, 0x20,
                                      0x69, 0x73, 0x20, 0x74};

static const byte des3_test_ecb_dec[8] = {0x83, 0x25, 0x39, 0x76,
                                          0x44, 0x09, 0x1A, 0x0A};

static const byte des3_test_ecb_enc[8] = {0xDD, 0x17, 0xE8, 0xB8,
                                          0xB4, 0x37, 0xD2, 0x32};

Z_GROUP_EXPORT(des) {
    Z_TEST(ECB) {
        des3_ctx ctx3;
        byte buf[8];

        memcpy(buf, des3_test_buf, 8);
        des3_set3key_dec(&ctx3, des3_test_keys);
        for (int j = 0; j < 10000; j++) {
            des3_crypt_ecb(&ctx3, buf, buf);
        }
        Z_ASSERT_EQUAL(buf, 8, des3_test_ecb_dec, 8);

        memcpy(buf, des3_test_buf, 8);
        des3_set3key_enc(&ctx3, des3_test_keys);
        for (int j = 0; j < 10000; j++) {
            des3_crypt_ecb(&ctx3, buf, buf);
        }
        Z_ASSERT_EQUAL(buf, 8, des3_test_ecb_enc, 8);
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
/* {{{ md5 */

/*
 * RFC 1321 test vectors
 */
static byte md5_test_buf[7][81] = {
    {""},
    {"a"},
    {"abc"},
    {"message digest"},
    {"abcdefghijklmnopqrstuvwxyz"},
    {"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"},
    {("12345678901234567890123456789012345678901234567890123456789012"
      "345678901234567890")}
};

static const int md5_test_buflen[7] = {0, 1, 3, 14, 26, 62, 80};

static const byte md5_test_sum[7][16] = {
    {0xD4, 0x1D, 0x8C, 0xD9, 0x8F, 0x00, 0xB2, 0x04, 0xE9, 0x80, 0x09, 0x98,
     0xEC, 0xF8, 0x42, 0x7E},
    {0x0C, 0xC1, 0x75, 0xB9, 0xC0, 0xF1, 0xB6, 0xA8, 0x31, 0xC3, 0x99, 0xE2,
     0x69, 0x77, 0x26, 0x61},
    {0x90, 0x01, 0x50, 0x98, 0x3C, 0xD2, 0x4F, 0xB0, 0xD6, 0x96, 0x3F, 0x7D,
     0x28, 0xE1, 0x7F, 0x72},
    {0xF9, 0x6B, 0x69, 0x7D, 0x7C, 0xB7, 0x93, 0x8D, 0x52, 0x5A, 0x2F, 0x31,
     0xAA, 0xF1, 0x61, 0xD0},
    {0xC3, 0xFC, 0xD3, 0xD7, 0x61, 0x92, 0xE4, 0x00, 0x7D, 0xFB, 0x49, 0x6C,
     0xCA, 0x67, 0xE1, 0x3B},
    {0xD1, 0x74, 0xAB, 0x98, 0xD2, 0x77, 0xD9, 0xF5, 0xA5, 0x61, 0x1C, 0x2C,
     0x9F, 0x41, 0x9D, 0x9F},
    {0x57, 0xED, 0xF4, 0xA2, 0x2B, 0xE3, 0xC9, 0x55, 0xAC, 0x49, 0xDA, 0x2E,
     0x21, 0x07, 0xB6, 0x7A}
};

/*
 * RFC 2202 test vectors
 */
static byte md5_hmac_test_key[7][26] = {
    {"\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B\x0B"},
    {"Jefe"},
    {"\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA\xAA"},
    {("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A\x0B\x0C\x0D\x0E\x0F\x10"
      "\x11\x12\x13\x14\x15\x16\x17\x18\x19")},
    {"\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C\x0C"},
    {""}, /* 0xAA 80 times */
    {""}
};

static const int md5_hmac_test_keylen[7] = {16, 4, 16, 25, 16, 80, 80};

static byte md5_hmac_test_buf[7][74] = {
    {"Hi There"},
    {"what do ya want for nothing?"},
    {("\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD"
      "\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD\xDD")},
    {("\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD"
      "\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD\xCD")},
    {"Test With Truncation"},
    {"Test Using Larger Than Block-Size Key - Hash Key First"},
    {("Test Using Larger Than Block-Size Key and Larger"
      " Than One Block-Size Data")}
};

static const int md5_hmac_test_buflen[7] = {8, 28, 50, 50, 20, 54, 73};

static const byte md5_hmac_test_sum[7][16] = {
    {0x92, 0x94, 0x72, 0x7A, 0x36, 0x38, 0xBB, 0x1C, 0x13, 0xF4, 0x8E, 0xF8,
     0x15, 0x8B, 0xFC, 0x9D},
    {0x75, 0x0C, 0x78, 0x3E, 0x6A, 0xB0, 0xB5, 0x03, 0xEA, 0xA8, 0x6E, 0x31,
     0x0A, 0x5D, 0xB7, 0x38},
    {0x56, 0xBE, 0x34, 0x52, 0x1D, 0x14, 0x4C, 0x88, 0xDB, 0xB8, 0xC7, 0x33,
     0xF0, 0xE8, 0xB3, 0xF6},
    {0x69, 0x7E, 0xAF, 0x0A, 0xCA, 0x3A, 0x3A, 0xEA, 0x3A, 0x75, 0x16, 0x47,
     0x46, 0xFF, 0xAA, 0x79},
    {0x56, 0x46, 0x1E, 0xF2, 0x34, 0x2E, 0xDC, 0x00, 0xF9, 0xBA, 0xB9, 0x95},
    {0x6B, 0x1A, 0xB7, 0xFE, 0x4B, 0xD7, 0xBF, 0x8F, 0x0B, 0x62, 0xE6, 0xCE,
     0x61, 0xB9, 0xD0, 0xCD},
    {0x6F, 0x63, 0x0F, 0xAD, 0x67, 0xCD, 0xA0, 0xEE, 0x1F, 0xB1, 0xF5, 0x62,
     0xDB, 0x3A, 0xA5, 0x3E}
};

Z_GROUP_EXPORT(md5) {
    Z_TEST(hash) {
        byte md5sum[16];

        for (int i = 0; i < 7; i++) {
            md5(md5_test_buf[i], md5_test_buflen[i], md5sum);
            Z_ASSERT_EQUAL(md5sum, 16, md5_test_sum[i], 16);
        }
    } Z_TEST_END;

    Z_TEST(hmac) {
        byte buf[1024];
        byte md5sum[16];
        md5_ctx ctx;

        for (int i = 0; i < 7; i++) {
            if (i == 5 || i == 6) {
                memset(buf, '\xAA', 80);
                md5_hmac_starts(&ctx, buf, 80);
            } else {
                md5_hmac_starts(
                    &ctx, md5_hmac_test_key[i], md5_hmac_test_keylen[i]
                );
            }

            md5_hmac_update(
                &ctx, md5_hmac_test_buf[i], md5_hmac_test_buflen[i]
            );
            md5_hmac_finish(&ctx, md5sum);

            if (i == 4) {
                Z_ASSERT_EQUAL(md5sum, 12, md5_hmac_test_sum[i], 12);
            } else {
                Z_ASSERT_EQUAL(md5sum, 16, md5_hmac_test_sum[i], 16);
            }
        }
    } Z_TEST_END;

    Z_TEST(variants, "hexadecimal, one-shot, 64-bit and file variants") {
        t_scope;
        const char *abc_hex = "900150983cd24fb0d6963f7d28e17f72";
        char *path = t_fmt("%*pM/abc", LSTR_FMT_ARG(z_tmpdir_g));
        char *missing = t_fmt("%*pM/missing", LSTR_FMT_ARG(z_tmpdir_g));
        md5_ctx ctx;
        byte sum[MD5_DIGEST_SIZE];
        char hex[MD5_HEX_DIGEST_SIZE];

        /* An update with no data does not change the digest. */
        md5_starts(&ctx);
        md5_update(&ctx, "ab", 2);
        md5_update(&ctx, "", 0);
        md5_update(&ctx, "c", 1);
        md5_finish_hex(&ctx, hex);
        Z_ASSERT_STREQUAL(hex, abc_hex);

        md5_hex("abc", 3, hex);
        Z_ASSERT_STREQUAL(hex, abc_hex);

        md5("abc", 3, sum);
        Z_ASSERT_EQ(
            md5_hash_64("abc", 3),
            get_unaligned_cpu64(sum) ^ get_unaligned_cpu64(sum + 8)
        );

        md5_hmac(
            md5_hmac_test_key[1], md5_hmac_test_keylen[1],
            md5_hmac_test_buf[1], md5_hmac_test_buflen[1], sum
        );
        Z_ASSERT_EQUAL(sum, 16, md5_hmac_test_sum[1], 16);

        Z_ASSERT_N(xwrite_file(path, "abc", 3));
        Z_ASSERT_ZERO(md5_file(path, sum));
        Z_ASSERT_LSTREQUAL(
            t_lstr_hexencode(LSTR_DATA_V(sum, 16)), LSTR(abc_hex)
        );
        Z_ASSERT_EQ(md5_file(missing, sum), 1, "missing file");
        Z_ASSERT_EQ(
            md5_file(t_fmt("%*pM", LSTR_FMT_ARG(z_tmpdir_g)), sum), 2,
            "read error on a directory"
        );
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */

/* LCOV_EXCL_STOP */
