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

#include <lib-common/z.h>

/* Allocate memory in a pool, and fill it with a byte. */
static char *z_alloc_fill(mem_pool_t *mp, size_t size, char c)
{
    return memset(mp_new_raw(mp, char, size), c, size);
}

/* Check that each byte of a memory area equals a given byte. */
static int z_check_fill(const char *data, size_t size, char c)
{
    size_t i = 0;

    while (i < size && data[i] == c) {
        i++;
    }
    Z_ASSERT_EQ(i, size, "unexpected byte at offset %zu", i);
    Z_HELPER_END;
}

/*{{{1 Memory Pool Macros */

/* The purpose of these checks is to make sure that:
 *     1. The syntax of these helpers is not broken;
 *     2. They can run at least once without crashing immediately.
 *
 * The purpose of these checks is *not* to fully check any allocator.
 */

typedef struct {
    int foo;
    int tab[];
} z_mp_test_t;

Z_GROUP_EXPORT(mem_pool_macros) {
    Z_TEST(t_pool) {
        t_scope;
        int *p;
        z_mp_test_t *t;
        char *s;

        p = t_new_raw(int, 42);
        p = t_new(int, 42);
        t_realloc0(&p, 42, 64);
        t_realloc_from(&p, 64, 512);

        p = t_new_extra_raw(int, 42);
        p = t_new_extra(int, 16);
        t_realloc0_extra(&p, 16, 21);
        t_realloc_extra_from(&p, 21, 123);

        t = t_new_extra_field_raw(z_mp_test_t, tab, 42);
        t = t_new_extra_field(z_mp_test_t, tab, 56);
        t_realloc0_extra_field(&t, tab, 56, 256);
        t_realloc_extra_field_from(&t, tab, 256, 916);

        p = t_dup(t->tab, 256);
        s = t_dupz("toto", 4);
        IGNORE(t_strdup(s));

        Z_ASSERT(true, "execution OK");
    } Z_TEST_END;

    Z_TEST(r_pool) {
        const void *frame;
        int *p;
        z_mp_test_t *t;
        char *s;

        frame = r_newframe();

        p = r_new_raw(int, 42);
        p = r_new(int, 42);
        r_realloc0(&p, 42, 64);
        r_realloc_from(&p, 64, 512);

        p = r_new_extra_raw(int, 42);
        p = r_new_extra(int, 16);
        r_realloc0_extra(&p, 16, 21);
        r_realloc_extra_from(&p, 21, 123);

        t = r_new_extra_field_raw(z_mp_test_t, tab, 42);
        t = r_new_extra_field(z_mp_test_t, tab, 56);
        r_realloc0_extra_field(&t, tab, 56, 256);
        r_realloc_extra_field_from(&t, tab, 256, 916);

        p = r_dup(t->tab, 256);
        s = r_dupz("toto", 4);
        IGNORE(r_strdup(s));

        r_release(frame);

        Z_ASSERT(true, "execution OK");
    } Z_TEST_END;

    Z_TEST(mem_libc) {
        int *p;
        z_mp_test_t *t;
        char *s;

        p = p_new_raw(int, 42);
        p_delete(&p);
        p = p_new(int, 42);
        p_realloc0(&p, 42, 512);
        p_realloc(&p, 386);
        p_delete(&p);

        p_delete(&p);
        p = p_new_extra_raw(int, 16);
        p_delete(&p);
        p = p_new_extra(int, 16);
        p_realloc0_extra(&p, 16, 21);
        p_realloc_extra(&p, 21);
        p_delete(&p);

        t = p_new_extra_field_raw(z_mp_test_t, tab, 42);
        p_delete(&t);
        t = p_new_extra_field(z_mp_test_t, tab, 128);
        p_realloc0_extra_field(&t, tab, 128, 256);
        p_realloc_extra_field(&t, tab, 2048);
        p_delete(&t);

        s = p_dup("toto", 5);
        p_delete(&s);
        s = p_dupz("toto", 4);
        p_delete(&s);
        s = p_strdup("toto");
        p_delete(&s);

        Z_ASSERT(true, "execution OK");
    } Z_TEST_END;

    Z_TEST(mem_libc_size0) {
        int *p;

        p = p_new(int, 0);
        Z_ASSERT_EQ((intptr_t)p, (intptr_t)MEM_EMPTY_ALLOC);
        p_delete(&p);

        p = p_new(int, 42);
        Z_ASSERT_NE((intptr_t)p, (intptr_t)MEM_EMPTY_ALLOC);
        p_realloc(&p, 0);
        Z_ASSERT_EQ((intptr_t)p, (intptr_t)MEM_EMPTY_ALLOC);
        p_delete(&p);
    } Z_TEST_END;
} Z_GROUP_END;

/*}}}1*/
/*{{{1 FIFO Pool */

