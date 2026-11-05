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
#include <lib-common/file.h>
#include <lib-common/iop.h>
#include <lib-common/log.h>
#include <lib-common/unix.h>
#include <lib-common/core/yaml-priv.h>

/* {{{ Helpers */

static int z_yaml_test_parse_fail(
    unsigned flags, const char *yaml, const char *expected_err
)
{
    t_scope;
    yaml_data_t data;
    yaml_parse_t *env = t_yaml_parse_new(flags);
    SB_1k(err);

    yaml_parse_attach_ps(env, ps_initstr(yaml));
    Z_ASSERT_NEG(t_yaml_parse(env, &data, &err));
    Z_ASSERT_STREQUAL(
        err.data, expected_err, "wrong error message on yaml string `%s`",
        yaml
    );
    yaml_parse_delete(&env);

    Z_HELPER_END;
}

static int z_create_tmp_subdir(const char *dirpath)
{
    t_scope;
    const char *path;

    path = t_fmt("%pL/%s", &z_tmpdir_g, dirpath);
    Z_ASSERT_N(mkdir_p(path, 0777));

    Z_HELPER_END;
}

static int z_write_yaml_file(const char *filepath, const char *yaml)
{
    t_scope;
    file_t *file;
    const char *path;

    path = t_fmt("%pL/%s", &z_tmpdir_g, filepath);
    file = file_open(path, FILE_WRONLY | FILE_CREATE | FILE_TRUNC, 0644);
    Z_ASSERT_P(file);

    file_puts(file, yaml);
    file_puts(file, "\n");

    Z_ASSERT_N(file_close(&file));

    Z_HELPER_END;
}

static int _z_pack_yaml_file(
    const char *filepath, const yaml_data_t *data,
    const yaml__document_presentation__t *presentation, unsigned flags,
    bool check_reparse_equals
)
{
    t_scope;
    yaml_pack_env_t *env;
    yaml_parse_t *parse_env;
    yaml_data_t parsed_data;
    char *path;
    SB_1k(err);

    env = t_yaml_pack_env_new();
    if (flags) {
        yaml_pack_env_set_flags(env, flags);
    }
    path = t_fmt("%pL/%s", &z_tmpdir_g, filepath);
    if (presentation) {
        t_yaml_pack_env_set_presentation(env, presentation);
    }
    Z_ASSERT_N(
        t_yaml_pack_file(env, path, data, &err),
        "cannot pack YAML file %s: %pL", filepath, &err
    );

    if (flags & YAML_PACK_NO_SUBFILES) {
        /* this does not repack the full ast, so do not try to reparse it */
        return 0;
    }

    /* parse file and ensure the resulting AST is equal to what was packed. */
    if (flags & YAML_PACK_ALLOW_UNBOUND_VARIABLES) {
        parse_env = t_yaml_parse_new(YAML_PARSE_ALLOW_UNBOUND_VARIABLES);
    } else {
        parse_env = t_yaml_parse_new(0);
    }
    Z_ASSERT_N(
        t_yaml_parse_attach_file(parse_env, filepath, z_tmpdir_g.s, &err)
    );
    Z_ASSERT_N(
        t_yaml_parse(parse_env, &parsed_data, &err),
        "could not reparse the packed file: %pL", &err
    );

    if (check_reparse_equals) {
        Z_ASSERT(yaml_data_equals(data, &parsed_data, true));
    }

    Z_HELPER_END;
}

static int z_pack_yaml_file(
    const char *filepath, const yaml_data_t *data,
    const yaml__document_presentation__t *presentation, unsigned flags
)
{
    return _z_pack_yaml_file(filepath, data, presentation, flags, true);
}

static int z_pack_yaml_in_sb_with_subfiles(
    const char *dirpath, const yaml_data_t *data,
    const yaml__document_presentation__t *presentation,
    const char *expected_res
)
{
    t_scope;
    yaml_pack_env_t *env;
    SB_1k(out);
    SB_1k(err);

    env = t_yaml_pack_env_new();
    dirpath = t_fmt("%pL/%s", &z_tmpdir_g, dirpath);
    Z_ASSERT_N(t_yaml_pack_env_set_outdir(env, dirpath, &err));
    if (presentation) {
        t_yaml_pack_env_set_presentation(env, presentation);
    }
    Z_ASSERT_N(
        t_yaml_pack_sb(env, data, &out, &err), "cannot pack YAML buffer: %pL",
        &err
    );
    Z_ASSERT_STREQUAL(out.data, expected_res);

    Z_HELPER_END;
}

static int z_check_file(const char *path, const char *expected_contents)
{
    t_scope;
    lstr_t contents;

    path = t_fmt("%pL/%s", &z_tmpdir_g, path);
    Z_ASSERT_N(lstr_init_from_file(&contents, path, PROT_READ, MAP_SHARED));
    Z_ASSERT_LSTREQUAL(contents, LSTR(expected_contents));
    lstr_wipe(&contents);

    Z_HELPER_END;
}

static int z_check_file_do_not_exist(const char *path)
{
    t_scope;

    path = t_fmt("%pL/%s", &z_tmpdir_g, path);
    Z_ASSERT_NEG(access(path, F_OK));

    Z_HELPER_END;
}

static int
z_yaml_test_file_parse_fail(const char *yaml, const char *expected_err)
{
    t_scope;
    yaml_data_t data;
    yaml_parse_t *env = t_yaml_parse_new(0);
    SB_1k(err);

    Z_HELPER_RUN(z_write_yaml_file("input.yml", yaml));
    Z_ASSERT_N(
        t_yaml_parse_attach_file(env, "input.yml", z_tmpdir_g.s, &err), "%pL",
        &err
    );
    Z_ASSERT_NEG(t_yaml_parse(env, &data, &err));
    Z_ASSERT_STREQUAL(
        err.data, expected_err, "wrong error message on yaml string `%s`",
        yaml
    );
    yaml_parse_delete(&env);

    Z_HELPER_END;
}

/* Write the packed data in \p b, but fail on a chunk that holds a 'y'. */
static int z_yaml_write_fail_on_y(
    void *nonnull b, const void *nonnull buf, int len, sb_t *nonnull err
)
{
    if (memchr(buf, 'y', len)) {
        sb_sets(err, "cannot write `y`");
        return -1;
    }
    sb_add(b, buf, len);
    return len;
}

static int z_yaml_test_pack(
    const yaml_data_t *nonnull data,
    yaml__document_presentation__t *nullable pres, unsigned flags,
    const char *nonnull expected_pack
)
{
    t_scope;
    yaml_pack_env_t *pack_env;
    SB_1k(pack);
    SB_1k(err);

    pack_env = t_yaml_pack_env_new();
    if (pres) {
        t_yaml_pack_env_set_presentation(pack_env, pres);
    }
    yaml_pack_env_set_flags(pack_env, flags);
    Z_ASSERT_N(t_yaml_pack_sb(pack_env, data, &pack, &err));
    Z_ASSERT_STREQUAL(
        pack.data, expected_pack,
        "repacking the parsed data leads to differences"
    );

    Z_HELPER_END;
}

/* out parameter first to let the yaml string be last, which makes it
 * much easier to write multiple lines without horrible indentation */
static int t_z_yaml_test_parse_success_from_dir(
    yaml_data_t *nullable data, yaml__document_presentation__t *nullable pres,
    yaml_parse_t * nonnull * nullable env, unsigned flags,
    const char *nullable rootdir, const char *nonnull yaml,
    const char *nullable expected_repack
)
{
    yaml__document_presentation__t p;
    yaml_data_t local_data;
    yaml_parse_t *local_env = NULL;
    SB_1k(err);

    if (!pres) {
        pres = &p;
    }
    if (!data) {
        data = &local_data;
    }
    if (!env) {
        env = &local_env;
    }
    if (!rootdir) {
        rootdir = z_tmpdir_g.s;
    }

    *env = t_yaml_parse_new(flags | YAML_PARSE_GEN_PRES_DATA);
    /* hack to make relative inclusion work from the rootdir */
    yaml_parse_set_fullpath(*env, t_lstr_fmt("%s/foo.yml", rootdir));
    yaml_parse_attach_ps(*env, ps_initstr(yaml));
    Z_ASSERT_N(
        t_yaml_parse(*env, data, &err), "yaml parsing failed: %pL", &err
    );

    if (!expected_repack) {
        expected_repack = yaml;
    }

    /* repack using presentation data from the AST */
    Z_HELPER_RUN(z_yaml_test_pack(data, NULL, 0, expected_repack));

    /* repack using yaml_presentation_t specification, and not the
     * presentation data inside the AST */
    t_yaml_data_get_presentation(data, pres);
    Z_HELPER_RUN(z_yaml_test_pack(data, pres, 0, expected_repack));

    if (local_env) {
        yaml_parse_delete(&local_env);
    }

    Z_HELPER_END;
}

static int t_z_yaml_test_parse_success(
    yaml_data_t *nullable data, yaml__document_presentation__t *nullable pres,
    yaml_parse_t * nonnull * nullable env, unsigned flags,
    const char *nonnull yaml, const char *nullable expected_repack
)
{
    return t_z_yaml_test_parse_success_from_dir(
        data, pres, env, flags, NULL, yaml, expected_repack
    );
}

static int z_check_yaml_span(
    const yaml_span_t *span, uint32_t start_line, uint32_t start_col,
    uint32_t end_line, uint32_t end_col
)
{
    Z_ASSERT_EQ(span->start.line_nb, start_line);
    Z_ASSERT_EQ(span->start.col_nb, start_col);
    Z_ASSERT_EQ(span->end.line_nb, end_line);
    Z_ASSERT_EQ(span->end.col_nb, end_col);

    Z_HELPER_END;
}

static int z_check_yaml_data(
    const yaml_data_t *data, yaml_data_type_t type, uint32_t start_line,
    uint32_t start_col, uint32_t end_line, uint32_t end_col
)
{
    Z_ASSERT_EQ(data->type, type);
    Z_HELPER_RUN(z_check_yaml_span(
        &data->span, start_line, start_col, end_line, end_col
    ));

    Z_HELPER_END;
}

static int z_check_yaml_scalar(
    const yaml_data_t *data, yaml_scalar_type_t type, uint32_t start_line,
    uint32_t start_col, uint32_t end_line, uint32_t end_col
)
{
    Z_HELPER_RUN(z_check_yaml_data(
        data, YAML_DATA_SCALAR, start_line, start_col, end_line, end_col
    ));
    Z_ASSERT_EQ(data->scalar.type, type);

    Z_HELPER_END;
}

static int z_check_yaml_pack(
    const yaml_data_t *nonnull data,
    const yaml__document_presentation__t *nullable presentation,
    const char *yaml
)
{
    t_scope;
    yaml_pack_env_t *env = t_yaml_pack_env_new();
    SB_1k(sb);
    SB_1k(err);

    if (presentation) {
        t_yaml_pack_env_set_presentation(env, presentation);
    }
    Z_ASSERT_N(t_yaml_pack_sb(env, data, &sb, &err));
    Z_ASSERT_STREQUAL(sb.data, yaml);

    Z_HELPER_END;
}

static int z_check_inline_comment(
    const yaml_presentation_t *nonnull pres, lstr_t path, lstr_t comment
)
{
    const yaml__presentation_node__t *pnode;

    pnode = qm_get_def_safe(yaml_pres_node, &pres->nodes, &path, NULL);
    Z_ASSERT_P(pnode);
    Z_ASSERT_LSTREQUAL(pnode->inline_comment, comment);

    Z_HELPER_END;
}

static int z_check_prefix_comments(
    const yaml_presentation_t *nonnull pres, lstr_t path, lstr_t *comments,
    int len
)
{
    const yaml__presentation_node__t *pnode;

    pnode = qm_get_def_safe(yaml_pres_node, &pres->nodes, &path, NULL);
    Z_ASSERT_P(pnode);
    Z_ASSERT_EQ(len, pnode->prefix_comments.len);
    tab_for_each_pos(pos, &pnode->prefix_comments) {
        Z_ASSERT_LSTREQUAL(
            comments[pos], pnode->prefix_comments.tab[pos],
            "prefix comment number #%d differs", pos
        );
    }

    Z_HELPER_END;
}

static int z_test_var_in_str_change(
    const yaml_data_t *nonnull data,
    const yaml__document_presentation__t *nonnull pres,
    const char *nonnull root, const char *nonnull inner
)
{
    Z_HELPER_RUN(z_pack_yaml_file("vc_str/root.yml", data, pres, 0));
    Z_HELPER_RUN(z_check_file("vc_str/root.yml", root));
    Z_HELPER_RUN(z_check_file("vc_str/inner.yml", inner));

    Z_HELPER_END;
}

static int z_test_pretty_print(
    const yaml_span_t *nonnull span, const char *nonnull expected_err
)
{
    SB_1k(buf);

    yaml_parse_pretty_print_err(span, LSTR("err"), &buf);
    Z_ASSERT_STREQUAL(buf.data, expected_err);

    Z_HELPER_END;
}

/* Count the calls in \p nb_calls, and fail on the first one without setting
 * errno. */
static int z_yaml_write_fail_once(
    void *nonnull nb_calls, const void *nonnull buf, int len,
    sb_t *nonnull err
)
{
    if ((*(int *)nb_calls)++ == 0) {
        sb_sets(err, "cannot write");
        return -1;
    }
    return len;
}

/* Count the calls in \p nb_calls, and ask for a new call on the first one,
 * as write() does with EAGAIN. */
static int z_yaml_write_eagain_once(
    void *nonnull nb_calls, const void *nonnull buf, int len,
    sb_t *nonnull err
)
{
    if ((*(int *)nb_calls)++ == 0) {
        errno = EAGAIN;
        return -1;
    }
    return len;
}

static int z_yaml_test_changes(
    const char *nonnull filepath, int nb_changes,
    const char *nonnull expected_changes
)
{
    t_scope;
    yaml_parse_t *env = t_yaml_parse_new(YAML_PARSE_REPORT_CHANGES);
    yaml_data_t data;
    SB_1k(err);
    SB_1k(changes);

    Z_ASSERT_N(
        t_yaml_parse_attach_file(env, filepath, z_tmpdir_g.s, &err), "%pL",
        &err
    );
    Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
    Z_ASSERT_EQ(yaml_parse_print_changes(env, &changes), nb_changes);
    Z_ASSERT_STREQUAL(changes.data, expected_changes);
    yaml_parse_delete(&env);

    Z_HELPER_END;
}

/* }}} */

