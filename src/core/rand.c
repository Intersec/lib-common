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

#include <pthread.h>
#include <sys/random.h>

#include <lib-common/core.h>

static __thread struct {
    unsigned int seed;
    bool initialized;
} thr_rand_g;

void is_rand_set_seed(unsigned int seed)
{
    thr_rand_g.seed = seed;
    thr_rand_g.initialized = true;
}

int is_rand(void)
{
    if (unlikely(!thr_rand_g.initialized)) {
        struct timeval tm;

        gettimeofday(&tm, NULL);
        is_rand_set_seed(
            tm.tv_sec + tm.tv_usec + getpid() + (uintptr_t)pthread_self()
        );
    }

    return rand_r(&thr_rand_g.seed);
}

uint32_t rand32(void)
{
    STATIC_ASSERT(RAND_MAX >= INT_MAX);

    return ((uint32_t)rand()) | (((uint32_t)rand()) << 31);
}

uint64_t rand64(void)
{
    return ((uint64_t)rand()) | (((uint64_t)rand()) << 31) |
           (((uint64_t)rand()) << 62);
}

int64_t rand_range(int64_t first, int64_t last)
{
    const uint64_t range = last - first;
    uint64_t number;

    if (range <= RAND_MAX - 1) {
        number = rand();
    } else if (range < (1ull << 62) - 1) {
        number = ((uint64_t)rand()) | (((uint64_t)rand()) << 31);
    } else {
        number = rand64();
    }

    if (range == UINT64_MAX) {
        return number;
    }

    return first + (number % (range + 1));
}

double rand_ranged(double first, double last)
{
    return first + (last - first) * (rand() / (double)RAND_MAX);
}

void crypto_rand_bytes(void *dest, size_t len)
{
    byte *pos = dest;

    while (len > 0) {
        ssize_t res = getrandom(pos, len, 0);

        if (res < 0) {
            if (errno == EINTR) {
                continue;
            }
            e_panic("cannot read the system random generator: %m");
        }
        pos += res;
        len -= res;
    }
}

/*
 RFC 9562 §5.4, UUID version 4:
      0                   1                   2                   3
    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |                           random_a                            |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |          random_a             |  ver  |       random_b        |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |var|                       random_c                            |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |                           random_c                            |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

 ver is 0b0100, in the high nibble of uuid[6].
 var is 0b10, in the 2 high bits of uuid[8].
 The UUID takes the form:
    xxxxxxxx-xxxx-4xxx-[89ab]xxx-xxxxxxxxxxxx
*/
void rand_generate_uuid_v4(uuid_t uuid)
{
    crypto_rand_bytes(uuid, sizeof(uuid_t));

    uuid[6] = (uuid[6] & 0x0f) | 0x40;
    uuid[8] = (uuid[8] & 0x3f) | 0x80;
}

void __uuid_fmt(char buf[static UUID_HEX_LEN], uuid_t uuid)
{
    char *p = buf;

    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            *p++ = '-';
        }
        *p++ = __str_digits_lower[uuid[i] >> 4];
        *p++ = __str_digits_lower[uuid[i] & 15];
    }
}

void sb_add_uuid(sb_t *sb, uuid_t uuid)
{
    __uuid_fmt(sb_growlen(sb, UUID_HEX_LEN), uuid);
}
