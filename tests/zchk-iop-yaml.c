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

#include <math.h>

#include <lib-common/z.h>
#include <lib-common/iop.h>
#include <lib-common/iop-yaml.h>
#include <lib-common/iop-json.h>
#include "iop/tstiop.iop.h"
#include "iop/tstiop_typedef.iop.h"

/* {{{ IOP testing helpers */

static void t_z_yaml_pack_struct(
    const iop_struct_t *st, const void *v, unsigned flags, sb_t *out
)
{
    /* XXX: Use a small t_sb here to force a realloc during (un)packing
     *      and detect possible illegal usage of the t_pool in the
     *      (un)packing functions. */
    t_sb_init(out, 10);

    /* packing */
    if (flags == 0) {
        t_iop_sb_ypack(out, st, v, NULL);
    } else {
        t_iop_sb_ypack_with_flags(out, st, v, NULL, flags);
    }
}

static int iop_yaml_test_unpack_error(
    const iop_env_t *iop_env, const iop_struct_t *st, unsigned flags,
    const char *yaml, const char *expected_err, bool exact_match
)
{
    t_scope;
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    pstream_t ps;
    void *res = NULL;
    int ret;
    SB_1k(err);

    ps = ps_initstr(yaml);
    ret = t_iop_yunpack_ptr_ps(iop_env_ctx, &ps, st, &res, flags, NULL, &err);
    Z_ASSERT_NEG(ret, "YAML unpacking unexpected success");
    if (exact_match) {
        Z_ASSERT_STREQUAL(err.data, expected_err);
    } else {
        Z_ASSERT(
            lstr_contains(LSTR_SB_V(&err), LSTR(expected_err)),
            "error mismatch: `%s` not contained in `%pL`", expected_err, &err
        );
    }

    Z_HELPER_END;
}

static int iop_yaml_test_unpack(
    const iop_env_t *nonnull iop_env, const iop_struct_t *nonnull st,
    unsigned flags, const char *nonnull yaml, const char *nullable new_yaml
)
{
    t_scope;
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    yaml__document_presentation__t *pres;
    const char *path;
    pstream_t ps;
    void *res = NULL;
    void *file_res = NULL;
    int ret;
    SB_1k(err);
    SB_1k(packed);

    ps = ps_initstr(yaml);
    ret =
        t_iop_yunpack_ptr_ps(iop_env_ctx, &ps, st, &res, flags, &pres, &err);
    Z_ASSERT_N(ret, "YAML unpacking error: %pL", &err);

    t_z_yaml_pack_struct(st, res, 0, &packed);
    Z_ASSERT_STREQUAL(new_yaml ?: yaml, packed.data);

    /* Test iop_ypack_file / t_iop_yunpack_file */
    path = t_fmt("%*pM/tstyaml.yml", LSTR_FMT_ARG(z_tmpdir_g));
    Z_ASSERT_N(iop_ypack_file(path, st, res, pres, &err), "%pL", &err);
    Z_ASSERT_N(
        t_iop_yunpack_ptr_file(
            iop_env_ctx, path, st, &file_res, 0, NULL, &err
        ),
        "%pL", &err
    );
    Z_ASSERT_IOPEQUAL_DESC(st, res, file_res);

    Z_HELPER_END;
}

static int iop_yaml_test_pack(
    const iop_env_t *iop_env, const iop_struct_t *st, const void *value,
    unsigned flags, bool test_unpack, bool must_be_equal, const char *expected
)
{
    t_scope;
    t_SB_1k(sb);
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    void *unpacked = NULL;
    SB_1k(err);

    t_z_yaml_pack_struct(st, value, flags, &sb);
    Z_ASSERT_STREQUAL(sb.data, expected);

    if (test_unpack) {
        pstream_t ps = ps_initsb(&sb);

        Z_ASSERT_N(
            t_iop_yunpack_ptr_ps(
                iop_env_ctx, &ps, st, &unpacked, 0, NULL, &err
            ),
            "YAML unpacking error (%s): %pL", st->fullname.s, &err
        );
        if (must_be_equal) {
            Z_ASSERT(iop_equals_desc(st, value, unpacked));
        }
    }

    Z_HELPER_END;
}

/* Unpack a file that sets the variable "x" to \p value and includes the file
 * \p uses, as a tstiop.MyStructAOpt. Pack the value again with \p flags in
 * a new directory, check the variables that the including file sets, and
 * check that the output reads back to the same value.
 */
static int iop_yaml_test_pack_variable(
    const iop_env_t *nonnull iop_env, unsigned flags,
    const char *nonnull value, const char *nonnull uses,
    const char *nonnull exp_value
)
{
    t_scope;
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    const iop_struct_t *st = &tstiop__my_struct_a_opt__s;
    const char *dir = t_fmt("%*pM", LSTR_FMT_ARG(z_tmpdir_g));
    const char *outdir = t_fmt("%s/pv_out", dir);
    yaml__document_presentation__t *pres;
    yaml_pack_env_t *pack_env;
    yaml_data_t data;
    void *res = NULL;
    void *out_res = NULL;
    SB_1k(sb);
    SB_1k(err);

    sb_set(&sb, uses, strlen(uses));
    Z_ASSERT_N(sb_write_file(&sb, t_fmt("%s/pv_uses.yml", dir)));
    sb_setf(&sb, "!include:pv_uses.yml\nvariables:\n  x: %s\n", value);
    Z_ASSERT_N(sb_write_file(&sb, t_fmt("%s/pv_root.yml", dir)));
    Z_ASSERT_N(
        t_iop_yunpack_ptr_file(
            iop_env_ctx, t_fmt("%s/pv_root.yml", dir), st, &res, 0, &pres,
            &err
        ),
        "%pL", &err
    );

    t_iop_to_yaml_data(st, res, &data);
    pack_env = t_yaml_pack_env_new();
    yaml_pack_env_set_flags(pack_env, flags);
    t_yaml_pack_env_set_presentation(pack_env, pres);
    Z_ASSERT_N(
        t_yaml_pack_env_set_outdir(pack_env, outdir, &err), "%pL", &err
    );
    Z_ASSERT_N(
        t_yaml_pack_file(pack_env, "pv_root.yml", &data, &err), "%pL", &err
    );
    sb_reset(&sb);
    Z_ASSERT_N(sb_read_file(&sb, t_fmt("%s/pv_root.yml", outdir)));
    Z_ASSERT_STREQUAL(
        sb.data,
        t_fmt("!include:pv_uses.yml\nvariables:\n  x: %s\n", exp_value)
    );

    Z_ASSERT_N(
        t_iop_yunpack_ptr_file(
            iop_env_ctx, t_fmt("%s/pv_root.yml", outdir), st, &out_res, 0,
            NULL, &err
        ),
        "%pL", &err
    );
    Z_ASSERT_IOPEQUAL_DESC(st, res, out_res);

    Z_HELPER_END;
}

static int z_test_json_subfiles_conversion(
    const iop_env_t *iop_env, const iop_json_subfile__array_t *json_subfiles,
    const iop_struct_t *st, const void *value, const char *yaml_expected,
    const char *flat_subfiles_expected
)
{
    t_scope;
    SB_1k(err);
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    yaml__document_presentation__t *pres;
    yaml__document_presentation__t expected_pres;
    pstream_t ps;
    qv_t(lstr) expected_subfiles;
    qv_t(lstr) subfiles;

    pres = t_build_yaml_pres_from_json_subfiles(
        iop_env_ctx, json_subfiles, st, value
    );

    /* parse yaml to get expected pres */
    ps = ps_initstr(yaml_expected);
    Z_ASSERT_N(
        t_iop_yunpack_ps(
            iop_env_ctx, &ps, &yaml__document_presentation__s, &expected_pres,
            0, NULL, &err
        ),
        "cannot unpack: %pL", &err
    );
    Z_ASSERT_IOPEQUAL(yaml__document_presentation, pres, &expected_pres);

    /* Get flat subfiles from pres and compare with expected */
    ps = ps_initstr(flat_subfiles_expected);
    t_qv_init(&expected_subfiles, 0);
    ps_get_csv_line(t_pool(), &ps, ';', -1, &expected_subfiles, NULL);

    t_qv_init(&subfiles, 0);
    t_yaml_pres_get_flat_subfiles(pres, &subfiles);

    Z_ASSERT_EQ(subfiles.len, expected_subfiles.len);
    for (int i = 0; i < subfiles.len; i++) {
        Z_ASSERT_LSTREQUAL(subfiles.tab[i], expected_subfiles.tab[i]);
    }

    Z_HELPER_END;
}

/* }}} */
/* }}} */

/* }}} */

