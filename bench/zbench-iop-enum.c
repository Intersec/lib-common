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

/* Cost of the strict enum check: each value exists twice, once typed with a
 * strict enum and once with the same enum marked @nonStrict. The non-strict
 * one does what an enum without @strict did before enums became strict by
 * default. */

#include <lib-common/iop-json.h>
#include <lib-common/iop-rpc.h>
#include <lib-common/iop-yaml.h>
#include <lib-common/unix.h>
#include <lib-common/zbenchmark.h>

#include "zbench_iop_enum.iop.h"

#define ARRAY_LEN 1024
#define NB_ITEMS 8
#define IC_BATCH 1000

static struct {
    int nb_replies;
} zbench_g;
#define _G zbench_g

/* {{{ IChannel */

/* The implementation and the reply callback of one RPC of the bench. */
#define BENCH_RPC(_rpc)                                                      \
    static void IOP_RPC_IMPL(zbench_iop_enum__bench_mod, bench, _rpc)        \
    {                                                                        \
        ic_reply(ic, slot, zbench_iop_enum__bench_mod, bench, _rpc, .i = 0); \
    }                                                                        \
                                                                             \
    static void IOP_RPC_CB(zbench_iop_enum__bench_mod, bench, _rpc)          \
    {                                                                        \
        if (status != IC_MSG_OK) {                                           \
            e_panic(#_rpc ": status %d", status);                            \
        }                                                                    \
        _G.nb_replies++;                                                     \
    }

BENCH_RPC(send_strict)
BENCH_RPC(send_loose)

static void dummy_on_event(ichannel_t *ic, ic_event_t evt)
{
}

/* Send IC_BATCH queries in each measure, then wait for all the replies. */
#define BENCH_IC(_name, _ic, _rpc, _v)                                       \
    ZBENCH(_name){ZBENCH_LOOP(){ZBENCH_MEASURE(){_G.nb_replies = 0;          \
    for (int _i = 0; _i < IC_BATCH; _i++) {                                  \
        ic_query2_p(                                                         \
            _ic, ic_msg_new(0), zbench_iop_enum__bench_mod, bench, _rpc, _v  \
        );                                                                   \
    }                                                                        \
    while (_G.nb_replies < IC_BATCH) {                                       \
        el_loop_timeout(100);                                                \
    }                                                                        \
    }                                                                        \
    ZBENCH_MEASURE_END                                                       \
    }                                                                        \
    ZBENCH_LOOP_END                                                          \
    }                                                                        \
    ZBENCH_END

/* }}} */

typedef struct encoded_t {
    lstr_t bin;
    lstr_t json;
    lstr_t yaml;
} encoded_t;

static encoded_t t_encode(const iop_struct_t *st, const void *v)
{
    encoded_t res;
    sb_t sb;

    res.bin = t_iop_bpack_struct(st, v);

    t_sb_init(&sb, 1 << 10);
    iop_sb_jpack(&sb, st, v, IOP_JPACK_MINIMAL);
    res.json = LSTR_SB_V(&sb);

    t_sb_init(&sb, 1 << 10);
    t_iop_sb_ypack(&sb, st, v, NULL);
    res.yaml = LSTR_SB_V(&sb);

    return res;
}

/* Run `_stmt` `_nb` times in each measure. */
#define BENCH(_name, _nb, _stmt)                                             \
    ZBENCH(_name){ZBENCH_LOOP(){                                             \
        ZBENCH_MEASURE(){for (int _i = 0; _i < (_nb); _i++){t_scope;         \
                                                                             \
    _stmt;                                                                   \
    }                                                                        \
    }                                                                        \
    ZBENCH_MEASURE_END                                                       \
    }                                                                        \
    ZBENCH_LOOP_END                                                          \
    }                                                                        \
    ZBENCH_END

#define BENCH_OPS(_pfx, _nb, _st, _v, _enc)                                  \
    BENCH(_pfx##_bpack, _nb, {                                               \
        if (!t_iop_bpack_struct_flags(_st, _v, 0).s) {                       \
            e_panic("bpack");                                                \
        }                                                                    \
    });                                                                      \
    BENCH(_pfx##_bpack_strict, _nb, {                                        \
        if (!t_iop_bpack_struct_flags(_st, _v, IOP_BPACK_STRICT).s) {        \
            e_panic("bpack strict");                                         \
        }                                                                    \
    });                                                                      \
    BENCH(_pfx##_check, _nb, {                                               \
        if (iop_check_constraints_desc(_st, _v) < 0) {                       \
            e_panic("check");                                                \
        }                                                                    \
    });                                                                      \
    BENCH(_pfx##_bunpack, _nb, {                                             \
        void *out = NULL;                                                    \
                                                                             \
        if (iop_bunpack_ptr_flags(                                           \
                t_pool(), iop_env_ctx, _st, &out, ps_initlstr(&(_enc).bin),  \
                0                                                            \
            ) < 0)                                                           \
        {                                                                    \
            e_panic("bunpack");                                              \
        }                                                                    \
    });                                                                      \
    BENCH(_pfx##_junpack, _nb, {                                             \
        pstream_t ps = ps_initlstr(&(_enc).json);                            \
        void *out = NULL;                                                    \
                                                                             \
        if (t_iop_junpack_ptr_ps(iop_env_ctx, &ps, _st, &out, 0, NULL) <     \
            0) {                                                             \
            e_panic("junpack");                                              \
        }                                                                    \
    });                                                                      \
    BENCH(_pfx##_yunpack, _nb, {                                             \
        SB_1k(err);                                                          \
        pstream_t ps = ps_initlstr(&(_enc).yaml);                            \
        void *out = NULL;                                                    \
                                                                             \
        if (t_iop_yunpack_ptr_ps(                                            \
                iop_env_ctx, &ps, _st, &out, 0, NULL, &err                   \
            ) < 0)                                                           \
        {                                                                    \
            e_panic("yunpack: %pL", &err);                                   \
        }                                                                    \
    })