Z_GROUP_EXPORT(fifo) {
    Z_TEST(fifo_pool, "fifo_pool:allocate an amount near pool page size") {
        int page_size = 1 << 19;
        mem_pool_t *pool = mem_fifo_pool_new("fifo.fifo_pool", page_size);
        char vtest[2 * page_size];
        char *v;

        Z_ASSERT(pool);
        p_clear(&vtest, 1);

        v = mp_new(pool, char, page_size - 20);
        Z_ASSERT_ZERO(memcmp(v, vtest, page_size - 20));
        mp_delete(pool, &v);

        v = mp_new(pool, char, page_size);
        Z_ASSERT_ZERO(memcmp(v, vtest, page_size));
        mp_delete(pool, &v);

        v = mp_new(pool, char, page_size + 20);
        Z_ASSERT_ZERO(memcmp(v, vtest, page_size + 20));
        mp_delete(pool, &v);

        mem_fifo_pool_delete(&pool);
    } Z_TEST_END;
} Z_GROUP_END;

/*1}}}*/
/*{{{1 Memstack */

Z_GROUP_EXPORT(core_mem_stack) {
    Z_TEST(big_alloc_mean, "non regression on #39120") {
        mem_stack_pool_t sp;

        mem_stack_pool_init(&sp, "core_mem_stack.big_alloc_mean", 0, 0);
        mem_stack_pool_push(&sp);

        /* First big allocation to set a big allocation mean */
        Z_ASSERT_P(mp_new_raw(&sp.mp, char, 50 << 20));
        /* Second big allocation to make the allocator abort */
        Z_ASSERT_P(mp_new_raw(&sp.mp, char, 50 << 20));

        mem_stack_pool_pop(&sp);
        mem_stack_pool_wipe(&sp);
    } Z_TEST_END;

    Z_TEST(new_delete, "test mem_stack_new/mem_stack_delete") {
        lstr_t s;
        mem_pool_t *sp = mem_stack_new("core_mem_stack.new_delete", 0);

        mem_stack_push(sp);
        s = mp_lstr_fmt(
            sp, "C'qui est embêtant dans les oiseaux c'est le bec."
        );
        Z_ASSERT_P(s.s);
        mem_stack_pop(sp);
        mem_stack_delete(&sp);
    } Z_TEST_END;
} Z_GROUP_END;

/*}}}1*/
/*{{{1 Memring */

Z_GROUP_EXPORT(core_mem_ring) {
    static const size_t alloc_size = 50U << 20;

    Z_TEST(
        release_active, "release the active frame after the frame before it"
    ) {
        mem_pool_t *rp = mem_ring_new("core_mem_ring.release_active", 0);
        const void *f1;
        const void *f2;
        const void *f3;
        char *data;

        f1 = mem_ring_newframe(rp);
        data = z_alloc_fill(rp, 16, 'a');
        mem_ring_seal(rp);
        f2 = mem_ring_newframe(rp);
        z_alloc_fill(rp, 16, 'b');
        mem_ring_seal(rp);
        f3 = mem_ring_newframe(rp);
        z_alloc_fill(rp, 16, 'c');

        /* Release the middle frame, then the active one. */
        mem_ring_release(f2);
        mem_ring_release(f3);

        /* The pool must accept a new frame. */
        f3 = mem_ring_newframe(rp);
        z_alloc_fill(rp, 16, 'c');
        Z_HELPER_RUN(z_check_fill(data, 16, 'a'));
        mem_ring_release(f3);
        mem_ring_release(f1);
        mem_ring_delete(&rp);
    } Z_TEST_END;

    Z_TEST(big_alloc_mean, "non regression on #39120") {
        mem_pool_t *rp = mem_ring_new("core_mem_ring.big_alloc_mean", 0);
        const void *rframe = mem_ring_newframe(rp);

        /* First big allocation to set a big allocation mean */
        Z_ASSERT_P(mp_new_raw(rp, char, alloc_size));
        /* Second big allocation to make the allocator abort */
        Z_ASSERT_P(mp_new_raw(rp, char, alloc_size));

        mem_ring_release(rframe);
        mem_ring_delete(&rp);
    } Z_TEST_END;

    Z_TEST(reset_idle_big_pool, "non regression on #121146") {
        mem_pool_t *rp = mem_ring_new("core_mem_ring.reset_idle_big_pool", 0);
        const void *rframe = mem_ring_newframe(rp);
        size_t held;

        /* A single big frame, released long before 256 frames are opened.
         * The pool must give the memory back at once. */
        Z_ASSERT_P(mp_new_raw(rp, char, alloc_size));
        held = mem_ring_memory_footprint(rp);
        Z_ASSERT_GT(held, alloc_size);

        mem_ring_release(rframe);
        Z_ASSERT_LT(mem_ring_memory_footprint(rp), held / 2);

        mem_ring_delete(&rp);
    } Z_TEST_END;

    Z_TEST(reset_big_pool_once_a_minute) {
        mem_pool_t *rp = mem_ring_new("core_mem_ring.reset_once", 0);
        const void *rframe;
        size_t held;

        /* The first big frame resets the pool, the next one within a
         * minute keeps its blocks for the frames that follow. */
        for (int i = 0; i < 2; i++) {
            rframe = mem_ring_newframe(rp);
            Z_ASSERT_P(mp_new_raw(rp, char, alloc_size));
            mem_ring_release(rframe);
        }
        held = mem_ring_memory_footprint(rp);
        Z_ASSERT_GT(held, alloc_size);

        mem_ring_try_reset(rp);
        Z_ASSERT_EQ(mem_ring_memory_footprint(rp), held);

        mem_ring_delete(&rp);
    } Z_TEST_END;
} Z_GROUP_END;

/*}}}1*/