Z_GROUP_EXPORT(iop_yaml) {
    iop_env_t *iop_env;

    iop_env = iop_env_new();
    IOP_REGISTER_PACKAGES(iop_env, &tstiop__pkg);
    MODULE_REQUIRE(iop_yaml);

    Z_TEST(pack_flags) { /* {{{ */
        t_scope;
        tstiop__struct_jpack_flags__t st_jpack;
        tstiop__my_class1__t my_class_1;
        tstiop__my_class2__t my_class_2;
        tstiop__my_class2_priv__t my_class_2_priv;
        unsigned flags = 0;

        iop_init(tstiop__struct_jpack_flags, &st_jpack);
        iop_init(tstiop__my_class1, &my_class_1);
        iop_init(tstiop__my_class2, &my_class_2);
        iop_init(tstiop__my_class2_priv, &my_class_2_priv);

#define TST_FLAGS(_flags, _test_unpack, _must_be_equal, _exp)                \
    Z_HELPER_RUN(iop_yaml_test_pack(                                         \
        iop_env, &tstiop__struct_jpack_flags__s, &st_jpack, _flags,          \
        _test_unpack, _must_be_equal, _exp                                   \
    ))

        /* default is to skip everything optional */
        TST_FLAGS(0, true, true, "{}");
        /* NO_WHITESPACES is not valid for YAML */
        TST_FLAGS(
            IOP_JPACK_NO_WHITESPACES, true, true,
            "def: 1\n"
            "rep: []"
        );
        TST_FLAGS(
            IOP_JPACK_NO_TRAILING_EOL, true, true,
            "def: 1\n"
            "rep: []"
        );

        /* SKIP_DEFAULT */
        TST_FLAGS(IOP_JPACK_SKIP_DEFAULT, true, true, "rep: []");
        st_jpack.def = 2;
        TST_FLAGS(
            flags | IOP_JPACK_SKIP_DEFAULT, true, true,
            "def: 2\n"
            "rep: []"
        );
        st_jpack.def = 1;

        /* SKIP_EMPTY_ARRAYS */
        TST_FLAGS(flags | IOP_JPACK_SKIP_EMPTY_ARRAYS, true, true, "def: 1");
        st_jpack.rep.tab = &st_jpack.def;
        st_jpack.rep.len = 1;
        TST_FLAGS(
            flags | IOP_JPACK_SKIP_EMPTY_ARRAYS, true, true,
            "def: 1\n"
            "rep:\n"
            "  - 1"
        );
        st_jpack.rep.len = 0;
        flags |= IOP_JPACK_SKIP_EMPTY_ARRAYS;

        /* SKIP_OPTIONAL_CLASS_NAME */
        st_jpack.my_class = &my_class_1;
        TST_FLAGS(
            flags, false, true,
            "def: 1\n"
            "myClass: !tstiop.MyClass1\n"
            "  int1: 0"
        );
        TST_FLAGS(
            flags | IOP_JPACK_SKIP_OPTIONAL_CLASS_NAMES, false, true,
            "def: 1\n"
            "myClass:\n"
            "  int1: 0"
        );
        st_jpack.my_class = &my_class_2.super;
        TST_FLAGS(
            flags | IOP_JPACK_SKIP_OPTIONAL_CLASS_NAMES, false, true,
            "def: 1\n"
            "myClass: !tstiop.MyClass2\n"
            "  int1: 0\n"
            "  int2: 0"
        );

        /* SKIP_CLASS_NAMES is not valid for YAML */
        TST_FLAGS(
            flags | IOP_JPACK_SKIP_CLASS_NAMES, false, false,
            "def: 1\n"
            "myClass: !tstiop.MyClass2\n"
            "  int1: 0\n"
            "  int2: 0"
        );
        st_jpack.my_class = NULL;

        /* SKIP_PRIVATE */
        OPT_SET(st_jpack.priv, 12);
        TST_FLAGS(
            flags, false, true,
            "priv: 12\n"
            "def: 1"
        );
        TST_FLAGS(flags | IOP_JPACK_SKIP_PRIVATE, false, false, "def: 1");

        /* a private class is packed when the private data is kept */
        st_jpack.my_class = &my_class_2_priv.super.super;
        TST_FLAGS(
            flags, false, true,
            "priv: 12\n"
            "def: 1\n"
            "myClass: !tstiop.MyClass2Priv\n"
            "  int1: 0\n"
            "  int2: 0"
        );
        st_jpack.my_class = NULL;

#undef TST_FLAGS
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_file_with_flags) { /* {{{ */
        t_scope;
        iop_env_ctx_scope(iop_env, iop_env_ctx);
        tstiop__struct_jpack_flags__t orig;
        void *unpacked = NULL;
        const char *path;
        SB_1k(content);
        SB_1k(err);

        iop_init(tstiop__struct_jpack_flags, &orig);

        /* iop_ypack_file skips defaults: doc is empty. */
        path = t_fmt("%*pM/tstyaml-default.yml", LSTR_FMT_ARG(z_tmpdir_g));
        Z_ASSERT_N(
            iop_ypack_file(
                path, &tstiop__struct_jpack_flags__s, &orig, NULL, &err
            ),
            "%pL", &err
        );
        Z_ASSERT_N(sb_read_file(&content, path));
        Z_ASSERT_STREQUAL(content.data, "{}\n");

        /* Dropping SKIP_DEFAULT from the mask makes defaults appear. */
        sb_reset(&content);
        path = t_fmt("%*pM/tstyaml-full.yml", LSTR_FMT_ARG(z_tmpdir_g));
        Z_ASSERT_N(
            iop_ypack_file_with_flags(
                path, 0644, &tstiop__struct_jpack_flags__s, &orig, NULL,
                IOP_JPACK_SKIP_EMPTY_ARRAYS | IOP_JPACK_SKIP_EMPTY_STRUCTS |
                    IOP_JPACK_SKIP_OPTIONAL_CLASS_NAMES,
                &err
            ),
            "%pL", &err
        );
        Z_ASSERT_N(sb_read_file(&content, path));
        Z_ASSERT_STREQUAL(content.data, "def: 1\n");

        /* The produced YAML still unpacks to the same struct. */
        Z_ASSERT_N(
            t_iop_yunpack_ptr_file(
                iop_env_ctx, path, &tstiop__struct_jpack_flags__s, &unpacked,
                0, NULL, &err
            ),
            "%pL", &err
        );
        Z_ASSERT_IOPEQUAL_DESC(
            &tstiop__struct_jpack_flags__s, &orig, unpacked
        );
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_string) { /* {{{ */
        tstiop__my_union_a__t obj;
        const char invalid_utf8[3] = {0xC0, 0x21, '\0'};

        obj = IOP_UNION(tstiop__my_union_a, us, LSTR(""));

#define TST(str, _exp, _must_be_equal)                                       \
    do {                                                                     \
        obj.us = LSTR(str);                                                  \
        Z_HELPER_RUN(iop_yaml_test_pack(                                     \
            iop_env, &tstiop__my_union_a__s, &obj, 0, true,                  \
            (_must_be_equal), (_exp)                                         \
        ));                                                                  \
    } while (0)

        /* test cases when packing surrounds the string with quotes */

        /* for empty string */
        TST("", "us: \"\"", true);

        /* when starting with -, '&', '*' or '!' */
        TST("- muda", "us: \"- muda\"", true);
        TST("mu - da", "us: mu - da", true);
        TST("&muda", "us: \"&muda\"", true);
        TST("mu&da", "us: mu&da", true);
        TST("*muda", "us: \"*muda\"", true);
        TST("mu*da", "us: mu*da", true);
        TST("!muda", "us: \"!muda\"", true);
        TST("mu!da", "us: mu!da", true);

        /* when starting with '[' or '{' */
        TST("[mu\\da", "us: \"[mu\\\\da\"", true);
        TST("]mu\\da", "us: ]mu\\da", true);
        TST("{mu\\da", "us: \"{mu\\\\da\"", true);
        TST("}mu\\da", "us: }mu\\da", true);

        /* when containing ':' or '#' */
        TST(":muda", "us: \":muda\"", true);
        TST(": muda", "us: \": muda\"", true);
        TST("mu:da", "us: \"mu:da\"", true);
        TST("mu: da", "us: \"mu: da\"", true);
        TST("#muda", "us: \"#muda\"", true);
        TST("# muda", "us: \"# muda\"", true);
        TST("mu#da", "us: \"mu#da\"", true);
        TST("mu# da", "us: \"mu# da\"", true);

        /* when containing quotes or \X characters */
        TST("mu\"da", "us: mu\"da", true);
        TST("\"muda", "us: \"\\\"muda\"", true);
        TST("mu\rda\t", "us: \"mu\\rda\\t\"", true);
        TST("\a \b \e \f \n \r \t \\ \v",
            "us: \"\\a \\b \\e \\f \\n \\r \\t \\\\ \\v\"", true);

        /* when containing spaces */
        TST("mu da", "us: mu da", true);
        TST(" muda", "us: \" muda\"", true);
        TST("muda ", "us: \"muda \"", true);
        TST(" ", "us: \" \"", true);
        TST("", "us: \"\"", true);

        /* with an invalid utf-8 character.
         * The unpacked object won't be equal to the packed one, as the
         * invalid character will be repacked as a valid utf-8 sequence */
        TST(invalid_utf8, "us: \"\\u00c0!\"", false);

        TST("\a \b \e \f \n \r \t \\ \v",
            "us: \"\\a \\b \\e \\f \\n \\r \\t \\\\ \\v\"", true);

        TST("mùda", "us: \"m\\u00f9da\"", true);

        /* when it would be parsed as something else */
        TST("~", "us: \"~\"", true);
        TST("null", "us: \"null\"", true);
        TST("NULL", "us: \"NULL\"", true);
        TST("Null", "us: \"Null\"", true);
        {
            /* an enum value named NULL reads back too */
            tstiop__yaml_keyword_struct__t kw = {
                .k = YAML_KEYWORD_NULL,
            };

            Z_HELPER_RUN(iop_yaml_test_pack(
                iop_env, &tstiop__yaml_keyword_struct__s, &kw, 0, true, true,
                "k: \"NULL\""
            ));

            /* The parser reads TRUE as a boolean and NAN as a double, but
             * a field of an enum type takes their text. */
            kw.k = YAML_KEYWORD_TRUE;
            Z_HELPER_RUN(iop_yaml_test_pack(
                iop_env, &tstiop__yaml_keyword_struct__s, &kw, 0, true, true,
                "k: TRUE"
            ));
            kw.k = YAML_KEYWORD_NAN;
            Z_HELPER_RUN(iop_yaml_test_pack(
                iop_env, &tstiop__yaml_keyword_struct__s, &kw, 0, true, true,
                "k: NAN"
            ));
        }
        TST("TruE", "us: TruE", true);
        TST("FalSe", "us: FalSe", true);

        TST("4.2", "us: 4.2", true);
        TST("42", "us: 42", true);
#undef TST
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_corner_cases) { /* {{{ */
        tstiop__my_struct_a_opt__t obj;

        iop_init(tstiop__my_struct_a_opt, &obj);

#define TST(_exp, _test_unpack, _must_be_equal)                              \
    do {                                                                     \
        Z_HELPER_RUN(iop_yaml_test_pack(                                     \
            iop_env, &tstiop__my_struct_a_opt__s, &obj, 0, (_test_unpack),   \
            (_must_be_equal), (_exp)                                         \
        ));                                                                  \
    } while (0)

        /* test special double values */
        OPT_SET(obj.m, INFINITY);
        TST("m: .Inf", true, true);
        OPT_SET(obj.m, -INFINITY);
        TST("m: -.Inf", true, true);
        OPT_SET(obj.m, NAN);
        TST("m: .NaN", true, true);
        OPT_CLR(obj.m);

        /* test unknown integer enum value */
        OPT_SET(obj.k, 42);
        /* cannot unpack because value will be invalid */
        TST("k: 42", false, false);

#undef TST
    } Z_TEST_END;
    /* }}} */
    Z_TEST(empty_struct_pack_flags) { /* {{{ */
        t_scope;
        tstiop__jpack_empty_struct__t empty_jpack;
        tstiop__struct_jpack_flags__t sub_st;
        tstiop__jpack_empty_cls_b__t clsb;
        tstiop__jpack_empty_cls_c__t clsc;
        unsigned flags = IOP_JPACK_MINIMAL;

        iop_init(tstiop__jpack_empty_struct, &empty_jpack);
        iop_init(tstiop__jpack_empty_cls_b, &clsb);
        empty_jpack.sub.cls = &clsb;

#define TST(_flags, _must_be_equal, _exp)                                    \
    Z_HELPER_RUN(iop_yaml_test_pack(                                         \
        iop_env, &tstiop__jpack_empty_struct__s, &empty_jpack, _flags,       \
        false, _must_be_equal, _exp                                          \
    ))

        TST(flags, true, "{}");

        OPT_SET(empty_jpack.sub.priv, 8);
        TST(flags, true,
            "sub:\n"
            "  priv: 8");
        TST(flags | IOP_JPACK_SKIP_PRIVATE, false, "{}");
        OPT_CLR(empty_jpack.sub.priv);

        OPT_SET(empty_jpack.sub.opt, 12);
        TST(flags, true,
            "sub:\n"
            "  opt: 12");
        OPT_CLR(empty_jpack.sub.opt);

        empty_jpack.sub.def = 99;
        TST(flags, true,
            "sub:\n"
            "  def: 99");
        empty_jpack.sub.def = 42;

        empty_jpack.sub.rep.tab = &empty_jpack.sub.def;
        empty_jpack.sub.rep.len = 1;
        TST(flags, true,
            "sub:\n"
            "  rep:\n"
            "    - 42");
        empty_jpack.sub.rep.len = 0;

        OPT_SET(empty_jpack.sub.req_st.opt, 65);
        TST(flags, true,
            "sub:\n"
            "  reqSt:\n"
            "    opt: 65");
        OPT_CLR(empty_jpack.sub.req_st.opt);

        iop_init(tstiop__struct_jpack_flags, &sub_st);
        empty_jpack.sub.opt_st = &sub_st;
        TST(flags, true,
            "sub:\n"
            "  optSt: {}");
        empty_jpack.sub.opt_st = NULL;

        clsb.a = 10;
        TST(flags, true,
            "sub:\n"
            "  cls:\n"
            "    a: 10");
        clsb.a = 1;

        iop_init(tstiop__jpack_empty_cls_c, &clsc);
        empty_jpack.sub.cls = &clsc.super;
        TST(flags, true,
            "sub:\n"
            "  cls: !tstiop.JpackEmptyClsC {}");
        empty_jpack.sub.cls = &clsb;

#undef TST
    } Z_TEST_END;

    /* }}} */
    Z_TEST(unpack_errors) { /* {{{ */
        t_scope;
        iop_env_ctx_scope(iop_env, iop_env_ctx);
        const iop_struct_t *st;
        const char *path;
        const char *expected_err;
        void *res = NULL;
        SB_1k(err);

#define TST_ERROR(_flags, _yaml, _error)                                     \
    Z_HELPER_RUN(iop_yaml_test_unpack_error(                                 \
        iop_env, st, (_flags), (_yaml), (_error), true                       \
    ))
#define TST(_flags, _yaml, _new_yaml)                                        \
    Z_HELPER_RUN(                                                            \
        iop_yaml_test_unpack(iop_env, st, (_flags), (_yaml), (_new_yaml))    \
    )

        st = &tstiop__full_opt__s;
#define ERR_COMMON "cannot unpack YAML as a `tstiop.FullOpt` IOP struct"

        /* --- Type mismatches --- */

        /* null -> scalar */
        TST_ERROR(
            0, "d: ~",
            "<string>:1:4: " ERR_COMMON ": cannot set field `d`: "
            "cannot set a null value in a field of type double\n"
            "d: ~\n"
            "   ^"
        );
        /* string -> scalar */
        TST_ERROR(
            0, "d: str",
            "<string>:1:4: " ERR_COMMON ": cannot set field `d`: "
            "cannot set a string value in a field of type double\n"
            "d: str\n"
            "   ^^^"
        );
        /* double -> scalar */
        TST_ERROR(
            0, "data: 4.2",
            "<string>:1:7: " ERR_COMMON ": cannot set field `data`: "
            "cannot set a double value in a field of type bytes\n"
            "data: 4.2\n"
            "      ^^^"
        );
        /* uint -> scalar */
        TST_ERROR(
            0, "data: 42",
            "<string>:1:7: " ERR_COMMON ": cannot set field `data`: "
            "cannot set an unsigned integer value in a field of type "
            "bytes\n"
            "data: 42\n"
            "      ^^"
        );
        /* int -> scalar */
        TST_ERROR(
            0, "s: -42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `s`: "
            "cannot set an integer value in a field of type string\n"
            "s: -42\n"
            "   ^^^"
        );
        /* bool -> scalar */
        TST_ERROR(
            0, "data: true",
            "<string>:1:7: " ERR_COMMON ": cannot set field `data`: "
            "cannot set a boolean value in a field of type bytes\n"
            "data: true\n"
            "      ^^^^"
        );
        /* seq -> scalar */
        TST_ERROR(
            0, "s: - 42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `s`: "
            "cannot set a sequence in a non-array field\n"
            "s: - 42\n"
            "   ^^^^"
        );
        /* seq -> struct */
        TST_ERROR(
            0, "- 42",
            "<string>:1:1: " ERR_COMMON ": "
            "cannot unpack a sequence into a struct\n"
            "- 42\n"
            "^^^^"
        );
        /* obj -> scalar */
        TST_ERROR(
            0, "s: a: 42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `s`: "
            "cannot set an object in a field of type string\n"
            "s: a: 42\n"
            "   ^^^^^"
        );
        /* scalar -> union */
        TST_ERROR(
            0, "un: true",
            "<string>:1:5: " ERR_COMMON ": cannot set field `un`: "
            "cannot set a boolean value in a field of type union\n"
            "un: true\n"
            "    ^^^^"
        );
        /* use of tag */
        TST_ERROR(
            0, "s: !str jojo",
            "<string>:1:4: " ERR_COMMON ": cannot set field `s`: "
            "specifying a tag on a string value is not allowed\n"
            "s: !str jojo\n"
            "   ^^^^"
        );

        /* --- OOB --- */

        /* byte */
#define ERR                                                                  \
    "<string>:1:5: " ERR_COMMON ": cannot set field `i8`: "                  \
    "the value is out of range for the field of type byte\n"

        TST_ERROR(
            0, "i8: 128",
            ERR "i8: 128\n"
                "    ^^^"
        );
        TST_ERROR(
            0, "i8: -129",
            ERR "i8: -129\n"
                "    ^^^^"
        );

        /* ubyte */
#undef ERR
#define ERR                                                                  \
    "<string>:1:5: " ERR_COMMON ": cannot set field `u8`: "                  \
    "the value is out of range for the field of type ubyte\n"
        TST_ERROR(
            0, "u8: 256",
            ERR "u8: 256\n"
                "    ^^^"
        );
        TST_ERROR(
            0, "u8: -1",
            ERR "u8: -1\n"
                "    ^^"
        );

        /* short */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `i16`: "                 \
    "the value is out of range for the field of type short\n"
        TST_ERROR(
            0, "i16: 32768",
            ERR "i16: 32768\n"
                "     ^^^^^"
        );
        TST_ERROR(
            0, "i16: -32769",
            ERR "i16: -32769\n"
                "     ^^^^^^"
        );

        /* ushort */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `u16`: "                 \
    "the value is out of range for the field of type ushort\n"
        TST_ERROR(
            0, "u16: 65536",
            ERR "u16: 65536\n"
                "     ^^^^^"
        );
        TST_ERROR(
            0, "u16: -1",
            ERR "u16: -1\n"
                "     ^^"
        );

        /* int */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `i32`: "                 \
    "the value is out of range for the field of type int\n"
        TST_ERROR(
            0, "i32: 2147483648",
            ERR "i32: 2147483648\n"
                "     ^^^^^^^^^^"
        );
        TST_ERROR(
            0, "i32: -2147483649",
            ERR "i32: -2147483649\n"
                "     ^^^^^^^^^^^"
        );

        /* uint */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `u32`: "                 \
    "the value is out of range for the field of type uint\n"
        TST_ERROR(
            0, "u32: 4294967296",
            ERR "u32: 4294967296\n"
                "     ^^^^^^^^^^"
        );
        TST_ERROR(
            0, "u32: -1",
            ERR "u32: -1\n"
                "     ^^"
        );

        /* long */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `i64`: "                 \
    "the value is out of range for the field of type long\n"
        TST_ERROR(
            0, "i64: 9223372036854775808",
            ERR "i64: 9223372036854775808\n"
                "     ^^^^^^^^^^^^^^^^^^^"
        );

        /* ulong */
#undef ERR
#define ERR                                                                  \
    "<string>:1:6: " ERR_COMMON ": cannot set field `u64`: "                 \
    "the value is out of range for the field of type ulong\n"
        TST_ERROR(
            0, "u64: -1",
            ERR "u64: -1\n"
                "     ^^"
        );

#undef ERR

        /* --- object field errors --- */

        /* unknown field in struct */
        TST_ERROR(
            0,
            "b: true\n"
            "z: 42",
            "<string>:2:1: " ERR_COMMON ": unknown field `z`\n"
            "z: 42\n"
            "^"
        );
        TST(IOP_UNPACK_IGNORE_UNKNOWN, "z: 42", "{}");

        /* missing field in struct */
        TST_ERROR(
            0, "st: i: 42",
            "<string>:1:5: " ERR_COMMON ": cannot set field `st`: "
            "cannot unpack YAML as a `tstiop.TestStruct` IOP struct: "
            "field `s` is invalid: missing mandatory field `s` in "
            "struct `tstiop.TestStruct`\n"
            "st: i: 42\n"
            "    ^^^^^"
        );

        /* using null for a struct with mandatory fields */
        TST_ERROR(
            0, "st: ~",
            "<string>:1:5: " ERR_COMMON ": cannot set field `st`: "
            "cannot unpack a null value into a struct with mandatory "
            "fields\n"
            "st: ~\n"
            "    ^"
        );

        /* multiple keys */
        TST_ERROR(
            0,
            "un: i: 42\n"
            "    s: foo",
            "<string>:1:5: " ERR_COMMON ": cannot set field `un`: "
            "cannot unpack YAML as a `tstiop.TestUnion` IOP union: "
            "a single key must be specified\n"
            "un: i: 42\n"
            "    ^ starting here"
        );

        /* wrong keys */
        TST_ERROR(
            0, "un: a: 42",
            "<string>:1:5: " ERR_COMMON ": cannot set field `un`: "
            "cannot unpack YAML as a `tstiop.TestUnion` IOP union: "
            "unknown field `a`\n"
            "un: a: 42\n"
            "    ^"
        );

        /* error on field unpacking */
        TST_ERROR(
            0, "un: i: foo",
            "<string>:1:8: " ERR_COMMON ": cannot set field `un`: "
            "cannot unpack YAML as a `tstiop.TestUnion` IOP union: "
            "cannot set field `i`: "
            "cannot set a string value in a field of type int\n"
            "un: i: foo\n"
            "       ^^^"
        );

        /* --- struct errors --- */

        /* wrong explicit tag */
        TST_ERROR(
            0, "!tstiop.FullDefVal i8: 1",
            "<string>:1:1: " ERR_COMMON ": "
            "wrong type `tstiop.FullDefVal` provided in tag, "
            "expected `tstiop.FullOpt`\n"
            "!tstiop.FullDefVal i8: 1\n"
            "^^^^^^^^^^^^^^^^^^"
        );

        /* --- class errors --- */

        /* abstract class */
        TST_ERROR(
            0, "o: i: 42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "`tstiop.TestClass` is abstract and cannot be unpacked\n"
            "o: i: 42\n"
            "   ^^^^^"
        );

        /* unknown class */
        TST_ERROR(
            0,
            "o: !foo\n"
            "  i: 42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "unknown type `foo` provided in tag, "
            "or not a child of `tstiop.TestClass`\n"
            "o: !foo\n"
            "   ^^^^"
        );

        /* unrelated class */
        TST_ERROR(
            0,
            "o: !tstiop.MyClass1\n"
            "  int1: 42",
            "<string>:1:4: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "unknown type `tstiop.MyClass1` provided in tag, "
            "or not a child of `tstiop.TestClass`\n"
            "o: !tstiop.MyClass1\n"
            "   ^^^^^^^^^^^^^^^^"
        );

        /* unknown class in a "_class" field */
        TST_ERROR(
            0,
            "o:\n"
            "  _class: foo\n"
            "  i: 42",
            "<string>:2:11: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "unknown type `foo` provided in `_class` field, "
            "or not a child of `tstiop.TestClass`\n"
            "  _class: foo\n"
            "          ^^^"
        );

        /* both a tag and a "_class" field */
        TST_ERROR(
            0,
            "o: !tstiop.TestClassChild\n"
            "  _class: tstiop.TestClassChild\n"
            "  i: 42",
            "<string>:2:3: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "the type cannot be given by both a tag and a `_class` field\n"
            "  _class: tstiop.TestClassChild\n"
            "  ^^^^^^"
        );

        /* as in IOP JSON, a struct or a union has no "_class" field */
        TST_ERROR(
            0,
            "un:\n"
            "  _class: tstiop.TestUnion\n"
            "  i: 42",
            "<string>:2:3: " ERR_COMMON ": cannot set field `un`: "
            "cannot unpack YAML as a `tstiop.TestUnion` IOP union: "
            "a single key must be specified\n"
            "  _class: tstiop.TestUnion\n"
            "  ^ starting here"
        );

        /* "_class" field that is not a string */
        TST_ERROR(
            0,
            "o:\n"
            "  _class: 42\n"
            "  i: 42",
            "<string>:2:11: " ERR_COMMON ": cannot set field `o`: "
            "cannot unpack YAML as a `tstiop.TestClass` IOP struct: "
            "the `_class` field must be a string\n"
            "  _class: 42\n"
            "          ^^"
        );

        st = &tstiop__struct_with_mandatory_abstract_object__s;
#undef ERR_COMMON
#define ERR_COMMON                                                           \
    "cannot unpack YAML as a `tstiop.StructWithMandatoryAbstractObject` "    \
    "IOP struct"

        /* missing mandatory (abstract) class field: reported as a validation
         * error, not a corrupt-stream error */
        TST_ERROR(
            0, "i1: 42",
            "<string>:1:1: " ERR_COMMON ": field `o` is invalid: "
            "missing mandatory field `o` in struct "
            "`tstiop.StructWithMandatoryAbstractObject`\n"
            "i1: 42\n"
            "^^^^^^"
        );

        st = &tstiop__my_class2__s;
#undef ERR_COMMON
#define ERR_COMMON "cannot unpack YAML as a `tstiop.MyClass2` IOP struct"

        /* same parent but not a child */
        TST_ERROR(
            0,
            "!tstiop.MyClass1\n"
            "int1: 42",
            "<string>:1:1: " ERR_COMMON ": "
            "provided tag `tstiop.MyClass1` is not a child of "
            "`tstiop.MyClass2`\n"
            "!tstiop.MyClass1\n"
            "^^^^^^^^^^^^^^^^"
        );

        st = &tstiop__struct_jpack_flags__s;
#undef ERR_COMMON
#define ERR_COMMON                                                           \
    "cannot unpack YAML as a `tstiop.StructJpackFlags` IOP struct"

        /* private field */
        TST_ERROR(
            IOP_UNPACK_FORBID_PRIVATE, "priv: 42\n",
            "<string>:1:1: " ERR_COMMON ": unknown field `priv`\n"
            "priv: 42\n"
            "^^^^"
        );

        /* private class */
        TST_ERROR(
            IOP_UNPACK_FORBID_PRIVATE,
            "myClass: !tstiop.MyClass2Priv\n"
            "  int1: 4\n"
            "  int2: 2",
            "<string>:1:10: " ERR_COMMON ": cannot set field `myClass`: "
            "cannot unpack YAML as a `tstiop.MyClass2Priv` IOP struct: "
            "`tstiop.MyClass2Priv` is private and cannot be "
            "unpacked\n"
            "myClass: !tstiop.MyClass2Priv\n"
            "         ^ starting here"
        );

        /* a string in a bytes field must be Base64 */
        st = &tstiop__my_struct_a_opt__s;
#undef ERR_COMMON
#define ERR_COMMON "cannot unpack YAML as a `tstiop.MyStructAOpt` IOP struct"
        TST_ERROR(
            0, "i: not base64!",
            "<string>:1:4: " ERR_COMMON ": cannot set field `i`: "
            "the value must be encoded in base64\n"
            "i: not base64!\n"
            "   ^^^^^^^^^^^"
        );

        /* as in IOP JSON, a struct has no "_class" field */
        TST_ERROR(
            0, "_class: tstiop.MyStructAOpt",
            "<string>:1:1: " ERR_COMMON ": unknown field `_class`\n"
            "_class: tstiop.MyStructAOpt\n"
            "^^^^^^"
        );

        /* test unpacking directly as a union */
        st = &tstiop__my_union_a__s;
#undef ERR_COMMON
#define ERR_COMMON "cannot unpack YAML as a `tstiop.MyUnionA` IOP union"

        /* wrong field */
        TST_ERROR(
            0, "o: ra\n",
            "<string>:1:1: " ERR_COMMON ": unknown field `o`\n"
            "o: ra\n"
            "^"
        );

        /* wrong tag */
        TST_ERROR(
            0, "!tstiop.MyUnion o: ra\n",
            "<string>:1:1: " ERR_COMMON ": wrong type `tstiop.MyUnion` "
            "provided in tag, expected `tstiop.MyUnionA`\n"
            "!tstiop.MyUnion o: ra\n"
            "^^^^^^^^^^^^^^^"
        );

        /* wrong data type */
        TST_ERROR(
            0, "yare yare\n",
            "<string>:1:1: " ERR_COMMON ": "
            "cannot unpack a string value into a union\n"
            "yare yare\n"
            "^^^^^^^^^"
        );

        /* test an error when unpacking a file: should display the filename */
        path = t_fmt(
            "%*pM/test-data/yaml/invalid_union.yml", LSTR_FMT_ARG(z_cmddir_g)
        );
        Z_ASSERT_NEG(
            t_iop_yunpack_ptr_file(iop_env_ctx, path, st, &res, 0, NULL, &err)
        );
        expected_err = t_fmt(
            "%s:1:1: " ERR_COMMON ": unknown field `o`\n"
            "o: ra\n"
            "^",
            path
        );
        Z_ASSERT_STREQUAL(err.data, expected_err);

        /* on unknown file */
        Z_ASSERT_NEG(t_iop_yunpack_ptr_file(
            iop_env_ctx, "foo.yml", st, &res, 0, NULL, &err
        ));
        Z_ASSERT_STREQUAL(
            err.data, "cannot read file foo.yml: "
                      "No such file or directory"
        );

        /* --- enum errors --- */

        st = &tstiop__struct_with_enum_strict__s;
#undef ERR_COMMON
#define ERR_COMMON                                                           \
    "cannot unpack YAML as a `tstiop.StructWithEnumStrict` IOP struct"

        /* invalid string */
        TST_ERROR(
            0, "e: D",
            "<string>:1:4: " ERR_COMMON ": cannot set field `e`: "
            "the value is not valid for the enum `EnumStrict`\n"
            "e: D\n"
            "   ^"
        );
        /* invalid number */
        TST_ERROR(
            0, "e: 999",
            "<string>:1:4: " ERR_COMMON ": cannot set field `e`: "
            "the value is not valid for the enum `EnumStrict`\n"
            "e: 999\n"
            "   ^^^"
        );
        TST_ERROR(
            0, "e: -10",
            "<string>:1:4: " ERR_COMMON ": cannot set field `e`: "
            "the value is not valid for the enum `EnumStrict`\n"
            "e: -10\n"
            "   ^^^"
        );
        /* overflow is handled, integer for enums is an int32 */
        TST_ERROR(
            0, "e: -5000000000",
            "<string>:1:4: " ERR_COMMON ": cannot set field `e`: "
            "the value is out of range for the field of type enum\n"
            "e: -5000000000\n"
            "   ^^^^^^^^^^^"
        );
        TST_ERROR(
            0, "e: 5000000000",
            "<string>:1:4: " ERR_COMMON ": cannot set field `e`: "
            "the value is out of range for the field of type enum\n"
            "e: 5000000000\n"
            "   ^^^^^^^^^^"
        );

        /* --- array errors --- */

        st = &tstiop__my_struct_a_opt__s;
#undef ERR_COMMON
#define ERR_COMMON "cannot unpack YAML as a `tstiop.MyStructAOpt` IOP struct"

        TST_ERROR(
            0, "u: - - 2",
            "<string>:1:6: " ERR_COMMON ": cannot set field `u`: "
            "cannot unpack an array as an element of an array, "
            "did you insert one too many - ?\n"
            "u: - - 2\n"
            "     ^^^"
        );

        /* an error on an alias points to the alias */
        TST_ERROR(
            0,
            "j: &x foo\n"
            "n: true\n"
            "a: *x",
            "<string>:3:4: " ERR_COMMON ": cannot set field `a`: "
            "cannot set a string value in a field of type int\n"
            "a: *x\n"
            "   ^^"
        );
        /* so does an error on its tag */
        TST_ERROR(
            0,
            "o: &x !tstiop.MyStructB { a: 1 }\n"
            "j: foo\n"
            "l: *x",
            "<string>:3:4: " ERR_COMMON ": cannot set field `l`: "
            "cannot unpack YAML as a `tstiop.MyUnionA` IOP union: wrong type "
            "`tstiop.MyStructB` provided in tag, expected `tstiop.MyUnionA`\n"
            "l: *x\n"
            "   ^^"
        );

#undef ERR_COMMON
#undef TST
#undef TST_ERROR
    } Z_TEST_END;
    /* }}} */
    Z_TEST(unpack) { /* {{{ */
#define TST(_st, _yaml, _new_yaml)                                           \
    Z_HELPER_RUN(                                                            \
        iop_yaml_test_unpack(iop_env, (_st), 0, (_yaml), (_new_yaml))        \
    )

        /* test a lot of different types */
        TST(&tstiop__my_struct_a__s,
            "a: -1\n"
            "b: 2\n"
            "cOfMyStructA: -3\n"
            "d: 4\n"
            "e: -5\n"
            "f: 6\n"
            "g: -7\n"
            "h: 8\n"
            "htab:\n"
            "  - 9\n"
            "  - 10\n"
            "i: !bin YmxvYg==\n"
            "j: foo\n"
            "xmlField: <b><bar /><foobar attr=\"value\">baz</foobar></b>\n"
            "k: B\n"
            "l:\n"
            "  ua: 11\n"
            "lr:\n"
            "  ub: 12\n"
            "cls2: !tstiop.MyClass3\n"
            "  int1: -13\n"
            "  int2: -14\n"
            "  int3: 15\n"
            "  bool1: true\n"
            "m: 1.5\n"
            "n: false\n"
            "p: 16\n"
            "q: 17\n"
            "r: 18\n"
            "s: 19\n"
            "t: 20",
            NULL);

        /* bytes, as the first data, packed into a small buffer */
        TST(&tstiop__my_struct_a_opt__s, "i: !bin YmxvYg==", NULL);

        /* test uint unpacking into different IOP number sizes */
        TST(&tstiop__my_struct_a_opt__s,
            "a: 5\n"
            "b: 5\n"
            "cOfMyStructA: 5\n"
            "d: 5\n"
            "e: 5\n"
            "f: 5\n"
            "g: 5\n"
            "h: 5",
            NULL);

        /* an alias of a number in a string field gives the text of the
         * anchored number */
        TST(&tstiop__my_struct_a_opt__s,
            "a: &x 01\n"
            "j: *x",
            "a: 1\n"
            "j: 01");

        /* keys can be quoted */
        TST(&tstiop__my_struct_a_opt__s,
            "\"a\": 1\n"
            "'b': 2",
            "a: 1\n"
            "b: 2");

        /* a string in a bytes field is Base64, as in IOP JSON */
        TST(&tstiop__my_struct_a_opt__s, "i: YmxvYg==", "i: !bin YmxvYg==");

        /* ~ can be used to indicate a field is present */
        TST(&tstiop__my_struct_a_opt__s, "v: ~", "v: {}");
        TST(&tstiop__my_struct_a_opt__s, "v: {}", NULL);
        /* ~ can also be used for optional void fields */
        TST(&tstiop__my_struct_a_opt__s, "w: ~", NULL);

        /* ~ can be unpacked into a struct */
        TST(&tstiop__my_struct_a_opt__s, "~", "{}");
        TST(&tstiop__jpack_empty_cls_a__s, "!tstiop.JpackEmptyClsC ~",
            "!tstiop.JpackEmptyClsC {}");
        TST(&tstiop__jpack_empty_cls_a__s, "!tstiop.JpackEmptyClsC {}", NULL);

        /* a tag can be specified for a struct too, but will be removed on
         * packing */
        TST(&tstiop__my_struct_a_opt__s, "!tstiop.MyStructAOpt ~", "{}");
        TST(&tstiop__my_struct_a_opt__s, "!tstiop.MyStructAOpt {}", "{}");
        /* idem for a union */
        TST(&tstiop__test_union__s, "!tstiop.TestUnion i: 42", "i: 42");
        TST(&tstiop__my_struct_a_opt__s,
            "l: !tstiop.MyUnionA\n"
            "  ua: 0",
            "l:\n"
            "  ua: 0");

        /* unpacking a class as a base class should work */
        TST(&tstiop__my_class2__s,
            "!tstiop.MyClass3\n"
            "int1: 1\n"
            "int2: 2\n"
            "int3: 3\n"
            "bool1: true\n"
            "string1: a",
            NULL);

        /* the type can be given by a "_class" field, as in IOP JSON. It is
         * repacked as a tag. */
        TST(&tstiop__my_class2__s,
            "_class: tstiop.MyClass3\n"
            "int1: 1\n"
            "int2: 2\n"
            "int3: 3\n"
            "bool1: true",
            "!tstiop.MyClass3\n"
            "int1: 1\n"
            "int2: 2\n"
            "int3: 3\n"
            "bool1: true");
        TST(&tstiop__my_class2__s,
            "int1: 1\n"
            "_class: tstiop.MyClass2\n"
            "int2: 2",
            "!tstiop.MyClass2\n"
            "int1: 1\n"
            "int2: 2");
        TST(&tstiop__my_struct_a_opt__s,
            "cls2:\n"
            "  _class: tstiop.MyClass3\n"
            "  int1: 1\n"
            "  int2: 2\n"
            "  int3: 3\n"
            "  bool1: false",
            "cls2: !tstiop.MyClass3\n"
            "  int1: 1\n"
            "  int2: 2\n"
            "  int3: 3\n"
            "  bool1: false");

        /* Test with a parent with more fields than the child */
        TST(&tstiop__small_child__s,
            "!tstiop.SmallChild\n"
            "a: a\n"
            "b: b\n"
            "c: c",
            NULL);

        /* unpacking list of struct inside struct */
        TST(&tstiop__my_struct_c__s,
            "a: 1\n"
            "b:\n"
            "  a: 2\n"
            "c:\n"
            "  - a: 3\n"
            "    c:\n"
            "      - a: 4\n"
            "      - a: 5\n"
            "  - a: 6",
            NULL);

        /* backward compat: unpacking a struct/union/class into a repeated
         * field creates a single-element array. */
        TST(&tstiop__my_struct_f__s,
            "c:\n"
            "  a: 2",
            "c:\n"
            "  - a: 2");
        TST(&tstiop__my_struct_f__s,
            "d:\n"
            "  ua: 3",
            "d:\n"
            "  - ua: 3");
        TST(&tstiop__my_struct_f__s,
            "e: !tstiop.MyClass1\n"
            "  int1: 4",
            "e:\n"
            "  - int1: 4");

        /* unpacking an integer inside an enum works, but is repacked as a
         * string. */
        TST(&tstiop__my_struct_a_opt__s, "k: 0", "k: A");
        /* works with negative number as well */
        TST(&tstiop__struct_with_negative_enum__s, "e: -2", "e: NEG");
        /* unpacking an integer not matching any enum element is valid for
         * a non-strict enum, and will be packed as an integer as well. */
        TST(&tstiop__struct_with_negative_enum__s, "e: -10", NULL);
        TST(&tstiop__struct_with_negative_enum__s, "e: 10", NULL);

        /* unpacking anything into void is allowed */
        TST(&tstiop__my_struct_a_opt__s, "w: str", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: 3.5", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: 53", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: -27", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: true", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: { a: 2 }", "w: ~");
        TST(&tstiop__my_struct_a_opt__s, "w: [1, 2]", "w: ~");

        /* unpacking a typedef class should work */
        TST(&tstiop__struct_with_mandatory_object__s,
            "i1: 12\n"
            "c:\n"
            "  i: 42\n"
            "i2: 24",
            NULL);
        TST(&tstiop__struct_with_typedef__s,
            "i1: 12\n"
            "c:\n"
            "  i: 42\n"
            "i2: 24",
            NULL);
        TST(&tstiop__struct_with_optional_object__s,
            "i1: 12\n"
            "c:\n"
            "  i: 42\n"
            "i2: 24",
            NULL);
        TST(&tstiop__struct_with_optional_object__s,
            "i1: 12\n"
            "i2: 24",
            NULL);
        TST(&tstiop__struct_with_child_class__s,
            "myClass:\n"
            "  i: 1\n"
            "  d: 3.1000000000000041",
            NULL);
        TST(&tstiop__struct_with_child_inherit_typedef__s,
            "myClass:\n"
            "  i: 1\n"
            "  d: 3.1000000000000041",
            NULL);

        /* unpacking a remote typedef class should work */
        TST(&tstiop_typedef__struct_with_typedefs_from_ext__s,
            "tdefS:\n"
            "  i: 11\n"
            "i1: 12\n"
            "tdefC:\n"
            "  i: 42\n"
            "i2: 24\n"
            "tdefE: A\n"
            "i3: 48",
            NULL);
        TST(&tstiop_typedef__struct_with_ext_typedef__s,
            "i1: 12\n"
            "c:\n"
            "  i: 43\n"
            "i2: 14",
            NULL);

#undef TST
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_standard) { /* {{{ */
        t_scope;
        iop_env_ctx_scope(iop_env, iop_env_ctx);
        const iop_struct_t *st = &tstiop__my_struct_a_opt__s;
        pstream_t ps;
        void *value = NULL;
        void *res = NULL;
        yaml_data_t data;
        yaml_pack_env_t *pack_env;
        SB_1k(out);
        SB_1k(err);

        /* The IOP unpacker reads the standard output back to the same
         * value: a "_class" key, and a Base64 string in a bytes field. */
        ps = ps_initstr(
            "i: !bin YmxvYg==\n"
            "cls2: !tstiop.MyClass3\n"
            "  int1: 1\n"
            "  int2: 2\n"
            "  int3: 3\n"
            "  bool1: true"
        );
        Z_ASSERT_N(
            t_iop_yunpack_ptr_ps(iop_env_ctx, &ps, st, &value, 0, NULL, &err),
            "%pL", &err
        );
        t_iop_to_yaml_data(st, value, &data);
        pack_env = t_yaml_pack_env_new();
        yaml_pack_env_set_flags(pack_env, YAML_PACK_STANDARD);
        Z_ASSERT_N(t_yaml_pack_sb(pack_env, &data, &out, &err), "%pL", &err);
        Z_ASSERT_STREQUAL(
            out.data, "i: YmxvYg==\n"
                      "cls2:\n"
                      "  _class: tstiop.MyClass3\n"
                      "  int1: 1\n"
                      "  int2: 2\n"
                      "  int3: 3\n"
                      "  bool1: true"
        );

        ps = ps_initsb(&out);
        Z_ASSERT_N(
            t_iop_yunpack_ptr_ps(iop_env_ctx, &ps, st, &res, 0, NULL, &err),
            "%pL", &err
        );
        Z_ASSERT_IOPEQUAL_DESC(st, value, res);
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_variable_string_and_number) { /* {{{ */
        /* A string field or a template that uses the variable "x: 3" gets
         * the string "3". A number field that uses "x" too reads it back
         * only if "x" stays plain, also in standard mode. The packer meets
         * the uses in the order of the fields: "a", "j", then "m", "n" and
         * "p". */
#define TST(_value, _uses, _exp)                                             \
    do {                                                                     \
        Z_HELPER_RUN(iop_yaml_test_pack_variable(                            \
            iop_env, 0, (_value), (_uses), (_exp)                            \
        ));                                                                  \
        Z_HELPER_RUN(iop_yaml_test_pack_variable(                            \
            iop_env, YAML_PACK_STANDARD, (_value), (_uses), (_exp)           \
        ));                                                                  \
    } while (0)

        TST("3", "j: x-$(x)\np: $(x)\n", "3");
        TST("3", "j: $(x)\np: $(x)\n", "3");
        TST("-3", "j: x-$(x)\np: $(x)\n", "-3");
        TST("true", "j: x-$(x)\nn: $(x)\n", "true");
        TST("1.5", "j: x-$(x)\nm: $(x)\n", "1.5");
        TST("2", "j: x-$(x)\nm: $(x)\n", "2");
        TST("2.0", "j: x-$(x)\nm: $(x)\n", "2.0");

        /* the number comes first */
        TST("3", "a: $(x)\nj: x-$(x)\n", "3");

#undef TST
    } Z_TEST_END;
    /* }}} */
    Z_TEST(pack_variable_int_double) { /* {{{ */
        t_scope;
        iop_env_ctx_scope(iop_env, iop_env_ctx);
        const iop_struct_t *st = &tstiop__my_struct_a_opt__s;
        const char *dir = z_tmpdir_g.s;
        const char *root = "!include:vid_inner.yml\n"
                           "variables:\n"
                           "  n: 2\n";
        SB_1k(sb);
        SB_1k(err);

        /* An integer field and a double field share the variable "n: 2".
         * The packer writes it "2", which both fields read, whatever the
         * order of the uses, and without the subfiles too. The packer meets
         * the uses in the order of the fields: "a", then the double "m",
         * then "p". */
        for (int order = 0; order < 2; order++) {
            const char *inner =
                order ? "m: $(n)\np: $(n)\n" : "a: $(n)\nm: $(n)\n";
            yaml__document_presentation__t *pres;
            yaml_pack_env_t *pack_env;
            yaml_data_t data;
            void *value = NULL;
            void *res = NULL;

            sb_set(&sb, inner, strlen(inner));
            Z_ASSERT_N(sb_write_file(&sb, t_fmt("%s/vid_inner.yml", dir)));
            sb_set(&sb, root, strlen(root));
            Z_ASSERT_N(sb_write_file(&sb, t_fmt("%s/vid_root.yml", dir)));
            Z_ASSERT_N(
                t_iop_yunpack_ptr_file(
                    iop_env_ctx, t_fmt("%s/vid_root.yml", dir), st, &value, 0,
                    &pres, &err
                ),
                "%pL", &err
            );

            Z_ASSERT_N(
                iop_ypack_file(
                    t_fmt("%s/vid_root2.yml", dir), st, value, pres, &err
                ),
                "%pL", &err
            );
            sb_reset(&sb);
            Z_ASSERT_N(sb_read_file(&sb, t_fmt("%s/vid_root2.yml", dir)));
            Z_ASSERT_STREQUAL(sb.data, root);
            sb_reset(&sb);
            Z_ASSERT_N(sb_read_file(&sb, t_fmt("%s/vid_inner.yml", dir)));
            Z_ASSERT_STREQUAL(sb.data, inner);

            /* without the subfiles, the included file stays as it is */
            t_iop_to_yaml_data(st, value, &data);
            pack_env = t_yaml_pack_env_new();
            yaml_pack_env_set_flags(pack_env, YAML_PACK_NO_SUBFILES);
            t_yaml_pack_env_set_presentation(pack_env, pres);
            sb_reset(&sb);
            Z_ASSERT_N(
                t_yaml_pack_sb(pack_env, &data, &sb, &err), "%pL", &err
            );
            Z_ASSERT_STREQUAL(
                sb.data, "!include:vid_inner.yml\n"
                         "variables:\n"
                         "  n: 2"
            );
            Z_ASSERT_N(sb_write_file(&sb, t_fmt("%s/vid_root3.yml", dir)));
            Z_ASSERT_N(
                t_iop_yunpack_ptr_file(
                    iop_env_ctx, t_fmt("%s/vid_root3.yml", dir), st, &res, 0,
                    NULL, &err
                ),
                "%pL", &err
            );
            Z_ASSERT_IOPEQUAL_DESC(st, value, res);
        }
    } Z_TEST_END;
    /* }}} */
    Z_TEST(report_changes) { /* {{{ */
        t_scope;
        iop_env_ctx_scope(iop_env, iop_env_ctx);
        yaml_parse_t *env;
        yaml_data_t data;
        void *res = NULL;
        SB_1k(err);
        SB_1k(changes);

        /* The unpacker reports a string in a bytes field: older versions
         * took it as is. A "!bin" tag already decoded the data. */
        env = t_yaml_parse_new(YAML_PARSE_REPORT_CHANGES);
        yaml_parse_attach_ps(
            env, ps_initstr(
                     "i: YmxvYg==\n"
                     "j: !bin YmxvYg=="
                 )
        );
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        Z_ASSERT_N(
            t_iop_yunpack_ptr_yaml_data(
                iop_env_ctx, &data, &tstiop__my_struct_a_opt__s, &res, 0, &err
            ),
            "%pL", &err
        );
        Z_ASSERT_EQ(yaml_parse_print_changes(env, &changes), 1);
        Z_ASSERT_STREQUAL(
            changes.data,
            "<string>:1:4: a string in a bytes field is decoded from Base64; "
            "before, it was taken as is\n"
            "i: YmxvYg==\n"
            "   ^^^^^^^^\n"
        );
        yaml_parse_delete(&env);

        /* The unpacker can report from a nested t_frame:
         * the first report is in a nested frame, the next ones are in the
         * frame of the parsing. */
        env = t_yaml_parse_new(YAML_PARSE_REPORT_CHANGES);
        yaml_parse_attach_ps(env, ps_initstr("i: YmxvYg=="));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        {
            t_scope;
            void *frame_res = NULL;

            Z_ASSERT_N(
                t_iop_yunpack_ptr_yaml_data(
                    iop_env_ctx, &data, &tstiop__my_struct_a_opt__s,
                    &frame_res, 0, &err
                ),
                "%pL", &err
            );
        }
        for (int i = 0; i < 100; i++) {
            void *frame_res = NULL;

            Z_ASSERT_N(
                t_iop_yunpack_ptr_yaml_data(
                    iop_env_ctx, &data, &tstiop__my_struct_a_opt__s,
                    &frame_res, 0, &err
                ),
                "%pL", &err
            );
        }
        sb_reset(&changes);
        Z_ASSERT_EQ(yaml_parse_print_changes(env, &changes), 101);
        Z_ASSERT(strstart(
            changes.data,
            "<string>:1:4: a string in a bytes field is decoded from Base64; "
            "before, it was taken as is\n"
            "i: YmxvYg==\n"
            "   ^^^^^^^^\n",
            NULL
        ));
        yaml_parse_delete(&env);

        /* An empty string gives the same empty data as before. */
        env = t_yaml_parse_new(YAML_PARSE_REPORT_CHANGES);
        yaml_parse_attach_ps(env, ps_initstr("i: \"\""));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        Z_ASSERT_N(
            t_iop_yunpack_ptr_yaml_data(
                iop_env_ctx, &data, &tstiop__my_struct_a_opt__s, &res, 0, &err
            ),
            "%pL", &err
        );
        sb_reset(&changes);
        Z_ASSERT_ZERO(yaml_parse_print_changes(env, &changes));
        yaml_parse_delete(&env);

        /* An AST that code built has no parsing env to report to. */
        {
            tstiop__my_struct_a_opt__t *opt;
            yaml_data_t field;

            t_yaml_data_new_obj(&data, 1);
            yaml_data_set_string(&field, LSTR("YmxvYg=="));
            yaml_obj_add_field(&data, LSTR("i"), field);
            Z_ASSERT_N(
                t_iop_yunpack_ptr_yaml_data(
                    iop_env_ctx, &data, &tstiop__my_struct_a_opt__s, &res, 0,
                    &err
                ),
                "%pL", &err
            );
            opt = res;
            Z_ASSERT_LSTREQUAL(opt->i, LSTR("blob"));
        }
    } Z_TEST_END;
    /* }}} */
    Z_TEST(unpack_compat) { /* {{{ */
#define TST(_st, _yaml, _new_yaml)                                           \
    Z_HELPER_RUN(                                                            \
        iop_yaml_test_unpack(iop_env, (_st), 0, (_yaml), (_new_yaml))        \
    )
#define TST_ERROR(_st, _yaml, _error)                                        \
    Z_HELPER_RUN(iop_yaml_test_unpack_error(                                 \
        iop_env, (_st), 0, (_yaml), (_error), false                          \
    ))

        /* a scalar can be unpacked into an array */
        TST(&tstiop__my_struct_a_opt__s, "u: 3", "u:\n  - 3");
        /* must be of compatible type however */
        TST_ERROR(
            &tstiop__my_struct_a_opt__s, "u: wry",
            "cannot set a string value in a field of type int"
        );

        /* integers must be unpackable into doubles */
        TST(&tstiop__my_struct_a_opt__s, "m: 3", "m: 3.0");
        TST(&tstiop__my_struct_a_opt__s, "m: -3", "m: -3.0");
        /* reverse is not possible */
        TST_ERROR(
            &tstiop__my_struct_a_opt__s, "a: 3.2",
            "cannot set a double value in a field of type int"
        );

#undef TST_ERROR
#undef TST
    } Z_TEST_END;
    /* }}} */
    Z_TEST(constraints) { /* {{{ */
        tstiop__constraint_u__t u;
        tstiop__constraint_s__t s;
        lstr_t string = LSTR("ora");

#define TST_ERROR(st, v, yaml, err)                                          \
    do {                                                                     \
        Z_ASSERT_NEG(iop_check_constraints_desc((st), (v)));                 \
        Z_HELPER_RUN(iop_yaml_test_pack(                                     \
            iop_env, (st), (v), IOP_JPACK_MINIMAL, false, false, (yaml)      \
        ));                                                                  \
        Z_HELPER_RUN(iop_yaml_test_unpack_error(                             \
            iop_env, (st), 0, (yaml), (err), true                            \
        ));                                                                  \
    } while (0)

        /* check constraints are properly checked on unions */
        u = IOP_UNION(tstiop__constraint_u, u8, 0);
        TST_ERROR(
            &tstiop__constraint_u__s, &u, "u8: 0",
            "<string>:1:1: cannot unpack YAML as a `tstiop.ConstraintU` "
            "IOP union: field `u8` is invalid: in type tstiop.ConstraintU: "
            "violation of constraint nonZero on field u8\n"
            "u8: 0\n"
            "^^"
        );

        /* check constraints on arrays */
        iop_init(tstiop__constraint_s, &s);
        TST_ERROR(
            &tstiop__constraint_s__s, &s, "{}",
            "<string>:1:1: cannot unpack YAML as a `tstiop.ConstraintS` "
            "IOP struct: field `s` is invalid: in type tstiop.ConstraintS: "
            "empty array not allowed for field `s`\n"
            "{}\n"
            "^^"
        );

        /* check constraint on field */
        s.s.tab = &string;
        s.s.len = 1;
        TST_ERROR(
            &tstiop__constraint_s__s, &s,
            "s:\n"
            "  - ora",
            "<string>:2:3: cannot unpack YAML as a `tstiop.ConstraintS` "
            "IOP struct: field `s` is invalid: in type tstiop.ConstraintS: "
            "violation of constraint minOccurs (2) on field s: length=1\n"
            "  - ora\n"
            "  ^^^^^"
        );

#undef TST_ERROR
    } Z_TEST_END;
    /* }}} */

    Z_TEST(json_subfiles_conversion) { /* {{{ */
        t_scope;
        iop_json_subfile__array_t subfiles;
        tstiop__full_opt__t full_opt_val;
        tstiop__test_class_child__t tcc_val;

        subfiles = T_IOP_ARRAY(
            iop_json_subfile,
            {
                .iop_path = LSTR("a"),
                .file_path = LSTR("a.cf"),
            },
            {
                .iop_path = LSTR("b"),
                .file_path = LSTR("b.cf"),
            }
        );

        Z_HELPER_RUN(z_test_json_subfiles_conversion(
            iop_env, &subfiles, NULL, NULL,
            "mappings:\n"
            "  - path: .a!\n"
            "    node:\n"
            "      included: { path: a.yml, raw: false }\n"
            "  - path: .b!\n"
            "    node:\n"
            "      included: { path: b.yml, raw: false }",
            "a.yml;b.yml"
        ));

        subfiles = T_IOP_ARRAY(
            iop_json_subfile,
            {
                .iop_path = LSTR("a[1].c[1]"),
                .file_path = LSTR("a/5.json.cf"),
            },
            {
                .iop_path = LSTR("a[1]"),
                .file_path = LSTR("a/1.cf"),
            },
            {
                .iop_path = LSTR("a[1].c[0].d"),
                .file_path = LSTR("a/d/2.cf"),
            },
            {
                .iop_path = LSTR("a[1].c[0].d.b"),
                .file_path = LSTR("a/d/4"),
            },
            {
                .iop_path = LSTR("a[2]"),
                .file_path = LSTR("6.json"),
            },
            {
                .iop_path = LSTR("a[2].f"),
                .file_path = LSTR("f/7.cf"),
            },
            {
                .iop_path = LSTR("a[1].c[0].d.a[1]"),
                .file_path = LSTR("a/d/a/3.cf"),
            }
        );

        Z_HELPER_RUN(z_test_json_subfiles_conversion(
            iop_env, &subfiles, NULL, NULL,
            "mappings:\n"
            "  - path: .a[1]!\n"
            "    node:\n"
            "      included:\n"
            "        path: a/1.yml\n"
            "        raw: false\n"
            "        documentPresentation:\n"
            "          mappings:\n"
            "            - path: .c[0].d!\n"
            "              node:\n"
            "                included:\n"
            "                  path: d/2.yml\n"
            "                  raw: false\n"
            "                  documentPresentation:\n"
            "                    mappings:\n"
            "                      - path: .a[1]!\n"
            "                        node:\n"
            "                          included:\n"
            "                            path: a/3.yml\n"
            "                            raw: false\n"
            "                      - path: .b!\n"
            "                        node:\n"
            "                          included:\n"
            "                            path: 4.yml\n"
            "                            raw: false\n"
            "            - path: .c[1]!\n"
            "              node:\n"
            "                included: { path: 5.json.yml, raw: false }\n"
            "  - path: .a[2]!\n"
            "    node:\n"
            "      included:\n"
            "        path: 6.yml\n"
            "        raw: false\n"
            "        documentPresentation:\n"
            "          mappings:\n"
            "            - path: .f!\n"
            "              node:\n"
            "                included: { path: f/7.yml, raw: false }",
            "a/1.yml;a/d/2.yml;a/d/a/3.yml;a/d/4.yml;a/5.json.yml;6.yml;"
            "f/7.yml"
        ));

        /* Test detection of raw includes */
        subfiles = T_IOP_ARRAY(
            iop_json_subfile,
            {
                .iop_path = LSTR("i8"),
                .file_path = LSTR("1.cf"),
            },
            {
                .iop_path = LSTR("s"),
                .file_path = LSTR("2.py"),
            },
            {
                .iop_path = LSTR("un"),
                .file_path = LSTR("3.cf"),
            },
            {
                .iop_path = LSTR("un.s"),
                .file_path = LSTR("4.py"),
            },
            {
                .iop_path = LSTR("st.s"),
                .file_path = LSTR("5.toto"),
            },
            {
                .iop_path = LSTR("data"),
                .file_path = LSTR("key.pem.enc"),
            },
            {
                .iop_path = LSTR("e"),
                .file_path = LSTR("enum"),
            },
            {
                .iop_path = LSTR("xml"),
                .file_path = LSTR("doc.xml"),
            }
        );

        Z_HELPER_RUN(z_test_json_subfiles_conversion(
            iop_env, &subfiles, &tstiop__full_opt__s, NULL,
            "mappings:\n"
            "  - path: .data!\n"
            "    node:\n"
            "      included: { path: key.pem.enc, raw: true }\n"
            "  - path: .e!\n"
            "    node:\n"
            "      included: { path: enum.yml, raw: false }\n"
            "  - path: .i8!\n"
            "    node:\n"
            "      included: { path: 1.yml, raw: false }\n"
            "  - path: .s!\n"
            "    node:\n"
            "      included: { path: 2.py, raw: true }\n"
            "  - path: .st.s!\n"
            "    node:\n"
            "      included: { path: 5.toto, raw: true }\n"
            "  - path: .un!\n"
            "    node:\n"
            "      included:\n"
            "        path: 3.yml\n"
            "        raw: false\n"
            "        documentPresentation:\n"
            "          mappings:\n"
            "            - path: .s!\n"
            "              node:\n"
            "                included: { path: 4.py, raw: true }\n"
            "  - path: .xml!\n"
            "    node:\n"
            "      included: { path: doc.xml, raw: true }\n",
            "key.pem.enc;enum.yml;1.yml;2.py;5.toto;3.yml;4.py;doc.xml"
        ));

        /* Test path through a class using child fields */
        subfiles = T_IOP_ARRAY(
            iop_json_subfile, {
                                  .iop_path = LSTR("o.s"),
                                  .file_path = LSTR("os.txt"),
                              }
        );

        /* No value provided: not raw by default */
        Z_HELPER_RUN(z_test_json_subfiles_conversion(
            iop_env, &subfiles, &tstiop__full_opt__s, NULL,
            "mappings:\n"
            "  - path: .o.s!\n"
            "    node:\n"
            "      included: { path: os.yml, raw: false }\n",
            "os.yml"
        ));

        /* Value provided: string is detected */
        iop_init(tstiop__full_opt, &full_opt_val);
        iop_init(tstiop__test_class_child, &tcc_val);
        full_opt_val.o = &tcc_val.super;
        Z_HELPER_RUN(z_test_json_subfiles_conversion(
            iop_env, &subfiles, &tstiop__full_opt__s, &full_opt_val,
            "mappings:\n"
            "  - path: .o.s!\n"
            "    node:\n"
            "      included: { path: os.txt, raw: true }\n",
            "os.txt"
        ));
    } Z_TEST_END;
    /* }}} */

    MODULE_RELEASE(iop_yaml);
    iop_env_delete(&iop_env);
} Z_GROUP_END;

/* LCOV_EXCL_STOP */