/* Fill the two twin values of a shape with the same integers. */
#define SET_KINDS(_v, _pfx)                                                  \
    do {                                                                     \
        (_v).k1 = _pfx##_A;                                                  \
        (_v).k2 = _pfx##_B;                                                  \
        (_v).k3 = _pfx##_C;                                                  \
        (_v).k4 = _pfx##_D;                                                  \
        (_v).k5 = _pfx##_E;                                                  \
        (_v).k6 = _pfx##_F;                                                  \
        (_v).k7 = _pfx##_G;                                                  \
        (_v).k8 = _pfx##_H;                                                  \
    } while (0)

ZBENCH_GROUP_EXPORT(iop_enum)
{
    t_scope;
    iop_env_t *iop_env = iop_env_new();
    zbench_iop_enum__strict_fields__t strict_fields;
    zbench_iop_enum__loose_fields__t loose_fields;
    zbench_iop_enum__strict_array__t strict_array;
    zbench_iop_enum__loose_array__t loose_array;
    zbench_iop_enum__strict_item__t strict_items[NB_ITEMS];
    zbench_iop_enum__loose_item__t loose_items[NB_ITEMS];
    zbench_iop_enum__strict_msg__t strict_msg;
    zbench_iop_enum__loose_msg__t loose_msg;
    encoded_t enc_strict_fields;
    encoded_t enc_loose_fields;
    encoded_t enc_strict_array;
    encoded_t enc_loose_array;
    encoded_t enc_strict_msg;
    encoded_t enc_loose_msg;
    const iop_struct_t *st_strict_fields = &zbench_iop_enum__strict_fields__s;
    const iop_struct_t *st_loose_fields = &zbench_iop_enum__loose_fields__s;
    const iop_struct_t *st_strict_array = &zbench_iop_enum__strict_array__s;
    const iop_struct_t *st_loose_array = &zbench_iop_enum__loose_array__s;
    const iop_struct_t *st_strict_msg = &zbench_iop_enum__strict_msg__s;
    const iop_struct_t *st_loose_msg = &zbench_iop_enum__loose_msg__s;

    IOP_REGISTER_PACKAGES(iop_env, &zbench_iop_enum__pkg);
    {
        iop_env_ctx_scope(iop_env, iop_env_ctx);

        iop_init(zbench_iop_enum__strict_fields, &strict_fields);
        iop_init(zbench_iop_enum__loose_fields, &loose_fields);
        SET_KINDS(strict_fields, STRICT_KIND);
        SET_KINDS(loose_fields, LOOSE_KIND);

        strict_array.tab =
            T_IOP_ARRAY_NEW(zbench_iop_enum__strict_kind, ARRAY_LEN);
        loose_array.tab =
            T_IOP_ARRAY_NEW(zbench_iop_enum__loose_kind, ARRAY_LEN);
        for (int i = 0; i < ARRAY_LEN; i++) {
            strict_array.tab.tab[i] = i % 8;
            loose_array.tab.tab[i] = i % 8;
        }

        for (int i = 0; i < NB_ITEMS; i++) {
            strict_items[i] = (zbench_iop_enum__strict_item__t){
                .id = i,
                .name = LSTR_IMMED("item"),
                .kind = i % 8,
            };
            loose_items[i] = (zbench_iop_enum__loose_item__t){
                .id = i,
                .name = LSTR_IMMED("item"),
                .kind = i % 8,
            };
        }
        strict_msg = (zbench_iop_enum__strict_msg__t){
            .id = 1234567890123,
            .version = 3,
            .src = LSTR_IMMED("source-endpoint"),
            .dst = LSTR_IMMED("destination-endpoint"),
            .payload = LSTR_IMMED("0123456789abcdef0123456789abcdef"),
            .urgent = true,
            .score = 0.75,
            .kind = STRICT_KIND_C,
            .prev_kind = OPT(STRICT_KIND_B),
            .items = IOP_TYPED_ARRAY(
                zbench_iop_enum__strict_item, strict_items, NB_ITEMS
            ),
        };
        loose_msg = (zbench_iop_enum__loose_msg__t){
            .id = 1234567890123,
            .version = 3,
            .src = LSTR_IMMED("source-endpoint"),
            .dst = LSTR_IMMED("destination-endpoint"),
            .payload = LSTR_IMMED("0123456789abcdef0123456789abcdef"),
            .urgent = true,
            .score = 0.75,
            .kind = LOOSE_KIND_C,
            .prev_kind = OPT(LOOSE_KIND_B),
            .items = IOP_TYPED_ARRAY(
                zbench_iop_enum__loose_item, loose_items, NB_ITEMS
            ),
        };

        enc_strict_fields = t_encode(st_strict_fields, &strict_fields);
        enc_loose_fields = t_encode(st_loose_fields, &loose_fields);
        enc_strict_array = t_encode(st_strict_array, &strict_array);
        enc_loose_array = t_encode(st_loose_array, &loose_array);
        enc_strict_msg = t_encode(st_strict_msg, &strict_msg);
        enc_loose_msg = t_encode(st_loose_msg, &loose_msg);

        BENCH_OPS(
            fields_strict, 10000, st_strict_fields, &strict_fields,
            enc_strict_fields
        );
        BENCH_OPS(
            fields_loose, 10000, st_loose_fields, &loose_fields,
            enc_loose_fields
        );
        BENCH_OPS(
            array_strict, 100, st_strict_array, &strict_array,
            enc_strict_array
        );
        BENCH_OPS(
            array_loose, 100, st_loose_array, &loose_array, enc_loose_array
        );
        BENCH_OPS(
            msg_strict, 10000, st_strict_msg, &strict_msg, enc_strict_msg
        );
        BENCH_OPS(msg_loose, 10000, st_loose_msg, &loose_msg, enc_loose_msg);
    }

    /* IChannel: a local channel checks the constraints of the arguments
     * and the reply; a remote one packs and unpacks them. */
    MODULE_REQUIRE(ic);
    {
        qm_t(ic_cbs) impl = QM_INIT(ic_cbs, impl);
        ichannel_t ic_local;
        ichannel_t *ic_client = ic_new();
        ichannel_t *ic_server = ic_new();
        int sv[2];

        ic_register(&impl, zbench_iop_enum__bench_mod, bench, send_strict);
        ic_register(&impl, zbench_iop_enum__bench_mod, bench, send_loose);

        ic_init(&ic_local);
        ic_local.iop_env = iop_env;
        ic_set_local(&ic_local, false);
        ic_local.impl = &impl;

        ic_client->no_autodel = ic_server->no_autodel = true;
        ic_client->iop_env = ic_server->iop_env = iop_env;
        ic_client->on_event = ic_server->on_event = &dummy_on_event;
        ic_server->impl = &impl;
        if (socketpairx(AF_UNIX, SOCK_STREAM, 0, O_NONBLOCK, sv) < 0) {
            e_panic("socketpair: %m");
        }
        ic_spawn(ic_client, sv[0], NULL);
        ic_spawn(ic_server, sv[1], NULL);

        BENCH_IC(ic_local_msg_strict, &ic_local, send_strict, &strict_msg);
        BENCH_IC(ic_local_msg_loose, &ic_local, send_loose, &loose_msg);
        BENCH_IC(ic_remote_msg_strict, ic_client, send_strict, &strict_msg);
        BENCH_IC(ic_remote_msg_loose, ic_client, send_loose, &loose_msg);

        ic_delete(&ic_client);
        ic_delete(&ic_server);
        ic_wipe(&ic_local);
        qm_wipe(ic_cbs, &impl);
    }
    MODULE_RELEASE(ic);
    iop_env_delete(&iop_env);
}
ZBENCH_GROUP_END

int main(int argc, char **argv)
{
    return zbenchmark_main(argc, argv);
}