Z_GROUP_EXPORT(yaml) {
    MODULE_REQUIRE(yaml);

    /* {{{ Parsing errors */

    Z_TEST(parsing_errors) {
        /* wrong object continuation */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: 5\nb",

            "<string>:2:2: invalid key, missing colon\n"
            "b\n"
            " ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: 5\n%:",

            "<string>:2:1: invalid key, invalid character used\n"
            "%:\n"
            "^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "5: ~",

            "<string>:1:1: invalid key, quote this key: a plain key starts "
            "with a letter, '_', '$', '/' or '.'\n"
            "5: ~\n"
            "^"
        ));

        /* wrong explicit string */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "\" unfinished string",

            "<string>:1:1: expected string, missing closing '\"'\n"
            "\" unfinished string\n"
            "^^^^^^^^^^^^^^^^^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "'unfinished string",

            "<string>:1:1: expected string, missing closing \"'\"\n"
            "'unfinished string\n"
            "^^^^^^^^^^^^^^^^^^"
        ));
        /* a quoted string can span lines: the error shows where it
         * starts */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a:\n"
            "  b: 1\n"
            "  c: \"x\n",

            "<string>:3:6: expected string, missing closing '\"'\n"
            "  c: \"x\n"
            "     ^ starting here"
        ));
        /* a single-quoted string is the whole value */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: 'x' y",

            "<string>:1:8: wrong indentation, line not aligned with current "
            "object\n"
            "a: 'x' y\n"
            "       ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "['x' y, b]",

            "<string>:1:6: wrong type of data, expected another element of "
            "sequence\n"
            "['x' y, b]\n"
            "     ^"
        ));

        /* wrong escaped code */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "\"\\",

            "<string>:1:2: expected string, invalid backslash\n"
            "\"\\\n"
            " ^"
        ));

        /* wrong tag */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "!-",

            "<string>:1:2: invalid tag, must start with a letter\n"
            "!-\n"
            " ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "!a,\n"
            "a: 5",

            "<string>:1:3: invalid tag, wrong character in tag\n"
            "!a,\n"
            "  ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "!4a\n"
            "a: 5",

            "<string>:1:2: invalid tag, must start with a letter\n"
            "!4a\n"
            " ^"
        ));
        /* TODO: improve span */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "!tag1\n"
            "!tag2\n"
            "a: 2",

            "<string>:2:1: wrong object, two tags have been declared\n"
            "!tag2\n"
            "^"
        ));

        /* wrong list continuation */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "- 2\n"
            "-3",

            "<string>:2:1: extra characters after data, "
            "expected end of document\n"
            "-3\n"
            "^"
        ));

        /* wrong indent */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: 2\n"
            " b: 3",

            "<string>:2:2: wrong indentation, "
            "line not aligned with current object\n"
            " b: 3\n"
            " ^"
        ));
        /* after a plain scalar, " - 3" would continue it */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "- [ 2 ]\n"
            " - 3",

            "<string>:2:2: wrong indentation, "
            "line not aligned with current sequence\n"
            " - 3\n"
            " ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a:\n"
            "  - 2\n"
            "  b: 3",

            "<string>:3:3: wrong indentation, "
            "line not aligned with current object\n"
            "  b: 3\n"
            "  ^"
        ));

        /* wrong object */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "foo: 1\n"
            "foo: 2",

            "<string>:2:1: invalid key, "
            "key is already declared in the object\n"
            "foo: 2\n"
            "^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "{ a: 1, a: 2}",

            "<string>:1:9: invalid key, "
            "key is already declared in the object\n"
            "{ a: 1, a: 2}\n"
            "        ^"
        ));

        /* cannot use tab characters for indentation */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a:\t1",

            "<string>:1:3: tab character detected, "
            "cannot use tab characters for indentation\n"
            "a:\t1\n"
            "  ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a:\n"
            "\t- 2\n"
            "\t- 3",

            "<string>:2:1: tab character detected, "
            "cannot use tab characters for indentation\n"
            "\t- 2\n"
            "^"
        ));

        /* extra data after the parsing */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "1\n"
            "# comment\n"
            "2",

            "<string>:3:1: extra characters after data, "
            "expected end of document\n"
            "2\n"
            "^"
        ));

        /* flow seq */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "[a[",

            "<string>:1:3: wrong type of data, "
            "expected another element of sequence\n"
            "[a[\n"
            "  ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "[",

            "<string>:1:2: missing data, unexpected end of line\n"
            "[\n"
            " ^"
        ));

        /* flow obj */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "{,",

            "<string>:1:2: missing data, unexpected character\n"
            "{,\n"
            " ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "{a:b}",

            "<string>:1:2: wrong type of data, "
            "only key-value mappings are allowed inside an object\n"
            "{a:b}\n"
            " ^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "{a: b[",

            "<string>:1:6: wrong type of data, "
            "expected another element of object\n"
            "{a: b[\n"
            "     ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "{ a: b: c }",

            "<string>:1:7: wrong type of data, unexpected colon\n"
            "{ a: b: c }\n"
            "      ^"
        ));

        /* Unbound variables are rejected by default */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "key: $(var)",

            "the document is invalid: there are unbound variables: var"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "- $(a)\n"
            "- $(boo)",

            "the document is invalid: there are unbound variables: a, boo"
        ));

        /* Use of variables can be forbidden */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            YAML_PARSE_FORBID_VARIABLES,
            "key: 1\n"
            "a: <use of $(var)>\n",

            "<string>:2:4: use of variables is forbidden, "
            "cannot use variables in this context\n"
            "a: <use of $(var)>\n"
            "   ^^^^^^^^^^^^^^^"
        ));

        /* Merge key must be first */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "key: 1\n"
            "<<: { a: 2 }",

            "<string>:2:1: invalid key, "
            "merge key must be the first key in the object\n"
            "<<: { a: 2 }\n"
            "^^"
        ));

        /* merge key must contain an object, or a sequence of objects */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "<<: 2",

            "<string>:1:5: wrong type of data, "
            "value of merge key must be an object, or a list of objects\n"
            "<<: 2\n"
            "    ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "<<:\n"
            "  - a: 2\n"
            "  - - 2",

            "<string>:3:5: wrong type of data, "
            "value of merge key must be an object, or a list of objects\n"
            "  - - 2\n"
            "    ^^^"
        ));

        /* merge key elements must not use tags */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "<<: !foo { a: 2 }\n",

            "<string>:1:5: invalid tag, "
            "cannot use tags in a merge key\n"
            "<<: !foo { a: 2 }\n"
            "    ^^^^"
        ));

        /* invalid base64 */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "!bin foo",

            "<string>:1:1: wrong type of data, "
            "binary data must be base64 encoded\n"
            "!bin foo\n"
            "^^^^^^^^"
        ));
        /* invalid binary tag use */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "!bin a: 2",

            "<string>:1:1: wrong type of data, "
            "binary tag can only be used on strings\n"
            "!bin a: 2\n"
            "^^^^^^^^^"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing file errors */

    Z_TEST(parsing_file_errors) {
        t_scope;
        yaml_parse_t *env;
        const char *path;
        const char *filename;
        SB_1k(err);

        env = t_yaml_parse_new(0);
        Z_ASSERT_NEG(
            t_yaml_parse_attach_file(env, "unknown.yml", NULL, &err)
        );
        Z_ASSERT_STREQUAL(
            err.data,
            "cannot read file unknown.yml: No such file or directory"
        );

        if (getuid() != 0) {
            /* create a file but make it unreadable */
            /* XXX: this does not work when running the tests with the root
             * user */
            filename = "unreadable.yml";
            Z_HELPER_RUN(z_write_yaml_file(filename, "2"));
            path = t_fmt("%pL/%s", &z_tmpdir_g, filename);
            chmod(path, 220);

            Z_ASSERT_NEG(
                t_yaml_parse_attach_file(env, filename, z_tmpdir_g.s, &err)
            );
            Z_ASSERT_STREQUAL(
                err.data, "cannot read file unreadable.yml: Permission denied"
            );
        }
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing file */

    Z_TEST(parsing_file) {
        t_scope;
        yaml_parse_t *env;
        const char *filename;
        yaml_data_t data;
        SB_1k(err);

        /* make sure including a file relative to "." works */
        filename = "rel_include.yml";
        Z_HELPER_RUN(z_write_yaml_file(filename, "2"));
        Z_ASSERT_N(chdir(z_tmpdir_g.s));

        env = t_yaml_parse_new(0);
        Z_ASSERT_N(t_yaml_parse_attach_file(env, filename, ".", &err));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err));
        Z_ASSERT(data.type == YAML_DATA_SCALAR);
        Z_ASSERT(data.scalar.type == YAML_SCALAR_UINT);
        Z_ASSERT(data.scalar.u == 2);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include errors */

    Z_TEST(include_errors) {
        /* unknown file */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:foo.yml",

            "input.yml:1:1: invalid include, "
            "cannot read file foo.yml: No such file or directory\n"
            "!include:foo.yml\n"
            "^ starting here"
        ));

        /* error in included file */
        Z_HELPER_RUN(z_write_yaml_file(
            "has_errors.yml", "key: 1\n"
                              "key: 2"
        ));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:has_errors.yml",

            "input.yml:1:1: error in included file\n"
            "!include:has_errors.yml\n"
            "^ starting here\n"
            "has_errors.yml:2:1: invalid key, "
            "key is already declared in the object\n"
            "key: 2\n"
            "^^^"
        ));

        /* loop detection: include one-self */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:input.yml",

            "input.yml:1:1: invalid include, inclusion loop detected\n"
            "!include:input.yml\n"
            "^ starting here"
        ));
        /* loop detection: include a parent */
        Z_HELPER_RUN(z_write_yaml_file("loop-1.yml", "!include:loop-2.yml"));
        Z_HELPER_RUN(z_write_yaml_file("loop-2.yml", "!include:loop-3.yml"));
        Z_HELPER_RUN(z_write_yaml_file("loop-3.yml", "!include:loop-1.yml"));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:loop-1.yml",

            "input.yml:1:1: error in included file\n"
            "!include:loop-1.yml\n"
            "^ starting here\n"
            "loop-1.yml:1:1: error in included file\n"
            "!include:loop-2.yml\n"
            "^ starting here\n"
            "loop-2.yml:1:1: error in included file\n"
            "!include:loop-3.yml\n"
            "^ starting here\n"
            "loop-3.yml:1:1: invalid include, inclusion loop detected\n"
            "!include:loop-1.yml\n"
            "^ starting here"
        ));

        /* includes must be in same directory as including file */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:../input.yml",

            "input.yml:1:1: invalid include, cannot include subfile "
            "`../input.yml`: only includes contained in the directory of the "
            "including file are allowed\n"
            "!include:../input.yml\n"
            "^ starting here"
        ));

        Z_HELPER_RUN(z_create_tmp_subdir("a/b"));
        Z_HELPER_RUN(
            z_write_yaml_file("a/b/gc.yml", "gc: !include:../../c.yml")
        );
        Z_HELPER_RUN(z_write_yaml_file("c.yml", "c: !include:../p.yml"));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "!include:a/b/gc.yml",

            "input.yml:1:1: error in included file\n"
            "!include:a/b/gc.yml\n"
            "^ starting here\n"
            "a/b/gc.yml:1:5: error in included file\n"
            "gc: !include:../../c.yml\n"
            "    ^ starting here\n"
            "../../c.yml:1:4: invalid include, cannot include subfile "
            "`../p.yml`: only includes contained in the directory of the "
            "including file are allowed\n"
            "c: !include:../p.yml\n"
            "   ^ starting here"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include */

    Z_TEST(include) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- a: 3\n"
                         "  b: { c: c }\n"
                         "- true"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "a: ~\n"
            "b: !include:inner.yml\n"
            "c: 3",

            "a: ~\n"
            "b:\n"
            "  - a: 3\n"
            "    b: { c: c }\n"
            "  - true\n"
            "c: 3"
        ));

        Z_HELPER_RUN(z_create_tmp_subdir("subdir/subsub"));
        Z_HELPER_RUN(z_write_yaml_file(
            "subdir/a.yml", "- a\n"
                            "- !include:b.yml\n"
                            "- !include:subsub/d.yml"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "subdir/b.yml", "- !include:subsub/c.yml\n"
                            "- b"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "subdir/subsub/c.yml", "- c\n"
                                   "- !include:d.yml"
        ));
        Z_HELPER_RUN(z_write_yaml_file("subdir/subsub/d.yml", "d"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0, "!include:subdir/a.yml",

            "- a\n"
            "- - - c\n"
            "    - d\n"
            "  - b\n"
            "- d"
        ));

        /* Parent includes that stays in the "root" directory are allowed:
         *
         * root.yml (include x/b.yml)
         * x/
         *   y/
         *     a.yml (include ../../d.yml)
         *   b.yml (include ../c.yml)
         * c.yml (include x/y/a.yml)
         * d.yml
         *
         */
        Z_HELPER_RUN(z_create_tmp_subdir("x/y"));
        Z_HELPER_RUN(
            z_write_yaml_file("x/y/a.yml", "a: !include:../../d.yml")
        );
        Z_HELPER_RUN(z_write_yaml_file("x/b.yml", "b: !include:../c.yml"));
        Z_HELPER_RUN(z_write_yaml_file("c.yml", "c: !include:x/y/a.yml"));
        Z_HELPER_RUN(z_write_yaml_file("d.yml", "d"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, "!include:x/b.yml",

            "b:\n"
            "  c:\n"
            "    a: d"
        ));

        Z_HELPER_RUN(z_pack_yaml_file("inc-rel/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("inc-rel/root.yml", "!include:x/b.yml\n"));
        Z_HELPER_RUN(
            z_check_file("inc-rel/x/y/a.yml", "a: !include:../../d.yml\n")
        );
        Z_HELPER_RUN(
            z_check_file("inc-rel/x/b.yml", "b: !include:../c.yml\n")
        );
        Z_HELPER_RUN(
            z_check_file("inc-rel/c.yml", "c: !include:x/y/a.yml\n")
        );
        Z_HELPER_RUN(z_check_file("inc-rel/d.yml", "d\n"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include shared files */

    Z_TEST(include_shared_files) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        Z_HELPER_RUN(z_create_tmp_subdir("sf/sub"));
        Z_HELPER_RUN(z_write_yaml_file("sf/shared_1.yml", "1"));
        Z_HELPER_RUN(z_write_yaml_file("sf/sub/shared_1.yml", "-1"));
        Z_HELPER_RUN(
            z_write_yaml_file("sf/shared_2", "!include:sub/shared_1.yml")
        );
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "- !include:sf/shared_1.yml\n"
            "- !include:sf/././shared_1.yml\n"
            "- !include:sf/shared_1.yml\n"
            "- !include:sf/sub/shared_1.yml\n"
            "- !include:sf/../sf/sub/shared_1.yml\n"
            "- !include:sf/sub/shared_1.yml\n"
            "- !include:sf/shared_2\n"
            "- !include:./sf/shared_2",

            "- 1\n"
            "- 1\n"
            "- 1\n"
            "- -1\n"
            "- -1\n"
            "- -1\n"
            "- -1\n"
            "- -1"
        ));

        /* repacking it will shared the same subfiles */
        Z_HELPER_RUN(z_create_tmp_subdir("sf-pack-1"));
        Z_HELPER_RUN(z_pack_yaml_file("sf-pack-1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "sf-pack-1/root.yml", "- !include:sf/shared_1.yml\n"
                                  "- !include:sf/shared_1.yml\n"
                                  "- !include:sf/shared_1.yml\n"
                                  "- !include:sf/sub/shared_1.yml\n"
                                  "- !include:sf/sub/shared_1.yml\n"
                                  "- !include:sf/sub/shared_1.yml\n"
                                  "- !include:sf/shared_2\n"
                                  "- !include:sf/shared_2\n"
        ));
        Z_HELPER_RUN(z_check_file("sf-pack-1/sf/shared_1.yml", "1\n"));
        Z_HELPER_RUN(z_check_file("sf-pack-1/sf/sub/shared_1.yml", "-1\n"));
        Z_HELPER_RUN(z_check_file(
            "sf-pack-1/sf/shared_2", "!include:sub/shared_1.yml\n"
        ));

        /* modifying some data will force the repacking to create new files */
        data.seq->datas.tab[1].scalar.u = 2;
        data.seq->datas.tab[2].scalar.u = 2;
        data.seq->datas.tab[4].scalar.i = -2;
        data.seq->datas.tab[5].scalar.i = -3;
        data.seq->datas.tab[7].scalar.i = -3;
        Z_HELPER_RUN(z_create_tmp_subdir("sf-pack-2"));
        Z_HELPER_RUN(z_pack_yaml_file("sf-pack-2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "sf-pack-2/root.yml", "- !include:sf/shared_1.yml\n"
                                  "- !include:sf/shared_1~1.yml\n"
                                  "- !include:sf/shared_1~1.yml\n"
                                  "- !include:sf/sub/shared_1.yml\n"
                                  "- !include:sf/sub/shared_1~1.yml\n"
                                  "- !include:sf/sub/shared_1~2.yml\n"
                                  "- !include:sf/shared_2\n"
                                  "- !include:sf/shared_2~1\n"
        ));
        Z_HELPER_RUN(z_check_file("sf-pack-2/sf/shared_1.yml", "1\n"));
        Z_HELPER_RUN(z_check_file("sf-pack-2/sf/shared_1~1.yml", "2\n"));
        Z_HELPER_RUN(z_check_file("sf-pack-2/sf/sub/shared_1.yml", "-1\n"));
        Z_HELPER_RUN(z_check_file("sf-pack-2/sf/sub/shared_1~1.yml", "-2\n"));
        Z_HELPER_RUN(z_check_file("sf-pack-2/sf/sub/shared_1~2.yml", "-3\n"));
        Z_HELPER_RUN(z_check_file(
            "sf-pack-2/sf/shared_2", "!include:sub/shared_1.yml\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "sf-pack-2/sf/shared_2~1", "!include:sub/shared_1~2.yml\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include presentation */

    Z_TEST(include_presentation) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        Z_HELPER_RUN(z_create_tmp_subdir("subpres/in"));
        Z_HELPER_RUN(z_write_yaml_file(
            "subpres/1.yml", "# Included!\n"
                             "!include:in/sub.yml"
        ));
        Z_HELPER_RUN(
            z_write_yaml_file("subpres/in/sub.yml", "[ 4, 2 ] # packed")
        );
        Z_HELPER_RUN(z_write_yaml_file(
            "subpres/weird~name", "jo: Jo\n"
                                  "# o\n"
                                  "o: ra"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "- !include:subpres/1.yml\n"
            "- !include:subpres/weird~name",

            /* XXX: the presentation associated with the "!include" data is
             * not included, as the data is inlined. */
            "- [ 4, 2 ] # packed\n"
            "- jo: Jo\n"
            "  # o\n"
            "  o: ra"
        ));

        Z_HELPER_RUN(z_create_tmp_subdir("newsubdir/in"));
        Z_HELPER_RUN(z_pack_yaml_file("newsubdir/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "newsubdir/root.yml", "- !include:subpres/1.yml\n"
                                  "- !include:subpres/weird~name\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "newsubdir/subpres/1.yml", "# Included!\n"
                                       "!include:in/sub.yml\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "newsubdir/subpres/in/sub.yml", "[ 4, 2 ] # packed\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "newsubdir/subpres/weird~name", "jo: Jo\n"
                                            "# o\n"
                                            "o: ra\n"
        ));

        /* Test erasing the include presentation for a node. The include tags
         * should still be:
         *  !include:path
         * and not:
         *  !include:path ~
         */
        tab_for_each_ptr(mapping, &pres.mappings) {
            if (lstr_equal(mapping->path, LSTR("[0]!"))) {
                Z_ASSERT(mapping->node.included);
                iop_init(
                    yaml__document_presentation,
                    &mapping->node.included->include_presentation
                );
                break;
            }
        }
        Z_HELPER_RUN(
            z_pack_yaml_file("newsubdir2/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file(
            "newsubdir2/root.yml", "- !include:subpres/1.yml\n"
                                   "- !include:subpres/weird~name\n"
        ));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    Z_TEST(include_quoted_keys) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* A quoted key that holds a '.' has its own presentation path: it
         * does not take the path of a nested key. */
        Z_HELPER_RUN(z_write_yaml_file(
            "quoted_keys.yml", "\"a.b\": 1 # first\n"
                               "a:\n"
                               "  b: 2 # second"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "x: !include:quoted_keys.yml\n"
            "  \"c.d\": 3\n"
            "  \"e\\\"f\": 4\n"
            "  \"g h\": 5\n"
            "  i_j: 6",

            "x:\n"
            "  a.b: 1 # first\n"
            "  a:\n"
            "    b: 2 # second\n"
            "  c.d: 3\n"
            "  \"e\\\"f\": 4\n"
            "  \"g h\": 5\n"
            "  i_j: 6"
        ));

        Z_HELPER_RUN(
            z_pack_yaml_file("quoted_keys/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file(
            "quoted_keys/root.yml", "x: !include:quoted_keys.yml\n"
                                    "  c.d: 3\n"
                                    "  \"e\\\"f\": 4\n"
                                    "  \"g h\": 5\n"
                                    "  i_j: 6\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "quoted_keys/quoted_keys.yml", "a.b: 1 # first\n"
                                           "a:\n"
                                           "  b: 2 # second\n"
        ));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include raw */

    Z_TEST(include_raw) {
        t_scope;
        yaml_data_t data;
        yaml_data_t new_data;
        yaml_data_t bool_data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Write a JSON file */
        Z_HELPER_RUN(z_create_tmp_subdir("raw"));
        Z_HELPER_RUN(z_write_yaml_file(
            "raw/inner.json", "{\n"
                              "  \"foo\": 2\n"
                              "}"
        ));
        /* include it verbatim as a string in a YAML document */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, "- !includeraw:raw/inner.json",

            "- !bin ewogICJmb28iOiAyCn0K"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &data.seq->datas.tab[0].span, "<string>:1:3: err\n"
                                          "- !includeraw:raw/inner.json\n"
                                          "  ^^^^^^^^^^^^^^^^^^^^^^^^^^"
        ));

        /* check repacking with presentation */
        Z_HELPER_RUN(z_pack_yaml_file("packraw/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(
            z_check_file("packraw/root.yml", "- !includeraw:raw/inner.json\n")
        );
        Z_HELPER_RUN(z_check_file(
            "packraw/raw/inner.json", "{\n"
                                      "  \"foo\": 2\n"
                                      "}\n"
        ));

        /* check that repacking as a string instead of bytes does not change
         * the result. */
        Z_HELPER_RUN(z_check_yaml_scalar(
            &data.seq->datas.tab[0], YAML_SCALAR_BYTES, 1, 3, 1, 29
        ));
        data.seq->datas.tab[0].scalar.type = YAML_SCALAR_STRING;
        Z_HELPER_RUN(
            _z_pack_yaml_file("packraw/root.yml", &data, &pres, 0, false)
        );
        data.seq->datas.tab[0].scalar.type = YAML_SCALAR_BYTES;
        Z_HELPER_RUN(
            z_check_file("packraw/root.yml", "- !includeraw:raw/inner.json\n")
        );
        Z_HELPER_RUN(z_check_file(
            "packraw/raw/inner.json", "{\n"
                                      "  \"foo\": 2\n"
                                      "}\n"
        ));

        /* if the included data is no longer a string, it will be dumped as
         * a classic include. */
        t_yaml_data_new_obj(&new_data, 2);
        yaml_obj_add_field(&new_data, LSTR("json"), data.seq->datas.tab[0]);
        yaml_data_set_bool(&bool_data, true);
        yaml_obj_add_field(&new_data, LSTR("b"), bool_data);
        data.seq->datas.tab[0] = new_data;
        Z_HELPER_RUN(z_pack_yaml_file("packraw2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "packraw2/root.yml",
            /* TODO: we still keep the same file extension, which isn't ideal.
             * Maybe adding a .yml on top of it (without removing the old
             * extension) would be better, maybe even adding a prefix comment
             * for the include explaining the file could no longer be packed
             * raw. */
            "- !include:raw/inner.json\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "packraw2/raw/inner.json", "json: !bin ewogICJmb28iOiAyCn0K\n"
                                       "b: true\n"
        ));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include with symbolic links */

    Z_TEST(include_with_symlink) {
        t_scope;
        const char *path;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        Z_HELPER_RUN(z_write_yaml_file("a.yml", "a from top dir"));

        Z_HELPER_RUN(z_create_tmp_subdir("subdir"));
        Z_HELPER_RUN(z_write_yaml_file(
            "subdir/sym.yml", "- !include:a.yml\n"
                              "- !include:b.yml"
        ));
        Z_HELPER_RUN(z_write_yaml_file("subdir/b.yml", "I am b"));

        path = t_fmt("%pL/symlink.yml", &z_tmpdir_g);
        Z_ASSERT_N(symlink("subdir/sym.yml", path), "%m");

        /* This should fail: the include a.yml should not match
         * the top dir one. */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "!include:symlink.yml",

            "<string>:1:1: invalid include, cannot read file symlink.yml: "
            "No such file or directory\n"
            "!include:symlink.yml\n"
            "^^^^^^^^^^^^^^^^^^^^"
        ));

        Z_HELPER_RUN(z_write_yaml_file("subdir/a.yml", "a from sub dir"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "- !include:a.yml\n"
            "- !include:symlink.yml",

            "- a from top dir\n"
            "- - a from sub dir\n"
            "  - I am b"
        ));

        /* repack: this will cause conflict on a.yml */
        Z_HELPER_RUN(z_pack_yaml_file("out/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "out/root.yml", "- !include:a.yml\n"
                            "- !include:symlink.yml\n"
        ));
        Z_HELPER_RUN(z_check_file("out/a.yml", "a from top dir\n"));
        Z_HELPER_RUN(z_check_file(
            "out/symlink.yml", "- !include:a~1.yml\n"
                               "- !include:b.yml\n"
        ));
        Z_HELPER_RUN(z_check_file("out/a~1.yml", "a from sub dir\n"));
        Z_HELPER_RUN(z_check_file("out/b.yml", "I am b\n"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Include with symbolic links and root dir */

    Z_TEST(include_symlink_rootdir) {
        t_scope;
        const char *path;

        /* Including through a symbolic link resets the root dir, to allow
         * relative includes from a symbolic link outside of the original
         * root dir. */
        Z_HELPER_RUN(z_create_tmp_subdir("root_subdir"));
        Z_HELPER_RUN(z_create_tmp_subdir("sym_subdir"));

        Z_HELPER_RUN(
            z_write_yaml_file("sym_subdir/sym.yml", "!include:a.yml\n")
        );
        Z_HELPER_RUN(
            z_write_yaml_file("sym_subdir/a.yml", "I am a from sym dir")
        );
        path = t_fmt("%pL/root_subdir/symlink.yml", &z_tmpdir_g);
        Z_ASSERT_N(symlink("../sym_subdir/sym.yml", path), "%m");

        /* This should fail: the include a.yml should not match
         * the top dir one. */
        path = t_fmt("%pL/root_subdir", &z_tmpdir_g);
        Z_HELPER_RUN(t_z_yaml_test_parse_success_from_dir(
            NULL, NULL, NULL, 0, path, "!include:symlink.yml",

            "I am a from sym dir"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Override */

    Z_TEST(override) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *grandchild;
        const char *child;
        const char *root;

        /* test override of scalars, object, sequence */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "a: 3\n"
                         "b: { c: c }\n"
                         "c:\n"
                         "  - 3\n"
                         "  - 4\n"
                         "d: {}\n"
                         "e: []\n"
                         "f:\n"
                         "g: ~\n"
                         "h: ~"
        ));
        root = "- !include:inner.yml\n"
               "  a: 4\n"
               "\n"
               "  b: { new: true, c: ~ }\n"
               "  c: [ 5, 6 ] # array\n"
               "  d:\n"
               "    dd: 7\n"
               "  e:\n"
               "    - []\n"
               "  f: [ 1 ]\n"
               "  g: { b: 3 }\n"
               "  h: str\n"
               "  # prefix i\n"
               "  i: ~";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- a: 4\n"
            "  b: { c: ~, new: true }\n"
            "  c:\n"
            "    - 3\n"
            "    - 4\n"
            "    - 5\n"
            "    - 6\n"
            "  d:\n"
            "    dd: 7\n"
            "  e:\n"
            "    - []\n"
            "  f:\n"
            "    - 1\n"
            "  g:\n"
            "    b: 3\n"
            "  h: str\n"
            "  i: ~"
        ));
        /* test recreation of override when packing into files */
        Z_HELPER_RUN(
            z_pack_yaml_file("override_1/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(
            z_check_file("override_1/root.yml", t_fmt("%s\n", root))
        );
        Z_HELPER_RUN(z_check_file(
            "override_1/inner.yml",
            /* XXX: lost flow mode, incompatible with override */
            "a: 3\n"
            "b:\n"
            "  c: c\n"
            "c:\n"
            "  - 3\n"
            "  - 4\n"
            "d: {}\n"
            "e: []\n"
            "f:\n"
            "g: ~\n"
            "h: ~\n"
        ));
        Z_HELPER_RUN(
            z_check_file("override_1/root.yml", t_fmt("%s\n", root))
        );
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );
        yaml_parse_delete(&env);

        /* test override of override through includes */
        grandchild = "# prefix gc a\n"
                     "a: 1 # inline gc 1\n"
                     "# prefix gc b\n"
                     "b: 2 # inline gc 2\n"
                     "# prefix gc c\n"
                     "c: 3 # inline gc 3\n"
                     "# prefix gc d\n"
                     "d: 4 # inline gc 4\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));
        child = "# prefix child g\n"
                "g:\n"
                "  # prefix include gc\n"
                "  !include:grandchild.yml\n"
                "  c: 5 # inline child 5\n"
                "  # prefix child d\n"
                "  d: 6 # inline child 6\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "# prefix seq\n"
               "-\n"
               "  # prefix include c\n"
               "  !include:child.yml\n"
               "  g: # inline g\n"
               "    # prefix b\n"
               "    b: 7 # inline 7\n"
               "    # prefix c\n"
               "    c: 8 # inline 8\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            /* XXX: the presentation of the original file is used. This is
             * a side effect of how the presentation is stored, but it isn't
             * clear what would be the right behavior. Both have sensical
             * meaning. */
            "# prefix seq\n"
            "-\n"
            "  # prefix child g\n"
            "  g:\n"
            "    # prefix gc a\n"
            "    a: 1 # inline gc 1\n"
            "    # prefix gc b\n"
            "    b: 7 # inline gc 2\n"
            "    # prefix gc c\n"
            "    c: 8 # inline gc 3\n"
            "    # prefix gc d\n"
            "    d: 6 # inline gc 4\n"
        ));

        /* test recreation of override when packing into files */
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );
        Z_HELPER_RUN(
            z_pack_yaml_file("override_2/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file("override_2/grandchild.yml", grandchild));
        Z_HELPER_RUN(z_check_file("override_2/child.yml", child));
        Z_HELPER_RUN(z_check_file("override_2/root.yml", root));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    Z_TEST(override_original_text) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const yaml__presentation_override_node__t *node;
        const yaml__presentation_merge_key__t *merge_key;
        const yaml__data__t *original;

        /* The value that an override replaces keeps the text of a number,
         * but the packer writes the value. */
        Z_HELPER_RUN(z_write_yaml_file("text.yml", "a: 007"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:text.yml\n"
            "a: b",

            "a: b"
        ));
        Z_ASSERT_EQ(data.presentation->included->override->nodes.len, 1);
        node = &data.presentation->included->override->nodes.tab[0];
        original = node->original_data;
        Z_ASSERT_P(original);
        Z_ASSERT_EQ(original->value.scalar.u, 7U);
        Z_ASSERT_LSTREQUAL(original->text, LSTR("007"));
        Z_HELPER_RUN(
            z_pack_yaml_file("original_text/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file("original_text/text.yml", "a: 7\n"));
        yaml_parse_delete(&env);

        /* a negative integer keeps no text */
        Z_HELPER_RUN(z_write_yaml_file("negative.yml", "a: -7"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:negative.yml\n"
            "a: b",

            "a: b"
        ));
        node = &data.presentation->included->override->nodes.tab[0];
        original = node->original_data;
        Z_ASSERT_P(original);
        Z_ASSERT_EQ(original->value.scalar.i, -7);
        Z_ASSERT_NULL(original->text.s);

        /* a tagged number keeps no text: its span starts at the tag */
        Z_HELPER_RUN(z_write_yaml_file("tagged.yml", "a: !foo 007"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:tagged.yml\n"
            "a: b",

            "a: b"
        ));
        node = &data.presentation->included->override->nodes.tab[0];
        original = node->original_data;
        Z_ASSERT_P(original);
        Z_ASSERT_EQ(original->value.scalar.u, 7U);
        Z_ASSERT_NULL(original->text.s);

        /* the same for a key that overrides a merge key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "<<: { a: True }\n"
            "a: b",

            "<<: { a: true }\n"
            "a: b"
        ));
        merge_key = data.presentation->merge_key;
        Z_ASSERT_EQ(merge_key->elements.len, 2);
        original = merge_key->elements.tab[1].keys.tab[0].original_data;
        Z_ASSERT_P(original);
        Z_ASSERT(original->value.scalar.b);
        Z_ASSERT_LSTREQUAL(original->text, LSTR("True"));
    } Z_TEST_END;

    Z_TEST(override_dollar_key) {
        t_scope;
        yaml_data_t data;

        /* an override can set a key that starts with '$' */
        Z_HELPER_RUN(z_write_yaml_file(
            "dollar.yml", "a: 1\n"
                          "$ref: x"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:dollar.yml\n"
            "$ref: y",

            "a: 1\n"
            "$ref: y"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Override errors */

    Z_TEST(override_errors) {
        t_scope;

        Z_HELPER_RUN(
            z_write_yaml_file("inner.yml", "a: { b: { c: { d: { e: ~ } } } }")
        );
        Z_HELPER_RUN(z_write_yaml_file("override.yml", "2"));

        /* only objects allowed as overrides */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  - 1\n"
            "  - 2",

            "input.yml:1:6: wrong type of data, "
            "override data after include must be an object\n"
            "key: !include:inner.yml\n"
            "     ^ starting here"
        ));
        /* See ticket #73983. An override from an include should get a proper
         * span. We test this by triggering an error on the override. */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  - !include:override.yml",

            "input.yml:1:6: wrong type of data, "
            "override data after include must be an object\n"
            "key: !include:inner.yml\n"
            "     ^ starting here"
        ));

        /* must have same type as overridden data */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  a:\n"
            "    b:\n"
            "      c:\n"
            "        - 1",

            "input.yml:5:9: cannot change types of data in override, "
            "overridden data is an object and not a sequence\n"
            "        - 1\n"
            "        ^ starting here"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Override conflict handling */

    Z_TEST(override_conflict_handling) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;

        /* Test removal of added node */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "a: 1\n"
                         "b: 2"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "- !include:inner.yml\n"
            "  b: 3\n"
            "  c: 4",

            "- a: 1\n"
            "  b: 3\n"
            "  c: 4"
        ));

        /* modify value in the AST */
        data.seq->datas.tab[0].obj->fields.tab[1].data.scalar.u = 10;
        data.seq->datas.tab[0].obj->fields.tab[2].data.scalar.u = 20;

        /* This value should get resolved in the override */
        root = "- !include:inner.yml\n"
               "  b: 10\n"
               "  c: 20";
        Z_HELPER_RUN(
            z_pack_yaml_in_sb_with_subfiles("conflicts_1", &data, &pres, root)
        );
        Z_HELPER_RUN(z_check_file(
            "conflicts_1/inner.yml", "a: 1\n"
                                     "b: 2\n"
        ));
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );

        /* remove added node from AST */
        data.seq->datas.tab[0].obj->fields.len--;

        /* When packing into files, the override is normally recreated, but
         * here a node is removed. */
        Z_HELPER_RUN(z_pack_yaml_in_sb_with_subfiles(
            "conflicts_2", &data, &pres,
            "- !include:inner.yml\n"
            "  b: 10"
        ));
        Z_HELPER_RUN(z_check_file(
            "conflicts_2/inner.yml", "a: 1\n"
                                     "b: 2\n"
        ));

        /* Remove node b as well. This will remove the override entirely. */
        data.seq->datas.tab[0].obj->fields.len--;
        Z_HELPER_RUN(z_pack_yaml_in_sb_with_subfiles(
            "conflicts_3", &data, &pres,
            /* TODO: we lost the overrides, so we pack an empty obj. It would
             * be cleaner to pach an empty null. */
            "- !include:inner.yml {}"
        ));
        Z_HELPER_RUN(z_check_file("conflicts_3/inner.yml", "a: 1\n"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Override shared subfiles */

    Z_TEST(override_shared_subfiles) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;

        Z_HELPER_RUN(z_write_yaml_file(
            "grandchild.yml", "a: a\n"
                              "b: b"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "child.yml", "!include:grandchild.yml\n"
                         "b: B"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "- !include:child.yml\n"
            "  a: 0\n"
            "- !include:child.yml\n"
            "  a: 1\n"
            "- !include:child.yml\n"
            "  b: 2",

            "- a: 0\n"
            "  b: B\n"
            "- a: 1\n"
            "  b: B\n"
            "- a: a\n"
            "  b: 2"
        ));

        /* repack into a file: the included subfiles should be shared */
        root = "- !include:child.yml\n"
               "  a: 0\n"
               "- !include:child.yml\n"
               "  a: 1\n"
               "- !include:child.yml\n"
               "  b: 2";
        Z_HELPER_RUN(z_pack_yaml_in_sb_with_subfiles(
            "override_shared_1", &data, &pres, root
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_1/child.yml", "!include:grandchild.yml\n"
                                           "b: B\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_1/grandchild.yml", "a: a\n"
                                                "b: b\n"
        ));
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );

        /* modify [0].b. This will modify its child, but the grandchild is
         * still shared. */
        data.seq->datas.tab[0].obj->fields.tab[1].data.scalar.s = LSTR("B2");
        Z_HELPER_RUN(z_pack_yaml_in_sb_with_subfiles(
            "override_shared_2", &data, &pres,
            "- !include:child.yml\n"
            "  a: 0\n"
            "- !include:child~1.yml\n"
            "  a: 1\n"
            "- !include:child~1.yml\n"
            "  b: 2"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/child.yml", "!include:grandchild.yml\n"
                                           "b: B2\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/child~1.yml", "!include:grandchild.yml\n"
                                             "b: B\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/grandchild.yml", "a: a\n"
                                                "b: b\n"
        ));
        /* When packing with NO_SUBFILES, we do not check for collisions,
         * so the include path are kept. */
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );

        /* reset [0].b, and modify [2].a. The grandchild will differ, but the
         * child is the same */
        data.seq->datas.tab[0].obj->fields.tab[1].data.scalar.s = LSTR("B");
        data.seq->datas.tab[2].obj->fields.tab[0].data.scalar.s = LSTR("A");

        Z_HELPER_RUN(z_pack_yaml_in_sb_with_subfiles(
            "override_shared_2", &data, &pres,
            "- !include:child.yml\n"
            "  a: 0\n"
            "- !include:child.yml\n"
            "  a: 1\n"
            "- !include:child~1.yml\n"
            "  b: 2"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/child.yml", "!include:grandchild.yml\n"
                                           "b: B\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/child~1.yml", "!include:grandchild~1.yml\n"
                                             "b: B\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/grandchild.yml", "a: a\n"
                                                "b: b\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "override_shared_2/grandchild~1.yml", "a: A\n"
                                                  "b: b\n"
        ));
        Z_HELPER_RUN(
            z_yaml_test_pack(&data, &pres, YAML_PACK_NO_SUBFILES, root)
        );

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Merge key */

    Z_TEST(merge_key) {
        t_scope;
        yaml__document_presentation__t empty_pres;
        yaml_data_t data;
        yaml_data_t *f;
        yaml_pack_env_t *pack_env;
        SB_1k(pack);
        SB_1k(err);

        /* Allow packing with empty presentation, to get raw AST */
        iop_init(yaml__document_presentation, &empty_pres);

        /* test with a single merge key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!foo\n"
            "<<:\n"
            "  a: 2\n"
            "  d: ~",

            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, 0,
            "!foo\n"
            "a: 2\n"
            "d: ~"
        ));

        /* merge key + obj */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "<<:\n"
            "  a: 2\n"
            "  d: ~\n"
            "a: 1\n"
            "c: 3",

            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, 0,
            "a: 1\n"
            "d: ~\n"
            "c: 3"
        ));

        /* multiple merge elements + obj */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a:\n"
            "  <<:\n"
            "    - x: { a: 1, b: [ 1, 2, z: 5 ] }\n"
            "      y: 2\n"
            "      w: 8\n"
            "    - { x: 3, z: -1, p: 0 }\n"
            "  p: 3\n"
            "  w: a\n"
            "  q: ~",

            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, 0,
            "a:\n"
            "  x: 3\n"
            "  y: 2\n"
            "  w: a\n"
            "  z: -1\n"
            "  p: 3\n"
            "  q: ~"
        ));

        f = &data.obj->fields.tab[0].data;
        /* Test correct spans for all fields */
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[0].key_span, "<string>:6:9: err\n"
                                             "    - { x: 3, z: -1, p: 0 }\n"
                                             "        ^"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[0].data.span, "<string>:6:12: err\n"
                                              "    - { x: 3, z: -1, p: 0 }\n"
                                              "           ^"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[1].key_span, "<string>:4:7: err\n"
                                             "      y: 2\n"
                                             "      ^"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[1].data.span, "<string>:4:10: err\n"
                                              "      y: 2\n"
                                              "         ^"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[4].key_span, "<string>:7:3: err\n"
                                             "  p: 3\n"
                                             "  ^"
        ));
        Z_HELPER_RUN(z_test_pretty_print(
            &f->obj->fields.tab[4].data.span, "<string>:7:6: err\n"
                                              "  p: 3\n"
                                              "     ^"
        ));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "<<:\n"
            "  - x: 1\n"
            "  - x: 2\n"
            "x: 3",

            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(&data, &empty_pres, 0, "x: 3"));

        /* an error in the object of a merge key fails the packing */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a:\n"
            "  <<: { x: 1 }\n"
            "  y: 2",

            NULL
        ));
        pack_env = t_yaml_pack_env_new();
        Z_ASSERT_NEG(
            t_yaml_pack(pack_env, &data, &z_yaml_write_fail_on_y, &pack, &err)
        );
        Z_ASSERT_STREQUAL(err.data, "cannot write `y`");
    } Z_TEST_END;

    /* }}} */
    /* {{{ Merge key with includes */

    Z_TEST(merge_key_with_includes) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t empty_pres;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *child1;
        const char *child2;
        const char *gc2;
        const char *root;

        child1 = "# This is child1 values\n"
                 "a: se\n"
                 "b:\n"
                 "  - ki # comment\n"
                 "  - ro\n";
        Z_HELPER_RUN(z_write_yaml_file("child1.yml", child1));
        gc2 = "c: shu\n";
        Z_HELPER_RUN(z_write_yaml_file("gc2.yml", gc2));
        child2 = "!include:gc2.yml\n"
                 "d: ar\n";
        Z_HELPER_RUN(z_write_yaml_file("child2.yml", child2));
        root = "# Add default values\n"
               "<<:\n"
               "  # goty\n"
               "  - !include:child1.yml\n"
               "  # bad\n"
               "  - !include:child2.yml\n"
               "    d: ra\n"
               "\n"
               "# Then add specific values\n"
               "e: ISS\n";

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "# Add default values\n"
            "<<:\n"
            "  # goty\n"
            "  -\n"
            "    # This is child1 values\n"
            "    a: se\n"
            "    b:\n"
            "      - ki # comment\n"
            "      - ro\n"
            "  # bad\n"
            "  - c: shu\n"
            "    d: ra\n"
            "\n"
            "# Then add specific values\n"
            "e: ISS"
        ));

        /* Test packing with empty presentation, to get raw AST */
        iop_init(yaml__document_presentation, &empty_pres);
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, 0,
            "a: se\n"
            "b:\n"
            "  - ki\n"
            "  - ro\n"
            "c: shu\n"
            "d: ra\n"
            "e: ISS"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("merge_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("merge_1/root.yml", root));
        Z_HELPER_RUN(z_check_file("merge_1/child1.yml", child1));
        Z_HELPER_RUN(z_check_file("merge_1/child2.yml", child2));
        Z_HELPER_RUN(z_check_file("merge_1/gc2.yml", gc2));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Merge key modification handling */

    Z_TEST(merge_key_modif_handling) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        yaml_data_t new_data;
        yaml_data_t new_scalar;

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "<<:\n"
            "  - { x: 1, y: 2, z: 3 }\n"
            "  - { a: a, y: 3, c: c }\n"
            "z: z\n"
            "c: C",

            NULL
        ));
        /* modify data to:
         *  - remove one override: x, y, z
         *  - change a value used in one element and after: c
         *  - add a new element: k
         */
        t_yaml_data_new_obj(&new_data, 3);

        yaml_data_set_string(&new_scalar, LSTR("O"));
        yaml_obj_add_field(&new_data, LSTR("c"), new_scalar);

        yaml_data_set_string(&new_scalar, LSTR("a"));
        yaml_obj_add_field(&new_data, LSTR("a"), new_scalar);

        yaml_data_set_string(&new_scalar, LSTR("K"));
        yaml_obj_add_field(&new_data, LSTR("k"), new_scalar);

        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<:\n"
            "  a: a\n"
            "  c: c\n"
            "c: O\n"
            "k: K"
        ));
        yaml_parse_delete(&env);

        /* test removal of keys not in merge key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "<<: { x: x }\n"
            "y: y\n"
            "z: z",

            NULL
        ));

        /* Remove y and z */
        data.obj->fields.len -= 2;
        Z_HELPER_RUN(z_yaml_test_pack(&data, &pres, 0, "<<: { x: x }"));

        /* change z */
        data.obj->fields.len += 2;
        data.obj->fields.tab[2].key = LSTR("a");
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &pres, 0,
            "<<: { x: x }\n"
            "y: y\n"
            "a: z"
        ));

        /* change y as well */
        data.obj->fields.tab[1].key = LSTR("b");
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &pres, 0,
            "<<: { x: x }\n"
            "b: y\n"
            "a: z"
        ));
        yaml_parse_delete(&env);

        /* test addition of new keys, spilling outside the merge key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, "<<: { x: x }",

            NULL
        ));

        t_yaml_data_new_obj(&new_data, 2);
        yaml_data_set_string(&new_scalar, LSTR("0"));
        yaml_obj_add_field(&new_data, LSTR("x"), new_scalar);
        yaml_data_set_string(&new_scalar, LSTR("1"));
        yaml_obj_add_field(&new_data, LSTR("y"), new_scalar);

        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<: { x: 0 }\n"
            "y: 1"
        ));
        yaml_parse_delete(&env);

        /* test suppression of last merge element, and addition of new fields.
         */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "<<:\n"
            "  - { x: x }\n"
            "  - { y: y }",

            NULL
        ));

        t_yaml_data_new_obj(&new_data, 2);
        yaml_data_set_string(&new_scalar, LSTR("x"));
        yaml_obj_add_field(&new_data, LSTR("x"), new_scalar);
        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<:\n"
            "  x: x"
        ));

        yaml_data_set_string(&new_scalar, LSTR("z"));
        yaml_obj_add_field(&new_data, LSTR("z"), new_scalar);
        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<:\n"
            "  x: x\n"
            "z: z"
        ));

        new_data.obj->fields.tab[0].key = LSTR("y");
        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<:\n"
            "  y: x\n"
            "z: z"
        ));

        new_data.obj->fields.len--;
        Z_HELPER_RUN(z_yaml_test_pack(
            &new_data, &pres, 0,
            "<<:\n"
            "  y: x"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Merge key with override */

    Z_TEST(merge_key_with_override) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *child;
        const char *root;

        /* TODO: overrides do not work well with merge keys. This is a
         * test example showing how it behaves... */

        child = "<<:\n"
                "  - { x: x, y: [ 1, 2 ], w: 2 }\n"
                "  - { x: X, z: z, w: 3 }\n"
                "x:\n"
                "  a: A\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "!include:child.yml\n"
               "w: 4\n"
               "x:\n"
               "  a: ~\n"
               "  b: b\n"
               "y:\n"
               "  - 3\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "<<:\n"
            "  - { x: x, y: [ 1, 2, 3 ], w: 2 }\n"
            "  - { x: X, z: z, w: 4 }\n"
            "x:\n"
            "  a: ~\n"
            "  b: b"
        ));

        Z_HELPER_RUN(
            z_pack_yaml_file("merge_ov_1/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file(
            "merge_ov_1/root.yml", "!include:child.yml\n"
                                   "x:\n"
                                   "  a: ~\n"
                                   "  b: b\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "merge_ov_1/child.yml", "<<:\n"
                                    "  - { x: x, y: [ 1, 2, 3 ], w: 2 }\n"
                                    "  - { x: X, z: z, w: 4 }\n"
                                    "x:\n"
                                    "  a: A\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Merge key with variables */

    Z_TEST(merge_key_with_variables) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *child;
        const char *root;

        /* TODO: overrides do not work well with merge keys. This is a
         * test example showing how it behaves... */

        child = "<<:\n"
                "  a: \"$(a) \\$(b)\"\n"
                "  b:\n"
                "    c: <$(c)>\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "!include:child.yml\n"
               "variables:\n"
               "  a: 1\n"
               "  c: 2\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "<<:\n"
            "  a: \"1 \\$(b)\"\n"
            "  b:\n"
            "    c: <2>"
        ));

        Z_HELPER_RUN(z_pack_yaml_file("merge_var/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("merge_var/root.yml", root));
        Z_HELPER_RUN(z_check_file("merge_var/child.yml", child));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing scalars */

    Z_TEST(parsing_scalar) {
        t_scope;
        yaml_data_t data;

        /* string */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "unquoted string", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 16)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("unquoted string"));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "a string value");

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!tag unquoted string", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 21)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("unquoted string"));
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged string value"
        );

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\" quoted: 5 \"", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 14)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR(" quoted: 5 "));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "  trimmed   ", "trimmed"
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 3, 1, 10)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("trimmed"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a:x:b", "\"a:x:b\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 6)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("a:x:b"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"true\"", "\"true\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 7)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("true"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\$a\"", "\"\\\\$a\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 6)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("\\$a"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\$(a\"", "\"\\$(a\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 7)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(a"));

        /* escape sequences of standard YAML */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "\"\\x41\\xe9\\U000000e9\\N\\_\\L\\P\\ \\t\\0\"",
            "\"A\\u00e9\\u00e9\\u0085\\u00a0\\u2028\\u2029 \\t\\u0000\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.scalar.s, LSTR_IMMED_V(
                               "A\xc3\xa9\xc3\xa9\xc2\x85\xc2\xa0\xe2\x80\xa8"
                               "\xe2\x80\xa9 \t\0"
                           )
        );

        /* a backslash before a tab character */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"a\\\tb\"", "\"a\\tb\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("a\tb"));

        /* a character above U+FFFF is written as a surrogate pair, which
         * the parsers of 2024.6 and later read */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\U0001F600\"", "\"\\ud83d\\ude00\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("\xf0\x9f\x98\x80"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\ud83d\\ude00\"", NULL
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("\xf0\x9f\x98\x80"));

        /* ps_getuc() decodes these invalid bytes as U+110000: they are
         * written one by one, as the other invalid UTF-8 */
        yaml_data_set_string(&data, LSTR("\xf4\x90\x80\x80"));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, NULL, 0, "\"\\u00f4\\u0090\\u0080\\u0080\""
        ));

        /* a code point above U+10FFFF is invalid */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "\"\\U80000000\"",

            "<string>:1:2: expected string, invalid backslash\n"
            "\"\\U80000000\"\n"
            " ^"
        ));

        /* "\0" is a null character, even before digits */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\012\"", "\"\\u000012\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.scalar.s, LSTR_IMMED_V(
                               "\0"
                               "12"
                           )
        );

        /* escape sequences that only IOP accepts */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\'\\101\\q\"", "\"'A\\\\q\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("'A\\q"));

        /* an escaped '$' before a '(' is not a variable */
        Z_HELPER_RUN(
            z_write_yaml_file("escaped_dollar.yml", "\"\\u0024(a) $(b)\"")
        );
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:escaped_dollar.yml\n"
            "variables:\n"
            "  b: c",

            "\"\\$(a) c\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(a) c"));

        /* idem when the escape sequences write the whole "$(" */
        Z_HELPER_RUN(z_write_yaml_file(
            "escaped_dollar2.yml", "\"\\x24\\x28a) \\x24(b) $(c)\""
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:escaped_dollar2.yml\n"
            "variables:\n"
            "  c: d",

            "\"\\$(a) \\$(b) d\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(a) $(b) d"));

        /* idem when an escaped line break joins a '$' and a '(' */
        Z_HELPER_RUN(
            z_write_yaml_file("escaped_dollar3.yml", "\"$\\\n  (a) $(b)\"")
        );
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:escaped_dollar3.yml\n"
            "variables:\n"
            "  b: c",

            "\"\\$(a) c\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(a) c"));

        Z_HELPER_RUN(z_write_yaml_file(
            "escaped_dollar4.yml", "\"\\$(a) $\\\n  (b) $(c)\""
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:escaped_dollar4.yml\n"
            "variables:\n"
            "  c: d",

            "\"\\$(a) \\$(b) d\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(a) $(b) d"));

        /* a '#' starts a comment only after a space */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a#b # c\n", "\"a#b\" # c\n"
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 4)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("a#b"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "[a#b, c] # d\n", "[ \"a#b\", c ] # d\n"
        ));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR("a#b"));

        /* single-quoted strings have no escape sequence, except "''" */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "'it''s: \\n'", "\"it's: \\\\n\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 12)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("it's: \\n"));

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "''", "\"\"")
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR(""));

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "\"'a\"", NULL)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("'a"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "'true'", "\"true\""
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_STRING, 1, 1, 1, 7)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("true"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "['a, b', '', c]", "[ \"a, b\", \"\", c ]"
        ));
        Z_ASSERT_EQ(data.seq->datas.len, 3);
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR("a, b"));

        /* null */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "~", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 2)
        );
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "a null value");

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "!tag ~", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 7)
        );
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged null value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "null", "~")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 5)
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "NulL", "~")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 5)
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "", "")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 1)
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "!v", "!v")
        );
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("v"));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_NULL, 1, 1, 1, 3)
        );

        /* bool */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "true", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BOOL, 1, 1, 1, 5)
        );
        Z_ASSERT(data.scalar.b);
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a boolean value"
        );

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!tag true", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BOOL, 1, 1, 1, 10)
        );
        Z_ASSERT(data.scalar.b);
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged boolean value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "TrUE", "true")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BOOL, 1, 1, 1, 5)
        );
        Z_ASSERT(data.scalar.b);

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "false", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BOOL, 1, 1, 1, 6)
        );
        Z_ASSERT(!data.scalar.b);

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "FALse", "false"
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BOOL, 1, 1, 1, 6)
        );
        Z_ASSERT(!data.scalar.b);

        /* uint */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "0", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_UINT, 1, 1, 1, 2)
        );
        Z_ASSERT_EQ(data.scalar.u, 0UL);
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "an unsigned integer value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "!tag 0", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_UINT, 1, 1, 1, 7)
        );
        Z_ASSERT_EQ(data.scalar.u, 0UL);
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false),
            "a tagged unsigned integer value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "153", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_UINT, 1, 1, 1, 4)
        );
        Z_ASSERT_EQ(data.scalar.u, 153UL);

        /* -0 will still generate UINT */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "-0", "0")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_UINT, 1, 1, 1, 3)
        );

        /* int */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "-1", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_scalar(&data, YAML_SCALAR_INT, 1, 1, 1, 3));
        Z_ASSERT_EQ(data.scalar.i, -1L);
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "an integer value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "!tag -1", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_scalar(&data, YAML_SCALAR_INT, 1, 1, 1, 8));
        Z_ASSERT_EQ(data.scalar.i, -1L);
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged integer value"
        );

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "-153", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_scalar(&data, YAML_SCALAR_INT, 1, 1, 1, 5));
        Z_ASSERT_EQ(data.scalar.i, -153L);

        /* double */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "0.5", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 4)
        );
        Z_ASSERT_EQ(data.scalar.d, 0.5);
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "a double value");

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!tag 0.5", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 9)
        );
        Z_ASSERT_EQ(data.scalar.d, 0.5);
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag"));
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged double value"
        );

        /* a double is written with a '.' */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "-1e3", "-1000.0"
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 5)
        );
        Z_ASSERT_EQ(data.scalar.d, -1000.0);

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "-.Inf", NULL)
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 6)
        );
        Z_ASSERT_EQ(isinf(data.scalar.d), -1);

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, ".INf", ".Inf")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 5)
        );
        Z_ASSERT_EQ(isinf(data.scalar.d), 1);

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, ".NAN", ".NaN")
        );
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_DOUBLE, 1, 1, 1, 5)
        );
        Z_ASSERT(isnan(data.scalar.d));

        /* binary */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!bin SGk=", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BYTES, 1, 1, 1, 10)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("Hi"));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "a binary value");

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!bin ABCDEFGH", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BYTES, 1, 1, 1, 14)
        );
        Z_ASSERT_LSTREQUAL(
            data.scalar.s, LSTR_DATA_V("\x00\x10\x83\x10\x51\x87", 6)
        );

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!bin \"1234\"", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BYTES, 1, 1, 1, 12)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR_DATA_V("\xd7\x6d\xf8", 3));
        /* the binary tag reads the text of a plain scalar, even if it reads
         * as a number */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!bin 1234", NULL
        ));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&data, YAML_SCALAR_BYTES, 1, 1, 1, 10)
        );
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR_DATA_V("\xd7\x6d\xf8", 3));

        /* "!!binary" is the binary tag of standard YAML */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!!binary |\n"
            "  SGVs\n"
            "  bG8=\n",

            "!bin \"SGVsbG8=\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("Hello"));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "!!str a",

            "<string>:1:1: invalid tag, only the !!binary tag of standard "
            "YAML is supported\n"
            "!!str a\n"
            "^^^^^"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing objects */

    Z_TEST(parsing_obj) {
        t_scope;
        yaml_data_t data;
        yaml_data_t field;
        yaml_data_t field2;

        logger_set_level(LSTR("yaml"), LOG_TRACE + 2, 0);

        /* one liner */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "a: 2", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 1, 5));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT(data.obj->fields.len == 1);
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("a"));
        Z_HELPER_RUN(
            z_check_yaml_span(&data.obj->fields.tab[0].key_span, 1, 1, 1, 2)
        );
        field = data.obj->fields.tab[0].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field, YAML_SCALAR_UINT, 1, 4, 1, 5)
        );
        Z_ASSERT_EQ(field.scalar.u, 2UL);
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "an object");

        /* quoted keys can hold any string. They are requoted on packing
         * only when needed. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "\"a b\": 1\n"
            "'y': 2\n"
            "\"it's\": { 'c,d': 3 }",

            "\"a b\": 1\n"
            "y: 2\n"
            "\"it's\": { \"c,d\": 3 }"
        ));
        Z_ASSERT_EQ(data.obj->fields.len, 3);
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("a b"));
        Z_HELPER_RUN(
            z_check_yaml_span(&data.obj->fields.tab[0].key_span, 1, 1, 1, 6)
        );
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].key, LSTR("y"));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[2].key, LSTR("it's"));

        /* the merge key is not supported in a flow object */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: { <<: { b: 1 } }",

            "<string>:1:6: invalid key, merge key is only supported in a "
            "block object\n"
            "a: { <<: { b: 1 } }\n"
            "     ^^"
        ));

        /* a quoted "<<" is not a merge key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: 1\n"
            "'<<': { b: 2 }",

            "a: 1\n"
            "\"<<\": { b: 2 }"
        ));
        Z_ASSERT_EQ(data.obj->fields.len, 2);
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].key, LSTR("<<"));

        /* a quoted "<<" is refused next to a merge key: the presentation
         * path of the merge key would be its path too */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "<<: { a: 1 }\n"
            "\"<<\": 2",

            "<string>:2:1: invalid key, key is already declared in the "
            "object\n"
            "\"<<\": 2\n"
            "^^^^"
        ));
        /* and in an include override: the included object can have a merge
         * key */
        Z_HELPER_RUN(z_write_yaml_file(
            "merge_inc.yml", "<<: { a: 1 }\n"
                             "b: 2"
        ));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "x: !include:merge_inc.yml\n"
            "  \"<<\": 5",

            "input.yml:2:3: invalid key, \"<<\" is not supported in an "
            "include override\n"
            "  \"<<\": 5\n"
            "  ^^^^"
        ));

        /* a key takes no variables */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"$(a)\": 1", "\"\\$(a)\": 1"
        ));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("$(a)"));

        /* a plain key can hold '.', '/', '$' and '+', as in standard YAML,
         * and start with '_', '$', '/' or '.' */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "app.kubernetes.io/name: x\n"
            "$ref: y\n"
            "/a/b: 1\n"
            "_c: 2\n"
            ".d: 3\n"
            "e+f: 4\n"
            "g:\n"
            "  - h.i: 5",
            NULL
        ));
        Z_ASSERT_EQ(data.obj->fields.len, 7);
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].key, LSTR("app.kubernetes.io/name")
        );
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].key, LSTR("$ref"));

        /* A key with these characters that is not valid is not a key: the
         * line is a string, as in older versions. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- 1.5: x\n"
            "- 10.0.0.1: srv\n"
            "- ~/bin: x\n"
            "- k: 1.5: x\n"
            "- [1.5: x]",
            "- \"1.5: x\"\n"
            "- \"10.0.0.1: srv\"\n"
            "- \"~/bin: x\"\n"
            "- k: \"1.5: x\"\n"
            "- [ \"1.5: x\" ]"
        ));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR("1.5: x"));

        /* with tag */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!tag1 a: 2",

            "!tag1\n"
            "a: 2"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 1, 11));
        Z_ASSERT_LSTREQUAL(data.tag, LSTR("tag1"));
        Z_ASSERT(data.obj->fields.len == 1);
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("a"));
        Z_HELPER_RUN(
            z_check_yaml_span(&data.obj->fields.tab[0].key_span, 1, 7, 1, 8)
        );
        field = data.obj->fields.tab[0].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field, YAML_SCALAR_UINT, 1, 10, 1, 11)
        );
        Z_ASSERT_EQ(field.scalar.u, 2UL);
        Z_ASSERT_STREQUAL(
            yaml_data_get_type(&data, false), "a tagged object"
        );

        /* imbricated objects */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: 2\n"
            "inner: b: 3\n"
            "       c: -4\n"
            "inner2: !tag\n"
            "  d:\n"
            "  e: my-label\n"
            "f: 1.2",

            "a: 2\n"
            "inner:\n"
            "  b: 3\n"
            "  c: -4\n"
            "inner2: !tag\n"
            "  d:\n"
            "  e: my-label\n"
            "f: 1.2"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 7, 7));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT(data.obj->fields.len == 4);

        /* a */
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("a"));
        field = data.obj->fields.tab[0].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field, YAML_SCALAR_UINT, 1, 4, 1, 5)
        );
        Z_ASSERT_EQ(field.scalar.u, 2UL);

        /* inner */
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].key, LSTR("inner"));
        Z_HELPER_RUN(
            z_check_yaml_span(&data.obj->fields.tab[1].key_span, 2, 1, 2, 6)
        );
        field = data.obj->fields.tab[1].data;
        Z_HELPER_RUN(z_check_yaml_data(&field, YAML_DATA_OBJ, 2, 8, 3, 13));
        Z_ASSERT_NULL(field.tag.s);
        Z_ASSERT(field.obj->fields.len == 2);

        Z_ASSERT_LSTREQUAL(field.obj->fields.tab[0].key, LSTR("b"));
        Z_HELPER_RUN(
            z_check_yaml_span(&field.obj->fields.tab[0].key_span, 2, 8, 2, 9)
        );
        field2 = field.obj->fields.tab[0].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field2, YAML_SCALAR_UINT, 2, 11, 2, 12)
        );
        Z_ASSERT_EQ(field2.scalar.u, 3UL);
        Z_ASSERT_LSTREQUAL(field.obj->fields.tab[1].key, LSTR("c"));
        Z_HELPER_RUN(
            z_check_yaml_span(&field.obj->fields.tab[1].key_span, 3, 8, 3, 9)
        );
        field2 = field.obj->fields.tab[1].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field2, YAML_SCALAR_INT, 3, 11, 3, 13)
        );
        Z_ASSERT_EQ(field2.scalar.i, -4L);

        /* inner2 */
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[2].key, LSTR("inner2"));
        Z_HELPER_RUN(
            z_check_yaml_span(&data.obj->fields.tab[2].key_span, 4, 1, 4, 7)
        );
        field = data.obj->fields.tab[2].data;
        Z_HELPER_RUN(z_check_yaml_data(&field, YAML_DATA_OBJ, 4, 9, 6, 14));
        Z_ASSERT_LSTREQUAL(field.tag, LSTR("tag"));
        Z_ASSERT(field.obj->fields.len == 2);

        Z_ASSERT_LSTREQUAL(field.obj->fields.tab[0].key, LSTR("d"));
        field2 = field.obj->fields.tab[0].data;
        /* TODO: span could be better, on the previous line */
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field2, YAML_SCALAR_NULL, 6, 3, 6, 3)
        );
        Z_ASSERT_LSTREQUAL(field.obj->fields.tab[1].key, LSTR("e"));
        field2 = field.obj->fields.tab[1].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field2, YAML_SCALAR_STRING, 6, 6, 6, 14)
        );
        Z_ASSERT_LSTREQUAL(field2.scalar.s, LSTR("my-label"));

        /* f */
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[3].key, LSTR("f"));
        field = data.obj->fields.tab[3].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field, YAML_SCALAR_DOUBLE, 7, 4, 7, 7)
        );
        Z_ASSERT_EQ(field.scalar.d, 1.2);
    } Z_TEST_END;

    Z_TEST(parsing_obj_without_presentation) {
        t_scope;
        yaml_parse_t *env = t_yaml_parse_new(0);
        yaml_data_t data;
        SB_1k(err);

        /* Without YAML_PARSE_GEN_PRES_DATA, the keys have no presentation.
         * The packer reads the presentation of a key even when it packs
         * with no document presentation. */
        yaml_parse_attach_ps(env, ps_initstr("a: 1\nb: x\nc:\n  d: 2"));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        Z_ASSERT(data.type == YAML_DATA_OBJ);
        Z_ASSERT_EQ(data.obj->fields.len, 3);
        tab_for_each_ptr(kd, &data.obj->fields) {
            Z_ASSERT_NULL(kd->key_presentation, "key `%pL`", &kd->key);
        }
        Z_ASSERT_NULL(
            data.obj->fields.tab[2].data.obj->fields.tab[0].key_presentation
        );
        Z_HELPER_RUN(
            z_check_yaml_pack(&data, NULL, "a: 1\nb: x\nc:\n  d: 2")
        );
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing sequences */

    Z_TEST(parsing_seq) {
        t_scope;
        yaml_data_t data;
        yaml_data_t elem;

        /* one liner */
        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "- a", NULL)
        );
        Z_ASSERT_NULL(data.tag.s);
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 1, 4));
        Z_ASSERT_EQ(data.seq->datas.len, 1);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &data.seq->datas.tab[0], YAML_SCALAR_STRING, 1, 3, 1, 4
        ));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR("a"));
        Z_ASSERT_STREQUAL(yaml_data_get_type(&data, false), "a sequence");

        /* imbricated sequences */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- \"a: 2\"\n"
            "- - 5\n"
            "  - -5\n"
            "-\n"
            "-\n"
            "  !tag - TRUE\n"
            "- FALSE\n",

            "- \"a: 2\"\n"
            "- - 5\n"
            "  - -5\n"
            "-\n"
            "- !tag\n"
            "  - true\n"
            "- false"
        ));

        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 8, 1));
        Z_ASSERT_EQ(data.seq->datas.len, 5);

        /* "a: 2" */
        elem = data.seq->datas.tab[0];
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem, YAML_SCALAR_STRING, 1, 3, 1, 9)
        );
        Z_ASSERT_LSTREQUAL(elem.scalar.s, LSTR("a: 2"));

        /* subseq */
        elem = data.seq->datas.tab[1];
        Z_HELPER_RUN(z_check_yaml_data(&elem, YAML_DATA_SEQ, 2, 3, 4, 1));
        Z_ASSERT_EQ(elem.seq->datas.len, 2);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem.seq->datas.tab[0], YAML_SCALAR_UINT, 2, 5, 2, 6
        ));
        Z_ASSERT_EQ(elem.seq->datas.tab[0].scalar.u, 5UL);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem.seq->datas.tab[1], YAML_SCALAR_INT, 3, 5, 3, 7
        ));
        Z_ASSERT_EQ(elem.seq->datas.tab[1].scalar.i, -5L);

        /* null */
        elem = data.seq->datas.tab[2];
        /* TODO: span could be better */
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem, YAML_SCALAR_NULL, 5, 1, 5, 1)
        );

        /* subseq */
        elem = data.seq->datas.tab[3];
        Z_HELPER_RUN(z_check_yaml_data(&elem, YAML_DATA_SEQ, 6, 3, 7, 1));
        Z_ASSERT_LSTREQUAL(elem.tag, LSTR("tag"));
        Z_ASSERT_EQ(elem.seq->datas.len, 1);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem.seq->datas.tab[0], YAML_SCALAR_BOOL, 6, 10, 6, 14
        ));
        Z_ASSERT(elem.seq->datas.tab[0].scalar.b);

        /* false */
        elem = data.seq->datas.tab[4];
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem, YAML_SCALAR_BOOL, 7, 3, 7, 8)
        );
        Z_ASSERT(!elem.scalar.b);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing complex data */

    Z_TEST(parsing_complex_data) {
        t_scope;
        yaml_data_t data;
        yaml_data_t field;

        /* sequence on same level as key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a:\n"
            "- 3\n"
            "- ~\n"
            "b:4",

            "a:\n"
            "  - 3\n"
            "  - ~\n"
            "b: 4"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 4, 4));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT(data.obj->fields.len == 2);
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].key, LSTR("a"));
        field = data.obj->fields.tab[0].data;

        Z_HELPER_RUN(z_check_yaml_data(&field, YAML_DATA_SEQ, 2, 1, 4, 1));
        Z_ASSERT_EQ(field.seq->datas.len, 2);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &field.seq->datas.tab[0], YAML_SCALAR_UINT, 2, 3, 2, 4
        ));
        Z_ASSERT_EQ(field.seq->datas.tab[0].scalar.u, 3UL);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &field.seq->datas.tab[1], YAML_SCALAR_NULL, 3, 3, 3, 4
        ));

        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].key, LSTR("b"));
        field = data.obj->fields.tab[1].data;
        Z_HELPER_RUN(
            z_check_yaml_scalar(&field, YAML_SCALAR_UINT, 4, 3, 4, 4)
        );
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing flow sequence */

    Z_TEST(parsing_flow_seq) {
        t_scope;
        yaml_data_t data;
        const yaml_data_t *subdata;
        const yaml_data_t *elem;

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "[]", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 1, 3));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT(data.seq->datas.len == 0);

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "[ ~ ]", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 1, 6));
        Z_ASSERT(data.seq->datas.len == 1);
        elem = &data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_scalar(elem, YAML_SCALAR_NULL, 1, 3, 1, 4));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "[ ~, ]", "[ ~ ]"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 1, 7));
        Z_ASSERT(data.seq->datas.len == 1);
        elem = &data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_scalar(elem, YAML_SCALAR_NULL, 1, 3, 1, 4));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "[1 ,a:\n"
            "2,c d ,]",

            "[ 1, a: 2, c d ]"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 2, 9));
        Z_ASSERT(data.seq->datas.len == 3);

        elem = &data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_scalar(elem, YAML_SCALAR_UINT, 1, 2, 1, 3));
        Z_ASSERT_EQ(elem->scalar.u, 1UL);

        elem = &data.seq->datas.tab[1];
        Z_HELPER_RUN(z_check_yaml_data(elem, YAML_DATA_OBJ, 1, 5, 2, 2));
        Z_ASSERT_EQ(elem->obj->fields.len, 1);
        Z_ASSERT_LSTREQUAL(elem->obj->fields.tab[0].key, LSTR("a"));
        Z_HELPER_RUN(
            z_check_yaml_span(&elem->obj->fields.tab[0].key_span, 1, 5, 1, 6)
        );
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem->obj->fields.tab[0].data, YAML_SCALAR_UINT, 2, 1, 2, 2
        ));
        Z_ASSERT_EQ(elem->obj->fields.tab[0].data.scalar.u, 2UL);

        elem = &data.seq->datas.tab[2];
        Z_HELPER_RUN(
            z_check_yaml_scalar(elem, YAML_SCALAR_STRING, 2, 3, 2, 6)
        );
        Z_ASSERT_LSTREQUAL(elem->scalar.s, LSTR("c d"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- [ ~,\n"
            " [[ true, [ - 2 ] ]\n"
            "   ] , a:  [  -2] ,\n"
            "]",

            "- [ ~, [ [ true, [ \"- 2\" ] ] ], a: [ -2 ] ]"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 4, 2));
        Z_ASSERT(data.seq->datas.len == 1);
        data = data.seq->datas.tab[0];

        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 3, 4, 2));
        Z_ASSERT(data.seq->datas.len == 3);
        /* first elem: ~ */
        elem = &data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_scalar(elem, YAML_SCALAR_NULL, 1, 5, 1, 6));
        /* second elem: [[ true, [-2]] */
        elem = &data.seq->datas.tab[1];
        Z_HELPER_RUN(z_check_yaml_data(elem, YAML_DATA_SEQ, 2, 2, 3, 5));
        Z_ASSERT(elem->seq->datas.len == 1);

        /* [ true, [-2] ] */
        subdata = &elem->seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_data(subdata, YAML_DATA_SEQ, 2, 3, 2, 20));
        Z_ASSERT(subdata->seq->datas.len == 2);
        elem = &subdata->seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_scalar(elem, YAML_SCALAR_BOOL, 2, 5, 2, 9));
        elem = &subdata->seq->datas.tab[1];
        Z_HELPER_RUN(z_check_yaml_data(elem, YAML_DATA_SEQ, 2, 11, 2, 18));
        Z_ASSERT_EQ(elem->seq->datas.len, 1);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem->seq->datas.tab[0], YAML_SCALAR_STRING, 2, 13, 2, 16
        ));
        Z_ASSERT_LSTREQUAL(elem->seq->datas.tab[0].scalar.s, LSTR("- 2"));

        /* third elem: a: [-2] */
        elem = &data.seq->datas.tab[2];
        Z_HELPER_RUN(z_check_yaml_data(elem, YAML_DATA_OBJ, 3, 8, 3, 18));
        Z_ASSERT_EQ(elem->obj->fields.len, 1);
        /* [-2] */
        Z_ASSERT_LSTREQUAL(elem->obj->fields.tab[0].key, LSTR("a"));
        Z_HELPER_RUN(
            z_check_yaml_span(&elem->obj->fields.tab[0].key_span, 3, 8, 3, 9)
        );
        subdata = &elem->obj->fields.tab[0].data;
        Z_HELPER_RUN(z_check_yaml_data(subdata, YAML_DATA_SEQ, 3, 12, 3, 18));
        Z_ASSERT_EQ(subdata->seq->datas.len, 1);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &subdata->seq->datas.tab[0], YAML_SCALAR_INT, 3, 15, 3, 17
        ));
        Z_ASSERT_EQ(subdata->seq->datas.tab[0].scalar.i, -2L);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Parsing flow object */

    Z_TEST(parsing_flow_obj) {
        t_scope;
        yaml_data_t data;
        const yaml_key_data_t *elem;

        Z_HELPER_RUN(
            t_z_yaml_test_parse_success(&data, NULL, NULL, 0, "{}", NULL)
        );
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 1, 3));
        Z_ASSERT_NULL(data.tag.s);
        Z_ASSERT(data.obj->fields.len == 0);

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "{ a: ~ }", NULL
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 1, 9));
        Z_ASSERT(data.obj->fields.len == 1);
        elem = &data.obj->fields.tab[0];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("a"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 1, 3, 1, 4));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_NULL, 1, 6, 1, 7)
        );

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "{ a: foo, }", "{ a: foo }"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 1, 12));
        Z_ASSERT(data.obj->fields.len == 1);
        elem = &data.obj->fields.tab[0];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("a"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 1, 3, 1, 4));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_STRING, 1, 6, 1, 9)
        );
        Z_ASSERT_LSTREQUAL(elem->data.scalar.s, LSTR("foo"));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "{ a: ~ ,b:\n"
            "2,}",

            "{ a: ~, b: 2 }"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 1, 2, 4));
        Z_ASSERT(data.obj->fields.len == 2);
        elem = &data.obj->fields.tab[0];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("a"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 1, 3, 1, 4));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_NULL, 1, 6, 1, 7)
        );
        elem = &data.obj->fields.tab[1];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("b"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 1, 9, 1, 10));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_UINT, 2, 1, 2, 2)
        );
        Z_ASSERT_EQ(elem->data.scalar.u, 2UL);

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- { a: [true,\n"
            "   false,]\n"
            "     , b: f   \n"
            "  ,\n"
            "    z: { y: 1  }}\n"
            "- ~",

            "- { a: [ true, false ], b: f, z: { y: 1 } }\n"
            "- ~"
        ));
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_SEQ, 1, 1, 6, 4));
        Z_ASSERT(data.seq->datas.len == 2);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &data.seq->datas.tab[1], YAML_SCALAR_NULL, 6, 3, 6, 4
        ));

        data = data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_data(&data, YAML_DATA_OBJ, 1, 3, 5, 18));
        Z_ASSERT(data.seq->datas.len == 3);

        elem = &data.obj->fields.tab[0];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("a"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 1, 5, 1, 6));
        Z_HELPER_RUN(
            z_check_yaml_data(&elem->data, YAML_DATA_SEQ, 1, 8, 2, 11)
        );
        Z_ASSERT_EQ(elem->data.seq->datas.len, 2);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem->data.seq->datas.tab[0], YAML_SCALAR_BOOL, 1, 9, 1, 13
        ));
        Z_ASSERT(elem->data.seq->datas.tab[0].scalar.b);
        Z_HELPER_RUN(z_check_yaml_scalar(
            &elem->data.seq->datas.tab[1], YAML_SCALAR_BOOL, 2, 4, 2, 9
        ));
        Z_ASSERT(!elem->data.seq->datas.tab[1].scalar.b);

        elem = &data.obj->fields.tab[1];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("b"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 3, 8, 3, 9));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_STRING, 3, 11, 3, 12)
        );
        Z_ASSERT_LSTREQUAL(elem->data.scalar.s, LSTR("f"));

        elem = &data.obj->fields.tab[2];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("z"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 5, 5, 5, 6));
        Z_HELPER_RUN(
            z_check_yaml_data(&elem->data, YAML_DATA_OBJ, 5, 8, 5, 17)
        );
        Z_ASSERT_EQ(elem->data.obj->fields.len, 1);

        /* { y: 1 } */
        elem = &elem->data.obj->fields.tab[0];
        Z_ASSERT_LSTREQUAL(elem->key, LSTR("y"));
        Z_HELPER_RUN(z_check_yaml_span(&elem->key_span, 5, 10, 5, 11));
        Z_HELPER_RUN(
            z_check_yaml_scalar(&elem->data, YAML_SCALAR_UINT, 5, 13, 5, 14)
        );
        Z_ASSERT_EQ(elem->data.scalar.u, 1UL);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Packing simple data */

    Z_TEST(pack) {
        t_scope;
        yaml_data_t scalar;
        yaml_data_t data;
        yaml_data_t data2;

        /* empty obj */
        t_yaml_data_new_obj(&data, 0);
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, "{}"));

        /* empty obj in seq */
        t_yaml_data_new_seq(&data2, 1);
        yaml_seq_add_data(&data2, data);
        Z_HELPER_RUN(z_check_yaml_pack(&data2, NULL, "- {}"));

        /* empty seq */
        t_yaml_data_new_seq(&data, 0);
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, "[]"));

        /* empty seq in obj */
        t_yaml_data_new_obj(&data2, 1);
        yaml_obj_add_field(&data2, LSTR("a"), data);
        Z_HELPER_RUN(z_check_yaml_pack(&data2, NULL, "a: []"));

        /* seq in seq */
        t_yaml_data_new_seq(&data, 1);
        yaml_data_set_bool(&scalar, true);
        yaml_seq_add_data(&data, scalar);
        t_yaml_data_new_seq(&data2, 1);
        yaml_seq_add_data(&data2, data);
        Z_HELPER_RUN(z_check_yaml_pack(&data2, NULL, "- - true"));

        /* a string that starts with a single quote is quoted */
        yaml_data_set_string(&scalar, LSTR("'a"));
        Z_HELPER_RUN(z_check_yaml_pack(&scalar, NULL, "\"'a\""));
    } Z_TEST_END;

    Z_TEST(pack_write_error) {
        t_scope;
        yaml_pack_env_t *env = t_yaml_pack_env_new();
        yaml_data_t data;
        int nb_calls = 0;
        SB_1k(err);

        yaml_data_set_string(&data, LSTR("a"));
        /* An errno left by an earlier call does not make the packer call the
         * callback again. */
        errno = EAGAIN;
        Z_ASSERT_NEG(
            t_yaml_pack(env, &data, &z_yaml_write_fail_once, &nb_calls, &err)
        );
        Z_ASSERT_EQ(nb_calls, 1);

        /* A callback that sets EAGAIN is called again. */
        nb_calls = 0;
        Z_ASSERT_N(t_yaml_pack(
            env, &data, &z_yaml_write_eagain_once, &nb_calls, &err
        ));
        Z_ASSERT_GT(nb_calls, 1);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Packing flags */

    Z_TEST(pack_flags) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        Z_HELPER_RUN(z_write_yaml_file("not_recreated.yml", "1"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, "key: !include:not_recreated.yml",

            "key: 1"
        ));

        Z_HELPER_RUN(z_create_tmp_subdir("flags"));
        Z_HELPER_RUN(z_pack_yaml_file(
            "flags/root.yml", &data, &pres, YAML_PACK_NO_SUBFILES
        ));
        Z_HELPER_RUN(z_check_file(
            "flags/root.yml", "key: !include:not_recreated.yml\n"
        ));
        Z_HELPER_RUN(z_check_file_do_not_exist("flags/not_recreated.yml"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Comment presentation */

#define CHECK_PREFIX_COMMENTS(pres, path, ...)                               \
    do {                                                                     \
        lstr_t comments[] = {__VA_ARGS__};                                   \
                                                                             \
        Z_HELPER_RUN(z_check_prefix_comments(                                \
            (pres), (path), comments, countof(comments)                      \
        ));                                                                  \
    } while (0)

    Z_TEST(comment_presentation, "test saving of comments in presentation") {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t doc_pres;
        const yaml_presentation_t *pres;
        lstr_t key;

        /* comments around a tag */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "# prefix\n"
            "!foo # inline tag\n"
            "# prefix val\n"
            "a # inline val",

            "# prefix val\n"
            "!foo a # inline val\n"
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(1, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("prefix val"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR("!"), LSTR("inline val"))
        );

        /* comments around a null value */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "# prefix a\n"
            "a: # inline a\n"
            "# prefix b\n"
            "b: 2",
            NULL
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(4, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("prefix a"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".a"), LSTR("inline a"))
        );
        CHECK_PREFIX_COMMENTS(pres, LSTR(".b"), LSTR("prefix b"));
        /* last element is .a! for the empty_null flag */
        key = LSTR(".a!");
        Z_ASSERT_N(qm_find_safe(yaml_pres_node, &pres->nodes, &key));

        /* comment on a scalar => saved on '!' */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "# my scalar\n"
            "3",
            NULL
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(1, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("my scalar"));

        /* comment on a key => path is key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0, "a: 3 #ticket is #42  ",

            "a: 3 # ticket is #42\n"
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(1, qm_len(yaml_pres_node, &pres->nodes));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".a!"), LSTR("ticket is #42"))
        );

        /* comment on a list => path is index */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "# prefix comment\n"
            "- 1 # first\n"
            "- # item\n"
            "  2 # second\n",

            NULL
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(4, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("prefix comment"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR("[0]!"), LSTR("first"))
        );
        Z_HELPER_RUN(z_check_inline_comment(pres, LSTR("[1]"), LSTR("item")));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR("[1]!"), LSTR("second"))
        );

        /* prefix comment with multiple lines */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "key:\n"
            "   # first line\n"
            " #   and second\n"
            "     # bad indent is ok\n"
            "  a: # inline a\n"
            " # prefix scalar\n"
            "     ~ # inline scalar\n"
            "    # this is lost",

            "key:\n"
            "  # first line\n"
            "  #   and second\n"
            "  # bad indent is ok\n"
            "  a: # inline a\n"
            "    # prefix scalar\n"
            "    ~ # inline scalar\n"
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(3, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(
            pres, LSTR(".key!"), LSTR("first line"), LSTR("  and second"),
            LSTR("bad indent is ok")
        );
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".key.a"), LSTR("inline a"))
        );
        CHECK_PREFIX_COMMENTS(pres, LSTR(".key.a!"), LSTR("prefix scalar"));
        Z_HELPER_RUN(z_check_inline_comment(
            pres, LSTR(".key.a!"), LSTR("inline scalar")
        ));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, NULL, 0,
            "# prefix key\n"
            "key: # inline key\n"
            "# prefix [0]\n"
            "- # inline [0]\n"
            " # prefix key2\n"
            " key2: ~ # inline key2\n",

            "# prefix key\n"
            "key: # inline key\n"
            "  # prefix [0]\n"
            "  - # inline [0]\n"
            "    # prefix key2\n"
            "    key2: ~ # inline key2\n"
        ));
        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(6, qm_len(yaml_pres_node, &pres->nodes));
        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("prefix key"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".key"), LSTR("inline key"))
        );
        CHECK_PREFIX_COMMENTS(pres, LSTR(".key!"), LSTR("prefix [0]"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".key[0]"), LSTR("inline [0]"))
        );
        CHECK_PREFIX_COMMENTS(pres, LSTR(".key[0]!"), LSTR("prefix key2"));
        Z_HELPER_RUN(z_check_inline_comment(
            pres, LSTR(".key[0].key2!"), LSTR("inline key2")
        ));

        /* prefix comment must be written before tag */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "# prefix key\n"
            "!toto 3",

            NULL
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "# a\n"
            "a: # b\n"
            "  !foo b",

            NULL
        ));

        /* inline comments with flow data */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- # prefix\n"
            "  1 # inline\n",
            NULL
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- # prefix\n"
            "  [ 1 ] # inline\n"
            "- # prefix2\n"
            "  { a: b } # inline2\n",

            NULL
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Comment presentation with include */

    Z_TEST(comment_presentation_with_include) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t doc_pres;
        const yaml_presentation_t *pres;
        yaml_parse_t *env;
        const char *root;
        const yaml__presentation_node__t *pnode;
        lstr_t path;

        /* test replacement of variables */
        Z_HELPER_RUN(z_write_yaml_file("inner.yml", "2"));
        root = "# prefix a\n"
               "a: !include:inner.yml # inline a\n"
               "\n"
               "# prefix b\n"
               "b: 3 # inline b\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &doc_pres, &env, 0, root,

            "# prefix a\n"
            "a: 2\n"
            "\n"
            "# prefix b\n"
            "b: 3 # inline b\n"
        ));

        pres = t_yaml_doc_pres_to_map(&doc_pres);
        Z_ASSERT_P(pres);
        Z_ASSERT_EQ(4, qm_len(yaml_pres_node, &pres->nodes));

        CHECK_PREFIX_COMMENTS(pres, LSTR("!"), LSTR("prefix a"));

        CHECK_PREFIX_COMMENTS(pres, LSTR(".b"), LSTR("prefix b"));
        Z_HELPER_RUN(
            z_check_inline_comment(pres, LSTR(".b!"), LSTR("inline b"))
        );

        path = LSTR(".a!");
        pnode = qm_get_def_safe(yaml_pres_node, &pres->nodes, &path, NULL);
        Z_ASSERT_P(pnode);
        Z_ASSERT_P(pnode->included);
        Z_ASSERT_LSTREQUAL(pnode->included->path, LSTR("inner.yml"));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Empty lines presentation */

    Z_TEST(empty_lines_presentation) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "\n"
            "  # comment\n"
            "\n"
            "a: ~",

            /* First empty lines, then prefix comment. */
            "\n"
            "\n"
            "# comment\n"
            "a: ~"
        ));

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "# 1\n"
            "a: # 2\n"
            "\n"
            "  - b: 3\n"
            "\n"
            "    c: 4\n"
            "\n"
            "  -\n"
            "\n"
            "    # foo\n"
            "    2\n"
            "  - 3",

            NULL
        ));

        /* max two new lines */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "\n\n\n\n"
            "a: 4\n"
            "\n\n\n"
            "b: 3\n"
            "\n"
            "# comment\n"
            "\n"
            "c: 2\n"
            "\n"
            "d: 1\n"
            "e: 0",

            "\n\n"
            "a: 4\n"
            "\n\n"
            "b: 3\n"
            "\n\n"
            "# comment\n"
            "c: 2\n"
            "\n"
            "d: 1\n"
            "e: 0"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Flow presentation */

    Z_TEST(flow_presentation) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        const char *expected;

        /* A quoted string stays quoted in a flow collection. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "a: [ \"true\", \"1\", x ]\n"
            "b: { k: \"~\", l: [ \"x\" ], \"m[0]\": \"1\" }",

            NULL
        ));

        /* Make sure that flow syntax is reverted if a tag is added in the
         * data. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "a: { k: d }\n"
            "b: [ 1, 2 ]",

            NULL
        ));
        data.obj->fields.tab[0].data.obj->fields.tab[0].data.tag =
            LSTR("tag1");
        data.obj->fields.tab[1].data.seq->datas.tab[1].tag = LSTR("tag2");

        expected = "a:\n"
                   "  k: !tag1 d\n"
                   "b:\n"
                   "  - 1\n"
                   "  - !tag2 2";
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, expected));
        Z_HELPER_RUN(z_check_yaml_pack(&data, &pres, expected));

        /* Binary data has a tag too. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0, "a: [ 1, 2 ]", NULL
        ));
        yaml_data_set_bytes(
            &data.obj->fields.tab[0].data.seq->datas.tab[1], LSTR("blob")
        );

        expected = "a:\n"
                   "  - 1\n"
                   "  - !bin YmxvYg==";
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, expected));
        Z_HELPER_RUN(z_check_yaml_pack(&data, &pres, expected));

        /* In flow mode, ',', '[', ']', '{' and '}' end an unquoted string,
         * so a string that contains them must be quoted. The strings are
         * set after the parse, so that no quoted presentation hides the
         * rule. A block value is not quoted. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "a: [ x, y, z ]\n"
            "g: { h: w }\n"
            "k: l, m",

            NULL
        ));
        yaml_data_set_string(
            &data.obj->fields.tab[0].data.seq->datas.tab[0], LSTR("b, c")
        );
        yaml_data_set_string(
            &data.obj->fields.tab[0].data.seq->datas.tab[1], LSTR("d]")
        );
        yaml_data_set_string(
            &data.obj->fields.tab[0].data.seq->datas.tab[2], LSTR("e{f}")
        );
        yaml_data_set_string(
            &data.obj->fields.tab[1].data.obj->fields.tab[0].data,
            LSTR("i, j")
        );
        expected = "a: [ \"b, c\", \"d]\", \"e{f}\" ]\n"
                   "g: { h: \"i, j\" }\n"
                   "k: l, m";
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, expected));
        Z_HELPER_RUN(z_check_yaml_pack(&data, &pres, expected));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable */

    Z_TEST(variable) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *inner;
        const char *root;
        const char *child;
        const char *grandchild;

        /* test replacement of variables */
        inner = "- a:\n"
                "    - 1\n"
                "    - $(a)\n"
                "- b:\n"
                "    a: $(a)\n"
                "    b: $(a-b)\n";
        Z_HELPER_RUN(z_write_yaml_file("inner.yml", inner));
        root = "!include:inner.yml\n"
               "variables:\n"
               "  a: 3\n"
               "  a-b:\n"
               "    - 1\n"
               "    - 2\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- a:\n"
            "    - 1\n"
            "    - 3\n"
            "- b:\n"
            "    a: 3\n"
            "    b:\n"
            "      - 1\n"
            "      - 2"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(
            z_pack_yaml_file("variables_1/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file("variables_1/root.yml", root));
        Z_HELPER_RUN(z_check_file("variables_1/inner.yml", inner));
        yaml_parse_delete(&env);

        /* test combination of variables settings + override */
        grandchild = "var: $(var)\n"
                     "var2: $(var_2)\n"
                     "a: 0\n"
                     "b: 1\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));
        child = "key: !include:grandchild.yml\n"
                "  variables:\n"
                "    var: 3\n"
                "    var_2: \"$(var_3) \\$(var_4)\"\n"
                "  b: $(var_3)\n"
                "  c: \"\\$(var_4): $(var_4)\"\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "!include:child.yml\n"
               "variables:\n"
               "  var_3: 4\n"
               "  var_4: 5\n"
               "key:\n"
               "  a: a\n"
               "  var: 1\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "key:\n"
            "  var: 1\n"
            "  var2: \"4 \\$(var_4)\"\n"
            "  a: a\n"
            "  b: 4\n"
            "  c: \"\\$(var_4): 5\""
        ));

        Z_HELPER_RUN(
            z_pack_yaml_file("variables_2/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file("variables_2/root.yml", root));
        Z_HELPER_RUN(z_check_file("variables_2/child.yml", child));
        Z_HELPER_RUN(z_check_file("variables_2/grandchild.yml", grandchild));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable in scalar */

    Z_TEST(variable_in_scalar) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *inner;
        const char *root;

        /* modify a template through a direct include of the scalar */
        inner = "$(a) $(b)\n";
        Z_HELPER_RUN(z_write_yaml_file("inner.yml", inner));
        root = "!include:inner.yml\n"
               "variables:\n"
               "  a: pi\n"
               "  b: ka\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "pi ka"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(
            z_pack_yaml_file("var_scalar_1/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file("var_scalar_1/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_scalar_1/inner.yml", inner));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable used multiple times */

    Z_TEST(variable_multiple) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *child;
        const char *grandchild;

        /* test replacement of variables */
        grandchild = "key: $(var)\n"
                     "key2: var2 is <$(var2)>\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));
        child = "inc: !include:grandchild.yml\n"
                "  variables:\n"
                "    var: 1\n"
                "other: $(var)\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "all: !include:child.yml\n"
               "  variables:\n"
               "    var: 2\n"
               "    var2: 3\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "all:\n"
            "  inc:\n"
            "    key: 1\n"
            "    key2: var2 is <3>\n"
            "  other: 2"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_mul/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_mul/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_mul/child.yml", child));
        Z_HELPER_RUN(z_check_file("var_mul/grandchild.yml", grandchild));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable scalars used multiple times */

    Z_TEST(variable_multiple_scalar) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *inner;

        /* test use of non-string scalars in multiple contexts */
        inner = "ur: $(u)\n"
                "us: <$(u)>\n"
                "ir: $(i)\n"
                "is: <$(i)>\n"
                "nr: $(n)\n"
                "ns: <$(n)>\n"
                "br: $(b)\n"
                "bs: <$(b)>\n"
                "sr: $(s)\n"
                "ss: <$(s)>\n"
                "dr: $(d)\n"
                "ds: <$(d)>\n"
                "d2r: $(d2)\n"
                "d2s: <$(d2)>\n";
        Z_HELPER_RUN(z_write_yaml_file("inner.yml", inner));
        root = "inc: !include:inner.yml\n"
               "  variables:\n"
               "    u: 42\n"
               "    i: -23\n"
               "    n: ~\n"
               "    b: false\n"
               "    s: \"2\"\n"
               "    d: 12.73\n"
               "    d2: .NaN\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "inc:\n"
            "  ur: 42\n"
            "  us: <42>\n"
            "  ir: -23\n"
            "  is: <-23>\n"
            "  nr: ~\n"
            "  ns: <~>\n"
            "  br: false\n"
            "  bs: <false>\n"
            "  sr: 2\n"
            "  ss: <2>\n"
            "  dr: 12.73\n"
            "  ds: <12.73>\n"
            "  d2r: .NaN\n"
            "  d2s: <.NaN>"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_mul_s/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_mul_s/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_mul_s/inner.yml", inner));
        yaml_parse_delete(&env);

        /* A template gives the text of a non-canonical number or boolean,
         * which is the same value. In a template, a null gives the string
         * "null": another value. */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "nr: $(n)\n"
                         "ns: <$(n)>\n"
                         "br: $(b)\n"
                         "bs: <$(b)>\n"
                         "dr: $(d)\n"
                         "ds: <$(d)>\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "inc: !include:inner.yml\n"
            "  variables:\n"
            "    n: null\n"
            "    b: tRuE\n"
            "    d: 10.0e-3\n",

            "inc:\n"
            "  nr: ~\n"
            "  ns: <null>\n"
            "  br: true\n"
            "  bs: <tRuE>\n"
            "  dr: 0.01\n"
            "  ds: <10.0e-3>"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(
            z_pack_yaml_file("var_mul_s2/root.yml", &data, &pres, 0)
        );
        Z_HELPER_RUN(z_check_file(
            "var_mul_s2/root.yml", "inc: !include:inner.yml\n"
                                   "  variables:\n"
                                   "    n: ~\n"
                                   "    n~1: \"null\"\n"
                                   "    b: tRuE\n"
                                   "    d: 10.0e-3\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "var_mul_s2/inner.yml", "nr: $(n)\n"
                                    "ns: <$(n~1)>\n"
                                    "br: $(b)\n"
                                    "bs: <$(b)>\n"
                                    "dr: $(d)\n"
                                    "ds: <$(d)>\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    Z_TEST(variable_shared_value) {
        t_scope;

        /* Each use of a variable that holds another variable gets the value
         * that an outer include binds to it. */
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_inner.yml", "- $(v)\n"
                            "- $(v)\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_mid.yml", "!include:sv_inner.yml\n"
                          "variables:\n"
                          "  v: $(w)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "!include:sv_mid.yml\n"
            "variables:\n"
            "  w: 5\n",

            "- 5\n"
            "- 5"
        ));

        /* The uses of a variable share a collection. The walk of an include
         * meets the value that it binds again at the second use: the
         * variables of that value belong to the including file. */
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_shared.yml", "- $(v)\n"
                             "- - $(v)\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_obj.yml", "!include:sv_shared.yml\n"
                          "variables:\n"
                          "  v:\n"
                          "    k: $(w)\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_pass.yml", "!include:sv_obj.yml\n"
                           "variables:\n"
                           "  w: $(w)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "!include:sv_pass.yml\n"
            "variables:\n"
            "  w: 1\n",

            "- k: 1\n"
            "- - k: 1"
        ));
        /* a value of "w" that holds "$(w)" does not hold itself */
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_self.yml", "!include:sv_obj.yml\n"
                           "variables:\n"
                           "  w:\n"
                           "    - $(w)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "!include:sv_self.yml\n"
            "variables:\n"
            "  w: 1\n",

            "- k:\n"
            "    - 1\n"
            "- - k:\n"
            "      - 1"
        ));

        /* the same when the value of "w" is an include */
        Z_HELPER_RUN(z_write_yaml_file("sv_list.yml", "- $(w)\n"));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_self_inc.yml", "!include:sv_obj.yml\n"
                               "variables:\n"
                               "  w: !include:sv_list.yml\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "!include:sv_self_inc.yml\n"
            "variables:\n"
            "  w: 1\n",

            "- k:\n"
            "    - 1\n"
            "- - k:\n"
            "      - 1"
        ));
        Z_HELPER_RUN(z_write_yaml_file("sv_k.yml", "k: $(v)\n"));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_two.yml", "- $(u)\n"
                          "- $(u)\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_u.yml", "!include:sv_two.yml\n"
                        "variables:\n"
                        "  u:\n"
                        "    - $(v)\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "sv_v_inc.yml", "!include:sv_u.yml\n"
                            "variables:\n"
                            "  v: !include:sv_k.yml\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "!include:sv_v_inc.yml\n"
            "variables:\n"
            "  v: 7\n",

            "- - k: 7\n"
            "- - k: 7"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable in string */

    Z_TEST(variable_in_string) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *inner;
        const char *child;
        const char *grandchild;

        /* test replacement of variables */
        /* TODO: handle variables in flow context? */
        inner = "- \"foo var is: `$(foo)`\"\n"
                "- <$(foo)> unquoted also works </$(foo)>\n"
                "- a: $(foo)\n"
                "  b: $(foo)$(foo)a$(qux)-$(qux)\n";
        Z_HELPER_RUN(z_write_yaml_file("inner.yml", inner));

        root = "!include:inner.yml\n"
               "variables:\n"
               "  foo: bar\n"
               "  qux: c\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- \"foo var is: `bar`\"\n"
            "- <bar> unquoted also works </bar>\n"
            "- a: bar\n"
            "  b: barbarac-c"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_str/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_str/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_str/inner.yml", inner));
        yaml_parse_delete(&env);

        /* test partial modification of templated string */
        grandchild = "addr: \"$(host):$(port)\"\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));

        child = "!include:grandchild.yml\n"
                "variables:\n"
                "  port: 80\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));

        root = "!include:child.yml\n"
               "variables:\n"
               "  host: website.org\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "addr: \"website.org:80\""
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_str2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_str2/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_str2/child.yml", child));
        Z_HELPER_RUN(z_check_file("var_str2/grandchild.yml", grandchild));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Variable errors */

    Z_TEST(variable_errors) {
        t_scope;

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "a: $(a)\n"
                         "s: \"<$(s)>\"\n"
                         "t: <$(t)>"
        ));

        /* wrong variable settings */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  variables:",

            "input.yml:3:1: wrong type of data, "
            "variable settings must be an object"
        ));
        /* TODO: improve span for empty null scalar */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  variables:\n"
            "key2: 3",

            "input.yml:3:1: wrong type of data, "
            "variable settings must be an object\n"
            "key2: 3\n"
            "^ starting here"
        ));

        /* unknown variable being set */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  variables:\n"
            "    b: foo",

            "input.yml:3:5: invalid key, unknown variable\n"
            "    b: foo\n"
            "    ^"
        ));

        /* string-variable being set with wrong type */
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  variables:\n"
            "    s: [ 1, 2 ]",

            "input.yml:3:8: wrong type of data, "
            "this variable can only be set with a scalar\n"
            "    s: [ 1, 2 ]\n"
            "       ^^^^^^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "key: !include:inner.yml\n"
            "  variables:\n"
            "    t: [ 1, 2 ]",

            "input.yml:3:8: wrong type of data, "
            "this variable can only be set with a scalar\n"
            "    t: [ 1, 2 ]\n"
            "       ^^^^^^^^"
        ));

        /* invalid variable name */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: $()",

            "<string>:1:4: invalid variable, "
            "the string contains a variable with an invalid name\n"
            "a: $()\n"
            "   ^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: $(5a)",

            "<string>:1:4: invalid variable, "
            "the string contains a variable with an invalid name\n"
            "a: $(5a)\n"
            "   ^^^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: \"a \\$(b) $(b) $(-)\"",

            "<string>:1:4: invalid variable, "
            "the string contains a variable with an invalid name\n"
            "a: \"a \\$(b) $(b) $(-)\"\n"
            "   ^^^^^^^^^^^^^^^^^^^"
        ));

        /* cannot use variables in flow context */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: [ 1, 2, $(b) ]",

            "<string>:1:12: use of variables is forbidden, "
            "cannot use variables in this context\n"
            "a: [ 1, 2, $(b) ]\n"
            "           ^^^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: { a: 1, b: $(b) }",

            "<string>:1:15: use of variables is forbidden, "
            "cannot use variables in this context\n"
            "a: { a: 1, b: $(b) }\n"
            "              ^^^^"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ Raw variable modification handling */

    Z_TEST(raw_variable_modif) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file("inner.yml", "a: $(var)"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var:\n"
            "    b: 1\n"
            "    c: 2",

            "a:\n"
            "  b: 1\n"
            "  c: 2"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("vm_raw_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vm_raw_1/root.yml", "!include:inner.yml\n"
                                 "variables:\n"
                                 "  var:\n"
                                 "    b: 1\n"
                                 "    c: 2\n"
        ));
        Z_HELPER_RUN(z_check_file("vm_raw_1/inner.yml", "a: $(var)\n"));

        /* any change to the AST is properly handled */
        yaml_data_set_null(&data.obj->fields.tab[0].data);
        Z_HELPER_RUN(z_pack_yaml_file("vm_raw_2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vm_raw_2/root.yml", "!include:inner.yml\n"
                                 "variables:\n"
                                 "  var: ~\n"
        ));
        Z_HELPER_RUN(z_check_file("vm_raw_2/inner.yml", "a: $(var)\n"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ variable in string modification handling */

    Z_TEST(variable_in_string_modif) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "a: <$(var)>\n"
                         "b: \"<\\$(a) $b $(var) \\$(c>\""
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: yare",

            "a: <yare>\n"
            "b: \"<\\$(a) $b yare \\$(c>\""
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_test_var_in_str_change(
            &data, &pres,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: yare\n",

            "a: <$(var)>\n"
            "b: \"<\\$(a) $b $(var) \\$(c>\"\n"
        ));

        /* changing the value while still matching the template will work */
        data.obj->fields.tab[0].data.scalar.s = LSTR("<daze>");
        data.obj->fields.tab[1].data.scalar.s = LSTR("<$(a) $b daze $(c>");
        Z_HELPER_RUN(z_test_var_in_str_change(
            &data, &pres,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: daze\n",

            "a: <$(var)>\n"
            "b: \"<\\$(a) $b $(var) \\$(c>\"\n"
        ));

        /* changing the value and not matching the template will lose the
         * var */
        data.obj->fields.tab[0].data.scalar.s = LSTR("<daze");
        data.obj->fields.tab[1].data.scalar.s = LSTR("<$(a) b daze $(c>");
        Z_HELPER_RUN(z_test_var_in_str_change(
            &data, &pres, "!include:inner.yml {}\n",

            "a: <daze\n"
            "b: \"<\\$(a) b daze \\$(c>\"\n"
        ));

        data.obj->fields.tab[0].data.scalar.s = LSTR("");
        data.obj->fields.tab[1].data.scalar.s = LSTR("<a b d c>");
        Z_HELPER_RUN(z_test_var_in_str_change(
            &data, &pres, "!include:inner.yml {}\n",

            "a: \"\"\n"
            "b: <a b d c>\n"
        ));

        data.obj->fields.tab[0].data.scalar.s = LSTR("d");
        data.obj->fields.tab[1].data.scalar.s = LSTR("d");
        Z_HELPER_RUN(z_test_var_in_str_change(
            &data, &pres, "!include:inner.yml {}\n",

            "a: d\n"
            "b: d\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ multiple variables modification handling */

    Z_TEST(variable_multiple_modif) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file("inner.yml", "a: $(par) $(ker)"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  par: \" he \"\n"
            "  ker: roes",

            "a: \" he  roes\""
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("vm_mul_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vm_mul_1/root.yml", "!include:inner.yml\n"
                                 "variables:\n"
                                 "  par: \" he \"\n"
                                 "  ker: roes\n"
        ));
        Z_HELPER_RUN(
            z_check_file("vm_mul_1/inner.yml", "a: $(par) $(ker)\n")
        );

        /* changing the value will always lose the variables */
        data.obj->fields.tab[0].data.scalar.s = LSTR("her oes");

        Z_HELPER_RUN(z_pack_yaml_file("vm_mul_2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(
            z_check_file("vm_mul_2/root.yml", "!include:inner.yml {}\n")
        );
        Z_HELPER_RUN(z_check_file("vm_mul_2/inner.yml", "a: her oes\n"));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Raw variable conflict handling */

    Z_TEST(raw_variable_conflict) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- $(var)\n"
                         "- $(var)\n"
                         "- $(var)\n"
                         "- $(var)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1\n",

            "- 1\n"
            "- 1\n"
            "- 1\n"
            "- 1\n"
            "- 1"
        ));

        /* modify AST to get: [ 1, 2, 2, 1, ~ ] */
        yaml_data_set_uint(&data.seq->datas.tab[1], 2);
        yaml_data_set_uint(&data.seq->datas.tab[2], 2);
        yaml_data_set_null(&data.seq->datas.tab[4]);

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("vc_raw_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vc_raw_1/root.yml", "!include:inner.yml\n"
                                 "variables:\n"
                                 "  var: 1\n"
                                 "  var~1: 2\n"
                                 "  var~2: ~\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vc_raw_1/inner.yml", "- $(var)\n"
                                  "- $(var~1)\n"
                                  "- $(var~1)\n"
                                  "- $(var)\n"
                                  "- $(var~2)\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    Z_TEST(raw_variable_text) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        yaml_data_t *elem;

        /* A reader that knows the IOP types can turn a number in a string
         * field into the string of its text. The other uses of the variable
         * keep the number: both are one value, written with its text. */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- $(var)\n"
                         "- $(var)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1.50\n",

            "- 1.5\n"
            "- 1.5\n"
            "- 1.5"
        ));
        elem = &data.seq->datas.tab[1];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR("1.50");

        /* the reparse reads a number in each element */
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_raw/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_raw/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: 1.50\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vt_raw/inner.yml", "- $(var)\n"
                                "- $(var)\n"
                                "- $(var)\n"
        ));
        /* in standard mode too: only the parser reads the variables, and
         * a quoted value would not read back in a number field */
        Z_HELPER_RUN(_z_pack_yaml_file(
            "vt_std/root.yml", &data, &pres, YAML_PACK_STANDARD, false
        ));
        Z_HELPER_RUN(z_check_file(
            "vt_std/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: 1.50\n"
        ));
        yaml_parse_delete(&env);

        /* So does a value that starts with '-' or '.', or a boolean, and
         * the output reads back. The string "null" is not the text of a
         * number: it stays quoted. */
        for (int i = 0; i < 4; i++) {
            static const char *values[] = {"-1.5", ".5", "true", "\"null\""};
            static const char *reads[] = {"-1.5", "0.5", "true", "\"null\""};
            const char *dir = t_fmt("%s/vt_std%d", z_tmpdir_g.s, i);
            yaml_parse_t *reenv;
            yaml_data_t redata;
            SB_1k(err);

            Z_HELPER_RUN(t_z_yaml_test_parse_success(
                &data, &pres, &env, 0,
                t_fmt(
                    "!include:inner.yml\n"
                    "variables:\n"
                    "  var: %s\n",
                    values[i]
                ),
                t_fmt("- %s\n- %s\n- %s", reads[i], reads[i], reads[i])
            ));
            if (i < 3) {
                elem = &data.seq->datas.tab[1];
                elem->scalar.type = YAML_SCALAR_STRING;
                elem->scalar.s = LSTR(values[i]);
            }
            Z_HELPER_RUN(_z_pack_yaml_file(
                t_fmt("vt_std%d/root.yml", i), &data, &pres,
                YAML_PACK_STANDARD, false
            ));
            Z_HELPER_RUN(z_check_file(
                t_fmt("vt_std%d/root.yml", i), t_fmt(
                                                   "!include:inner.yml\n"
                                                   "variables:\n"
                                                   "  var: %s\n",
                                                   values[i]
                                               )
            ));
            yaml_parse_delete(&env);

            reenv = t_yaml_parse_new(0);
            Z_ASSERT_N(
                t_yaml_parse_attach_file(reenv, "root.yml", dir, &err), "%pL",
                &err
            );
            Z_ASSERT_N(t_yaml_parse(reenv, &redata, &err), "%pL", &err);
            Z_HELPER_RUN(z_yaml_test_pack(
                &redata, NULL, 0,
                t_fmt("- %s\n- %s\n- %s", reads[i], reads[i], reads[i])
            ));
            yaml_parse_delete(&reenv);
        }

        /* the same when a string also holds the variable */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- $(var)\n"
                         "- <$(var)>\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1.50\n",

            "- 1.5\n"
            "- 1.5\n"
            "- <1.50>"
        ));
        elem = &data.seq->datas.tab[1];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR("1.50");

        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_str/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_str/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: 1.50\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vt_str/inner.yml", "- $(var)\n"
                                "- $(var)\n"
                                "- <$(var)>\n"
        ));
        yaml_parse_delete(&env);

        /* a template gives the text too, before or after the number */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- <$(var)>\n"
                         "- $(var)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1.50\n",

            "- 1.5\n"
            "- <1.50>\n"
            "- 1.5"
        ));
        elem = &data.seq->datas.tab[2];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR("1.50");
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_tpl/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_tpl/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: 1.50\n"
        ));
        yaml_parse_delete(&env);

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- <$(var)>\n"
                         "- $(var)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1.50\n",

            "- <1.50>\n"
            "- 1.5"
        ));
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_tpl2/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_tpl2/root.yml", "!include:inner.yml\n"
                                "variables:\n"
                                "  var: 1.50\n"
        ));
        yaml_parse_delete(&env);

        /* The string of the text of a number is written plain in the
         * settings of an include, even "-1.5" or ".5": the double field
         * reads it back. */
        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- $(var)\n"
                         "- $(var)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: -1.5\n",

            "- -1.5\n"
            "- -1.5\n"
            "- -1.5"
        ));
        elem = &data.seq->datas.tab[1];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR("-1.5");
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_neg/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_neg/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: -1.5\n"
        ));
        yaml_parse_delete(&env);

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: .5\n",

            "- 0.5\n"
            "- 0.5\n"
            "- 0.5"
        ));
        elem = &data.seq->datas.tab[1];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR(".5");
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_dot/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_dot/root.yml", "!include:inner.yml\n"
                               "variables:\n"
                               "  var: .5\n"
        ));
        yaml_parse_delete(&env);

        /* Once the weak comparison took the string "1.5" for the number,
         * the string "1.50" of its text is another value. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: 1.50\n",

            "- 1.5\n"
            "- 1.5\n"
            "- 1.5"
        ));
        yaml_data_set_string(&data.seq->datas.tab[1], LSTR("1.5"));
        elem = &data.seq->datas.tab[2];
        elem->scalar.type = YAML_SCALAR_STRING;
        elem->scalar.s = LSTR("1.50");
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_weak/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_weak/root.yml", "!include:inner.yml\n"
                                "variables:\n"
                                "  var: 1.5\n"
                                "  var~1: 1.50\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vt_weak/inner.yml", "- $(var)\n"
                                 "- $(var)\n"
                                 "- $(var~1)\n"
        ));
        yaml_parse_delete(&env);

        /* an empty value has an empty text: a templated string that uses
         * it with another variable keeps its template */
        Z_HELPER_RUN(z_write_yaml_file("empty_inc.yml", "s: $(v)-$(w)\n"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "a: !include:empty_inc.yml\n"
            "  variables:\n"
            "    v:\n"
            "    w: 1\n"
            "b: 1",

            "a:\n"
            "  s: \"-1\"\n"
            "b: 1"
        ));
        Z_HELPER_RUN(
            _z_pack_yaml_file("vt_empty/root.yml", &data, &pres, 0, false)
        );
        Z_HELPER_RUN(z_check_file(
            "vt_empty/root.yml", "a: !include:empty_inc.yml\n"
                                 "  variables:\n"
                                 "    v: \"\"\n"
                                 "    w: 1\n"
                                 "b: 1\n"
        ));
        Z_HELPER_RUN(
            z_check_file("vt_empty/empty_inc.yml", "s: $(v)-$(w)\n")
        );
        yaml_parse_delete(&env);

        /* the text of a tagged value starts at its tag, as in older
         * versions */
        Z_HELPER_RUN(z_write_yaml_file("tag_inc.yml", "s: a-$(v)\n"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag_inc.yml\n"
            "  variables:\n"
            "    v: !foo 1\n",

            "a:\n"
            "  s: a-!foo 1"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag_inc.yml\n"
            "  variables:\n"
            "    v: !foo\n",

            "a:\n"
            "  s: a-!foo"
        ));
        /* the text of an empty tagged value does not take the comments
         * that follow it */
        Z_HELPER_RUN(
            z_write_yaml_file("tag2_inc.yml", "s: a-$(v)\nt: $(w)\n")
        );
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag2_inc.yml\n"
            "  variables:\n"
            "    v: !foo # c\n"
            "    # other\n"
            "\n"
            "    w: 2\n",

            "a:\n"
            "  s: a-!foo\n"
            "  t: 2"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag2_inc.yml\n"
            "  variables:\n"
            "    v: !foo &x # c\n"
            "    # other\n"
            "    w: 2\n",

            "a:\n"
            "  s: a-!foo\n"
            "  t: 2"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag2_inc.yml\n"
            "  variables:\n"
            "    v: &x !foo # c\n"
            "    # other\n"
            "    w: 2\n",

            "a:\n"
            "  s: a-!foo\n"
            "  t: 2"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: !include:tag2_inc.yml\n"
            "  variables:\n"
            "    v: !foo 1 # c\n"
            "    # other\n"
            "    w: 2\n",

            "a:\n"
            "  s: a-!foo 1\n"
            "  t: 2"
        ));
    } Z_TEST_END;

    /* }}} */
    /* {{{ variable in string conflict handling */

    Z_TEST(variable_in_string_conflict) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(var)\n"
                         "- \" $(var) \"\n"
                         "- <$(var)>\n"
                         "- $(var) $(var) $(var)\n"
                         "- <$(var)>\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  var: ga\n",

            "- ga\n"
            "- \" ga \"\n"
            "- <ga>\n"
            "- ga ga ga\n"
            "- <ga>"
        ));

        /* modify AST to get: [ bu, " ga ", <zo>, ga meu bu, ga zo, <bu> ] */
        yaml_data_set_string(&data.seq->datas.tab[0], LSTR("bu"));
        yaml_data_set_string(&data.seq->datas.tab[2], LSTR("<zo>"));
        yaml_data_set_string(&data.seq->datas.tab[3], LSTR("ga meu bu"));
        yaml_data_set_string(&data.seq->datas.tab[4], LSTR("<bu>"));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("vc_str_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vc_str_1/root.yml",
            "!include:inner.yml\n"
            "variables:\n"
            /* First value deduced is taken as the true value. */
            "  var: bu\n"
            /* Other deduced values are added as conflicts */
            "  var~1: ga\n"
            "  var~2: zo\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vc_str_1/inner.yml",
            "- $(var)\n"

            /* String did not change, but the value was already deduced to
             * a new string. */
            "- \" $(var~1) \"\n"

            /* Value changed, but template is simple, so new value is deduced.
             */
            "- <$(var~2)>\n"

            /* Loss of template due to use of multiple variables. */
            "- ga meu bu\n"

            /* Value changed, but match the deduced value, so template do not
             * change. */
            "- <$(var)>\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ multiple variables conflict handling */

    Z_TEST(variable_multiple_conflict) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        Z_HELPER_RUN(z_write_yaml_file(
            "inner.yml", "- $(foo)\n"
                         "- $(bar)\n"
                         "- $(foo) $(foo)\n"
                         "- $(foo) $(bar)\n"
                         "- $(foo) $(bar) $(foo)\n"
                         "- $(bar) $(bar) $(foo)\n"
                         "- $(foo) $(bar)\n"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0,
            "!include:inner.yml\n"
            "variables:\n"
            "  foo: ga\n"
            "  bar: bu\n",

            "- ga\n"
            "- bu\n"
            "- ga ga\n"
            "- ga bu\n"
            "- ga bu ga\n"
            "- bu bu ga\n"
            "- ga bu"
        ));

        /* force $foo and $bar to be deduced to a new string */
        yaml_data_set_string(&data.seq->datas.tab[0], LSTR("zo"));
        yaml_data_set_string(&data.seq->datas.tab[1], LSTR("meu"));
        yaml_data_set_string(&data.seq->datas.tab[6], LSTR("zo meu"));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("vc_mul_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file(
            "vc_mul_1/root.yml", "!include:inner.yml\n"
                                 "variables:\n"
                                 "  foo: zo\n"
                                 "  foo~1: ga\n"
                                 "  bar: meu\n"
                                 "  bar~1: bu\n"
        ));
        Z_HELPER_RUN(z_check_file(
            "vc_mul_1/inner.yml",
            "- $(foo)\n"
            "- $(bar)\n"
            /* Value did not change, but names conflicted: this
             * is properly handled */
            "- $(foo~1) $(foo~1)\n"
            "- $(foo~1) $(bar~1)\n"
            "- $(foo~1) $(bar~1) $(foo~1)\n"
            "- $(bar~1) $(bar~1) $(foo~1)\n"
            /* Even though the value matches the new variables,
             * the old variable values do not apply, and the
             * template uses multiple variables, so it is lost */
            "- zo meu\n"
        ));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ escaped variables */

    Z_TEST(variable_escaped) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *inner;
        const char *child;
        const char *grandchild;

        /* Test how changing in the parsed AST the value introduced by a
         * variable is reflected when repacking */

        inner =
            /* Not quoting the string won't handle escaping */
            "- $(foo)\n"
            "- \\$(foo)\n"
            "- \\\\$(foo)\n"
            "- <\\$(foo)>\n"
            "- <$(foo) \\$(foo) \\$(bar)$(foo)>\n"
            "- $(foo)\\$(bar)$(bar)\\\\$(foo)\n"

            /* Quoting the string will handle escaping */
            "- \"$(foo)\"\n"
            "- \"\\$(foo)\"\n"
            "- \"\\\\$(foo)\"\n"
            "- \"<\\$(foo)>\"\n"
            "- \"<$(foo) \\$(foo) \\$(bar)$(foo)>\"\n"
            "- \"$(foo)\\$(bar)$(bar)\\\\$(foo)\"\n";

        Z_HELPER_RUN(z_write_yaml_file("inner.yml", inner));
        root = "!include:inner.yml\n"
               "variables:\n"
               "  foo: ga\n"
               "  bar: bu\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- ga\n"
            "- \\ga\n"
            "- \\\\ga\n"
            "- <\\ga>\n"
            "- <ga \\ga \\buga>\n"
            "- ga\\bubu\\\\ga\n"
            "- ga\n"
            "- \"\\$(foo)\"\n"
            "- \\ga\n"
            "- \"<\\$(foo)>\"\n"
            "- \"<ga \\$(foo) \\$(bar)ga>\"\n"
            "- \"ga\\$(bar)bu\\\\ga\""
        ));

        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[7].scalar.s, LSTR("$(foo)"));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[9].scalar.s, LSTR("<$(foo)>"));
        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[10].scalar.s, LSTR("<ga $(foo) $(bar)ga>")
        );
        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[11].scalar.s, LSTR("ga$(bar)bu\\ga")
        );

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_esc_1/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_esc_1/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_esc_1/inner.yml", inner));
        yaml_parse_delete(&env);

        /* Test partial substitutions with escaped characters, + go above
         * 8 '$' characters to test bitmap alloc */

        grandchild = "- \"$(a) \\$(a) $(b) \\$(b) \\$(c) $(c) $(d) \\$(d) "
                     "$(e) $(e) \\$(e) $(f) "
                     "\\$(f1) \\$(f2) \\$(f3) \\$(f4) \\$(f5)\"\n"
                     "- $(g)\n";
        /* bitmap: 1, 0, 1, 0, 0, 1, 1, 0, 1, 1, 0, 1, 0, 0, 0, 0, 0.
         * ie: 0x65, 0x0B.
         * the last '0' is not part of the bitmap, this allows testing proper
         * OOB tests on the bitmap.
         */
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));

        child = "!include:grandchild.yml\n"
                "variables:\n"
                "  f: y\n"
                "  a: \"a\\$(\\$(\\$(a))\"\n"
                "  d: \"D:\"\n"
                "  b: b\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));

        root = "!include:child.yml\n"
               "variables:\n"
               "  c: \"c\\$(e)\\$(e)\"\n"
               "  e: e k s\n"
               "  g:\n"
               "    - ~\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- \"a\\$(\\$(\\$(a)) \\$(a) b \\$(b) \\$(c) c\\$(e)\\$(e) "
            "D: \\$(d) e k s e k s \\$(e) y "
            "\\$(f1) \\$(f2) \\$(f3) \\$(f4) \\$(f5)\"\n"
            "- - ~"
        ));

        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[0].scalar.s,
            LSTR(
                "a$($($(a)) $(a) b $(b) $(c) c$(e)$(e) "
                "D: $(d) e k s e k s $(e) y "
                "$(f1) $(f2) $(f3) $(f4) $(f5)"
            )
        );

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_esc_2/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_esc_2/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_esc_2/child.yml", child));
        Z_HELPER_RUN(z_check_file("var_esc_2/grandchild.yml", grandchild));
        yaml_parse_delete(&env);

        /* parse only child, look at ast, and repack */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, YAML_PARSE_ALLOW_UNBOUND_VARIABLES, child,

            /* repacking raw, without includes, will lose the variables,
             * and thus the string is packed as is, losing variable data */
            "- \"a\\$(\\$(\\$(a)) \\$(a) b \\$(b) \\$(c) \\$(c) "
            "D: \\$(d) \\$(e) \\$(e) \\$(e) y "
            "\\$(f1) \\$(f2) \\$(f3) \\$(f4) \\$(f5)\"\n"
            "- \"\\$(g)\""
        ));

        /* But repacking with files (and with the right flag) will work fine.
         */
        Z_HELPER_RUN(z_pack_yaml_file(
            "var_esc_3/child.yml", &data, &pres,
            YAML_PACK_ALLOW_UNBOUND_VARIABLES
        ));
        Z_HELPER_RUN(z_check_file("var_esc_3/child.yml", child));
        Z_HELPER_RUN(z_check_file("var_esc_3/grandchild.yml", grandchild));
        yaml_parse_delete(&env);

        /* Test partial substitutions, in a string with no escaped characters,
         * but some are introduced by substitutions */

        grandchild = "- $(a) $(b) $(c) $(a) $(b) $(c)\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));

        child = "!include:grandchild.yml\n"
                "variables:\n"
                "  b: \"<\\$(b)>\"\n"
                "  a: \"<\\$(a)>\"\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));

        root = "!include:child.yml\n"
               "variables:\n"
               "  c: \"<\\$(c)>\"\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "- \"<\\$(a)> <\\$(b)> <\\$(c)> <\\$(a)> <\\$(b)> <\\$(c)>\""
        ));

        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[0].scalar.s,
            LSTR("<$(a)> <$(b)> <$(c)> <$(a)> <$(b)> <$(c)>")
        );

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("var_esc_4/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("var_esc_4/root.yml", root));
        Z_HELPER_RUN(z_check_file("var_esc_4/child.yml", child));
        Z_HELPER_RUN(z_check_file("var_esc_4/grandchild.yml", grandchild));
        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ escaped variables in variables */

    Z_TEST(escaped_variables_in_variables) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *child;
        const char *grandchild;

        /* test replacement of variables */
        grandchild = "a: \"$(a) \\$(b) $(c) \\$(d) $(e)\"\n"
                     "b: \"\\$(a) $(b) $(c) $(d) $(e)\"\n"
                     "c: \"\\$(a) $(b) \\$(c) $(d) $(e)\"\n"
                     "d: \"$(a) \\$(b) \\$(c) \\$(d) $(e)\"\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));
        child = "!include:grandchild.yml\n"
                "variables:\n"
                "  b: z\n"
                "  c: \"c<\\$(b)>\"\n"
                "  a: y\n"
                "  d: \"d<\\$(c) \\$(d)>\"\n"
                "e: \"$(a) \\$(b) $(c) \\$(d) $(e)\"\n"
                "f: \"$(a) $(b) \\$(c) \\$(d) $(e)\"\n";

        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "!include:child.yml\n"
               "variables:\n"
               "  a: 1\n"
               "  b: 2\n"
               "  c: 3\n"
               "  e: 5\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "a: \"y \\$(b) c<\\$(b)> \\$(d) 5\"\n"
            "b: \"\\$(a) z c<\\$(b)> d<\\$(c) \\$(d)> 5\"\n"
            "c: \"\\$(a) z \\$(c) d<\\$(c) \\$(d)> 5\"\n"
            "d: \"y \\$(b) \\$(c) \\$(d) 5\"\n"
            "e: \"1 \\$(b) 3 \\$(d) 5\"\n"
            "f: \"1 2 \\$(c) \\$(d) 5\""
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("varsvars/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("varsvars/root.yml", root));
        Z_HELPER_RUN(z_check_file("varsvars/child.yml", child));
        Z_HELPER_RUN(z_check_file("varsvars/grandchild.yml", grandchild));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ escaped variables in variables */

    Z_TEST(escaped_variables_in_variables2) {
        t_scope;
        yaml_data_t data;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        const char *root;
        const char *child;
        const char *grandchild;

        /* test replacement of variables */
        grandchild = "a: $(a)\n"
                     "b: $(b)\n"
                     "c: $(c)\n";
        Z_HELPER_RUN(z_write_yaml_file("grandchild.yml", grandchild));
        child = "!include:grandchild.yml\n"
                "variables:\n"
                "  b: $(a)\n"
                "  c:\n"
                "    a: $(a)\n"
                "    b: \"$(a) $(b)\"\n"
                "    c: 3\n"
                "d:\n"
                "  c: $(c)\n";
        Z_HELPER_RUN(z_write_yaml_file("child.yml", child));
        root = "!include:child.yml\n"
               "variables:\n"
               "  a: A\n"
               "  b: B\n"
               "  c: C\n";
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, 0, root,

            "a: A\n"
            "b: A\n"
            "c:\n"
            "  a: A\n"
            "  b: A B\n"
            "  c: 3\n"
            "d:\n"
            "  c: C"
        ));

        /* pack into files, to test repacking of variables */
        Z_HELPER_RUN(z_pack_yaml_file("varsvars/root.yml", &data, &pres, 0));
        Z_HELPER_RUN(z_check_file("varsvars/root.yml", root));
        Z_HELPER_RUN(z_check_file("varsvars/child.yml", child));
        Z_HELPER_RUN(z_check_file("varsvars/grandchild.yml", grandchild));

        yaml_parse_delete(&env);
    } Z_TEST_END;

    /* }}} */
    /* {{{ deduce_var_in_string */

    Z_TEST(deduce_var_in_string) {
        t_scope;
        qv_t(u8) bitmap;

        t_qv_init(&bitmap, 1);

#define TST(tpl, value, exp_var_name, exp_var_value)                         \
    do {                                                                     \
        lstr_t var_name;                                                     \
        lstr_t var_value;                                                    \
                                                                             \
        Z_ASSERT_N(                                                          \
            yaml_deduce_var_in_string(                                       \
                LSTR(tpl), LSTR(value), &bitmap, &var_name, &var_value       \
            ),                                                               \
            "tpl: %s, var: %s failed", (tpl), (value)                        \
        );                                                                   \
        Z_ASSERT_LSTREQUAL(var_name, LSTR(exp_var_name));                    \
        Z_ASSERT_LSTREQUAL(var_value, LSTR(exp_var_value));                  \
    } while (0)

#define TST_ERR(tpl, value)                                                  \
    do {                                                                     \
        lstr_t var_name;                                                     \
        lstr_t var_value;                                                    \
                                                                             \
        Z_ASSERT_NEG(yaml_deduce_var_in_string(                              \
            LSTR(tpl), LSTR(value), &bitmap, &var_name, &var_value           \
        ));                                                                  \
    } while (0)

        TST_ERR("name", "foo");
        TST_ERR("$", "foo");
        TST_ERR("$()", "foo");
        TST_ERR("$(_", "_");
        TST("$(name)", "foo", "name", "foo");
        TST("$(name)", "", "name", "");
        TST("_$(name)_", "_foo_", "name", "foo");
        TST("_$(name)_", "__", "name", "");
        TST_ERR("_$(name)_", "_");
        TST_ERR("_$(name)_", "_foo_a");

        TST("_$(name)", "_foo_", "name", "foo_");
        TST("$(name)_", "_foo_", "name", "_foo");

        qv_append(&bitmap, 0x1);
        TST("$(a) $(b) $(c)", "ga $(b) $(c)", "a", "ga");
        TST_ERR("$(a) $(b) $(c)", "$(a) ga b");
        TST_ERR("$(a) $(b) $(c)", "a ga $(b)");
        TST_ERR("$(a) $(b) $(c)", "$(a) $(b)");
        TST_ERR("$(a) $(b) $(c)", "$(a) ga $(c)");
        TST_ERR("$(a) $(b) $(c)", "$(a) $(b) ga");

        bitmap.tab[0] = 0x2;
        TST("$(a) $(b) $(c)", "$(a) ga $(c)", "b", "ga");
        TST_ERR("$(a) $(b) $(c)", "$(a) ga b");
        TST_ERR("$(a) $(b) $(c)", "a ga $(b)");
        TST_ERR("$(a) $(b) $(c)", "$(a) $(b)");
        TST_ERR("$(a) $(b) $(c)", "ga $(b) $(c)");
        TST_ERR("$(a) $(b) $(c)", "$(a) $(b) ga");

        bitmap.tab[0] = 0x4;
        TST("$(a) $(b) $(c)", "$(a) $(b) ga", "c", "ga");
        TST_ERR("$(a) $(b) $(c)", "$(a) ga b");
        TST_ERR("$(a) $(b) $(c)", "a ga $(b)");
        TST_ERR("$(a) $(b) $(c)", "$(a) $(b)");
        TST_ERR("$(a) $(b) $(c)", "ga $(b) $(c)");
        TST_ERR("$(a) $(b) $(c)", "$(a) ga $(c)");

#undef TST_ERR
#undef TST
    } Z_TEST_END;

    /* }}} */
    /* {{{ yaml_data_equals strong */

    Z_TEST(yaml_data_equals_strong) {
        t_scope;
        yaml_data_t d1;
        yaml_data_t d2;
        yaml_data_t elem;

        yaml_data_set_string(&d1, LSTR("v"));
        yaml_data_set_bool(&d2, false);

        /* scalars with different types are never equal */
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* strings */
        yaml_data_set_string(&d2, LSTR("v"));
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
        yaml_data_set_string(&d2, LSTR("a"));
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* double */
        yaml_data_set_double(&d1, 1.2);
        yaml_data_set_double(&d2, 1.2);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
        yaml_data_set_double(&d2, 1.20000001);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* uint */
        yaml_data_set_uint(&d1, 1);
        yaml_data_set_uint(&d2, 1);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
        yaml_data_set_uint(&d2, 2);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* uint */
        yaml_data_set_int(&d1, -1);
        yaml_data_set_int(&d2, -1);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
        yaml_data_set_int(&d2, -2);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* bool */
        yaml_data_set_bool(&d1, true);
        yaml_data_set_bool(&d2, true);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
        yaml_data_set_int(&d2, false);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        /* null */
        yaml_data_set_null(&d1);
        yaml_data_set_null(&d2);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));

        /* sequences */
        t_yaml_data_new_seq(&d1, 1);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));
        t_yaml_data_new_seq(&d2, 1);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));

        yaml_data_set_string(&elem, LSTR("l"));
        yaml_seq_add_data(&d1, elem);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        yaml_data_set_string(&elem, LSTR("d"));
        yaml_seq_add_data(&d2, elem);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        d2.seq->datas.tab[0].scalar.s = LSTR("l");
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));

        /* obj */
        t_yaml_data_new_obj(&d1, 2);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));
        t_yaml_data_new_obj(&d2, 2);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));

        yaml_data_set_bool(&elem, true);
        yaml_obj_add_field(&d1, LSTR("v"), elem);
        yaml_obj_add_field(&d1, LSTR("a"), elem);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        yaml_data_set_bool(&elem, false);
        yaml_obj_add_field(&d2, LSTR("v"), elem);
        yaml_obj_add_field(&d2, LSTR("a"), elem);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        qv_clear(&d2.obj->fields);
        yaml_data_set_bool(&elem, true);
        yaml_obj_add_field(&d2, LSTR("a"), elem);
        yaml_obj_add_field(&d2, LSTR("v"), elem);
        Z_ASSERT(!yaml_data_equals(&d1, &d2, true));

        qv_clear(&d2.obj->fields);
        yaml_obj_add_field(&d2, LSTR("v"), elem);
        yaml_obj_add_field(&d2, LSTR("a"), elem);
        Z_ASSERT(yaml_data_equals(&d1, &d2, true));
    } Z_TEST_END;

    /* }}} */
    /* {{{ yaml_data_equals_weak */

    Z_TEST(yaml_data_equals_weak) {
        yaml_data_t d1;
        yaml_data_t d2;

        /* test weak equality between different types of scalars */
#define TST(v1, v2, strong_res, weak_res)                                    \
    do {                                                                     \
        Z_ASSERT_EQ(                                                         \
            yaml_data_equals((v1), (v2), true), (strong_res),                \
            "invalid strong equality result"                                 \
        );                                                                   \
        Z_ASSERT_EQ(                                                         \
            yaml_data_equals((v1), (v2), false), (weak_res),                 \
            "invalid weak equality result"                                   \
        );                                                                   \
    } while (0)

        /* bool */
        yaml_data_set_bool(&d1, true);
        yaml_data_set_bool(&d2, true);
        TST(&d1, &d2, true, true);

        yaml_data_set_string(&d2, LSTR("true"));
        TST(&d1, &d2, false, true);

        yaml_data_set_string(&d2, LSTR("false"));
        TST(&d1, &d2, false, false);

        yaml_data_set_bool(&d1, false);
        TST(&d1, &d2, false, true);

        yaml_data_set_null(&d2);
        TST(&d1, &d2, false, false);

        /* uint */
        yaml_data_set_uint(&d1, 5);
        yaml_data_set_uint(&d2, 5);
        TST(&d1, &d2, true, true);

        yaml_data_set_string(&d2, LSTR("5"));
        TST(&d1, &d2, false, true);

        yaml_data_set_string(&d2, LSTR("05"));
        TST(&d1, &d2, false, false);

        yaml_data_set_int(&d2, 5);
        TST(&d1, &d2, false, true);

        /* int */
        yaml_data_set_int(&d1, -5);
        yaml_data_set_int(&d2, -5);
        TST(&d1, &d2, true, true);

        yaml_data_set_string(&d2, LSTR("-5"));
        TST(&d1, &d2, false, true);

        yaml_data_set_string(&d2, LSTR("5"));
        TST(&d1, &d2, false, false);

        yaml_data_set_int(&d1, 5);
        TST(&d1, &d2, false, true);

        /* double: the packer writes 1 as "1.0", which an integer field
         * refuses */
        yaml_data_set_double(&d1, 1);
        yaml_data_set_double(&d2, 1);
        TST(&d1, &d2, true, true);

        yaml_data_set_uint(&d2, 1);
        TST(&d1, &d2, false, false);

        yaml_data_set_int(&d2, 1);
        TST(&d1, &d2, false, false);

        yaml_data_set_string(&d2, LSTR("1"));
        TST(&d1, &d2, false, false);

        yaml_data_set_string(&d2, LSTR("1.0"));
        TST(&d1, &d2, false, true);

        yaml_data_set_double(&d1, -1.5);
        yaml_data_set_string(&d2, LSTR("-1.5"));
        TST(&d1, &d2, false, true);

        yaml_data_set_int(&d2, -1);
        TST(&d1, &d2, false, false);

        yaml_data_set_double(&d1, INFINITY);
        yaml_data_set_string(&d2, LSTR(".Inf"));
        TST(&d1, &d2, false, true);

        yaml_data_set_double(&d1, -INFINITY);
        TST(&d1, &d2, false, false);

        yaml_data_set_string(&d2, LSTR("-.Inf"));
        TST(&d1, &d2, false, true);

        yaml_data_set_double(&d1, NAN);
        yaml_data_set_string(&d2, LSTR(".NaN"));
        TST(&d1, &d2, false, true);

        yaml_data_set_string(&d2, LSTR(".NAN"));
        TST(&d1, &d2, false, false);

        /* null */
        yaml_data_set_null(&d1);
        yaml_data_set_null(&d2);
        TST(&d1, &d2, true, true);

        yaml_data_set_string(&d2, LSTR(""));
        TST(&d1, &d2, false, false);

        yaml_data_set_string(&d2, LSTR("~"));
        TST(&d1, &d2, false, true);
    } Z_TEST_END;

    /* }}} */
    /* {{{ Standard YAML */

    Z_TEST(block_scalars) {
        t_scope;
        yaml_data_t data;

        /* literal: the line breaks are kept */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |\n"
            "  line 1\n"
            "    indented\n"
            "  line 3\n"
            "\n"
            "b: x",

            "a: \"line 1\\n  indented\\nline 3\\n\"\n"
            "\n"
            "b: x"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s,
            LSTR("line 1\n  indented\nline 3\n")
        );
        Z_HELPER_RUN(z_check_yaml_scalar(
            &data.obj->fields.tab[0].data, YAML_SCALAR_STRING, 1, 4, 4, 9
        ));

        /* folded: a line break between two lines is a space, except
         * around more indented lines; "-" strips the final line break */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- >-\n"
            "  folded\n"
            "  text\n"
            "\n"
            "  para\n"
            "- >\n"
            "  one\n"
            "    more\n"
            "  two\n"
            "- end",

            "- \"folded text\\npara\"\n"
            "- \"one\\n  more\\ntwo\\n\"\n"
            "- end"
        ));
        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[0].scalar.s, LSTR("folded text\npara")
        );
        Z_ASSERT_LSTREQUAL(
            data.seq->datas.tab[1].scalar.s, LSTR("one\n  more\ntwo\n")
        );

        /* a comment can follow the header, and a header with no content
         * line gives an empty string */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: | # comment\n"
            "  x\n"
            "b: |\n"
            "c: 1",

            "a: \"x\\n\" # comment\n"
            "b: \"\"\n"
            "c: 1"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\n")
        );
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].data.scalar.s, LSTR(""));

        /* a "$(" is text, not a variable */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |\n"
            "  echo $(date)\n",

            "a: \"echo \\$(date)\\n\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("echo $(date)\n")
        );

        /* a tab can separate the header from the comment */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a: |\t# comment\n  x\n",
            "a: \"x\\n\" # comment\n"
        ));

        /* "+" keeps the trailing empty lines, "-" drops the final line
         * break */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |+\n"
            "  x\n"
            "\n"
            "b: |-\n"
            "  y\n"
            "\n"
            "c: 1",

            "a: \"x\\n\\n\"\n"
            "\n"
            "b: \"y\"\n"
            "\n"
            "c: 1"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\n\n")
        );
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].data.scalar.s, LSTR("y"));

        /* with no content line, "+" still keeps the empty lines, as in
         * example 8.6 of the YAML 1.2 spec */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "strip: |-\n"
            "\n"
            "clip: |\n"
            "\n"
            "keep: |+\n"
            "\n"
            "z: 1",

            "strip: \"\"\n"
            "\n"
            "clip: \"\"\n"
            "\n"
            "keep: \"\\n\"\n"
            "\n"
            "z: 1"
        ));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].data.scalar.s, LSTR(""));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].data.scalar.s, LSTR(""));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[2].data.scalar.s, LSTR("\n"));

        /* blanks at the end of the stream, with no line break, are not an
         * empty line */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a: |+\n  x\n  ", "a: \"x\\n\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\n")
        );

        /* "+" keeps the trailing empty lines, an indentation indicator
         * keeps the spaces after the indentation */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |+\n"
            "  x\n"
            "\n"
            "b: |2 # comment\n"
            "   y\n"
            "c: |\n"
            "d: 1",

            "a: \"x\\n\\n\"\n"
            "\n"
            "b: \" y\\n\" # comment\n"
            "c: \"\"\n"
            "d: 1"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\n\n")
        );
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[1].data.scalar.s, LSTR(" y\n")
        );
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[2].data.scalar.s, LSTR(""));

        /* the empty lines before the first line are kept */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |\n"
            "\n"
            "  x\n"
            "b: >\n"
            "\n"
            "\n"
            "  y\n"
            "  z\n",

            "a: \"\\nx\\n\"\n"
            "b: \"\\n\\ny z\\n\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("\nx\n")
        );
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[1].data.scalar.s, LSTR("\n\ny z\n")
        );

        /* the stream can end with the last line */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- |\n"
            "  x",

            "- \"x\""
        ));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR("x"));

        /* the indentation indicator is relative to the parent node */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "x:\n"
            "  a: |1\n"
            "     y\n"
            "  b:\n"
            "    - |2\n"
            "         z\n",

            "x:\n"
            "  a: \"  y\\n\"\n"
            "  b:\n"
            "    - \"   z\\n\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.obj->fields.tab[0].data.scalar.s,
            LSTR("  y\n")
        );
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0]
                .data.obj->fields.tab[1]
                .data.seq->datas.tab[0]
                .scalar.s,
            LSTR("   z\n")
        );

        /* the stream can end with the last line, with no line break */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- |2\n"
            "   x",

            "- \" x\""
        ));
        Z_ASSERT_LSTREQUAL(data.seq->datas.tab[0].scalar.s, LSTR(" x"));

        /* the indentation indicator can come before or after the chomping
         * indicator */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |2-\n"
            "   x\n"
            "b: |-2\n"
            "   y\n",

            "a: \" x\"\n"
            "b: \" y\""
        ));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[0].data.scalar.s, LSTR(" x"));
        Z_ASSERT_LSTREQUAL(data.obj->fields.tab[1].data.scalar.s, LSTR(" y"));

        /* a second indicator of the same kind, or a '0', is refused */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: |22",

            "<string>:1:6: wrong type of data, invalid block scalar header, "
            "quote the value if it is a string\n"
            "a: |22\n"
            "     ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: |--",

            "<string>:1:6: wrong type of data, invalid block scalar header, "
            "quote the value if it is a string\n"
            "a: |--\n"
            "     ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: |0",

            "<string>:1:5: wrong type of data, invalid block scalar header, "
            "quote the value if it is a string\n"
            "a: |0\n"
            "    ^"
        ));

        /* the '\r' of CRLF line ends is not content */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |\r\n"
            "  x\r\n"
            "  y\r\n"
            "b: 1\r\n",

            "a: \"x\\ny\\n\"\n"
            "b: 1"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\ny\n")
        );

        /* a line of spaces past the indentation keeps its extra spaces */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: |\n"
            "  x\n"
            "    \n"
            "  y\n"
            "b: >\n"
            "  p\n"
            "    \n"
            "  q\n",

            "a: \"x\\n  \\ny\\n\"\n"
            "b: \"p\\n  \\nq\\n\""
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("x\n  \ny\n")
        );
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[1].data.scalar.s, LSTR("p\n  \nq\n")
        );

        /* a string that starts with '|' or '>' is quoted on packing, with
         * no presentation data that keeps the quotes */
        yaml_data_set_string(&data, LSTR("|"));
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, "\"|\""));
        yaml_data_set_string(&data, LSTR(">"));
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, "\">\""));
        yaml_data_set_string(&data, LSTR(">x"));
        Z_HELPER_RUN(z_check_yaml_pack(&data, NULL, "\">x\""));

        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: | x",

            "<string>:1:6: wrong type of data, invalid block scalar header, "
            "quote the value if it is a string\n"
            "a: | x\n"
            "     ^"
        ));
    } Z_TEST_END;

    Z_TEST(multi_line_strings) {
        t_scope;
        yaml_data_t data;

        /* a single line break gives a space, an empty line gives a line
         * break */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: one\n"
            "  two\n"
            "\n"
            "  three\n"
            "b: \"one  \n"
            "   two\n"
            "\n"
            "  three \\\n"
            "  four\"\n"
            "c: 'it''s\n"
            "  long'\n"
            "d:\n"
            "  - 1\n"
            "    2\n"
            "  - x # comment\n"
            "e: f",

            "a: \"one two\\nthree\"\n"
            "b: \"one two\\nthree four\"\n"
            "c: \"it's long\"\n"
            "d:\n"
            "  - 1 2\n"
            "  - x # comment\n"
            "e: f"
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[0].data.scalar.s, LSTR("one two\nthree")
        );
        Z_HELPER_RUN(z_check_yaml_scalar(
            &data.obj->fields.tab[0].data, YAML_SCALAR_STRING, 1, 4, 4, 8
        ));
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[1].data.scalar.s, LSTR("one two\nthree four")
        );
        Z_ASSERT_LSTREQUAL(
            data.obj->fields.tab[2].data.scalar.s, LSTR("it's long")
        );

        /* a line of blanks is an empty line */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: x\n"
            "  \t\n"
            "  y",

            "a: \"x\\ny\""
        ));

        /* the blanks after the indentation are not content */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: x\n"
            "  \ty",

            "a: x y"
        ));

        /* idem with "\r\n" line breaks */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: one\r\n"
            "  two\r\n"
            "b: \"one\r\n"
            "\r\n"
            "  two \\\r\n"
            "  three\"\r\n"
            "c: 'one\r\n"
            "  two'\r\n",

            "a: one two\n"
            "b: \"one\\ntwo three\"\n"
            "c: \"one two\""
        ));

        /* each empty line after an escaped line break is a line break */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: \"one\\\n"
            "\n"
            "  two\\\n"
            "\n"
            "\n"
            "  three\"",

            "a: \"one\\ntwo\\n\\nthree\""
        ));

        /* The value of a "?" complex key ends a plain scalar: the parser
         * does not support these keys, and rejects the document. */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "? a\n: b",

            "<string>:2:1: extra characters after data, expected end of "
            "document\n"
            ": b\n"
            "^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: x\n  : y",

            "<string>:2:3: wrong indentation, line not aligned with current "
            "object\n"
            "  : y\n"
            "  ^"
        ));

        /* a key or a comment ends a plain scalar */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: x\n"
            "  k: v",

            "<string>:2:3: wrong indentation, line not aligned with current "
            "object\n"
            "  k: v\n"
            "  ^"
        ));
        /* so does a key that the parser reads as a string: a plain scalar
         * cannot hold the ':' of a value */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "cidrs:\n"
            "  10.0.0.0/8: internal\n"
            "  192.168.0.0/16: lan\n"
            "b: 1",

            "<string>:3:3: wrong indentation, line not aligned with current "
            "object\n"
            "  192.168.0.0/16: lan\n"
            "  ^"
        ));
        /* a first line that holds the ':' of a value takes no continuation
         * line either */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "cidrs:\n"
            "  10.0.0.0/8: a long\n"
            "    description",

            "<string>:3:5: wrong indentation, line not aligned with current "
            "object\n"
            "    description\n"
            "    ^"
        ));
        /* a ':' that no blank follows is part of a plain scalar */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: see\n"
            "  http://h:80/p",

            "a: \"see http://h:80/p\""
        ));

        /* As in standard YAML, a line that starts with "- " continues a
         * plain scalar: PyYAML can wrap a long string there. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: x\n"
            "  - y\n"
            "b:\n"
            "  - 1\n"
            "    - 2",

            "a: x - y\n"
            "b:\n"
            "  - 1 - 2"
        ));

        /* in a flow collection, a plain scalar can span lines too, until a
         * flow indicator */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: [ one\n"
            "  two, three\n"
            "  ]\n"
            "b: { k: x\n"
            "\n"
            "  - y }",

            "a: [ one two, three ]\n"
            "b: { k: \"x\\n- y\" }"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "[ a\n"
            "  b: c ]",

            "<string>:2:3: wrong type of data, expected another element of "
            "sequence\n"
            "  b: c ]\n"
            "  ^"
        ));

        /* a quoted key ends on its line: the parser checks it before it
         * reads the key, so a missing closing quote fails on its line */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "x: 1\n"
            "\"a\n"
            " b\": 2",

            "<string>:2:1: invalid key, a quoted key must end on its line\n"
            "\"a\n"
            "^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "x: 1\n"
            "\"a: 2\n"
            "b: 3",

            "<string>:2:1: invalid key, a quoted key must end on its line\n"
            "\"a: 2\n"
            "^"
        ));
        /* the first key of an object is read as a string, until its ':' */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "\"a\n"
            " b\": 2",

            "<string>:2:4: invalid key, a quoted key must end on its line\n"
            " b\": 2\n"
            "   ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "k:\n"
            "  'a\n"
            "   b': 2",

            "<string>:3:6: invalid key, a quoted key must end on its line\n"
            "   b': 2\n"
            "     ^"
        ));

        /* the next lines of a quoted string are indented more than its
         * key: a quote that is not closed does not take the next keys */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: \"x\n"
            "b: y\"",

            "<string>:2:1: wrong indentation, close the quoted string before "
            "this line, or indent the line\n"
            "b: y\"\n"
            "^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "- 'abc\n"
            "\n"
            "- def'",

            "<string>:3:1: wrong indentation, close the quoted string before "
            "this line, or indent the line\n"
            "- def'\n"
            "^"
        ));
        /* the same in a flow collection: it takes the indentation of its
         * block data, and a flow collection at the root has none */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: [ \"x\n"
            "b: y\" ]",

            "<string>:2:1: wrong indentation, close the quoted string before "
            "this line, or indent the line\n"
            "b: y\" ]\n"
            "^"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: [ \"x\n"
            "  y\", { k: 'z\n"
            "  t', l: 1 } ]",

            "a: [ \"x y\", { k: \"z t\", l: 1 } ]"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "[ \"x\n"
            "y\" ]",

            "[ \"x y\" ]"
        ));
        /* idem after an escaped line break */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: \"x\\\n"
            "b: y\"",

            "<string>:2:1: wrong indentation, close the quoted string before "
            "this line, or indent the line\n"
            "b: y\"\n"
            "^"
        ));
    } Z_TEST_END;

    Z_TEST(document_markers) {
        t_scope;
        yaml_data_t data;

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "---\n"
            "a: 1\n"
            "b:\n"
            "  - c\n"
            "...",

            "a: 1\n"
            "b:\n"
            "  - c"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "--- text\n...\n", "text"
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("text"));

        /* the comments before and after "---" are comments of the
         * document */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "# header\n"
            "--- # c\n"
            "# c2\n"
            "a: 1",

            "# header\n"
            "# c\n"
            "# c2\n"
            "a: 1"
        ));

        /* a comment after "..." does not replace the comment of the root */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "abc # one\n"
            "... # end",

            "abc # one\n"
        ));

        /* a marker line ends a block scalar or a quoted string too */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "|\n"
            "abc\n"
            "...\n",

            "\"abc\\n\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("abc\n"));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: \"x\n"
            "...\n"
            "  y\"",

            "<string>:1:4: expected string, missing closing '\"'\n"
            "a: \"x\n"
            "   ^ starting here"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: 'x\n"
            "---\n"
            "  y'",

            "<string>:1:4: expected string, missing closing \"'\"\n"
            "a: 'x\n"
            "   ^ starting here"
        ));

        /* a marker line in a flow collection ends the document */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: [ x,\n"
            "... ]",

            "<string>:2:1: missing data, unexpected end of line\n"
            "... ]\n"
            "^"
        ));

        /* as in standard YAML, a block collection cannot start on the line
         * of "---" */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "--- a: 1",

            "<string>:1:5: wrong type of data, a block collection cannot "
            "start on the line of '---'\n"
            "--- a: 1\n"
            "    ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "--- - a",

            "<string>:1:5: wrong type of data, a block collection cannot "
            "start on the line of '---'\n"
            "--- - a\n"
            "    ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "--- !t a: 1",

            "<string>:1:8: wrong type of data, a block collection cannot "
            "start on the line of '---'\n"
            "--- !t a: 1\n"
            "       ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "--- &x - a",

            "<string>:1:8: wrong type of data, a block collection cannot "
            "start on the line of '---'\n"
            "--- &x - a\n"
            "       ^"
        ));

        /* a stream holds a single document: a second one is an error */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: 1\n"
            "---\n"
            "b: 2",

            "<string>:2:1: extra characters after data, expected end of "
            "document\n"
            "---\n"
            "^"
        ));
    } Z_TEST_END;

    Z_TEST(anchors) {
        t_scope;
        yaml_data_t data;
        const yaml_data_t *base;
        const yaml_data_t *copy;
        yaml__document_presentation__t pres;
        yaml_parse_t *env;
        SB_1k(err);

        /* an alias gives a copy of the data of its anchor */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "base: &b\n"
            "  x: 1\n"
            "  y: 2\n"
            "copy: *b\n"
            "merged:\n"
            "  <<: *b\n"
            "  y: 3\n"
            "list: [ &s str, *s ]",

            "base:\n"
            "  x: 1\n"
            "  y: 2\n"
            "copy:\n"
            "  x: 1\n"
            "  y: 2\n"
            "merged:\n"
            "  <<:\n"
            "    x: 1\n"
            "    y: 2\n"
            "  y: 3\n"
            "list: [ str, str ]"
        ));
        base = &data.obj->fields.tab[0].data;
        copy = &data.obj->fields.tab[1].data;
        Z_ASSERT(base->obj != copy->obj);
        Z_HELPER_RUN(z_check_yaml_data(copy, YAML_DATA_OBJ, 4, 7, 4, 9));

        /* the inline comment after an alias of a block collection stays
         * on the line of its key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x\n"
            "  k: 1\n"
            "  l:\n"
            "    m: 2\n"
            "b: *x # c\n"
            "c:\n"
            "  - *x # d\n"
            "e: 2",

            "a:\n"
            "  k: 1\n"
            "  l:\n"
            "    m: 2\n"
            "b: # c\n"
            "  k: 1\n"
            "  l:\n"
            "    m: 2\n"
            "c:\n"
            "  - # d\n"
            "    k: 1\n"
            "    l:\n"
            "      m: 2\n"
            "e: 2"
        ));

        /* an alias keeps the variables of its anchor */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, YAML_PARSE_ALLOW_UNBOUND_VARIABLES,
            "a: &x $(v)\n"
            "b: *x\n"
            "c: &y\n"
            "  k: str $(v)\n"
            "d: *y",

            "a: \"\\$(v)\"\n"
            "b: \"\\$(v)\"\n"
            "c:\n"
            "  k: \"str \\$(v)\"\n"
            "d:\n"
            "  k: \"str \\$(v)\""
        ));
        Z_HELPER_RUN(z_pack_yaml_file(
            "anchors/root.yml", &data, &pres,
            YAML_PACK_ALLOW_UNBOUND_VARIABLES
        ));
        Z_HELPER_RUN(z_check_file(
            "anchors/root.yml", "a: $(v)\n"
                                "b: $(v)\n"
                                "c:\n"
                                "  k: str $(v)\n"
                                "d:\n"
                                "  k: str $(v)\n"
        ));

        /* a variable in a string, bound to an alias of a number, gets the
         * text of the anchored number */
        Z_HELPER_RUN(z_write_yaml_file("alias_var.yml", "<$(v)>"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x 01\n"
            "b: !include:alias_var.yml\n"
            "  variables:\n"
            "    v: *x",

            "a: 1\n"
            "b: <01>"
        ));

        /* a variable that an include binds is a value in the alias */
        Z_HELPER_RUN(z_write_yaml_file("alias_tpl.yml", "\"$(v)\""));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x !include:alias_tpl.yml\n"
            "  variables:\n"
            "    v: 1\n"
            "b: *x",

            "a: 1\n"
            "b: \"1\""
        ));

        /* the alias and its anchor do not share their variables: an outer
         * include binds both */
        Z_HELPER_RUN(z_write_yaml_file(
            "alias_vars.yml", "a: &x $(v)\n"
                              "b: *x\n"
                              "c: &y \"p-$(v)\"\n"
                              "d: *y"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, &env, 0,
            "!include:alias_vars.yml\n"
            "variables:\n"
            "  v: 1",

            "a: 1\n"
            "b: 1\n"
            "c: p-1\n"
            "d: p-1"
        ));
        yaml_parse_delete(&env);

        /* an alias keeps the variables that an include leaves unbound */
        Z_HELPER_RUN(z_write_yaml_file("alias_partial.yml", "$(a) $(b)"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, &env, YAML_PARSE_ALLOW_UNBOUND_VARIABLES,
            "x: &x !include:alias_partial.yml\n"
            "  variables:\n"
            "    a: 1\n"
            "y: *x",

            "x: \"1 \\$(b)\"\n"
            "y: \"1 \\$(b)\""
        ));
        Z_HELPER_RUN(z_pack_yaml_file(
            "alias_partial/root.yml", &data, &pres,
            YAML_PACK_ALLOW_UNBOUND_VARIABLES
        ));
        Z_HELPER_RUN(z_check_file(
            "alias_partial/root.yml", "x: !include:alias_partial.yml\n"
                                      "  variables:\n"
                                      "    a: 1\n"
                                      "y: 1 $(b)\n"
        ));
        yaml_parse_delete(&env);

        /* a flow collection cannot have variables, even through an alias */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            YAML_PARSE_ALLOW_UNBOUND_VARIABLES,
            "a: &x $(v)\n"
            "b: [ *x ]",

            "<string>:2:6: use of variables is forbidden, cannot use "
            "variables in this context: the anchored data has variables\n"
            "b: [ *x ]\n"
            "     ^^"
        ));

        /* an anchor before a key would name the key, even with a tag
         * between them */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "- &x k: 1",

            "<string>:1:3: invalid key, an anchor on a key is not supported, "
            "quote the value if it is a string\n"
            "- &x k: 1\n"
            "  ^^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "- &x !t k: 1",

            "<string>:1:3: invalid key, an anchor on a key is not supported, "
            "quote the value if it is a string\n"
            "- &x !t k: 1\n"
            "  ^^"
        ));

        /* PyYAML writes a shared sequence at the indentation of its key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &id001\n"
            "- 1\n"
            "- 2\n"
            "b: *id001",

            "a:\n"
            "  - 1\n"
            "  - 2\n"
            "b:\n"
            "  - 1\n"
            "  - 2"
        ));
        /* empty lines and comment lines can come before it */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x\n"
            "\n"
            "  # c\n"
            "- 1\n"
            "b: *x",

            "a:\n"
            "\n"
            "  # c\n"
            "  - 1\n"
            "b:\n"
            "  - 1"
        ));
        Z_ASSERT_EQ(data.obj->fields.tab[1].data.seq->datas.len, 1);

        /* An include that binds a variable of the copies of an alias adds
         * its value to the size that the aliases copy. A raw value counts
         * its nodes, a value in a string its text. Each copy gets its own
         * copy of a raw value, so an outer include that binds a variable of
         * that value adds it for each copy too. */
        for (int pass = 0; pass < 3; pass++) {
            bool raw = pass != 1;
            bool nested = pass == 2;
            const char *value;
            t_SB_1k(inner);
            t_SB_1k(root);
            t_SB_1k(expected);

            /* 11,100 copies of the variable */
            sb_adds(&inner, "a: &a\n");
            for (int i = 0; i < 10; i++) {
                sb_adds(&inner, raw ? "  - $(v)\n" : "  - x$(v)\n");
            }
            for (char name = 'b'; name <= 'd'; name++) {
                sb_addf(&inner, "%c: &%c\n", name, name);
                for (int i = 0; i < 10; i++) {
                    sb_addf(&inner, "  - *%c\n", name - 1);
                }
            }
            Z_HELPER_RUN(z_write_yaml_file("alias_size.yml", inner.data));
            Z_HELPER_RUN(z_write_yaml_file(
                "alias_mid.yml", "!include:alias_size.yml\n"
                                 "variables:\n"
                                 "  v:\n"
                                 "    k: $(w)\n"
            ));

            if (raw) {
                value = "[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]";
            } else {
                t_SB_1k(buf);

                sb_addnc(&buf, 2048, 'y');
                value = buf.data;
            }
            sb_addf(
                &root,
                "!include:%s\n"
                "variables:\n"
                "  %c: %s",
                nested ? "alias_mid.yml" : "alias_size.yml",
                nested ? 'w' : 'v', value
            );
            sb_addf(
                &expected,
                "input.yml:3:6: invalid alias, the aliases of the document "
                "copy more than %s\n"
                "  %c: %s\n"
                "     ",
                raw ? "100,000 nodes" : "16 MiB of text", nested ? 'w' : 'v',
                value
            );
            sb_addnc(&expected, strlen(value), '^');
            Z_HELPER_RUN(
                z_yaml_test_file_parse_fail(root.data, expected.data)
            );
        }

        /* a '\r' of a CRLF line end is not part of the name */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x 1\r\n"
            "b: *x\r\n",

            "a: 1\n"
            "b: 1"
        ));

        /* a later anchor with the same name replaces the first one */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "[ &a 1, &a 2, *a ]", "[ 1, 2, 2 ]"
        ));

        /* An alias has its own span, so that an error points to it. The
         * copy of a scalar keeps the text of the anchored scalar. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a: &x 01\nb: [ k: *x ]",
            "a: 1\nb: [ k: 1 ]"
        ));
        copy = &data.obj->fields.tab[1].data.seq->datas.tab[0];
        Z_HELPER_RUN(z_check_yaml_data(copy, YAML_DATA_OBJ, 2, 6, 2, 11));
        copy = &copy->obj->fields.tab[0].data;
        Z_HELPER_RUN(z_check_yaml_data(copy, YAML_DATA_SCALAR, 2, 9, 2, 11));
        Z_ASSERT_LSTREQUAL(copy->scalar.text, LSTR("01"));

        /* an alias cannot have a tag */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: &x 1\nb: !foo *x",

            "<string>:2:4: invalid tag, an alias cannot have a tag\n"
            "b: !foo *x\n"
            "   ^^^^"
        ));

        /* an include replaces its data after the anchor recorded it */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: !include:x.yml &x\nb: *x",

            "<string>:1:19: invalid include, put the anchor before the tag\n"
            "a: !include:x.yml &x\n"
            "                  ^"
        ));

        /* as in standard YAML, a value has one anchor at most, and an alias
         * has none */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: &x &y 1",

            "<string>:1:7: invalid anchor, a value cannot have two anchors\n"
            "a: &x &y 1\n"
            "      ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "- &x\n  &y 1",

            "<string>:2:3: invalid anchor, a value cannot have two anchors\n"
            "  &y 1\n"
            "  ^"
        ));
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: &x 1\nb: &y *x",

            "<string>:2:7: invalid alias, an alias cannot have an anchor\n"
            "b: &y *x\n"
            "      ^"
        ));

        /* a tag before the anchor applies to the anchored data */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "- !bin &x SGk=\n"
            "- *x",

            "- !bin SGk=\n"
            "- !bin SGk="
        ));
        Z_ASSERT(data.seq->datas.tab[1].scalar.type == YAML_SCALAR_BYTES);

        /* an alias keeps the quotes of its strings: "true" stays a string */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x \"true\"\n"
            "b: *x\n"
            "c: &y\n"
            "  k: \"12\"\n"
            "d: *y",

            "a: \"true\"\n"
            "b: \"true\"\n"
            "c:\n"
            "  k: \"12\"\n"
            "d:\n"
            "  k: \"12\""
        ));
        /* and the quotes of an included string */
        Z_HELPER_RUN(z_write_yaml_file("alias_str.yml", "\"true\""));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a: &x !include:alias_str.yml\n"
            "b: *x",

            "a: \"true\"\n"
            "b: \"true\""
        ));
        /* even without presentation data */
        Z_HELPER_RUN(z_write_yaml_file(
            "alias_root.yml", "a: &x !include:alias_str.yml\n"
                              "b: *x"
        ));
        env = t_yaml_parse_new(0);
        Z_ASSERT_N(t_yaml_parse_attach_file(
            env, "alias_root.yml", z_tmpdir_g.s, &err
        ));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        copy = &data.obj->fields.tab[1].data;
        Z_ASSERT(copy->scalar.type == YAML_SCALAR_STRING);
        yaml_parse_delete(&env);

        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: *x",

            "<string>:1:4: invalid alias, unknown anchor `x`, quote the "
            "value if it is a string\n"
            "a: *x\n"
            "   ^^"
        ));
        /* nested aliases cannot fill the memory */
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0,
            "a: &a [x, x, x, x, x, x, x, x, x, x]\n"
            "b: &b [*a, *a, *a, *a, *a, *a, *a, *a, *a, *a]\n"
            "c: &c [*b, *b, *b, *b, *b, *b, *b, *b, *b, *b]\n"
            "d: &d [*c, *c, *c, *c, *c, *c, *c, *c, *c, *c]\n"
            "e: &e [*d, *d, *d, *d, *d, *d, *d, *d, *d, *d]",

            "<string>:5:36: invalid alias, the aliases of the document copy "
            "more than 100,000 nodes\n"
            "e: &e [*d, *d, *d, *d, *d, *d, *d, *d, *d, *d]\n"
            "                                   ^^"
        ));
        /* nor can a long string, number or tag with many aliases: the
         * users of the AST copy their text */
        for (int value = 0; value < 3; value++) {
            t_SB_1k(doc);

            sb_adds(&doc, "a: &a ");
            switch (value) {
            case 0:
                sb_addnc(&doc, 1024, 'x');
                break;
            case 1:
                sb_adds(&doc, "1.");
                sb_addnc(&doc, 1022, '0');
                break;
            default:
                sb_addc(&doc, '!');
                sb_addnc(&doc, 1023, 't');
                sb_adds(&doc, " x");
                break;
            }
            sb_adds(&doc, "\nb: &b [ *a");
            for (int i = 1; i < 64; i++) {
                sb_adds(&doc, ", *a");
            }
            sb_adds(&doc, " ]\nc: &c [ *b");
            for (int i = 1; i < 64; i++) {
                sb_adds(&doc, ", *b");
            }
            sb_adds(&doc, " ]\nd: [ *c, *c, *c ]");
            Z_HELPER_RUN(z_yaml_test_parse_fail(
                0, doc.data,

                "<string>:4:14: invalid alias, the aliases of the document "
                "copy more than 16 MiB of text\n"
                "d: [ *c, *c, *c ]\n"
                "             ^^"
            ));
        }
        /* the aliases of the included files count in the same bound: each
         * include of this file copies about 57,000 nodes */
        Z_HELPER_RUN(z_write_yaml_file(
            "aliases.yml", "a: &a [x, x, x, x, x, x, x, x, x, x]\n"
                           "b: &b [*a, *a, *a, *a, *a, *a, *a, *a, *a, *a]\n"
                           "c: &c [*b, *b, *b, *b, *b, *b, *b, *b, *b, *b]\n"
                           "d: &d [*c, *c, *c, *c, *c, *c, *c, *c, *c, *c]\n"
                           "e: [*d, *d, *d, *d]"
        ));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "- !include:aliases.yml\n"
            "- !include:aliases.yml",

            "input.yml:2:3: error in included file\n"
            "- !include:aliases.yml\n"
            "  ^ starting here\n"
            "aliases.yml:5:13: invalid alias, the aliases of the document "
            "copy more than 100,000 nodes\n"
            "e: [*d, *d, *d, *d]\n"
            "            ^^"
        ));

        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, "a: & b",

            "<string>:1:4: invalid anchor, missing name, quote the value if "
            "it is a string\n"
            "a: & b\n"
            "   ^"
        ));

        /* the anchors of a file are not visible in its included files */
        Z_HELPER_RUN(z_write_yaml_file("anchor_inc.yml", "b: *p"));
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            "a: &p 1\n"
            "c: !include:anchor_inc.yml",

            "input.yml:2:4: error in included file\n"
            "c: !include:anchor_inc.yml\n"
            "   ^ starting here\n"
            "anchor_inc.yml:1:4: invalid alias, unknown anchor `p`, quote "
            "the value if it is a string\n"
            "b: *p\n"
            "   ^^"
        ));

        /* the copy is deep: an override of the alias does not change its
         * anchor */
        Z_HELPER_RUN(z_write_yaml_file(
            "anchor_copy.yml", "base: &b { x: 1, n: { m: 1 } }\n"
                               "copy: *b"
        ));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!include:anchor_copy.yml\n"
            "copy:\n"
            "  n:\n"
            "    m: 2",

            "base: { x: 1, n: { m: 1 } }\n"
            "copy:\n"
            "  x: 1\n"
            "  n:\n"
            "    m: 2"
        ));
    } Z_TEST_END;

    Z_TEST(depth) {
        t_scope;
        yaml_parse_t *env;
        yaml_data_t data;
        t_SB_1k(doc);
        t_SB_1k(inc);
        t_SB_1k(exp);
        SB_1k(err);

        /* a document can nest 100 collections, not more: the parser and
         * the packer recurse once per level */
        sb_addnc(&doc, 100, '[');
        sb_addnc(&doc, 100, ']');
        env = t_yaml_parse_new(0);
        yaml_parse_attach_ps(env, ps_initsb(&doc));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        yaml_parse_delete(&env);
        sb_reset(&doc);
        sb_addnc(&doc, 101, '[');
        sb_addnc(&doc, 101, ']');
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, doc.data,

            t_fmt(
                "<string>:1:101: too deep, the document nests more than 100 "
                "collections\n"
                "%s\n"
                "%*s^",
                doc.data, 100, ""
            )
        ));

        /* the object of one key in a flow sequence counts too */
        sb_reset(&doc);
        for (int i = 0; i < 50; i++) {
            sb_adds(&doc, "[k: ");
        }
        sb_addc(&doc, '1');
        sb_addnc(&doc, 50, ']');
        env = t_yaml_parse_new(0);
        yaml_parse_attach_ps(env, ps_initsb(&doc));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        yaml_parse_delete(&env);
        sb_reset(&doc);
        for (int i = 0; i < 51; i++) {
            sb_adds(&doc, "[k: ");
        }
        sb_addc(&doc, '1');
        sb_addnc(&doc, 51, ']');
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, doc.data,

            t_fmt(
                "<string>:1:201: too deep, the document nests more than 100 "
                "collections\n"
                "%s\n"
                "%*s^",
                doc.data, 200, ""
            )
        ));

        /* the copy of an alias counts too: it nests the anchored data at
         * the depth of the alias */
        sb_reset(&doc);
        sb_adds(&doc, "- &a ");
        sb_addnc(&doc, 99, '[');
        sb_addnc(&doc, 99, ']');
        sb_adds(&doc, "\n- *a");
        env = t_yaml_parse_new(0);
        yaml_parse_attach_ps(env, ps_initsb(&doc));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        yaml_parse_delete(&env);
        sb_reset(&doc);
        sb_adds(&doc, "- &a ");
        sb_addnc(&doc, 99, '[');
        sb_addnc(&doc, 99, ']');
        sb_adds(&doc, "\n- [*a]");
        Z_HELPER_RUN(z_yaml_test_parse_fail(
            0, doc.data,

            "<string>:2:4: too deep, the document nests more than 100 "
            "collections\n"
            "- [*a]\n"
            "   ^^"
        ));

        /* the collections of the including file count: 50 of them hold the
         * 51 collections of the included file */
        for (int i = 0; i < 50; i++) {
            sb_addnc(&inc, 2 * i, ' ');
            sb_adds(&inc, "-\n");
        }
        sb_addnc(&inc, 100, ' ');
        sb_adds(&inc, "- x");
        Z_HELPER_RUN(z_write_yaml_file("deep.yml", inc.data));
        sb_reset(&doc);
        for (int i = 0; i < 50; i++) {
            sb_adds(&doc, "- ");
        }
        sb_adds(&doc, "!include:deep.yml");
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            doc.data, t_fmt(
                          "input.yml:1:101: error in included file\n"
                          "%s\n"
                          "%*s^ starting here\n"
                          "deep.yml:51:101: too deep, the document nests "
                          "more than 100 collections\n"
                          "%*s- x\n"
                          "%*s^",
                          doc.data, 100, "", 100, "", 100, ""
                      )
        ));

        /* the value of a variable nests its collections at the depth of
         * its use: the 3 sequences of the included file hold the 98
         * sequences of the value, 101 levels. In the settings, 2 objects
         * hold them: 100 levels. */
        Z_HELPER_RUN(z_write_yaml_file(
            "var_deep.yml", "-\n"
                            "  -\n"
                            "    - $(v)\n"
        ));
        sb_reset(&doc);
        sb_adds(&doc, "!include:var_deep.yml\nvariables:\n  v: ");
        sb_addnc(&doc, 97, '[');
        sb_addnc(&doc, 97, ']');
        Z_HELPER_RUN(z_write_yaml_file("input.yml", doc.data));
        env = t_yaml_parse_new(0);
        Z_ASSERT_N(
            t_yaml_parse_attach_file(env, "input.yml", z_tmpdir_g.s, &err),
            "%pL", &err
        );
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        yaml_parse_delete(&env);
        sb_reset(&doc);
        sb_adds(&doc, "!include:var_deep.yml\nvariables:\n  v: ");
        sb_addnc(&doc, 98, '[');
        sb_addnc(&doc, 98, ']');
        sb_reset(&inc);
        sb_addnc(&inc, 196, '^');
        Z_HELPER_RUN(z_yaml_test_file_parse_fail(
            doc.data, t_fmt(
                          "input.yml:3:6: too deep, the document nests "
                          "more than 100 collections\n"
                          "  v: %*pM\n"
                          "     %s",
                          196, doc.data + doc.len - 196, inc.data
                      )
        ));

        /* Two uses share the value of a variable. An outer include replaces
         * a variable of that value once, at the first use, but the deeper
         * use counts too, in both orders of the uses. */
        Z_HELPER_RUN(z_write_yaml_file(
            "var_mid.yml", "!include:var_shared.yml\n"
                           "variables:\n"
                           "  v:\n"
                           "    k: $(w)\n"
        ));
        sb_reset(&doc);
        sb_adds(&doc, "!include:var_mid.yml\nvariables:\n  w: ");
        sb_addnc(&doc, 60, '[');
        sb_addc(&doc, '1');
        sb_addnc(&doc, 60, ']');
        for (int deep_first = 0; deep_first < 2; deep_first++) {
            sb_reset(&inc);
            if (!deep_first) {
                sb_adds(&inc, "- $(v)\n");
            }
            for (int i = 0; i < 49; i++) {
                sb_addnc(&inc, 2 * i, ' ');
                sb_adds(&inc, "-\n");
            }
            sb_addnc(&inc, 98, ' ');
            sb_adds(&inc, "- $(v)\n");
            if (deep_first) {
                sb_adds(&inc, "- $(v)\n");
            }
            Z_HELPER_RUN(z_write_yaml_file("var_shared.yml", inc.data));
            /* If the deeper use comes first, the check of the use refuses
             * the whole value. Else the walk refuses the 50th sequence of
             * the value. */
            sb_setf(
                &exp,
                "input.yml:3:%d: too deep, the document nests more than 100 "
                "collections\n"
                "%s\n",
                deep_first ? 6 : 55, doc.data + doc.len - 121 - 5
            );
            sb_addnc(&exp, deep_first ? 5 : 54, ' ');
            sb_addnc(&exp, deep_first ? 121 : 23, '^');
            Z_HELPER_RUN(z_yaml_test_file_parse_fail(doc.data, exp.data));
        }
    } Z_TEST_END;

    Z_TEST(pack_standard) {
        t_scope;
        yaml__document_presentation__t empty_pres;
        yaml__document_presentation__t pres;
        yaml_data_t data;
        yaml_parse_t *env;
        yaml_pack_env_t *pack_env;
        SB_1k(pack);
        SB_1k(err);

        iop_init(yaml__document_presentation, &empty_pres);

        /* The parser applies the sources of a merge key last-wins, YAML 1.1
         * readers first-wins: when two sources set the same key, the
         * merged object is written. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "a:\n"
            "  <<: [ { k: 1, l: 1 }, k: 2 ]\n"
            "  m: 3\n"
            "b:\n"
            "  <<: [ k: 1, l: 2 ]\n"
            "  k: 3",
            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, NULL, YAML_PACK_STANDARD,
            "a:\n"
            "  k: 2\n"
            "  l: 1\n"
            "  m: 3\n"
            "b:\n"
            "  <<: [ k: 1, l: 2 ]\n"
            "  k: 3"
        ));

        /* With the presentation data of t_yaml_pack_env_set_presentation(),
         * the keys after the merge key keep their presentation in the
         * merged object. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, &pres, NULL, 0,
            "a:\n"
            "  <<: [ { k: 1, l: 1 }, k: 2 ]\n"
            "  # m\n"
            "  m: 3 # three\n",
            NULL
        ));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &pres, YAML_PACK_STANDARD,
            "a:\n"
            "  k: 2\n"
            "  l: 1\n"
            "  # m\n"
            "  m: 3 # three\n"
        ));

        /* Without its tag, binary data stays in a flow collection. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "a: [ 1, 2 ]", NULL
        ));
        yaml_data_set_bytes(
            &data.obj->fields.tab[0].data.seq->datas.tab[1], LSTR("blob")
        );
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, NULL, YAML_PACK_STANDARD, "a: [ 1, YmxvYg== ]"
        ));

        /* the IOP unpacker refuses both a class tag and a "_class" key */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "!pkg.Cls\n_class: pkg.Cls", NULL
        ));
        pack_env = t_yaml_pack_env_new();
        yaml_pack_env_set_flags(pack_env, YAML_PACK_STANDARD);
        Z_ASSERT_NEG(t_yaml_pack_sb(pack_env, &data, &pack, &err));
        Z_ASSERT_STREQUAL(
            err.data, "the type cannot be given by both the tag `!pkg.Cls` "
                      "and a `_class` key"
        );

        /* An override replaces a null, but merges into an object: a tagged
         * null that an override replaces stays a null, not an object. */
        Z_HELPER_RUN(z_write_yaml_file("tagged_null.yml", "b: !pkg.Empty"));
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, &env, 0,
            "r: !include:tagged_null.yml\n"
            "  b: 5",

            "r:\n"
            "  b: 5"
        ));
        Z_HELPER_RUN(z_pack_yaml_file(
            "std_null/root.yml", &data, NULL, YAML_PACK_STANDARD
        ));
        Z_HELPER_RUN(z_check_file("std_null/tagged_null.yml", "b:\n"));
        yaml_parse_delete(&env);

        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0,
            "!pkg.Cls\n"
            "a: yes\n"
            "b: \"on\"\n"
            "c: 0123\n"
            "d: 2024-01-01\n"
            "e: 1.0\n"
            "f: 1e20\n"
            "g: !bin aGVsbG8=\n"
            "h: \"caf\\u00e9 \\u0085 \\ud800 \\ufffe \\U0001F600 \\u2028\"\n"
            "i: \"\\$(x)\"\n"
            "j: !pkg.Sub\n"
            "  k: 1\n"
            "l: !pkg.Empty\n"
            "y: 1\n"
            "on: [ \"n\", No ]\n"
            "p: @/var/run/a.ctl\n"
            "q: %Y-%m-%d\n"
            "r: [ \"+.inf\", \"+inf\", \"<<\", \"+_1\" ]\n"
            "s: \"x\\x7f\"\n"
            "t: \"true\"\n"
            "\".nan\": 1",

            "!pkg.Cls\n"
            "a: yes\n"
            "b: \"on\"\n"
            "c: 123\n"
            "d: 2024-01-01\n"
            "e: 1.0\n"
            "f: 1.0e+20\n"
            "g: !bin aGVsbG8=\n"
            "h: \"caf\\u00e9 \\u0085 \\ud800 \\ufffe \\ud83d\\ude00 "
            "\\u2028\"\n"
            "i: \"\\$(x)\"\n"
            "j: !pkg.Sub\n"
            "  k: 1\n"
            "l: !pkg.Empty\n"
            "y: 1\n"
            "on: [ \"n\", No ]\n"
            "p: @/var/run/a.ctl\n"
            "q: %Y-%m-%d\n"
            "r: [ \"+.inf\", \"+inf\", \"<<\", \"+_1\" ]\n"
            "s: \"x\\u007f\"\n"
            "t: \"true\"\n"
            ".nan: 1"
        ));

        /* the class tags are "_class" keys, and the strings and keys that
         * a reader could take as another type are quoted */
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, YAML_PACK_STANDARD,
            "_class: pkg.Cls\n"
            "a: \"yes\"\n"
            "b: \"on\"\n"
            "c: 123\n"
            "d: \"2024-01-01\"\n"
            "e: 1.0\n"
            "f: 1.0e+20\n"
            "g: aGVsbG8=\n"
            "h: \"caf\xc3\xa9 \\u0085 \xef\xbf\xbd \\ufffe \xf0\x9f\x98\x80 "
            "\\u2028\"\n"
            "i: \"\\u0024(x)\"\n"
            "j:\n"
            "  _class: pkg.Sub\n"
            "  k: 1\n"
            "l:\n"
            "  _class: pkg.Empty\n"
            "\"y\": 1\n"
            "\"on\":\n"
            "  - \"n\"\n"
            "  - \"No\"\n"
            "p: \"@/var/run/a.ctl\"\n"
            "q: \"%Y-%m-%d\"\n"
            "r:\n"
            "  - \"+.inf\"\n"
            "  - \"+inf\"\n"
            "  - \"<<\"\n"
            "  - \"+_1\"\n"
            "s: \"x\\u007f\"\n"
            "t: \"true\"\n"
            "\".nan\": 1"
        ));

        /* a character in a longer form than UTF-8 allows is encoded again,
         * so that the output stays valid UTF-8 */
        yaml_data_set_string(&data, LSTR_IMMED_V("\xe0\x82\xa9"));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, YAML_PACK_STANDARD, "\"\xc2\xa9\""
        ));

        /* ps_getuc() decodes these invalid bytes as U+110000: they are
         * written one by one, as the other invalid UTF-8 */
        yaml_data_set_string(&data, LSTR_IMMED_V("\xf4\x90\x80\x80"));
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, &empty_pres, YAML_PACK_STANDARD,
            "\"\\u00f4\\u0090\\u0080\\u0080\""
        ));

        /* "\u0024(" reads back as an escaped "$(": in a template, it stays
         * apart from the variables */
        env = t_yaml_parse_new(
            YAML_PARSE_GEN_PRES_DATA | YAML_PARSE_ALLOW_UNBOUND_VARIABLES
        );
        yaml_parse_attach_ps(env, ps_initstr("a: \"$(a) \\$(b)\""));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, NULL,
            YAML_PACK_STANDARD | YAML_PACK_ALLOW_UNBOUND_VARIABLES,
            "a: \"$(a) \\u0024(b)\""
        ));
        yaml_parse_delete(&env);
        env = t_yaml_parse_new(
            YAML_PARSE_GEN_PRES_DATA | YAML_PARSE_ALLOW_UNBOUND_VARIABLES
        );
        yaml_parse_attach_ps(env, ps_initstr("a: \"$(a) \\u0024(b)\""));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        Z_HELPER_RUN(z_yaml_test_pack(
            &data, NULL, YAML_PACK_ALLOW_UNBOUND_VARIABLES,
            "a: \"$(a) \\$(b)\""
        ));
        yaml_parse_delete(&env);
        /* without a variable, it is the text "$(" */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            &data, NULL, NULL, 0, "\"\\u0024(x)\"", "\"\\$(x)\""
        ));
        Z_ASSERT_LSTREQUAL(data.scalar.s, LSTR("$(x)"));
    } Z_TEST_END;

    Z_TEST(report_changes) {
        t_scope;

        Z_HELPER_RUN(z_write_yaml_file(
            "changes_inner.yml", "a: plain\n"
                                 "b: 'quoted'"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "changes.yml", "a: 'it''s'\n"
                           "b: \"double\"\n"
                           "c: !include:changes_inner.yml"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "changes.yml", 2,
            "changes.yml:1:4: single quotes delimit the string; before, they "
            "were part of its value\n"
            "a: 'it''s'\n"
            "   ^^^^^^^\n"
            "changes.yml:3:4: in included file\n"
            "c: !include:changes_inner.yml\n"
            "   ^ starting here\n"
            "changes_inner.yml:2:4: single quotes delimit the string; "
            "before, they were part of its value\n"
            "b: 'quoted'\n"
            "   ^^^^^^^^\n"
        ));

        /* a single-quoted key and its value were one plain string */
        Z_HELPER_RUN(z_write_yaml_file("quoted_key.yml", "- 'a': 1"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "quoted_key.yml", 1,
            "quoted_key.yml:1:3: a single-quoted key starts a key-value "
            "pair; before, the key and its value were one string\n"
            "- 'a': 1\n"
            "  ^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file("flow_quoted_key.yml", "['a': 1]"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "flow_quoted_key.yml", 1,
            "flow_quoted_key.yml:1:2: a single-quoted key starts a key-value "
            "pair; before, the key and its value were one string\n"
            "['a': 1]\n"
            " ^^^\n"
        ));
        /* a later key, or a key in a flow object, was an error */
        Z_HELPER_RUN(z_write_yaml_file(
            "later_quoted_key.yml", "b: 1\n"
                                    "'a': 2\n"
                                    "c: { 'd': 3 }"
        ));
        Z_HELPER_RUN(z_yaml_test_changes("later_quoted_key.yml", 0, ""));

        /* The line of a key with '.', '/', '$' or '+' was a plain string,
         * also in a flow sequence. A later key, or a key that starts with
         * '_', was an error. "1.5: x" is still a string. */
        Z_HELPER_RUN(z_write_yaml_file(
            "plain_key.yml", "- a.b: c\n"
                             "- $ref: x\n"
                             "- _d: 1\n"
                             "- e: 1\n"
                             "  f/g: 2\n"
                             "- [a.b: c]\n"
                             "- 1.5: x"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "plain_key.yml", 3,
            "plain_key.yml:1:3: a key with '.', '/', '$' or '+' starts a "
            "key-value pair; before, the key and its value were one string\n"
            "- a.b: c\n"
            "  ^^^\n"
            "plain_key.yml:2:3: a key with '.', '/', '$' or '+' starts a "
            "key-value pair; before, the key and its value were one string\n"
            "- $ref: x\n"
            "  ^^^^\n"
            "plain_key.yml:6:4: a key with '.', '/', '$' or '+' starts a "
            "key-value pair; before, the key and its value were one string\n"
            "- [a.b: c]\n"
            "   ^^^\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file("hash.yml", "a: b#c # d"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "hash.yml", 1,
            "hash.yml:1:4: a '#' after a non-space character is part of the "
            "value; before, it started a comment\n"
            "a: b#c # d\n"
            "   ^^^\n"
        ));
        /* the report of a multi-line scalar covers all its lines */
        Z_HELPER_RUN(z_write_yaml_file(
            "hash_lines.yml", "a: b#c\n"
                              "  d\n"
                              "e: f"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "hash_lines.yml", 1,
            "hash_lines.yml:1:4: a '#' after a non-space character is part "
            "of the value; before, it started a comment\n"
            "a: b#c\n"
            "   ^ starting here\n"
        ));

        /* "$(" given by an escape sequence in a string with a variable */
        Z_HELPER_RUN(
            z_write_yaml_file("escaped_var.yml", "\"\\x24(a) $(b)\"")
        );
        Z_HELPER_RUN(z_write_yaml_file(
            "escaped_var_root.yml", "a: !include:escaped_var.yml\n"
                                    "  variables:\n"
                                    "    b: c"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "escaped_var_root.yml", 1,
            "escaped_var_root.yml:1:4: in included file\n"
            "a: !include:escaped_var.yml\n"
            "   ^ starting here\n"
            "escaped_var.yml:1:1: an escape sequence that gives \"$(\" is "
            "not "
            "a variable; before, it was one in a string with a variable\n"
            "\"\\x24(a) $(b)\"\n"
            "^^^^^^^^^^^^^^\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file(
            "escapes.yml", "a: \"\\xe9\"\n"
                           "b: \"\\x41\\N\"\n"
                           "c: \"\\012\"\n"
                           "d: \"\\101\\0\""
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "escapes.yml", 3,
            "escapes.yml:1:4: '\\x' gives a character; before, it gave a "
            "byte\n"
            "a: \"\\xe9\"\n"
            "   ^^^^^^\n"
            "escapes.yml:2:4: this escape sequence is decoded; before, it "
            "was kept as is\n"
            "b: \"\\x41\\N\"\n"
            "   ^^^^^^^^\n"
            "escapes.yml:3:4: '\\0' is a null character; before, it started "
            "an octal escape sequence\n"
            "c: \"\\012\"\n"
            "   ^^^^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file("tab_escape.yml", "a: \"x\\\ty\""));
        Z_HELPER_RUN(z_yaml_test_changes(
            "tab_escape.yml", 1,
            "tab_escape.yml:1:4: this escape sequence is decoded; before, it "
            "was kept as is\n"
            "a: \"x\\\ty\"\n"
            "   ^^^^^^\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file(
            "anchors.yml", "a: &x 1\n"
                           "b: *x"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "anchors.yml", 2,
            "anchors.yml:1:4: '&' starts an anchor; before, it was part of a "
            "string\n"
            "a: &x 1\n"
            "   ^^\n"
            "anchors.yml:2:4: '*' starts an alias; before, it was part of a "
            "string\n"
            "b: *x\n"
            "   ^^\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file(
            "block.yml", "a: |\n"
                         "b: >\n"
                         "  c"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "block.yml", 1,
            "block.yml:1:4: '|' starts a block scalar; before, it was a "
            "string\n"
            "a: |\n"
            "   ^\n"
        ));

        /* lines that all start with '#' were comments */
        Z_HELPER_RUN(z_write_yaml_file(
            "block_comments.yml", "a: |\n"
                                  "  # c\n"
                                  "b: 1"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "block_comments.yml", 1,
            "block_comments.yml:1:4: '|' starts a block scalar; before, it "
            "was a string\n"
            "a: |\n"
            "   ^ starting here\n"
        ));
        /* and a line of blanks was an empty line */
        Z_HELPER_RUN(z_write_yaml_file(
            "block_blanks.yml", "a: |\n"
                                " \t\n"
                                "b: 1"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "block_blanks.yml", 1,
            "block_blanks.yml:1:4: '|' starts a block scalar; before, it was "
            "a string\n"
            "a: |\n"
            "   ^ starting here\n"
        ));

        /* a line of spaces past the indentation is content, but older
         * versions read it as an empty line */
        Z_HELPER_RUN(z_write_yaml_file(
            "block_indent_blanks.yml", "a: |1\n"
                                       "   \n"
                                       "b: 1"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "block_indent_blanks.yml", 1,
            "block_indent_blanks.yml:1:4: '|' starts a block scalar; before, "
            "it was a string\n"
            "a: |1\n"
            "   ^ starting here\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file("folded.yml", "a: >"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "folded.yml", 1,
            "folded.yml:1:4: '>' starts a block scalar; before, it was a "
            "string\n"
            "a: >\n"
            "   ^\n"
        ));

        Z_HELPER_RUN(z_write_yaml_file(
            "line_break.yml", "a: \"b\\\n"
                              "  c\""
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "line_break.yml", 1,
            "line_break.yml:1:4: an escaped line break joins the lines; "
            "before, the backslash and the line break were kept\n"
            "a: \"b\\\n"
            "   ^ starting here\n"
        ));

        /* a marker was part of the string of a document on one line; it
         * made any other document invalid */
        Z_HELPER_RUN(z_write_yaml_file("markers.yml", "--- [ a, b ]"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "markers.yml", 1,
            "markers.yml:1:1: '---' starts a document; before, it was part "
            "of a string\n"
            "--- [ a, b ]\n"
            "^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file("end_marker.yml", "# c\n..."));
        Z_HELPER_RUN(z_yaml_test_changes(
            "end_marker.yml", 1,
            "end_marker.yml:2:1: '...' ends a document; before, it was part "
            "of a string\n"
            "...\n"
            "^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file("two_markers.yml", "--- text\n..."));
        Z_HELPER_RUN(z_yaml_test_changes("two_markers.yml", 0, ""));

        /* the document starts on the line of the marker, even if its data
         * ends on the next line or in an included file */
        Z_HELPER_RUN(z_write_yaml_file("tag_marker.yml", "--- !tag\n"));
        Z_HELPER_RUN(z_yaml_test_changes(
            "tag_marker.yml", 1,
            "tag_marker.yml:1:1: '---' starts a document; before, it was "
            "part of a string\n"
            "--- !tag\n"
            "^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file("marker_inc.yml", "a: 1\nb: 2\n"));
        Z_HELPER_RUN(z_write_yaml_file(
            "inc_marker.yml", "--- !include:marker_inc.yml\n"
        ));
        Z_HELPER_RUN(z_yaml_test_changes(
            "inc_marker.yml", 1,
            "inc_marker.yml:1:1: '---' starts a document; before, it was "
            "part of a string\n"
            "--- !include:marker_inc.yml\n"
            "^^^\n"
        ));
        Z_HELPER_RUN(z_write_yaml_file(
            "inc_next_line.yml", "---\n!include:marker_inc.yml\n"
        ));
        Z_HELPER_RUN(z_yaml_test_changes("inc_next_line.yml", 0, ""));

        Z_HELPER_RUN(z_write_yaml_file("no_changes.yml", "a: \"b\""));
        Z_HELPER_RUN(z_yaml_test_changes("no_changes.yml", 0, ""));
    } Z_TEST_END;

    Z_TEST(span_report_change) {
        t_scope;
        yaml_parse_t *env;
        yaml_data_t data;
        yaml_data_t field;
        SB_1k(err);
        SB_1k(changes);

        /* A user of the AST, such as the IOP unpacker, reports a change
         * through the span of a node. It can report in another t_frame than
         * the parsing: the first report is in a nested frame, the next ones
         * are in the frame of the parsing. */
        env = t_yaml_parse_new(YAML_PARSE_REPORT_CHANGES);
        yaml_parse_attach_ps(env, ps_initstr("i: x"));
        Z_ASSERT_N(t_yaml_parse(env, &data, &err), "%pL", &err);
        {
            t_scope;

            yaml_span_report_change(
                &data.obj->fields.tab[0].data.span, "a change"
            );
        }
        for (int i = 0; i < 100; i++) {
            yaml_span_report_change(
                &data.obj->fields.tab[0].data.span, "a change"
            );
        }
        Z_ASSERT_EQ(yaml_parse_print_changes(env, &changes), 101);
        Z_ASSERT(strstart(
            changes.data,
            "<string>:1:4: a change\n"
            "i: x\n"
            "   ^\n",
            NULL
        ));
        yaml_parse_delete(&env);

        /* An AST that code built has no parsing env to report to. */
        t_yaml_data_new_obj(&data, 1);
        yaml_data_set_string(&field, LSTR("x"));
        yaml_obj_add_field(&data, LSTR("i"), field);
        yaml_span_report_change(
            &data.obj->fields.tab[0].data.span, "a change"
        );
    } Z_TEST_END;

    /* }}} */
    /* {{{ Double packing */

    Z_TEST(double_packing) {
        t_scope;

        /* Doubles are packed with enough precision to repack those values
         * as they were written. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "- 0.25\n"
            "- 1.23e+20\n"
            "- 18014398509481982",

            NULL
        ));

        /* When written in scientific style, or when too big, the repacking
         * will change. */
        Z_HELPER_RUN(t_z_yaml_test_parse_success(
            NULL, NULL, NULL, 0,
            "- 12e3\n"
            "- 0.66666666666666666667\n",

            "- 12000.0\n"
            "- 0.66666666666666663"
        ));
    } Z_TEST_END;

    /* }}} */

    MODULE_RELEASE(yaml);
} Z_GROUP_END;

/* LCOV_EXCL_STOP */
