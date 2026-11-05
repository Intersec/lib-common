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

#include <math.h>

#include <lib-common/yaml.h>
#include <lib-common/core/yaml-priv.h>
#include <lib-common/parsing-helpers.h>
#include <lib-common/log.h>
#include <lib-common/file.h>
#include <lib-common/unix.h>
#include <lib-common/iop.h>
#include <lib-common/iop-json.h>

static struct yaml_g {
    logger_t logger;
} yaml_g = {
#define _G yaml_g
    .logger = LOGGER_INIT(NULL, "yaml", LOG_INHERITS),
};

/** YAML handling.
 *
 * Introduction
 * ============
 *
 * This file contains all code related to YAML, in three main parts:
 *  * Parsing (file | string -> [AST, presentation])
 *  * Packing ([AST, presentation] -> file | string)
 *  * AST API: creating/manipulating YAML AST from code.
 *
 * Not all of YAML 1.2 is supported, and custom features are added on top of
 * it. See the "YAML representation" page of the IOP documentation
 * (docs/modules/iop/pages/spec/yaml.adoc) for a description of handled
 * features.
 *
 * In addition to AST, presentation data is parsed and used when packing.
 * Presentation data is everything that is related to how a document is
 * written, so that it can be repacked in the exact same way. This includes:
 *  - empty lines
 *  - comments
 *  - alternatives syntaxes (null or ~, flow mode or not, etc)
 *  - files includes
 *  - variables
 *  - overrides
 *
 * For example, when parsing
 *
 * a: !include:foo.yml
 *   variables:
 *     b: 3 # comment
 *
 * with "foo.yml" being "var_b: $(b)"
 *
 * The parsed AST will be the final resolved document, such as:
 *
 * a:
 *   var_b: 3
 *
 * And the presentation data will contain:
 *  - the include details
 *  - the variable details
 *  - the inline comment
 *
 * For this reason, there is very important rule for every new feature:
 *
 * /!\ Any new parsing syntax must have a presentation counterpart /!\
 *
 * All tests often check that parsing then repacking keeps the document the
 * same, to ensure this rule is always verified.
 *
 * Presentation
 * ============
 *
 * After parsing, presentation data is returned decoupled from the AST, for
 * two main reasons:
 *  * The AST is usually used to deserialize the data into another object
 *    representation (for example, iop/yaml.c converts the AST into an IOP
 *    object). By keeping the presentation data separated from the AST, it can
 *    be saved while the AST is discarded after being deserialized. Then, when
 *    the object is serialized again into a YAML ast, the presentation data
 *    can be re-used during packign.
 *  * We want to allow modification of the AST, for example through automatic
 *    migration of the object deserialized from the AST. The presentation data
 *    must thus be separated from the AST.
 *
 * The consequence of this separation is that:
 *
 * /!\ There is no guarantee during repacking that the AST matches the /!\
 * /!\ presentation, it may have been modified.                        /!\
 *
 * This fact is the cause of most of the complexity of the presentation
 * handling during repacking, for example:
 * * if a file was included multiple times, the AST might have changed, so
 *   a single file cannot be used when repacking
 * * if a variable was mused multiple times, same thing
 * * if an override was used, the underlying AST might have changed, rendering
 *   the override invalid
 * * ...
 *
 * Presentation layout
 * ===================
 *
 * Presentation data is stored inside the YAML datas during parsing. Then,
 * it is converted into IOP when parsing is over. This IOP associates
 * presentation data to AST nodes using paths with this syntax:
 *  '.a': applies to the 'a' key of the YAML object
 *  '[0]': applies to the first element of the YAML array
 *  '!': applies to the YAML value
 *  '."a.b"': applies to the 'a.b' key. A key that holds '!', '"', '.', '['
 *            or a backslash is quoted, with '"' and the backslash escaped
 *            by a backslash.
 *
 * For example:
 *
 *  '.a!': value of the key 'a'
 *  '[1].b[2]!': value of the 2nd element of the key b of the first element
 *  '!': value of the document
 *  '.a.b': key 'b' inside key 'a'.
 *
 * There is a distinction between a value and a key/element because
 * presentation data can be associated with one or the other:
 *
 * a: # a
 *   3 # b
 *
 * Comment "a" is associated with ".a", comment "b" is associated with ".a!".
 */

/* {{{ yaml_env_presentation_t */

/* Presentation details currently being constructed */
typedef struct yaml_env_presentation_t {
    /* Presentation node of the last parsed element.
     *
     * This can point to:
     *  * the node of the last parsed yaml_data_t object.
     *  * the node of a sequence element.
     *  * the node of an object key.
     *
     * It can be NULL at the very beginning of the document.
     */
    yaml__presentation_node__t * nonnull * nullable last_node;

    /* Presentation detail for the next element to generate.
     *
     * When parsing presentation data that applies to the next element (for
     * example, with prefix comments), this element is filled, and retrieved
     * when the next element is created.
     */
    yaml__presentation_node__t *nullable next_node;
} yaml_env_presentation_t;

/* }}} */
/* {{{ Data -> IOP, IOP -> Data */

qvector_t(yaml_iop_data, yaml__data__t);
qvector_t(yaml_iop_key_data, yaml__key_data__t);

static void t_yaml_data_to_iop(
    const yaml_data_t *nonnull data, yaml__data__t *nonnull out
)
{

    out->tag = data->tag;

    switch (data->type) {
    case YAML_DATA_SCALAR: {
        yaml__scalar_value__t *scalar;

        scalar = IOP_UNION_SET(yaml__data_value, &out->value, scalar);

        switch (data->scalar.type) {
#define CASE(_name, _prefix)                                                 \
    case YAML_SCALAR_##_name:                                                \
        *IOP_UNION_SET(yaml__scalar_value, scalar, _prefix) =                \
            data->scalar._prefix;                                            \
        break

            CASE(STRING, s);
            CASE(DOUBLE, d);
            CASE(UINT, u);
            CASE(INT, i);
            CASE(BOOL, b);
            CASE(BYTES, s);

#undef CASE

        case YAML_SCALAR_NULL:
            IOP_UNION_SET_V(yaml__scalar_value, scalar, nil);
            break;
        }
        /* The value of a number or a boolean loses its text: keep it. A
         * tagged scalar and a negative integer keep none: the unpacker
         * refuses both in a string field. */
        if (data->tag.s) {
            break;
        }
        switch (data->scalar.type) {
        case YAML_SCALAR_DOUBLE:
        case YAML_SCALAR_UINT:
        case YAML_SCALAR_BOOL:
            out->text = t_lstr_dup(data->scalar.text);
            break;
        case YAML_SCALAR_INT:
        case YAML_SCALAR_STRING:
        case YAML_SCALAR_BYTES:
        case YAML_SCALAR_NULL:
            break;
        }
    } break;

    case YAML_DATA_SEQ: {
        qv_t(yaml_iop_data) datas;
        yaml__seq_value__t *seq_value;

        t_qv_init(&datas, data->seq->datas.len);
        tab_for_each_ptr(seq_elem, &data->seq->datas) {
            yaml__data__t *iop_elem = qv_growlen(&datas, 1);

            iop_init(yaml__data, iop_elem);
            t_yaml_data_to_iop(seq_elem, iop_elem);
        }
        seq_value = IOP_UNION_SET(yaml__data_value, &out->value, seq);
        iop_init(yaml__seq_value, seq_value);
        seq_value->datas = IOP_TYPED_ARRAY_TAB(yaml__data, &datas);
    } break;

    case YAML_DATA_OBJ: {
        qv_t(yaml_iop_key_data) kds;
        yaml__obj_value__t *obj_value;

        t_qv_init(&kds, data->obj->fields.len);
        tab_for_each_ptr(kd, &data->obj->fields) {
            yaml__key_data__t *iop_kd = qv_growlen(&kds, 1);

            iop_init(yaml__key_data, iop_kd);
            iop_kd->key = lstr_dupc(kd->key);
            t_yaml_data_to_iop(&kd->data, &iop_kd->data);
        }
        obj_value = IOP_UNION_SET(yaml__data_value, &out->value, obj);
        iop_init(yaml__obj_value, obj_value);
        obj_value->fields = IOP_TYPED_ARRAY_TAB(yaml__key_data, &kds);
    } break;
    }
}

static void t_iop_data_to_yaml(
    const yaml__data__t *nonnull data, yaml_data_t *nonnull out
)
{
    switch (data->value.iop_tag) {
    case IOP_UNION_TAG(yaml__data_value, scalar):
        IOP_UNION_SWITCH(&data->value.scalar) {
            IOP_UNION_CASE(yaml__scalar_value, &data->value.scalar, s, s)
            {
                yaml_data_set_string(out, s);
            }
            IOP_UNION_CASE(yaml__scalar_value, &data->value.scalar, d, d)
            {
                yaml_data_set_double(out, d);
            }
            IOP_UNION_CASE(yaml__scalar_value, &data->value.scalar, u, u)
            {
                yaml_data_set_uint(out, u);
            }
            IOP_UNION_CASE(yaml__scalar_value, &data->value.scalar, i, i)
            {
                yaml_data_set_int(out, i);
            }
            IOP_UNION_CASE(yaml__scalar_value, &data->value.scalar, b, b)
            {
                yaml_data_set_bool(out, b);
            }
            IOP_UNION_CASE_V(yaml__scalar_value, &data->value.scalar, nil)
            {
                yaml_data_set_null(out);
            }
            IOP_UNION_CASE(
                yaml__scalar_value, &data->value.scalar, data, bytes
            )
            {
                yaml_data_set_bytes(out, bytes);
            }
        }
        /* Keep yaml.Data.text: the packer compares it to take a string made
         * of the text of a number and that number as one variable value. */
        out->scalar.text = data->text;
        break;

    case IOP_UNION_TAG(yaml__data_value, seq): {
        const yaml__seq_value__t *seq = &data->value.seq;

        t_yaml_data_new_seq(out, seq->datas.len);
        tab_for_each_ptr(elem, &seq->datas) {
            yaml_data_t out_elem;

            t_iop_data_to_yaml(elem, &out_elem);
            yaml_seq_add_data(out, out_elem);
        }
    } break;

    case IOP_UNION_TAG(yaml__data_value, obj): {
        const yaml__obj_value__t *obj = &data->value.obj;

        t_yaml_data_new_obj(out, obj->fields.len);
        tab_for_each_ptr(kd, &obj->fields) {
            yaml_data_t out_data;

            t_iop_data_to_yaml(&kd->data, &out_data);
            yaml_obj_add_field(out, kd->key, out_data);
        }
    } break;
    }

    out->tag = data->tag;
}

/* }}} */
/* {{{ Data -> description string */

static const char *nonnull
yaml_scalar_get_type(const yaml_scalar_t *nonnull scalar, bool has_tag)
{
    switch (scalar->type) {
    case YAML_SCALAR_STRING:
        return has_tag ? "a tagged string value" : "a string value";
    case YAML_SCALAR_DOUBLE:
        return has_tag ? "a tagged double value" : "a double value";
    case YAML_SCALAR_UINT:
        return has_tag ? "a tagged unsigned integer value"
                       : "an unsigned integer value";
    case YAML_SCALAR_INT:
        return has_tag ? "a tagged integer value" : "an integer value";
    case YAML_SCALAR_BOOL:
        return has_tag ? "a tagged boolean value" : "a boolean value";
    case YAML_SCALAR_NULL:
        return has_tag ? "a tagged null value" : "a null value";
    case YAML_SCALAR_BYTES:
        return "a binary value";
    }

    assert(false);
    return "";
}

const char *yaml_data_get_type(const yaml_data_t *data, bool ignore_tag)
{
    bool has_tag = data->tag.s && !ignore_tag;

    switch (data->type) {
    case YAML_DATA_OBJ:
        return has_tag ? "a tagged object" : "an object";
    case YAML_DATA_SEQ:
        return has_tag ? "a tagged sequence" : "a sequence";
    case YAML_DATA_SCALAR:
        return yaml_scalar_get_type(&data->scalar, has_tag);
    }

    assert(false);
    return "";
}

static const char *yaml_data_get_data_type(const yaml_data_t *data)
{
    switch (data->type) {
    case YAML_DATA_OBJ:
        return "an object";
    case YAML_DATA_SEQ:
        return "a sequence";
    case YAML_DATA_SCALAR:
        return "a scalar";
    }

    assert(false);
    return "";
}

/* }}} */
/* {{{ Equality */

/* Size of the buffer of yaml_format_double(). */
#define YAML_DOUBLE_LEN 32

/* Format a finite double as the packer writes it: "%.17g", with ".0" before
 * the exponent if it has no '.'. Without the '.', YAML 1.1 readers read "1"
 * as an integer and "1e+20" as a string, and the parser reads "1" as an
 * integer. */
static lstr_t yaml_format_double(double d, char buf[static YAML_DOUBLE_LEN])
{
    int len = snprintf(buf, YAML_DOUBLE_LEN, "%.17g", d);
    const char *e;
    int mantissa_len;

    if (memchr(buf, '.', len)) {
        return LSTR_INIT_V(buf, len);
    }
    e = memchr(buf, 'e', len);
    mantissa_len = e ? e - buf : len;
    memmove(buf + mantissa_len + 2, buf + mantissa_len, len - mantissa_len);
    memcpy(buf + mantissa_len, ".0", 2);

    return LSTR_INIT_V(buf, len + 2);
}

/* XXX: canonical string version of a scalar. Used for weak comparisons
 * between different types of scalars. A double is formatted as the packer
 * writes it, with a '.': it is never equal to an integer, and it is equal to
 * a string only if the string is that text. */
static lstr_t t_yaml_scalar_to_string(const yaml_scalar_t *nonnull scalar)
{
    switch (scalar->type) {
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_BYTES:
        return scalar->s;

    case YAML_SCALAR_DOUBLE: {
        int inf = isinf(scalar->d);

        if (inf == 1) {
            return LSTR(".Inf");
        } else if (inf == -1) {
            return LSTR("-.Inf");
        } else if (isnan(scalar->d)) {
            return LSTR(".NaN");
        } else {
            char buf[YAML_DOUBLE_LEN];

            return t_lstr_dup(yaml_format_double(scalar->d, buf));
        }
    } break;

    case YAML_SCALAR_UINT:
        return t_lstr_fmt("%ju", scalar->u);

    case YAML_SCALAR_INT:
        return t_lstr_fmt("%jd", scalar->i);

    case YAML_SCALAR_BOOL:
        return scalar->b ? LSTR("true") : LSTR("false");

    case YAML_SCALAR_NULL:
        return LSTR("~");
    }

    assert(false);
    return LSTR("");
}

static bool yaml_scalar_equals(
    const yaml_scalar_t *nonnull s1, const yaml_scalar_t *nonnull s2,
    bool strong
)
{
    if (!strong) {
        t_scope;
        lstr_t v1 = t_yaml_scalar_to_string(s1);
        lstr_t v2 = t_yaml_scalar_to_string(s2);

        return lstr_equal(v1, v2);
    }

    if (s1->type != s2->type) {
        return false;
    }

    switch (s1->type) {
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_BYTES:
        return lstr_equal(s1->s, s2->s);
    case YAML_SCALAR_DOUBLE:
        return memcmp(&s1->d, &s2->d, sizeof(double)) == 0;
    case YAML_SCALAR_UINT:
        return s1->u == s2->u;
    case YAML_SCALAR_INT:
        return s1->i == s2->i;
    case YAML_SCALAR_BOOL:
        return s1->b == s2->b;
    case YAML_SCALAR_NULL:
        return true;
    }

    return false;
}

static bool yaml_key_data_equals(
    const yaml_key_data_t *nonnull kd1, const yaml_key_data_t *nonnull kd2,
    bool strong
)
{
    return lstr_equal(kd1->key, kd2->key) &&
           yaml_data_equals(&kd1->data, &kd2->data, strong);
}

/* Compare two yaml data recursively.
 *
 * Comparison can be weak or strong.
 * If strong, scalars must have the exact same type.
 * If weak, scalars are considered equal if their string representations are
 * the same.
 */
bool yaml_data_equals(
    const yaml_data_t *nonnull d1, const yaml_data_t *nonnull d2, bool strong
)
{
    if (d1->type != d2->type) {
        return false;
    }

    switch (d1->type) {
    case YAML_DATA_SCALAR:
        return yaml_scalar_equals(&d1->scalar, &d2->scalar, strong);
    case YAML_DATA_SEQ:
        if (d1->seq->datas.len != d2->seq->datas.len) {
            return false;
        }
        tab_for_each_pos(pos, &d1->seq->datas) {
            if (!yaml_data_equals(
                    &d1->seq->datas.tab[pos], &d2->seq->datas.tab[pos], strong
                ))
            {
                return false;
            }
        }
        break;
    case YAML_DATA_OBJ:
        if (d1->obj->fields.len != d2->obj->fields.len) {
            return false;
        }
        tab_for_each_pos(pos, &d1->obj->fields) {
            if (!yaml_key_data_equals(
                    &d1->obj->fields.tab[pos], &d2->obj->fields.tab[pos],
                    strong
                ))
            {
                return false;
            }
        }
        break;
    }

    return true;
}

/* }}} */
/* {{{ Parser */
/* {{{ yaml_parse_t */

qvector_t(yaml_parse, yaml_parse_t *);

/* A construct that older versions of the parser read differently. */
typedef struct yaml_change_t {
    yaml_span_t span;

    /* How the meaning changed. */
    const char *nonnull msg;
} yaml_change_t;
qvector_t(yaml_change, yaml_change_t);

typedef struct yaml_included_file_t {
    /* Parsing context that included the current file. */
    const yaml_parse_t *nonnull parent;

    /** Data from the including file, that caused the inclusion.
     *
     * This is the "!include <file>" data. It is not stored in the including
     * yaml_parse_t object, as the inclusion is transparent in its AST.
     * However, it is stored here to provide proper error messages.
     */
    yaml_data_t data;
} yaml_included_file_t;

typedef struct yaml_parse_t {
    /* String to parse. */
    pstream_t ps;

    /* End of the stream. The parser ends ps earlier, at the end of the
     * document. */
    const char *stream_end;

    /* Name of the file being parsed.
     *
     * This is the name of the file as it was given to yaml_parse_attach_file.
     * It can be an absolute or a relative path.
     *
     * NULL if a stream is being parsed.
     */
    const char *nullable filepath;

    /* Path to the "root" directory.
     *
     * The "root" directory is the directory of the initial file imported.
     * All includes are allowed inside this directory, so that includes from
     * sibling directories is allowed, for example:
     *
     * toto/ <-- this is the root directory
     *   root.yml <-- first file included
     *   sub1/
     *     a.yml <-- can include ../sub2/b.yml
     *   sub2/
     *     b.yml
     */
    const char *nullable rootdirpath;

    /* Fullpath to the file being parsed.
     *
     * LSTR_NULL_V if a stream is being parsed.
     */
    lstr_t fullpath;

    /* mmap'ed contents of the file. */
    lstr_t file_contents;

    /* Bitfield of yaml_parse_flags_t elements. */
    int flags;

    /* Current line number. */
    uint32_t line_number;

    /* Pointer to the first character of the current line.
     * Used to compute current column number of ps->s */
    const char *pos_newline;

    /* Error buffer. */
    sb_t err;

    /* Presentation details.
     *
     * Can be NULL if the user did not asked for presentation details.
     */
    yaml_env_presentation_t *nullable pres;

    /* Included files.
     *
     * List of parse context of every subfiles included. */
    qv_t(yaml_parse) subfiles;

    /* Included details.
     *
     * This is set if the current file was included from another file.
     */
    yaml_included_file_t *nullable included;

    /* Hash of unbounded vars in the document. */
    qh_t(lstr) unbounded_vars;

    /* Constructs that older versions of the parser read differently.
     *
     * Shared with the included files. NULL unless the flag
     * YAML_PARSE_REPORT_CHANGES is set. It is on the heap, so that a
     * report of the IOP unpacker from a nested t_frame can grow it.
     */
    qv_t(yaml_change) *nullable changes;

    /* Data of the anchors defined so far in the document, by name. */
    qm_t(yaml_data) anchors;

    /* The data that an anchor names, while its properties are parsed: it
     * cannot have a second anchor, or be an alias. */
    const yaml_data_t *nullable anchored_data;

    /* Number of nodes, and of bytes of text, that the aliases of the
     * document copied. */
    int64_t nb_alias_nodes;
    int64_t nb_alias_bytes;

    /* Number of collections that hold the data that the parser reads, in
     * the including files too. */
    int depth;
    /* Column that the next lines of a quoted string in a flow collection
     * must reach: one more than the column of the key or of the '-' of the
     * collection, as for a quoted string out of a flow collection. 0 at the
     * root. */
    uint32_t flow_min_indent;
} yaml_parse_t;

/* }}} */
/* {{{ yaml_span_t */

lstr_t yaml_span_to_lstr(const yaml_span_t *nonnull span)
{
    return LSTR_PTR_V(span->start.s, span->end.s);
}

static uint32_t yaml_env_get_column_nb(const yaml_parse_t *env)
{
    return env->ps.s - env->pos_newline + 1;
}

static yaml_pos_t yaml_env_get_pos(const yaml_parse_t *env)
{
    return (yaml_pos_t){
        .line_nb = env->line_number,
        .col_nb = yaml_env_get_column_nb(env),
        .s = env->ps.s,
    };
}

/* Move the env to a position of the stream: the inverse of
 * yaml_env_get_pos(). */
static void yaml_env_set_pos(yaml_parse_t *env, yaml_pos_t pos)
{
    env->ps.s = pos.s;
    env->line_number = pos.line_nb;
    env->pos_newline = pos.s - (pos.col_nb - 1);
}

static inline void yaml_env_skipc(yaml_parse_t *env)
{
    IGNORE(ps_getc(&env->ps));
}

static void yaml_span_init(
    yaml_span_t *nonnull span, const yaml_parse_t *nonnull env,
    yaml_pos_t pos_start, yaml_pos_t pos_end
)
{
    p_clear(span, 1);
    span->start = pos_start;
    span->end = pos_end;
    span->env = env;
}

/* XXX: this function is reentrant, in the case of a tagged data. It is
 * called first to initialize the data with the tag, then a second time
 * to initialize with the YAML value */
static void yaml_env_start_data_with_pos(
    yaml_parse_t *nonnull env, yaml_data_type_t type, yaml_pos_t pos_start,
    bool use_prefix_pres, yaml_data_t *nonnull out
)
{
    out->type = type;
    yaml_span_init(&out->span, env, pos_start, pos_start);

    if (use_prefix_pres && env->pres && env->pres->next_node) {
        /* Get the saved presentation details that were stored for the next
         * data (ie this one).
         */
        out->presentation = env->pres->next_node;
        env->pres->next_node = NULL;

        logger_trace(
            &_G.logger, 2,
            "adding prefixed presentation details "
            "for data starting at " YAML_POS_FMT,
            YAML_POS_ARG(pos_start)
        );
    }
}

static void yaml_env_start_data(
    yaml_parse_t *nonnull env, yaml_data_type_t type, yaml_data_t *nonnull out
)
{
    yaml_env_start_data_with_pos(env, type, yaml_env_get_pos(env), true, out);
}

static void yaml_env_end_data_with_pos(
    yaml_parse_t *nonnull env, yaml_pos_t pos_end, yaml_data_t *nonnull out
)
{
    out->span.end = pos_end;

    if (env->pres) {
        env->pres->last_node = &out->presentation;
    }
}

static void
yaml_env_end_data(yaml_parse_t *nonnull env, yaml_data_t *nonnull out)
{
    yaml_env_end_data_with_pos(env, yaml_env_get_pos(env), out);
}

/* }}} */
/* {{{ yaml_variable_t */

struct yaml_variable_t {
    /* Is the variable in a string, or raw?
     *
     * Raw means any AST is valid:
     *
     * foo: $bar
     *
     * In string means it must be a string value, and will be set in the
     * data:
     *
     * addr: "$host:ip"
     */
    bool in_string;

    /* Bitmap indicating which '$' char are variables.
     *
     * If the template has escaped some '$' characters, we will end up with
     * a string with multiple '$', some being variables, some not. This bitmap
     * allows finding out which one are variables.
     *
     * For example:
     * "$a \\$b \\\\$$c" will give the string "$a $b \\$$c", and the bitmap
     * [0x09] (first and fourth '$' are variables).
     *
     * \warning If the bitmap is NOT set (ie len == 0), then it means every
     * '$' is a variable.
     */
    qv_t(u8) var_bitmap;

    /* Set of variable names used in this data. */
    qh_t(lstr) var_names;

    /* Whether the data is in the copy of an alias. An include that binds
     * such a variable adds its value to the size that the aliases copy. */
    bool in_alias;
};

/* }}} */
/* {{{ yaml_presentation_override_t */

qvector_t(override_nodes, yaml__presentation_override_node__t);

/* Presentation details of an override.
 *
 * This object is used to build a yaml.PresentationOverride. See the document
 * of this object for more details.
 */
typedef struct yaml_presentation_override_t {
    /* List of nodes of the override. */
    qv_t(override_nodes) nodes;

    /* Current path from the override root point.
     *
     * Describe the path not from the document's root, but from the override's
     * root. Used to build the nodes.
     */
    sb_t path;
} yaml_presentation_override_t;

static yaml__presentation_override__t *nonnull t_presentation_override_to_iop(
    const yaml_presentation_override_t *nonnull pres,
    const yaml_data_t *nonnull override_data
)
{
    yaml__presentation_override__t *out;

    out = t_iop_new(yaml__presentation_override);
    out->nodes =
        IOP_TYPED_ARRAY_TAB(yaml__presentation_override_node, &pres->nodes);

    return out;
}

/* }}} */
/* {{{ Errors */

typedef enum yaml_error_t {
    YAML_ERR_BAD_KEY,
    YAML_ERR_BAD_STRING,
    YAML_ERR_MISSING_DATA,
    YAML_ERR_WRONG_DATA,
    YAML_ERR_WRONG_INDENT,
    YAML_ERR_WRONG_OBJECT,
    YAML_ERR_TAB_CHARACTER,
    YAML_ERR_INVALID_TAG,
    YAML_ERR_EXTRA_DATA,
    YAML_ERR_INVALID_INCLUDE,
    YAML_ERR_INVALID_OVERRIDE,
    YAML_ERR_INVALID_VAR,
    YAML_ERR_FORBIDDEN_VAR,
    YAML_ERR_INVALID_ALIAS,
    YAML_ERR_INVALID_ANCHOR,
    YAML_ERR_TOO_DEEP,
} yaml_error_t;

static int yaml_env_set_err_at(
    yaml_parse_t *nonnull env, const yaml_span_t *nonnull span,
    yaml_error_t type, const char *nonnull msg
)
{
    SB_1k(err);

    switch (type) {
    case YAML_ERR_BAD_KEY:
        sb_addf(&err, "invalid key, %s", msg);
        break;
    case YAML_ERR_BAD_STRING:
        sb_addf(&err, "expected string, %s", msg);
        break;
    case YAML_ERR_MISSING_DATA:
        sb_addf(&err, "missing data, %s", msg);
        break;
    case YAML_ERR_WRONG_DATA:
        sb_addf(&err, "wrong type of data, %s", msg);
        break;
    case YAML_ERR_WRONG_INDENT:
        sb_addf(&err, "wrong indentation, %s", msg);
        break;
    case YAML_ERR_WRONG_OBJECT:
        sb_addf(&err, "wrong object, %s", msg);
        break;
    case YAML_ERR_TAB_CHARACTER:
        sb_addf(&err, "tab character detected, %s", msg);
        break;
    case YAML_ERR_INVALID_TAG:
        sb_addf(&err, "invalid tag, %s", msg);
        break;
    case YAML_ERR_EXTRA_DATA:
        sb_addf(&err, "extra characters after data, %s", msg);
        break;
    case YAML_ERR_INVALID_INCLUDE:
        sb_addf(&err, "invalid include, %s", msg);
        break;
    case YAML_ERR_INVALID_OVERRIDE:
        sb_addf(&err, "cannot change types of data in override, %s", msg);
        break;
    case YAML_ERR_INVALID_VAR:
        sb_addf(&err, "invalid variable, %s", msg);
        break;
    case YAML_ERR_FORBIDDEN_VAR:
        sb_addf(&err, "use of variables is forbidden, %s", msg);
        break;
    case YAML_ERR_INVALID_ALIAS:
        sb_addf(&err, "invalid alias, %s", msg);
        break;
    case YAML_ERR_INVALID_ANCHOR:
        sb_addf(&err, "invalid anchor, %s", msg);
        break;
    case YAML_ERR_TOO_DEEP:
        sb_addf(&err, "too deep, %s", msg);
        break;
    }

    yaml_parse_pretty_print_err(span, LSTR_SB_V(&err), &env->err);

    return -1;
}

/* Set an error on the span from \p pos_start to the current position: for
 * a construct that can span several lines, the error shows where it
 * starts. */
static int yaml_env_set_err_from(
    yaml_parse_t *nonnull env, yaml_pos_t pos_start, yaml_error_t type,
    const char *nonnull msg
)
{
    yaml_span_t span;

    yaml_span_init(&span, env, pos_start, yaml_env_get_pos(env));
    return yaml_env_set_err_at(env, &span, type, msg);
}

static int yaml_env_set_err(
    yaml_parse_t *nonnull env, yaml_error_t type, const char *nonnull msg
)
{
    yaml_span_t span;
    yaml_pos_t start;
    yaml_pos_t end;

    /* build a span on the current position, to have a cursor on this
     * character in the pretty printed error message. */
    start = yaml_env_get_pos(env);
    end = start;
    end.col_nb++;
    end.s++;
    yaml_span_init(&span, env, start, end);

    return yaml_env_set_err_at(env, &span, type, msg);
}

/* }}} */
/* {{{ Presentation utils */

static yaml__presentation_node__t *nonnull
t_yaml_env_pres_get_current_node(yaml_env_presentation_t *nonnull pres)
{
    /* last_node should be set, otherwise this means we are at the very
     * beginning of the document, and we should parse presentation data
     * as prefix rather than inline. */
    assert(pres->last_node);
    if (!(*pres->last_node)) {
        *pres->last_node = t_iop_new(yaml__presentation_node);
    }
    return *pres->last_node;
}

/* Record that the scalar just parsed is quoted, so that the packer quotes
 * it again. */
static void t_yaml_env_pres_set_quoted(yaml_parse_t *nonnull env)
{
    if (env->flags & YAML_PARSE_GEN_PRES_DATA) {
        t_yaml_env_pres_get_current_node(env->pres)->quoted = true;
    }
}

static yaml__presentation_node__t *nonnull
t_yaml_env_pres_get_next_node(yaml_env_presentation_t *nonnull pres)
{
    if (!pres->next_node) {
        pres->next_node = t_iop_new(yaml__presentation_node);
    }

    return pres->next_node;
}

/* Get the text of a comment, from its '#' to the end of \p comment_ps. */
static lstr_t yaml_comment_ps_get_text(pstream_t comment_ps)
{
    __ps_skipc(&comment_ps, '#');
    if (ps_peekc(comment_ps) == ' ') {
        /* do not save leading space in the comment string. This space is
         * expected and desired, so:
         *  * this saves some space in the presentation data
         *  * this normalizes the space when repacking
         */
        __ps_skip(&comment_ps, 1);
    }

    /* XXX: do not left-trim: we want to keep the leading spaces so that
     * yaml code can be commented out, for example:
     * # a:
     * #   - 1
     * #   - 2
     */
    return lstr_rtrim(LSTR_PS_V(&comment_ps));
}

static void t_yaml_env_handle_comment_ps(
    yaml_parse_t *nonnull env, pstream_t comment_ps, bool prefix,
    qv_t(lstr) *nonnull prefix_comments
)
{
    lstr_t comment;

    if (!env->pres) {
        return;
    }

    comment_ps.s_end = env->ps.s;
    comment = yaml_comment_ps_get_text(comment_ps);

    /* Before the first node, after "---" for example, and after "...", no
     * node can take an inline comment: the comment is a prefix comment. */
    if (prefix || !env->pres->last_node) {
        if (prefix_comments->len == 0) {
            t_qv_init(prefix_comments, 1);
        }
        qv_append(prefix_comments, comment);
        logger_trace(&_G.logger, 2, "adding prefix comment `%pL`", &comment);
    } else {
        yaml__presentation_node__t *pnode;

        pnode = t_yaml_env_pres_get_current_node(env->pres);
        pnode->inline_comment = comment;
        logger_trace(&_G.logger, 2, "adding inline comment `%pL`", &comment);
    }
}

/* Add comments to the prefix comments of the next node, after the ones that
 * it already has. */
static void t_yaml_env_add_prefix_comments(
    yaml_parse_t *nonnull env, qv_t(lstr) *nonnull prefix_comments
)
{
    yaml__presentation_node__t *pnode;

    if (!env->pres || prefix_comments->len == 0) {
        return;
    }

    pnode = t_yaml_env_pres_get_next_node(env->pres);
    /* The comments that the node already has come first, in the order of
     * the document. */
    qv_splice(
        prefix_comments, 0, 0, pnode->prefix_comments.tab,
        pnode->prefix_comments.len
    );
    pnode->prefix_comments = IOP_TYPED_ARRAY_TAB(lstr, prefix_comments);
}

static void t_yaml_env_pres_set_flow_mode(yaml_parse_t *nonnull env)
{
    yaml__presentation_node__t *pnode;

    if (!env->pres) {
        return;
    }

    pnode = t_yaml_env_pres_get_current_node(env->pres);
    pnode->flow_mode = true;
    logger_trace(&_G.logger, 2, "set flow mode");
}

static void t_yaml_env_pres_add_empty_line(yaml_parse_t *nonnull env)
{
    yaml__presentation_node__t *pnode;

    if (!env->pres) {
        return;
    }

    pnode = t_yaml_env_pres_get_next_node(env->pres);
    pnode->empty_lines = MIN(pnode->empty_lines + 1, 2);
}

/* }}} */
/* {{{ Var bitmap utils */

/* Var bitmap is a bitmap indicating which '$' characters are variables.
 *
 * The rules are:
 *  * if len is 0, then it means all '$' are variables (ie, the bitmap is full
 *    1's).
 *  * otherwise, only set bits are variables. OOB accessing is allowed, it
 *    just means it is evaluated to 0.
 */

static void var_bitmap_set_bit(qv_t(u8) *nonnull bitmap, int pos)
{
    if (bitmap->len * 8 <= pos) {
        qv_growlen0(bitmap, pos / 8 + 1 - bitmap->len);
    }
    SET_BIT(bitmap->tab, pos);
}

static bool var_bitmap_test_bit(const qv_t(u8) *nonnull bitmap, int pos)
{
    if (bitmap->len == 0) {
        return true;
    }
    if (pos < bitmap->len * 8 && TST_BIT(bitmap->tab, pos)) {
        return true;
    }
    return false;
}

/* }}} */
/* {{{ Parsing utils */

static void log_new_data(const yaml_data_t *nonnull data)
{
    if (logger_is_traced(&_G.logger, 2)) {
        logger_trace_scope(&_G.logger, 2);
        logger_cont(
            "parsed %s from " YAML_POS_FMT " up to " YAML_POS_FMT,
            yaml_data_get_type(data, false), YAML_POS_ARG(data->span.start),
            YAML_POS_ARG(data->span.end)
        );
        if (data->type == YAML_DATA_SCALAR) {
            lstr_t span = yaml_span_to_lstr(&data->span);

            logger_cont(": %pL", &span);
        }
    }
}

static int t_yaml_env_ltrim(yaml_parse_t *env)
{
    pstream_t comment_ps = ps_init(NULL, 0);
    bool in_comment = false;
    bool in_new_line = yaml_env_get_column_nb(env) == 1;
    qv_t(lstr) prefix_comments;

    p_clear(&prefix_comments, 1);

    while (!ps_done(&env->ps)) {
        int c = ps_peekc(env->ps);

        if (c == '#') {
            if (!in_comment) {
                in_comment = true;
                comment_ps = env->ps;
            }
        } else if (c == '\n') {
            if (env->pos_newline == env->ps.s) {
                /* Two \n in a row, indicating an empty line. Save this
                 * is the presentation data. */
                t_yaml_env_pres_add_empty_line(env);
            }
            env->line_number++;
            env->pos_newline = env->ps.s + 1;
            in_comment = false;
            if (comment_ps.s != NULL) {
                t_yaml_env_handle_comment_ps(
                    env, comment_ps, in_new_line, &prefix_comments
                );
                comment_ps.s = NULL;
            }
            in_new_line = true;
        } else if (c == '\t') {
            return yaml_env_set_err(
                env, YAML_ERR_TAB_CHARACTER,
                "cannot use tab characters for indentation"
            );
        } else if (!isspace(c) && !in_comment) {
            break;
        }
        yaml_env_skipc(env);
    }

    if (comment_ps.s != NULL) {
        t_yaml_env_handle_comment_ps(
            env, comment_ps, in_new_line, &prefix_comments
        );
    }

    t_yaml_env_add_prefix_comments(env, &prefix_comments);

    return 0;
}

static bool ps_startswith_yaml_seq_prefix(const pstream_t *ps)
{
    if (!ps_has(ps, 2)) {
        return false;
    }

    return ps->s[0] == '-' && isspace(ps->s[1]);
}

/* A line break is "\n", or "\r\n" in a file with Windows line ends. */
static bool ps_startswith_yaml_line_break(pstream_t ps)
{
    return ps_peekc(ps) == '\n' || ps_startswithstr(&ps, "\r\n");
}

static int ps_skip_yaml_line_break(pstream_t *nonnull ps)
{
    if (!ps_startswith_yaml_line_break(*ps)) {
        return -1;
    }
    IGNORE(ps_skipc(ps, '\r'));
    __ps_skip(ps, 1);

    return 0;
}

/* ' ' and '\t' */
static ctype_desc_t const ctype_yaml_blanks_g = {{
    0x00000200,
    0x00000001,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* ' ' */
static ctype_desc_t const ctype_yaml_space_g = {{
    0x00000000,
    0x00000001,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* Skip the YAML blanks: spaces and tabs. */
static void ps_skip_yaml_blanks(pstream_t *nonnull ps)
{
    ps_skip_span(ps, &ctype_yaml_blanks_g);
}

/* Skip the spaces at the start of a line, and return the column after
 * them. */
static uint32_t ps_skip_yaml_indent(pstream_t *nonnull ps)
{
    return 1 + ps_skip_span(ps, &ctype_yaml_space_g);
}

/* r:48-57 r:65-90 r:97-122 s:'-_~<'
 * ie: 0-9a-zA-Z-_~<, the characters of a variable name, and of a key in
 * older versions
 */
static ctype_desc_t const ctype_yaml_name_chars = {{
    0x00000000,
    0x13ff2000,
    0x87fffffe,
    0x47fffffe,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* r:48-57 r:65-90 r:97-122 s:'-_~<./$+'
 * ie: the characters of a name, and '.', '/', '$' and '+', as in
 * "app.kubernetes.io/name", "$ref" or "application/vnd.api+json". The other
 * characters that standard YAML allows in a plain key are not supported.
 */
static ctype_desc_t const ctype_yaml_key_chars = {{
    0x00000000,
    0x13ffe810,
    0x87fffffe,
    0x47fffffe,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* "---" starts a document and "..." ends it. The caller checks that `ps`
 * is at the start of a line. */
static bool ps_startswith_yaml_document_marker(pstream_t ps)
{
    if (!ps_startswithstr(&ps, "---") && !ps_startswithstr(&ps, "...")) {
        return false;
    }

    return !ps_has(&ps, 4) || isspace(ps.s[3]);
}

/* Skip the document marker \p marker, "---" or "...", if the stream is at
 * it. Set \p span to the marker when it is skipped.
 *
 * \return true if the marker is skipped.
 */
static bool yaml_env_skip_document_marker(
    yaml_parse_t *nonnull env, const char *nonnull marker,
    yaml_span_t *nonnull span
)
{
    yaml_pos_t start = yaml_env_get_pos(env);

    if (yaml_env_get_column_nb(env) != 1 ||
        !ps_startswith_yaml_document_marker(env->ps) ||
        ps_skipstr(&env->ps, marker) < 0)
    {
        return false;
    }
    yaml_span_init(span, env, start, yaml_env_get_pos(env));

    return true;
}

/* Find the first document marker line after the current position.
 *
 * \return the start of that line, or the end of the stream.
 */
static const char *nonnull
yaml_env_find_document_end(const yaml_parse_t *nonnull env)
{
    pstream_t ps = env->ps;

    /* The stream is past the first column of the current line: that line
     * is not a marker line. */
    if (ps.s != env->pos_newline && ps_skip_afterchr(&ps, '\n') < 0) {
        return ps.s_end;
    }
    while (!ps_done(&ps)) {
        if (ps_startswith_yaml_document_marker(ps)) {
            return ps.s;
        }
        if (ps_skip_afterchr(&ps, '\n') < 0) {
            break;
        }
    }

    return ps.s_end;
}

static bool ps_startswith_yaml_quote(pstream_t ps)
{
    return ps_peekc(ps) == '"' || ps_peekc(ps) == '\'';
}

/* Skip a quoted string that ends on the same line. Return -1 if it does
 * not end on this line. */
static int ps_skip_yaml_quoted_string(pstream_t *nonnull ps)
{
    int quote;

    assert(ps_startswith_yaml_quote(*ps));
    quote = __ps_getc(ps);

    while (!ps_done(ps)) {
        int c = __ps_getc(ps);

        if (c == '\n') {
            return -1;
        }
        if (c == '\\' && quote == '"') {
            if (ps_done(ps) || ps_peekc(*ps) == '\n') {
                return -1;
            }
            __ps_skip(ps, 1);
        } else if (c == quote) {
            if (quote == '\'' && ps_peekc(*ps) == '\'') {
                __ps_skip(ps, 1);
                continue;
            }
            return 0;
        }
    }

    return -1;
}

/* Whether a stream starts with the ':' of a value after a key: ':' followed
 * by a white space, such as a space or a line break, or ':' at the end of
 * the stream. */
static bool ps_startswith_yaml_value_indicator(pstream_t ps)
{
    return ps_skipc(&ps, ':') >= 0 && (ps_done(&ps) || isspace(ps_peekc(ps)));
}

static bool yaml_key_is_valid(const lstr_t key);

static bool ps_startswith_yaml_key(pstream_t ps)
{
    if (ps_startswith_yaml_quote(ps)) {
        if (ps_skip_yaml_quoted_string(&ps) < 0) {
            return false;
        }
    } else {
        pstream_t ps_key = ps_get_span(&ps, &ctype_yaml_key_chars);
        pstream_t old_key = ps_key;

        if (ps_len(&ps_key) == 0) {
            return false;
        }
        /* Older versions read a key of name characters only, so "1.5: x"
         * was a string. If a longer key is not valid, keep that reading. */
        ps_skip_span(&old_key, &ctype_yaml_name_chars);
        if (!ps_done(&old_key) && !yaml_key_is_valid(LSTR_PS_V(&ps_key))) {
            return false;
        }
    }

    return ps_startswith_yaml_value_indicator(ps);
}

/* Report the key that starts an object if older versions read the key and
 * its value as one plain string: a single-quoted key, or a plain key that
 * does not start with name characters followed by ':'. A double-quoted key,
 * a later key of a block object and a key in a flow object were errors.
 *
 * Older versions also refused an object with more keys after this one,
 * such as "'a': 1" then "b: 2". The parser still reports its first key:
 * no document that loaded before holds such an object. */
static void yaml_env_report_key_change(yaml_parse_t *nonnull env)
{
    pstream_t ps = env->ps;
    yaml_pos_t start = yaml_env_get_pos(env);
    yaml_pos_t end;
    yaml_span_t span;
    const char *msg;

    if (ps_peekc(ps) == '\'') {
        if (ps_skip_yaml_quoted_string(&ps) < 0) {
            return;
        }
        msg = "a single-quoted key starts a key-value pair; before, the key "
              "and its value were one string";
    } else if (ps_peekc(ps) == '"') {
        return;
    } else {
        pstream_t old = ps;

        if (ps_skip_span(&old, &ctype_yaml_name_chars) > 0 &&
            ps_skipc(&old, ':') >= 0 && (ps_done(&old) || isspace(old.s[0])))
        {
            return;
        }
        ps_skip_span(&ps, &ctype_yaml_key_chars);
        msg = "a key with '.', '/', '$' or '+' starts a key-value pair; "
              "before, the key and its value were one string";
    }
    end = (yaml_pos_t){
        .line_nb = start.line_nb,
        .col_nb = start.col_nb + (ps.s - start.s),
        .s = ps.s,
    };
    yaml_span_init(&span, env, start, end);
    yaml_span_report_change(&span, msg);
}

/* }}} */
/* {{{ Depth */

/* The parser and the packer recurse once per level, so a deep document
 * would overflow their stack. The packer also writes 2 spaces per level for
 * each node that an alias copies: the bound of the aliases keeps the output
 * small only with a bounded depth. */
#define YAML_MAX_DEPTH 100

static const char *nonnull t_yaml_too_deep_msg(void)
{
    return t_fmt(
        "the document nests more than %'d collections", YAML_MAX_DEPTH
    );
}

/* Enter a collection: a sequence or an object. The caller decrements the
 * depth when the collection ends. */
static int yaml_env_enter_collection(yaml_parse_t *nonnull env)
{
    if (env->depth >= YAML_MAX_DEPTH) {
        t_scope;

        return yaml_env_set_err(
            env, YAML_ERR_TOO_DEEP, t_yaml_too_deep_msg()
        );
    }
    env->depth++;

    return 0;
}

/* Get the depth of \p data: the number of collections on its deepest path,
 * 0 for a scalar. */
static int yaml_data_get_depth(const yaml_data_t *nonnull data)
{
    int depth = 0;

    switch (data->type) {
    case YAML_DATA_SCALAR:
        return 0;
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            int elem_depth = yaml_data_get_depth(elem);

            depth = MAX(depth, elem_depth);
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            int elem_depth = yaml_data_get_depth(&kd->data);

            depth = MAX(depth, elem_depth);
        }
        break;
    }

    return depth + 1;
}

/* }}} */
/* {{{ Variables */

static void
yaml_env_add_vars(yaml_parse_t *nonnull env, const qh_t(lstr) *nonnull vars)
{
    qh_for_each_key_p(lstr, name, vars) {
        if (qh_add(lstr, &env->unbounded_vars, name) < 0) {
            logger_trace(
                &_G.logger, 2, "add new occurrence of variable `%pL`", name
            );
        } else {
            logger_trace(&_G.logger, 2, "add new variable `%pL`", name);
        }
    }
}

/* Parse a variable name, following a '$(' pattern.
 *
 * Must be [a-zA-Z][a-ZA-Z0-9-_~]+ up to the ')'.
 */
static lstr_t ps_parse_variable_name(pstream_t *nonnull ps)
{
    pstream_t name;

    name = ps_get_span(ps, &ctype_yaml_name_chars);
    if (ps_len(&name) <= 0 || !isalpha(name.s[0])) {
        return LSTR_NULL_V;
    }
    if (ps_skipc(ps, ')') < 0) {
        return LSTR_NULL_V;
    }

    return LSTR_PS_V(&name);
}

/* Detect use of $foo in a quoted string, and add those variables in the
 * env */
static int t_yaml_env_add_variables(
    yaml_parse_t *nonnull env, yaml_data_t *nonnull data, bool in_string,
    qv_t(u8) *nullable var_bitmap
)
{
    pstream_t ps;
    qh_t(lstr) variables_found;
    bool whole = false;
    bool starts_with_dollar;
    int var_pos = 0;

    assert(
        data->type == YAML_DATA_SCALAR &&
        data->scalar.type == YAML_SCALAR_STRING
    );

    t_qh_init(lstr, &variables_found, 0);

    ps = ps_initlstr(&data->scalar.s);
    starts_with_dollar = ps_peekc(ps) == '$';
    for (;;) {
        lstr_t name;

        if (ps_skip_afterchr(&ps, '$') < 0) {
            break;
        }
        if (ps_peekc(ps) != '(') {
            continue;
        }
        ps_skip(&ps, 1);

        var_pos += 1;
        if (var_bitmap && !var_bitmap_test_bit(var_bitmap, var_pos - 1)) {
            continue;
        }

        name = ps_parse_variable_name(&ps);
        if (!name.s) {
            /* TODO: Ideally, the span should point to the '$' starting the
             * variable. This isn't easy to do so however, in the case of a
             * quoted string. */
            return yaml_env_set_err_at(
                env, &data->span, YAML_ERR_INVALID_VAR,
                "the string contains a variable with an invalid name"
            );
        }

        if (name.s) {
            if (ps_done(&ps) && starts_with_dollar &&
                qh_len(lstr, &variables_found) == 0)
            {
                /* The whole string is this variable */
                whole = true;
            }
            qh_add(lstr, &variables_found, &name);
        }
    }

    if (qh_len(lstr, &variables_found) > 0) {
        yaml_variable_t *var;

        if (env->flags & YAML_PARSE_FORBID_VARIABLES) {
            return yaml_env_set_err_at(
                env, &data->span, YAML_ERR_FORBIDDEN_VAR,
                "cannot use variables in this context"
            );
        }

        yaml_env_add_vars(env, &variables_found);

        var = t_new(yaml_variable_t, 1);
        var->in_string = in_string || !whole;
        if (var_bitmap) {
            var->var_bitmap = *var_bitmap;
        }
        var->var_names = variables_found;
        data->variable = var;

        if (env->flags & YAML_PARSE_GEN_PRES_DATA) {
            yaml__presentation_node__t *node;

            node = t_yaml_env_pres_get_current_node(env->pres);
            node->tpl = t_iop_new(yaml__presentation_template);
            node->tpl->original_value = data->scalar.s;
            if (var_bitmap) {
                node->tpl->variables_bitmap =
                    IOP_TYPED_ARRAY_TAB(u8, var_bitmap);
            }
        }
    }

    return 0;
}

static int count_escaped_vars(const lstr_t value)
{
    pstream_t ps = ps_initlstr(&value);
    int cnt = 0;

    while (ps_skip_afterchr(&ps, '$') >= 0) {
        if (ps_peekc(ps) == '(') {
            cnt++;
        }
    }

    return cnt;
}

/* Replace occurrences of $name with `value` in `data`.
 *
 * If var_bitmap is non-NULL, it is used to detect which '$' characters
 * are used for variables.
 * After the substitution, the var_bitmap is replaced by an updated one
 * (without the variables that were replaced).
 */
static lstr_t t_tpl_set_variable(
    const lstr_t tpl_string, const lstr_t name, const lstr_t value,
    qv_t(u8) *nonnull var_bitmap
)
{
    SB_1k(buf);
    pstream_t ps;
    pstream_t sub;
    qv_t(u8) *new_bitmap = NULL;
    int bitmap_pos = 0;
    int new_bitmap_pos = 0;
    int nb_raw_dollars;

    /* If the string to insert contains '$(' patterns, we need to properly
     * consider them to generate the right bitmap. */
    nb_raw_dollars = count_escaped_vars(value);

    ps = ps_initlstr(&tpl_string);
    if (var_bitmap->len > 0 || nb_raw_dollars > 0) {
        new_bitmap = t_qv_new(u8, 0);
    }

    for (;;) {
        pstream_t cpy;
        lstr_t var_name;

        /* copy up to next '$' */
        if (ps_get_ps_chr(&ps, '$', &sub) < 0) {
            /* no next '$', copy everything and stop */
            sb_add_ps(&buf, ps);
            break;
        }
        sb_add_ps(&buf, sub);
        if (!ps_has(&ps, 2) || ps.s[1] != '(') {
            ps_skip(&ps, 1);
            sb_addc(&buf, '$');
            continue;
        }

        if (!var_bitmap_test_bit(var_bitmap, bitmap_pos)) {
            bitmap_pos += 1;
            new_bitmap_pos += 1;
            /* add '$' and continue to get to next '$' char */
            sb_addc(&buf, ps_getc(&ps));
            continue;
        }

        bitmap_pos += 1;
        cpy = ps;
        ps_skip(&cpy, 2);
        var_name = ps_parse_variable_name(&cpy);
        if (lstr_equal(var_name, name)) {
            sb_add_lstr(&buf, value);
            new_bitmap_pos += nb_raw_dollars;
        } else {
            pstream_t var_string;

            if (expect(ps_get_ps_upto(&ps, cpy.b, &var_string) >= 0)) {
                sb_add_ps(&buf, var_string);
            }
            if (new_bitmap) {
                var_bitmap_set_bit(new_bitmap, new_bitmap_pos);
                new_bitmap_pos += 1;
            }
        }
        ps = cpy;
    }

    logger_trace(
        &_G.logger, 2,
        "apply replacement $(%pL)=%pL, data value "
        "changed from `%pL` to `%pL`",
        &name, &value, &tpl_string, &buf
    );
    if (new_bitmap) {
        *var_bitmap = *new_bitmap;
    }

    /* The copies of an alias can call this function many times: keep only
     * the result on the t_stack, not a buffer of 1 KiB. */
    return t_lstr_dup(LSTR_SB_V(&buf));
}

qvector_t(var_binding, yaml__presentation_variable_binding__t);

static void add_var_binding(
    lstr_t var_name, const lstr_t value, qv_t(var_binding) *nonnull bindings
)
{
    yaml__presentation_variable_binding__t *binding = qv_growlen(bindings, 1);

    iop_init(yaml__presentation_variable_binding, binding);
    binding->var_name = var_name;
    binding->value = value;
}

qm_kvec_t(str_value, lstr_t, lstr_t, qhash_lstr_hash, qhash_lstr_equal);

static void yaml_data_add_size(
    const yaml_data_t *nonnull data, int64_t *nonnull nb_nodes,
    int64_t *nonnull nb_bytes
);
static int t_yaml_env_check_alias_size(
    yaml_parse_t *nonnull env, const yaml_span_t *nonnull span
);

static void
t_yaml_data_dup_ast(const yaml_data_t *nonnull src, yaml_data_t *nonnull dst);
static void t_yaml_variable_dup(
    const yaml_variable_t *nonnull src, yaml_variable_t *nonnull dst,
    bool in_alias
);

/* Whether \p span is in the file \p file, or in a file that it includes. */
static bool yaml_span_is_in_file(
    const yaml_span_t *nonnull span, const yaml_parse_t *nonnull file
)
{
    for (const yaml_parse_t *env = span->env; env;
         env = env->included ? env->included->parent : NULL)
    {
        if (env == file) {
            return true;
        }
    }

    return false;
}

/* Replace the variables of \p data, which \p depth collections hold, with
 * the values of \p vars. \p value_depths has the depth of each value. Only
 * the nodes of \p subfile, the included file, and of the files that it
 * includes have variables to replace. */
static int t_yaml_scalar_replace_variables(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    yaml_data_t *nonnull data, const yaml_obj_t *nonnull vars,
    const int *nonnull value_depths, qm_t(str_value) *nonnull string_values,
    int depth
)
{
    /* The uses of a variable share its value, so the walk can meet a value
     * of \p vars again at another use. Its variables belong to the scope
     * of the including file, even if the value is an include: an outer
     * include binds them. */
    if (!data->variable || !yaml_span_is_in_file(&data->span, subfile)) {
        return 0;
    }

    tab_for_each_ptr(pair, &vars->fields) {
        if (qh_del_key(lstr, &data->variable->var_names, &pair->key) < 0) {
            continue;
        }
        if (data->variable->in_string) {
            lstr_t string_value;
            uint32_t pos;

            if (pair->data.variable) {
                yaml_env_set_err_at(
                    env, &pair->data.span, YAML_ERR_INVALID_VAR,
                    "a variable used in templated strings cannot reference "
                    "other variables"
                );
                return -1;
            }

            pos = qm_reserve(str_value, string_values, &pair->key, 0);
            if (pos & QHASH_COLLISION) {
                pos &= ~QHASH_COLLISION;
                string_value = string_values->values[pos];
            } else {
                if (pair->data.type != YAML_DATA_SCALAR) {
                    yaml_env_set_err_at(
                        env, &pair->data.span, YAML_ERR_WRONG_DATA,
                        "this variable can only be set with a scalar"
                    );
                    return -1;
                }

                if (pair->data.scalar.type == YAML_SCALAR_STRING) {
                    string_value = pair->data.scalar.s;
                } else {
                    string_value = pair->data.scalar.text;
                }
                string_values->values[pos] = string_value;
            }

            assert(data->scalar.type == YAML_SCALAR_STRING);
            data->scalar.s = t_tpl_set_variable(
                data->scalar.s, pair->key, string_value,
                &data->variable->var_bitmap
            );
            if (data->variable->in_alias) {
                /* each copy of an alias builds its own string */
                env->nb_alias_bytes += data->scalar.s.len;
                RETHROW(t_yaml_env_check_alias_size(env, &pair->data.span));
            }
            if (qh_len(lstr, &data->variable->var_names) == 0) {
                data->variable = NULL;
                return 0;
            }
        } else {
            bool in_alias = data->variable->in_alias;

            /* the value nests its collections at the depth of the use */
            if (depth + value_depths[pair - vars->fields.tab] >
                YAML_MAX_DEPTH)
            {
                return yaml_env_set_err_at(
                    env, &pair->data.span, YAML_ERR_TOO_DEEP,
                    t_yaml_too_deep_msg()
                );
            }
            if (in_alias) {
                /* Each copy of an alias gets its own copy of the value, with
                 * the variables of the value: the bounds then count the
                 * values that an outer include binds to them. */
                t_yaml_data_dup_ast(&pair->data, data);
                yaml_data_add_size(
                    &pair->data, &env->nb_alias_nodes, &env->nb_alias_bytes
                );
                RETHROW(t_yaml_env_check_alias_size(env, &pair->data.span));
            } else {
                *data = pair->data;
                if (data->variable) {
                    /* An outer include binds the variables of the scalar
                     * at each use: each use takes its own set of names. */
                    data->variable = t_new(yaml_variable_t, 1);
                    t_yaml_variable_dup(
                        pair->data.variable, data->variable, false
                    );
                }
            }
            return 0;
        }
    }

    return 0;
}

static int t_yaml_data_replace_variables(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    yaml_data_t *nonnull data, const yaml_obj_t *nonnull vars,
    const int *nonnull value_depths, qm_t(str_value) *nonnull string_values,
    int depth
)
{
    /* The uses of a variable share its value. An outer include replaces a
     * variable of that value once, at the use that the walk meets first,
     * and checks its depth there: check the depth of each collection that
     * the walk meets, for the deeper uses. */
    if (data->type != YAML_DATA_SCALAR && depth >= YAML_MAX_DEPTH) {
        return yaml_env_set_err_at(
            env, &data->span, YAML_ERR_TOO_DEEP, t_yaml_too_deep_msg()
        );
    }

    switch (data->type) {
    case YAML_DATA_SCALAR:
        RETHROW(t_yaml_scalar_replace_variables(
            env, subfile, data, vars, value_depths, string_values, depth
        ));
        break;
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            RETHROW(t_yaml_data_replace_variables(
                env, subfile, elem, vars, value_depths, string_values,
                depth + 1
            ));
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            RETHROW(t_yaml_data_replace_variables(
                env, subfile, &kd->data, vars, value_depths, string_values,
                depth + 1
            ));
        }
        break;
    }

    return 0;
}

static int t_yaml_env_replace_variables(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    const yaml_obj_t *nonnull override, qh_t(lstr) *nonnull vars_set,
    yaml_data_t *nonnull data, qv_t(var_binding) *nullable bindings
)
{
    qm_t(str_value) string_values;
    int *value_depths = t_new_raw(int, override->fields.len);

    tab_for_each_ptr(pair, &override->fields) {
        if (qh_del_key(lstr, vars_set, &pair->key) < 0) {
            yaml_env_set_err_at(
                env, &pair->key_span, YAML_ERR_BAD_KEY, "unknown variable"
            );
            return -1;
        }
        value_depths[pair - override->fields.tab] =
            yaml_data_get_depth(&pair->data);
    }

    /* the included data starts at the depth of the include */
    t_qm_init(str_value, &string_values, override->fields.len);
    RETHROW(t_yaml_data_replace_variables(
        env, subfile, data, override, value_depths, &string_values, env->depth
    ));

    if (bindings) {
        tab_for_each_ptr(pair, &override->fields) {
            lstr_t string_value = LSTR_NULL_V;
            int pos;

            pos = qm_find(str_value, &string_values, &pair->key);
            if (pos >= 0) {
                string_value = string_values.values[pos];
            }
            add_var_binding(pair->key, string_value, bindings);
        }
    }

    return 0;
}

/* }}} */

static int t_yaml_env_parse_data(
    yaml_parse_t *env, const uint32_t min_indent, yaml_data_t *out
);

/* {{{ Tag */

typedef enum yaml_tag_type_t {
    YAML_TAG_TYPE_NONE,
    YAML_TAG_TYPE_INCLUDE,
    YAML_TAG_TYPE_INCLUDERAW,
} yaml_tag_type_t;

static yaml_tag_type_t get_tag_type(const lstr_t tag)
{
    if (lstr_startswith(tag, LSTR("include:"))) {
        return YAML_TAG_TYPE_INCLUDE;
    } else if (lstr_startswith(tag, LSTR("includeraw:"))) {
        return YAML_TAG_TYPE_INCLUDERAW;
    } else {
        return YAML_TAG_TYPE_NONE;
    }
}

static int
t_handle_binary_tag(yaml_parse_t *nonnull env, yaml_data_t *nonnull data)
{
    if (data->type != YAML_DATA_SCALAR ||
        data->scalar.type != YAML_SCALAR_STRING)
    {
        return yaml_env_set_err_at(
            env, &data->span, YAML_ERR_WRONG_DATA,
            "binary tag can only be used on strings"
        );
    } else {
        sb_t sb;
        /* TODO: factorize this with iop-json, iop-xml, etc */
        int blen = DIV_ROUND_UP(data->scalar.s.len * 3, 4);
        char *buf = t_new_raw(char, blen + 1);

        sb_init_full(&sb, buf, 0, blen + 1, &mem_pool_static);
        if (sb_add_lstr_unb64(&sb, data->scalar.s) < 0) {
            return yaml_env_set_err_at(
                env, &data->span, YAML_ERR_WRONG_DATA,
                "binary data must be base64 encoded"
            );
        }
        data->scalar.s = LSTR_DATA_V(buf, sb.len);
        data->scalar.type = YAML_SCALAR_BYTES;
        data->tag = LSTR_NULL_V;
    }

    return 0;
}

/* Apply the tag of a data, once the data is parsed. Applying it again
 * changes nothing. */
static int
t_yaml_env_apply_tag(yaml_parse_t *nonnull env, yaml_data_t *nonnull data)
{
    data->span.start = data->tag_span->start;
    if (lstr_equal(data->tag, LSTR("bin"))) {
        RETHROW(t_handle_binary_tag(env, data));
    }
    /* The text of a tagged scalar starts at its tag: a template that uses
     * it as the value of a variable keeps the tag, as older versions did.
     * The IOP unpacker refuses a tag on a scalar of a field.
     * The span of an empty value ends at the next data, after the comments
     * and the empty lines that follow it: the text of an empty value is its
     * tag alone.
     * If an anchor comes before or after the tag, the parser applies the
     * tag twice. A text that starts at the tag is already set. */
    if (data->type == YAML_DATA_SCALAR &&
        data->scalar.type != YAML_SCALAR_STRING &&
        data->scalar.text.s != data->tag_span->start.s)
    {
        if (data->scalar.type == YAML_SCALAR_NULL && !data->scalar.text.len) {
            data->scalar.text = yaml_span_to_lstr(data->tag_span);
        } else {
            data->scalar.text = lstr_rtrim(yaml_span_to_lstr(&data->span));
        }
    }

    return 0;
}

static int t_yaml_env_parse_tag(
    yaml_parse_t *nonnull env, const uint32_t min_indent,
    yaml_data_t *nonnull out, yaml_tag_type_t *nonnull type
)
{
    /* r:32-127 -s:'[]{}, ' */
    static const ctype_desc_t ctype_tag = {{
        0x00000000,
        0xffffeffe,
        0xd7ffffff,
        0xd7ffffff,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    yaml_pos_t tag_pos_start = yaml_env_get_pos(env);
    pstream_t tag;
    bool is_std_tag;

    if (out->tag.s) {
        return yaml_env_set_err(
            env, YAML_ERR_WRONG_OBJECT, "two tags have been declared"
        );
    }

    assert(ps_peekc(env->ps) == '!');
    yaml_env_skipc(env);

    /* "!!" starts a tag of standard YAML */
    is_std_tag =
        ps_has(&env->ps, 2) && env->ps.s[0] == '!' && isalpha(env->ps.s[1]);
    if (!is_std_tag && !isalpha(ps_peekc(env->ps))) {
        return yaml_env_set_err(
            env, YAML_ERR_INVALID_TAG, "must start with a letter"
        );
    }

    tag = ps_get_span(&env->ps, &ctype_tag);
    if (is_std_tag && !lstr_equal(LSTR_PS_V(&tag), LSTR("!binary"))) {
        yaml_span_t span;

        yaml_span_init(&span, env, tag_pos_start, yaml_env_get_pos(env));
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_INVALID_TAG,
            "only the !!binary tag of standard YAML is supported"
        );
    }
    if (!isspace(ps_peekc(env->ps)) && !ps_done(&env->ps)) {
        return yaml_env_set_err(
            env, YAML_ERR_INVALID_TAG, "wrong character in tag"
        );
    }

    *type = get_tag_type(LSTR_PS_V(&tag));

    yaml_env_start_data_with_pos(
        env, YAML_DATA_SCALAR, tag_pos_start, true, out
    );
    /* "!!binary" is the "!bin" tag of IOP YAML */
    out->tag = is_std_tag ? LSTR("bin") : LSTR_PS_V(&tag);
    yaml_env_end_data(env, out);
    out->tag_span = t_new(yaml_span_t, 1);
    *out->tag_span = out->span;

    RETHROW(t_yaml_env_parse_data(env, min_indent, out));

    return t_yaml_env_apply_tag(env, out);
}

static bool
has_inclusion_loop(const yaml_parse_t *nonnull env, const lstr_t newfile)
{
    do {
        if (lstr_equal(env->fullpath, newfile)) {
            return true;
        }
        env = env->included ? env->included->parent : NULL;
    } while (env);

    return false;
}

static int t_yaml_env_do_include(
    yaml_parse_t *nonnull env, bool raw, lstr_t path,
    yaml_data_t *nonnull data, qh_t(lstr) *nonnull unbounded_vars
)
{
    yaml_parse_t *subfile = NULL;
    char dirpath[PATH_MAX];
    SB_1k(err);

    RETHROW(t_yaml_env_ltrim(env));

    path_dirname(dirpath, PATH_MAX, env->fullpath.s ?: "");

    if (raw) {
        logger_trace(&_G.logger, 2, "copying raw subfile %pL", &path);
    } else {
        logger_trace(&_G.logger, 2, "parsing subfile %pL", &path);
    }

    subfile = t_yaml_parse_new(
        YAML_PARSE_GEN_PRES_DATA | YAML_PARSE_ALLOW_UNBOUND_VARIABLES
    );
    subfile->rootdirpath = env->rootdirpath;
    subfile->changes = env->changes;
    if (t_yaml_parse_attach_file(
            subfile, t_fmt("%pL", &path), dirpath, &err
        ) < 0)
    {
        goto err;
    }
    if (has_inclusion_loop(env, subfile->fullpath)) {
        sb_sets(&err, "inclusion loop detected");
        goto err;
    }

    subfile->included = t_new(yaml_included_file_t, 1);
    subfile->included->parent = env;
    subfile->included->data = *data;
    qv_append(&env->subfiles, subfile);

    if (raw) {
        yaml_data_set_bytes(data, subfile->file_contents);
        /* As the include is raw, we do not want the span to point to the
         * content of the include, as it may be binary. So use the span
         * of the "!include" node.
         */
        data->span = subfile->included->data.span;
    } else {
        /* the aliases and the collections of the included files count in
         * the bounds of the document */
        subfile->depth = env->depth;
        subfile->nb_alias_nodes = env->nb_alias_nodes;
        subfile->nb_alias_bytes = env->nb_alias_bytes;
        if (t_yaml_parse(subfile, data, &err) < 0) {
            /* no call to yaml_env_set_err, because the generated error
             * message will already have all the including details. */
            env->err = subfile->err;
            return -1;
        }
        env->nb_alias_nodes = subfile->nb_alias_nodes;
        env->nb_alias_bytes = subfile->nb_alias_bytes;
    }

    *unbounded_vars = subfile->unbounded_vars;

    if (env->pres) {
        yaml__presentation_include__t *inc;

        inc = t_iop_new(yaml__presentation_include);

        if (subfile->included->data.type != YAML_DATA_SCALAR ||
            subfile->included->data.scalar.type != YAML_SCALAR_NULL ||
            subfile->included->data.presentation != NULL)
        {
            /* Only do this if the included data is not a raw null scalar, to
             * avoid filling the presentation with clutter. */
            t_yaml_data_get_presentation(
                &subfile->included->data, &inc->include_presentation
            );
        }

        inc->path = path;
        inc->raw = raw;
        t_yaml_data_get_presentation(data, &inc->document_presentation);

        /* XXX: create a new presentation node for data, that indicates it
         * is included. We should not modify the existing presentation node
         * (if it exists), as it indicates the presentation of the data
         * in the subfile, and was saved in "inc->presentation". */
        data->presentation = t_iop_new(yaml__presentation_node);
        data->presentation->included = inc;
    }

    return 0;

err:
    yaml_env_set_err_at(
        env, &data->span, YAML_ERR_INVALID_INCLUDE, t_fmt("%pL", &err)
    );
    return -1;
}

static int t_yaml_env_handle_override(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    yaml_data_t *nonnull override, qh_t(lstr) *nonnull vars,
    yaml__presentation_include__t *nullable pres, yaml_data_t *nonnull out
);

static int t_yaml_env_handle_include(
    yaml_parse_t *nonnull env, const uint32_t min_indent, bool raw,
    yaml_data_t *nonnull data
)
{
    yaml__presentation_include__t *pres;
    const yaml_parse_t *subfile;
    qh_t(lstr) vars;
    pstream_t path = ps_initlstr(&data->tag);
    yaml_data_t override = *data;

    if (raw) {
        ps_skip(&path, strlen("includeraw:"));
    } else {
        ps_skip(&path, strlen("include:"));
    }

    /* Parse and retrieve the included AST, and get the associated variables.
     */
    RETHROW(t_yaml_env_do_include(env, raw, LSTR_PS_V(&path), data, &vars));
    pres = data->presentation ? data->presentation->included : NULL;
    /* t_yaml_env_do_include() adds the included file last */
    subfile = *tab_last(&env->subfiles);

    /* Parse and apply override, including variable settings */
    RETHROW(
        t_yaml_env_handle_override(env, subfile, &override, &vars, pres, data)
    );

    /* Save remaining unbounded variables into the current document. */
    yaml_env_add_vars(env, &vars);

    return 0;
}

/* }}} */
/* {{{ Seq */

/** Get the presentation stored for the next node, and save in "last_node"
 * to ensure inline presentation data uses this node. */
static void yaml_env_pop_next_node(
    yaml_parse_t *nonnull env,
    yaml__presentation_node__t * nullable * nonnull node
)
{
    *node = env->pres->next_node;
    env->pres->next_node = NULL;
    env->pres->last_node = node;
}

static int t_yaml_env_parse_seq(
    yaml_parse_t *env, const uint32_t min_indent, yaml_data_t *out
)
{
    qv_t(yaml_data) datas;
    qv_t(yaml_pres_node) pres;
    yaml_pos_t pos_end;

    p_clear(&pos_end, 1);
    t_qv_init(&datas, 0);
    t_qv_init(&pres, 0);

    assert(ps_startswith_yaml_seq_prefix(&env->ps));
    yaml_env_start_data(env, YAML_DATA_SEQ, out);

    for (;;) {
        yaml__presentation_node__t *node = NULL;
        yaml_data_t *elem;
        uint32_t last_indent;

        RETHROW(t_yaml_env_ltrim(env));
        if (env->pres) {
            yaml_env_pop_next_node(env, &node);
        }

        /* skip '-' */
        yaml_env_skipc(env);

        elem = qv_growlen0(&datas, 1);
        RETHROW(t_yaml_env_parse_data(env, min_indent + 1, elem));

        pos_end = yaml_env_get_pos(env);
        RETHROW(t_yaml_env_ltrim(env));

        qv_append(&pres, node);

        if (ps_done(&env->ps)) {
            break;
        }

        last_indent = yaml_env_get_column_nb(env);
        if (last_indent < min_indent) {
            /* we go down on indent, so the seq is over */
            break;
        }
        if (last_indent > min_indent) {
            return yaml_env_set_err(
                env, YAML_ERR_WRONG_INDENT,
                "line not aligned with current sequence"
            );
        } else if (!ps_startswith_yaml_seq_prefix(&env->ps)) {
            /* tricky case where the next field has the same indentation as
             * the sequence */
            break;
        }
    }

    yaml_env_end_data(env, out);
    out->seq = t_new(yaml_seq_t, 1);
    out->seq->datas = datas;
    out->seq->pres_nodes = pres;

    return 0;
}

/* }}} */
/* {{{ Obj */

#define YAML_MERGE_KEY LSTR("<<")

/* A key starts with a letter, '_', '$', '/' or '.', or is the merge key
 * "<<". A key that starts with a digit stays refused, as in older
 * versions. */
static bool yaml_key_is_valid(const lstr_t key)
{
    int c = key.s[0];

    return isalpha(c) || c == '_' || c == '$' || c == '/' || c == '.' ||
           lstr_equal(key, YAML_MERGE_KEY);
}

static int yaml_parse_quoted_string(
    yaml_parse_t *nonnull env, const uint32_t min_indent, sb_t *nonnull buf,
    qv_t(u8) *nullable var_bitmap, bool *nullable has_escaped_dollars,
    const char *nullable *nonnull change
);
static int yaml_parse_single_quoted_string(
    yaml_parse_t *nonnull env, const uint32_t min_indent, sb_t *nonnull buf
);

/* Get the value of a quoted string, decoded in \p buf, from its opening
 * quote at \p start to the end of its closing quote at \p end.
 *
 * Without an escape sequence, a "''" or a line break, the value is the input
 * between the quotes: take it, as for a plain scalar, rather than a copy.
 */
static lstr_t t_yaml_get_quoted_value(
    const sb_t *nonnull buf, const char *nonnull start,
    const char *nonnull end
)
{
    lstr_t value = LSTR_SB_V(buf);
    lstr_t input = LSTR_PTR_V(start + 1, end - 1);

    return lstr_equal(value, input) ? input : t_lstr_dup(value);
}

/* A quoted key can hold any string, for example a name that a YAML 1.1
 * reader takes as a boolean when it is unquoted, such as "y". */
static int
t_yaml_env_parse_quoted_key(yaml_parse_t *nonnull env, lstr_t *nonnull key)
{
    int quote = ps_peekc(env->ps);
    yaml_pos_t pos_start = yaml_env_get_pos(env);
    pstream_t key_ps = env->ps;
    SB_1k(buf);

    /* As in standard YAML, a quoted key ends on its line. Check it before
     * reading the key, so that a missing closing quote does not take the
     * next lines. */
    if (ps_skip_yaml_quoted_string(&key_ps) < 0) {
        return yaml_env_set_err(
            env, YAML_ERR_BAD_KEY, "a quoted key must end on its line"
        );
    }
    if (quote == '"') {
        const char *change;

        /* a key takes no variables: "$(name)" is its text */
        RETHROW(yaml_parse_quoted_string(env, 0, &buf, NULL, NULL, &change));
    } else {
        RETHROW(yaml_parse_single_quoted_string(env, 0, &buf));
    }
    *key = t_yaml_get_quoted_value(&buf, pos_start.s, env->ps.s);

    return 0;
}

/* Parse a key.
 *
 * \param[out] is_merge_key  Set if the key is the merge key "<<". As in
 *                           standard YAML, a quoted "<<" is not the merge
 *                           key.
 */
static int t_yaml_env_parse_key(
    yaml_parse_t *nonnull env, lstr_t *nonnull key,
    yaml_span_t *nonnull key_span,
    yaml__presentation_node__t * nonnull * nullable node,
    bool *nonnull is_merge_key
)
{
    yaml_pos_t key_pos_start = yaml_env_get_pos(env);

    RETHROW(t_yaml_env_ltrim(env));
    if (env->pres && node) {
        yaml_env_pop_next_node(env, node);
    }

    *is_merge_key = false;
    if (ps_startswith_yaml_quote(env->ps)) {
        RETHROW(t_yaml_env_parse_quoted_key(env, key));
        yaml_span_init(key_span, env, key_pos_start, yaml_env_get_pos(env));
    } else {
        pstream_t ps_key = ps_get_span(&env->ps, &ctype_yaml_key_chars);

        yaml_span_init(key_span, env, key_pos_start, yaml_env_get_pos(env));
        *key = LSTR_PS_V(&ps_key);
        if (ps_len(&ps_key) == 0) {
            return yaml_env_set_err(
                env, YAML_ERR_BAD_KEY, "invalid character used"
            );
        } else if (unlikely(!yaml_key_is_valid(*key))) {
            return yaml_env_set_err_at(
                env, key_span, YAML_ERR_BAD_KEY,
                "quote this key: a plain key starts with a letter, '_', "
                "'$', '/' or '.'"
            );
        }
        *is_merge_key = lstr_equal(*key, YAML_MERGE_KEY);
    }
    if (ps_getc(&env->ps) != ':') {
        return yaml_env_set_err(env, YAML_ERR_BAD_KEY, "missing colon");
    }

    return 0;
}

static void t_add_merge_kd(
    yaml_key_data_t *nonnull kd, qv_t(yaml_key_data) *nonnull out_fields,
    qh_t(lstr) *nonnull keys_hash,
    yaml__presentation_merge_key_elem_key__t *nullable pres
)
{
    if (qh_add(lstr, keys_hash, &kd->key) < 0) {
        /* The field already exists, go through the existing ones to
         * find it, and copy over it */
        /* XXX: that's a deviation from the spec, which specifies the
         * key should be ignored here. However, this does not match up
         * with how our overrides works. */
        tab_for_each_ptr(existing_kd, out_fields) {
            if (lstr_equal(existing_kd->key, kd->key)) {
                if (pres) {
                    pres->original_data = t_iop_new(yaml__data);
                    t_yaml_data_to_iop(
                        &existing_kd->data, pres->original_data
                    );
                }
                *existing_kd = *kd;
                break;
            }
        }
    } else {
        qv_append(out_fields, *kd);
    }
}

qvector_t(elem_keys, yaml__presentation_merge_key_elem_key__t);
qvector_t(mk_elem, yaml__presentation_merge_key_elem__t);

static void t_add_merge_elem(
    const qv_t(yaml_key_data) *nonnull fields,
    qv_t(yaml_key_data) *nonnull out_fields, qh_t(lstr) *nonnull keys_hash,
    qv_t(mk_elem) *nullable pres
)
{
    yaml__presentation_merge_key_elem__t *elem_pres = NULL;
    qv_t(elem_keys) pres_keys;

    if (pres) {
        elem_pres = qv_growlen(pres, 1);
        iop_init(yaml__presentation_merge_key_elem, elem_pres);
        t_qv_init(&pres_keys, fields->len);
    }

    tab_for_each_ptr(kd, fields) {
        yaml__presentation_merge_key_elem_key__t *pres_key = NULL;

        if (pres) {
            pres_key = qv_growlen(&pres_keys, 1);
            iop_init(yaml__presentation_merge_key_elem_key, pres_key);
            pres_key->key = kd->key;
        }
        t_add_merge_kd(kd, out_fields, keys_hash, pres_key);
    }

    if (pres) {
        elem_pres->keys = IOP_TYPED_ARRAY_TAB(
            yaml__presentation_merge_key_elem_key, &pres_keys
        );
    }
}

static int t_add_merge_data(
    yaml_parse_t *nonnull env, const yaml_data_t *nonnull data,
    qv_t(yaml_key_data) *nonnull out_fields, qh_t(lstr) *nonnull keys_hash,
    qv_t(mk_elem) *nullable pres
)
{
    if (data->tag.s) {
        return yaml_env_set_err_at(
            env, data->tag_span, YAML_ERR_INVALID_TAG,
            "cannot use tags in a merge key"
        );
    }

    switch (data->type) {
    case YAML_DATA_SCALAR:
    case YAML_DATA_SEQ:
        return yaml_env_set_err_at(
            env, &data->span, YAML_ERR_WRONG_DATA,
            "value of merge key must be an object, or a list of objects"
        );
    case YAML_DATA_OBJ:
        t_add_merge_elem(&data->obj->fields, out_fields, keys_hash, pres);
        break;
    }

    return 0;
}

static int
t_handle_merge_key(yaml_parse_t *nonnull env, yaml_data_t *nonnull out)
{
    qv_t(yaml_key_data) fields;
    qh_t(lstr) keys_hash;
    qv_t(mk_elem) pres_elems;
    qv_t(mk_elem) *pres_elems_p = NULL;
    yaml__document_presentation__t *data_pres = NULL;
    const yaml_data_t *mk_data;

    t_qv_init(&fields, 0);
    t_qh_init(lstr, &keys_hash, 0);
    if (env->pres) {
        t_qv_init(&pres_elems, 0);
        pres_elems_p = &pres_elems;
        data_pres = t_iop_new(yaml__document_presentation);
        t_yaml_data_get_presentation(out, data_pres);
        if (out->presentation) {
            iop_init(yaml__presentation_node, out->presentation);
        }
    }

    assert(
        out->type == YAML_DATA_OBJ && out->obj->fields.len >= 1 &&
        lstr_equal(out->obj->fields.tab[0].key, YAML_MERGE_KEY)
    );
    mk_data = &out->obj->fields.tab[0].data;

    /* First, handle every element in merge key. */
    switch (mk_data->type) {
    case YAML_DATA_SEQ:
        tab_for_each_ptr(subdata, &mk_data->seq->datas) {
            RETHROW(t_add_merge_data(
                env, subdata, &fields, &keys_hash, pres_elems_p
            ));
        }
        break;

    case YAML_DATA_SCALAR:
    case YAML_DATA_OBJ:
        RETHROW(
            t_add_merge_data(env, mk_data, &fields, &keys_hash, pres_elems_p)
        );
        break;
    }

    /* Then, consider all the remaining fields as one big override. */
    out->obj->fields.tab++;
    out->obj->fields.len--;
    if (out->obj->fields.len > 0) {
        t_add_merge_elem(
            &out->obj->fields, &fields, &keys_hash, pres_elems_p
        );
    }

    if (env->pres) {
        yaml__presentation_node__t *pnode;
        yaml__presentation_merge_key__t *mk;

        mk = t_iop_new(yaml__presentation_merge_key);
        mk->elements = IOP_TYPED_ARRAY_TAB(
            yaml__presentation_merge_key_elem, &pres_elems
        );
        mk->has_only_merge_key = out->obj->fields.len == 0;
        mk->presentation = data_pres;

        pnode = t_yaml_env_pres_get_current_node(env->pres);
        pnode->merge_key = mk;
    }

    out->obj->fields = fields;

    return 0;
}

static int
yaml_env_parse_anchor_start(yaml_parse_t *nonnull env, lstr_t *nonnull name);
static void t_yaml_env_add_anchor(
    yaml_parse_t *nonnull env, lstr_t name, const yaml_data_t *nonnull data
);

static int t_yaml_env_parse_obj(
    yaml_parse_t *nonnull env, const uint32_t min_indent,
    yaml_data_t *nonnull out
)
{
    qv_t(yaml_key_data) fields;
    yaml_pos_t pos_end;
    qh_t(lstr) keys_hash;
    bool has_merge_key = false;

    p_clear(&pos_end, 1);
    t_qv_init(&fields, 0);
    t_qh_init(lstr, &keys_hash, 0);

    yaml_env_start_data(env, YAML_DATA_OBJ, out);

    for (;;) {
        lstr_t key;
        yaml_key_data_t *kd;
        uint32_t last_indent;
        yaml_span_t key_span;
        yaml__presentation_node__t *node = NULL;
        bool is_merge_key;
        lstr_t anchor = LSTR_NULL_V;

        RETHROW(
            t_yaml_env_parse_key(env, &key, &key_span, &node, &is_merge_key)
        );

        kd = qv_growlen0(&fields, 1);
        kd->key = key;
        kd->key_span = key_span;
        if (qh_add(lstr, &keys_hash, &kd->key) < 0) {
            return yaml_env_set_err_at(
                env, &key_span, YAML_ERR_BAD_KEY,
                "key is already declared in the object"
            );
        }
        if (unlikely(is_merge_key)) {
            if (fields.len > 1) {
                return yaml_env_set_err_at(
                    env, &key_span, YAML_ERR_BAD_KEY,
                    "merge key must be the first key in the object"
                );
            }
            has_merge_key = true;
        }

        /* XXX: This is a hack to handle the tricky case where a sequence
         * has the same indentation as the key:
         *  a:
         *  - 1
         *  - 2
         * This syntax is valid YAML, but breaks the otherwise valid contract
         * that a subdata always has a strictly greater indentation level than
         * its containing data. The sequence can have an anchor, as PyYAML
         * writes a shared list:
         *  a: &id001
         *  - 1
         */
        RETHROW(t_yaml_env_ltrim(env));
        if (ps_peekc(env->ps) == '&' &&
            yaml_env_get_column_nb(env) > min_indent)
        {
            RETHROW(yaml_env_parse_anchor_start(env, &anchor));
            env->anchored_data = &kd->data;
            RETHROW(t_yaml_env_ltrim(env));
        }

        if (ps_startswith_yaml_seq_prefix(&env->ps)) {
            RETHROW(t_yaml_env_parse_data(env, min_indent, &kd->data));
        } else {
            RETHROW(t_yaml_env_parse_data(env, min_indent + 1, &kd->data));
        }
        if (anchor.s) {
            env->anchored_data = NULL;
            t_yaml_env_add_anchor(env, anchor, &kd->data);
        }

        pos_end = yaml_env_get_pos(env);
        kd->key_presentation = node;
        RETHROW(t_yaml_env_ltrim(env));

        if (ps_done(&env->ps)) {
            break;
        }

        last_indent = yaml_env_get_column_nb(env);
        if (last_indent < min_indent) {
            /* we go down on indent, so the obj is over */
            break;
        }
        if (last_indent > min_indent) {
            return yaml_env_set_err(
                env, YAML_ERR_WRONG_INDENT,
                "line not aligned with current object"
            );
        }
    }

    yaml_env_end_data_with_pos(env, pos_end, out);
    out->obj = t_new(yaml_obj_t, 1);
    out->obj->fields = fields;

    if (unlikely(has_merge_key)) {
        RETHROW(t_handle_merge_key(env, out));
    }

    return 0;
}

/* }}} */
/* {{{ Scalar */

static void yaml_env_skip_newline(yaml_parse_t *nonnull env)
{
    assert(ps_startswith_yaml_line_break(env->ps));
    IGNORE(ps_skip_yaml_line_break(&env->ps));
    env->line_number++;
    env->pos_newline = env->ps.s;
}

/* Add the fold of the line breaks between two lines of a multi-line
 * string: a space, or a line break for each empty line. */
static void sb_add_line_fold(sb_t *nonnull buf, int nb_empty_lines)
{
    if (nb_empty_lines > 0) {
        sb_addnc(buf, nb_empty_lines, '\n');
    } else {
        sb_addc(buf, ' ');
    }
}

/* Skip the line break at the current position, the blanks that start the
 * next line, and the empty lines that follow.
 *
 * As in standard YAML, the next line must reach the column \p min_indent,
 * so that a quote that is not closed cannot take the next keys.
 *
 * \return the number of empty lines.
 */
static int yaml_env_skip_line_breaks(
    yaml_parse_t *nonnull env, const uint32_t min_indent
)
{
    int nb_line_breaks = 0;
    uint32_t indent;

    do {
        yaml_env_skip_newline(env);
        nb_line_breaks++;
        indent = ps_skip_yaml_indent(&env->ps);
        ps_skip_yaml_blanks(&env->ps);
    } while (ps_startswith_yaml_line_break(env->ps));
    /* At the end of the stream, the caller reports the missing quote. */
    if (indent < min_indent && !ps_done(&env->ps)) {
        return yaml_env_set_err(
            env, YAML_ERR_WRONG_INDENT,
            "close the quoted string before this line, or indent the line"
        );
    }

    /* The first line break ends the line, the next ones end empty lines. */
    return nb_line_breaks - 1;
}

/* End a line of a multi-line quoted string.
 *
 * Add the chunk of the line that starts at `start`: its trailing blanks,
 * and the '\r' of a "\r\n" line break, are not part of the string. Then
 * fold the line breaks that follow, and move `start` to the next line.
 *
 * As in standard YAML, a single line break gives a space, and each empty
 * line gives a line break. The leading blanks of the next line are not
 * part of the string.
 */
static int yaml_env_end_quoted_line(
    yaml_parse_t *nonnull env, const uint32_t min_indent, sb_t *nonnull buf,
    pstream_t *nonnull start
)
{
    pstream_t chunk = ps_initptr(start->s, env->ps.s);

    IGNORE(ps_shrinkc(&chunk, '\r'));
    while (!ps_done(&chunk) &&
           (chunk.s_end[-1] == ' ' || chunk.s_end[-1] == '\t'))
    {
        chunk.s_end--;
    }
    sb_add_ps(buf, chunk);
    sb_add_line_fold(
        buf, RETHROW(yaml_env_skip_line_breaks(env, min_indent))
    );
    *start = env->ps;

    return 0;
}

static pstream_t
yaml_env_get_scalar_ps(yaml_parse_t *nonnull env, bool in_flow)
{
    /* '\n' and '#' */
    static const ctype_desc_t ctype_scalarend = {{
        0x00000400,
        0x00000008,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    /* '\n', '#', '{, '[', '}', ']' or ',' */
    static const ctype_desc_t ctype_scalarflowend = {{
        0x00000400,
        0x00001008,
        0x28000000,
        0x28000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    const ctype_desc_t *end_chars;
    pstream_t scalar = env->ps;

    end_chars = in_flow ? &ctype_scalarflowend : &ctype_scalarend;
    ps_skip_cspan(&env->ps, end_chars);
    /* A '#' starts a comment at the start of the scalar, or after a
     * space. */
    while (ps_peekc(env->ps) == '#' && env->ps.s > scalar.s &&
           !isspace(env->ps.s[-1]))
    {
        __ps_skip(&env->ps, 1);
        ps_skip_cspan(&env->ps, end_chars);
    }
    scalar.s_end = env->ps.s;

    /* need to rtrim to remove extra spaces */
    ps_rtrim(&scalar);

    /* Position the env ps to the end of the trimmed scalar ps, so that
     * the span can be correctly computed. */
    env->ps.s = scalar.s_end;

    return scalar;
}

/* Decode the code point of a "\xHH" or "\UHHHHHHHH" escape sequence,
 * from its \p nb_digits hexadecimal digits. */
static int ps_get_yaml_escaped_codepoint(pstream_t *nonnull ps, int nb_digits)
{
    uint32_t codepoint = 0;

    for (int i = 0; i < nb_digits; i += 2) {
        codepoint = (codepoint << 8) | RETHROW(ps_hexdecode(ps));
        if (codepoint > UNICODE_CODEPOINT_MAX) {
            return -1;
        }
    }

    return codepoint;
}

/* Decode an escape sequence of a double-quoted string.
 *
 * The escape sequences of standard YAML are decoded as YAML does. The
 * others of parse_backslash() stay accepted: "\'", the octal ones, and
 * the unknown ones, kept as is.
 *
 * \param[out] change  Set if older versions of the parser read the escape
 *                     sequence differently.
 */
static int yaml_parse_backslash(
    pstream_t *nonnull ps, sb_t *nonnull buf,
    const char *nullable *nonnull change
)
{
    pstream_t start = *ps;
    int line_nb = 0;
    int col_nb = 0;
    int codepoint;

    if (!ps_has(ps, 2)) {
        return -1;
    }

    __ps_skip(ps, 2);
    switch (start.b[1]) {
    case '0':
        sb_addc(buf, '\0');
        if (ps_has(ps, 2) && '0' <= ps->b[0] && ps->b[0] <= '7' &&
            '0' <= ps->b[1] && ps->b[1] <= '7')
        {
            *change = "'\\0' is a null character; before, it started an "
                      "octal escape sequence";
        }
        return 0;

    case 'x':
        codepoint = ps_get_yaml_escaped_codepoint(ps, 2);
        if (codepoint < 0) {
            /* report the error on the backslash */
            *ps = start;
            return -1;
        }
        if (codepoint >= 0x80) {
            *change = "'\\x' gives a character; before, it gave a byte";
        }
        sb_adduc(buf, codepoint);
        return 0;

    case 'U':
        codepoint = ps_get_yaml_escaped_codepoint(ps, 8);
        if (codepoint < 0) {
            *ps = start;
            return -1;
        }
        break;

    case 'N':
        codepoint = 0x85;
        break;
    case '_':
        codepoint = 0xa0;
        break;
    case 'L':
        codepoint = 0x2028;
        break;
    case 'P':
        codepoint = 0x2029;
        break;
    case ' ':
    case '\t':
        codepoint = start.b[1];
        break;

    default:
        *ps = start;
        return parse_backslash(ps, buf, &line_nb, &col_nb);
    }

    *change = "this escape sequence is decoded; before, it was kept as is";
    sb_adduc(buf, codepoint);

    return 0;
}

/* Whether an escape sequence, just decoded in \p buf, wrote a "$(" in full
 * or in part, such as "\u0024(" or "\x24\x28". Like "\$(", it is not a
 * variable. */
static bool
yaml_escape_writes_dollar_paren(const sb_t *nonnull buf, pstream_t ps)
{
    lstr_t decoded = LSTR_SB_V(buf);

    return lstr_endswith(decoded, LSTR("$(")) ||
           (lstr_endswithc(decoded, '$') && ps_peekc(ps) == '(');
}

/* Parse a double-quoted string. Record its variables in \p var_bitmap, and
 * whether it has an escaped "$(" in \p has_escaped_dollars, unless they are
 * NULL. Set \p change to the message of a construct that older versions
 * read differently, or to NULL. */
static int yaml_parse_quoted_string(
    yaml_parse_t *nonnull env, const uint32_t min_indent, sb_t *nonnull buf,
    qv_t(u8) *nullable var_bitmap, bool *nullable has_escaped_dollars,
    const char *nullable *nonnull change
)
{
    yaml_pos_t quote_pos = yaml_env_get_pos(env);
    pstream_t start;
    int var_pos = 0;
    /* whether an escape sequence, such as "\x24(", gave a "$(" */
    bool escape_gives_dollar = false;

    *change = NULL;

    assert(ps_peekc(env->ps) == '"');
    yaml_env_skipc(env);
    start = env->ps;
    while (!ps_done(&env->ps)) {
        switch (ps_peekc(env->ps)) {
        case '\n':
            RETHROW(yaml_env_end_quoted_line(env, min_indent, buf, &start));
            break;

        case '"':
            sb_add(buf, start.p, env->ps.s - start.s);
            ps_skip(&env->ps, 1);
            /* Before, every "$(" of a string with a variable was a
             * variable. */
            if (escape_gives_dollar && var_bitmap && var_bitmap->len > 0) {
                *change = "an escape sequence that gives \"$(\" is not a "
                          "variable; before, it was one in a string with a "
                          "variable";
            }
            return 0;

        case '\\': {
            /* whether the escape wrote a "$(" that is not a variable */
            bool escaped_dollar;
            pstream_t after_backslash = env->ps;

            sb_add(buf, start.p, env->ps.s - start.s);
            __ps_skip(&after_backslash, 1);
            if (ps_startswith_yaml_line_break(after_backslash)) {
                /* An escaped line break joins the lines. Each empty line
                 * that follows gives a line break. */
                yaml_env_skipc(env);
                sb_addnc(
                    buf, RETHROW(yaml_env_skip_line_breaks(env, min_indent)),
                    '\n'
                );
                /* it can join a '$' and a '(' */
                escaped_dollar = lstr_endswithc(LSTR_SB_V(buf), '$') &&
                                 ps_peekc(env->ps) == '(';
                *change = "an escaped line break joins the lines; before, "
                          "the backslash and the line break were kept";
            } else if (
                ps_has(&env->ps, 3) && env->ps.b[1] == '$' &&
                env->ps.b[2] == '('
            )
            {
                /* escaped '$' */
                sb_adds(buf, "$(");
                ps_skip(&env->ps, 3);
                escaped_dollar = true;
            } else if (yaml_parse_backslash(&env->ps, buf, change) < 0) {
                return yaml_env_set_err(
                    env, YAML_ERR_BAD_STRING, "invalid backslash"
                );
            } else {
                escaped_dollar =
                    yaml_escape_writes_dollar_paren(buf, env->ps);
                escape_gives_dollar |= escaped_dollar;
            }
            if (escaped_dollar) {
                var_pos += 1;
                if (has_escaped_dollars) {
                    *has_escaped_dollars = true;
                }
            }
            start = env->ps;
        } break;

        case '$':
            if (ps_has(&env->ps, 2) && env->ps.b[1] == '(') {
                /* variable */
                if (var_bitmap) {
                    var_bitmap_set_bit(var_bitmap, var_pos);
                }
                var_pos += 1;
                ps_skip(&env->ps, 2);
                break;
            }

            /* FALLTHROUGH */

        default:
            ps_skip(&env->ps, 1);
            break;
        }
    }

    return yaml_env_set_err_from(
        env, quote_pos, YAML_ERR_BAD_STRING, "missing closing '\"'"
    );
}

/* Parse a single-quoted string: there is no escape sequence, except "''"
 * for a quote. */
static int yaml_parse_single_quoted_string(
    yaml_parse_t *nonnull env, const uint32_t min_indent, sb_t *nonnull buf
)
{
    yaml_pos_t quote_pos = yaml_env_get_pos(env);
    pstream_t start;

    assert(ps_peekc(env->ps) == '\'');
    yaml_env_skipc(env);
    start = env->ps;
    while (!ps_done(&env->ps)) {
        switch (ps_peekc(env->ps)) {
        case '\n':
            RETHROW(yaml_env_end_quoted_line(env, min_indent, buf, &start));
            break;

        case '\'':
            sb_add(buf, start.p, env->ps.s - start.s);
            ps_skip(&env->ps, 1);
            if (ps_peekc(env->ps) != '\'') {
                return 0;
            }
            /* "''": the second quote is the first character of the next
             * chunk. */
            start = env->ps;
            ps_skip(&env->ps, 1);
            break;

        default:
            ps_skip(&env->ps, 1);
            break;
        }
    }

    return yaml_env_set_err_from(
        env, quote_pos, YAML_ERR_BAD_STRING, "missing closing \"'\""
    );
}

/* Parse a quoted string, '"' or '\'', as a string scalar. Its next lines
 * must reach the column \p min_indent.
 *
 * \p var_bitmap and \p has_escaped_dollars are only filled for a
 * double-quoted string.
 */
static int t_yaml_env_parse_quoted_string(
    yaml_parse_t *env, const uint32_t min_indent, yaml_data_t *out,
    qv_t(u8) *nonnull var_bitmap, bool *nonnull has_escaped_dollars
)
{
    const char *start = env->ps.s;
    uint32_t start_line_nb = env->line_number;
    const char *change = NULL;
    SB_1k(buf);

    if (ps_peekc(env->ps) == '"') {
        RETHROW(yaml_parse_quoted_string(
            env, min_indent, &buf, var_bitmap, has_escaped_dollars, &change
        ));
    } else {
        RETHROW(yaml_parse_single_quoted_string(env, min_indent, &buf));
        change = "single quotes delimit the string; before, they were part "
                 "of its value";
    }
    /* A ':' after the string makes it a key, which must end on its line.
     * The key detection skips such a string. */
    if (env->line_number != start_line_nb && ps_peekc(env->ps) == ':') {
        return yaml_env_set_err(
            env, YAML_ERR_BAD_KEY, "a quoted key must end on its line"
        );
    }

    yaml_env_end_data(env, out);
    out->scalar.type = YAML_SCALAR_STRING;
    out->scalar.s = t_yaml_get_quoted_value(&buf, start, env->ps.s);
    if (change) {
        yaml_span_report_change(&out->span, change);
    }

    return 0;
}

static int yaml_parse_special_scalar(lstr_t line, yaml_scalar_t *out)
{
    if (lstr_equal(line, LSTR("~")) || lstr_ascii_iequal(line, LSTR("null")))
    {
        out->type = YAML_SCALAR_NULL;
        return 0;
    } else if (lstr_ascii_iequal(line, LSTR("true"))) {
        out->type = YAML_SCALAR_BOOL;
        out->b = true;
        return 0;
    } else if (lstr_ascii_iequal(line, LSTR("false"))) {
        out->type = YAML_SCALAR_BOOL;
        out->b = false;
        return 0;
    } else if (lstr_ascii_iequal(line, LSTR("-.inf"))) {
        out->type = YAML_SCALAR_DOUBLE;
        out->d = -INFINITY;
        return 0;
    } else if (lstr_ascii_iequal(line, LSTR(".inf"))) {
        out->type = YAML_SCALAR_DOUBLE;
        out->d = INFINITY;
        return 0;
    } else if (lstr_ascii_iequal(line, LSTR(".nan"))) {
        out->type = YAML_SCALAR_DOUBLE;
        out->d = NAN;
        return 0;
    }

    return -1;
}

static int yaml_parse_numeric_scalar(lstr_t line, yaml_scalar_t *out)
{
    double d;

    if (line.s[0] == '-') {
        int64_t i;

        if (lstr_to_int64(line, &i) == 0) {
            if (i >= 0) {
                /* This can happen for -0 for example. Force to use UINT
                 * in that case, to make sure INT is only used for < 0. */
                out->type = YAML_SCALAR_UINT;
                out->u = i;
            } else {
                out->type = YAML_SCALAR_INT;
                out->i = i;
            }
            return 0;
        }
    } else {
        uint64_t u;

        if (lstr_to_uint64(line, &u) == 0) {
            out->type = YAML_SCALAR_UINT;
            out->u = u;
            return 0;
        }
    }

    if (lstr_to_double(line, &d) == 0) {
        out->type = YAML_SCALAR_DOUBLE;
        out->d = d;
        return 0;
    }

    return -1;
}

/* Whether a plain text holds the ':' of a value: a ':' followed by a
 * blank, or at the end of the text. A plain scalar of standard YAML cannot
 * hold one: "10.0.0.0/8: x" is a key there, though the parser reads it as
 * a string. A line that holds one takes no continuation line, and ends the
 * scalar if it follows one. */
static bool ps_holds_yaml_value_indicator(pstream_t text)
{
    while (ps_skip_afterchr(&text, ':') >= 0) {
        if (ps_done(&text) || ps_peekc(text) == ' ' || ps_peekc(text) == '\t')
        {
            return true;
        }
    }

    return false;
}

/* Whether the plain text of the line at the env holds the ':' of a value,
 * see ps_holds_yaml_value_indicator(). */
static bool
yaml_env_line_holds_value_indicator(yaml_parse_t *nonnull env, bool in_flow)
{
    pstream_t saved = env->ps;
    pstream_t text = yaml_env_get_scalar_ps(env, in_flow);

    env->ps = saved;
    return ps_holds_yaml_value_indicator(text);
}

/* Skip to the next continuation line of a plain scalar, from the end of a
 * line: a line that is indented enough, is not a comment, and holds no ':'
 * of a value, as a key or the value of a complex key does. In a flow
 * collection, a line that starts with ',', '[', ']', '{' or '}' ends the
 * scalar too. The empty lines before it are skipped and counted.
 *
 * As in standard YAML, a line that starts with "- " continues the scalar:
 * PyYAML can wrap a long string before a " - ".
 *
 * \return true with the env at the start of the content of that line,
 *         false with the env unchanged if the scalar ends.
 */
static bool yaml_env_skip_to_plain_continuation(
    yaml_parse_t *nonnull env, uint32_t min_indent, bool in_flow,
    int *nonnull nb_empty_lines
)
{
    yaml_pos_t end = yaml_env_get_pos(env);

    *nb_empty_lines = 0;
    ps_skip_yaml_blanks(&env->ps);
    while (ps_startswith_yaml_line_break(env->ps)) {
        uint32_t indent;

        yaml_env_skip_newline(env);
        indent = ps_skip_yaml_indent(&env->ps);
        /* the blanks after the indentation are not content, as in a quoted
         * string */
        ps_skip_yaml_blanks(&env->ps);

        /* a line of blanks is empty */
        if (ps_done(&env->ps) || ps_startswith_yaml_line_break(env->ps)) {
            (*nb_empty_lines)++;
            continue;
        }

        if (indent >= min_indent && ps_peekc(env->ps) != '#' &&
            !(in_flow && memchr(",[]{}", ps_peekc(env->ps), 5)) &&
            !yaml_env_line_holds_value_indicator(env, in_flow))
        {
            return true;
        }
        break;
    }

    /* a comment, the end of the stream, or another construct */
    yaml_env_set_pos(env, end);
    return false;
}

/* Read the continuation lines of a plain scalar. The lines are folded as
 * in a quoted string.
 *
 * \return true if there are continuation lines, with the whole scalar in
 *         \p out.
 */
static bool t_yaml_env_parse_plain_continuation(
    yaml_parse_t *nonnull env, const uint32_t min_indent, bool in_flow,
    const lstr_t first_line, lstr_t *nonnull out
)
{
    int nb_empty_lines;
    sb_t buf;

    if (!yaml_env_skip_to_plain_continuation(
            env, min_indent, in_flow, &nb_empty_lines
        ))
    {
        return false;
    }

    t_sb_init(&buf, 2 * first_line.len);
    sb_add_lstr(&buf, first_line);
    do {
        sb_add_line_fold(&buf, nb_empty_lines);
        sb_add_ps(&buf, yaml_env_get_scalar_ps(env, in_flow));
    } while (yaml_env_skip_to_plain_continuation(
        env, min_indent, in_flow, &nb_empty_lines
    ));

    *out = LSTR_SB_V(&buf);
    return true;
}

static int t_yaml_env_parse_scalar(
    yaml_parse_t *env, const uint32_t min_indent, bool in_flow,
    yaml_data_t *out
)
{
    lstr_t line;
    pstream_t ps_line;
    bool has_hash;
    bool is_multi_line;

    yaml_env_start_data(env, YAML_DATA_SCALAR, out);
    if (ps_startswith_yaml_quote(env->ps)) {
        bool double_quoted = ps_peekc(env->ps) == '"';
        qv_t(u8) var_bitmap;
        bool has_escaped_dollars = false;

        t_qv_init(&var_bitmap, 0);
        RETHROW(t_yaml_env_parse_quoted_string(
            env, min_indent, out, &var_bitmap, &has_escaped_dollars
        ));

        t_yaml_env_pres_set_quoted(env);

        /* The bitmap of a double-quoted string marks its variables. The
         * single-quoted parser fills no bitmap: every "$(" is a variable.
         * Without an escaped "$(", the bitmap is not needed either. */
        if (!double_quoted || var_bitmap.len > 0) {
            RETHROW(t_yaml_env_add_variables(
                env, out, true, has_escaped_dollars ? &var_bitmap : NULL
            ));
        }

        return 0;
    }

    /* get scalar string, ie up to newline or comment, or ']' or ',' for flow
     * context */
    ps_line = yaml_env_get_scalar_ps(env, in_flow);
    if (ps_len(&ps_line) == 0) {
        return yaml_env_set_err(
            env, YAML_ERR_MISSING_DATA, "unexpected character"
        );
    }

    line = LSTR_PS_V(&ps_line);
    has_hash = env->changes && lstr_contains(line, LSTR("#"));
    is_multi_line = !ps_holds_yaml_value_indicator(ps_line) &&
                    t_yaml_env_parse_plain_continuation(
                        env, min_indent, in_flow, line, &line
                    );
    yaml_env_end_data(env, out);
    if (has_hash) {
        yaml_span_report_change(
            &out->span,
            "a '#' after a non-space character is part of the value; before, "
            "it started a comment"
        );
    }

    /* A multi-line plain scalar is always a string. So is the Base64 text
     * of a binary tag, even "1234". */
    if (!is_multi_line && !lstr_equal(out->tag, LSTR("bin"))) {
        /* special strings */
        if (yaml_parse_special_scalar(line, &out->scalar) >= 0) {
            out->scalar.text = line;
            return 0;
        }

        /* try to parse it as a int/uint or float */
        if (yaml_parse_numeric_scalar(line, &out->scalar) >= 0) {
            out->scalar.text = line;
            return 0;
        }
    }

    /* If all else fail, it is a string. */
    out->scalar.type = YAML_SCALAR_STRING;
    out->scalar.s = line;

    RETHROW(t_yaml_env_add_variables(env, out, false, NULL));

    return 0;
}

/* {{{ Block scalar */

typedef enum yaml_chomping_t {
    /* Keep the final line break, and drop the trailing empty lines. */
    YAML_CHOMPING_CLIP,
    /* Drop the final line break and the trailing empty lines. */
    YAML_CHOMPING_STRIP,
    /* Keep the final line break and the trailing empty lines. */
    YAML_CHOMPING_KEEP,
} yaml_chomping_t;

/* Header of a block scalar: '|' or '>', then an optional indentation
 * indicator and an optional chomping indicator, in any order. */
typedef struct yaml_block_scalar_header_t {
    bool folded;
    yaml_chomping_t chomping;

    /* Indentation of the content relative to the parent node, 0 if it is
     * detected from the first non-empty line. */
    int indent_indicator;
} yaml_block_scalar_header_t;

static int yaml_env_parse_block_scalar_header(
    yaml_parse_t *nonnull env, yaml_block_scalar_header_t *nonnull header
)
{
    p_clear(header, 1);
    header->folded = ps_getc(&env->ps) == '>';

    /* Read the optional indicators, in any order: one chomping indicator
     * and one indentation indicator, as in "|2-" or "|-2". A second
     * indicator of the same kind stops the loop, and the check of the end
     * of the header refuses it. */
    for (int i = 0; i < 2; i++) {
        int c = ps_peekc(env->ps);

        if (c == '-' && header->chomping == YAML_CHOMPING_CLIP) {
            header->chomping = YAML_CHOMPING_STRIP;
        } else if (c == '+' && header->chomping == YAML_CHOMPING_CLIP) {
            header->chomping = YAML_CHOMPING_KEEP;
        } else if ('1' <= c && c <= '9' && !header->indent_indicator) {
            header->indent_indicator = c - '0';
        } else {
            break;
        }
        yaml_env_skipc(env);
    }

    /* Only a comment can follow the header on its line. */
    ps_skip_yaml_blanks(&env->ps);
    if (ps_peekc(env->ps) == '#' && isspace(env->ps.s[-1])) {
        while (!ps_done(&env->ps) && ps_peekc(env->ps) != '\n') {
            yaml_env_skipc(env);
        }
    }
    if (!ps_done(&env->ps) && !ps_startswith_yaml_line_break(env->ps)) {
        return yaml_env_set_err(
            env, YAML_ERR_WRONG_DATA,
            "invalid block scalar header, quote the value if it is a string"
        );
    }

    return 0;
}

/* Read the lines of a block scalar, after its header, and join them in
 * \p out: the empty lines, and the lines that are indented enough. A
 * literal scalar keeps every line break. A folded scalar replaces a line
 * break between two lines with a space, but keeps the line breaks around the
 * lines that are more indented. The env moves to the end of the last
 * content line: the empty lines after it are left to the next data.
 *
 * \param[in] min_spaces  Minimum number of spaces before a content line: a
 *                        non-empty line with fewer spaces ends the scalar.
 * \param[in] indent  Indentation of the content, or -1 to detect it from
 *                    the first non-empty line.
 * \param[in] folded  Whether the scalar is folded, as described above.
 * \param[out] nb_trailing_lines  Number of empty lines after the content.
 * \param[out] only_comments  Whether each content line starts with '#' or
 *                            holds only blanks.
 * \return the number of content lines.
 */
static int yaml_env_read_block_scalar(
    yaml_parse_t *nonnull env, int min_spaces, int indent, bool folded,
    sb_t *nonnull out, int *nonnull nb_trailing_lines,
    bool *nonnull only_comments
)
{
    uint32_t line_nb = env->line_number;
    yaml_pos_t end = yaml_env_get_pos(env);
    int nb_content_lines = 0;
    int nb_empty_lines = 0;
    bool prev_is_text = false;
    pstream_t ps = env->ps;

    *only_comments = true;
    while (ps_skip_yaml_line_break(&ps) >= 0) {
        const char *line_start = ps.s;
        pstream_t line;
        pstream_t text;
        pstream_t rest;
        int nb_spaces;
        bool is_text;

        if (ps_get_ps_chr(&ps, '\n', &line) < 0) {
            line = ps;
            ps.s = ps.s_end;
        }
        if (ps_done(&line) && ps_done(&ps)) {
            /* end of the stream after a line break: not a line */
            break;
        }
        line_nb++;
        /* the '\r' of a CRLF line end is not content */
        IGNORE(ps_shrinkc(&line, '\r'));

        text = line;
        nb_spaces = ps_skip_yaml_indent(&text) - 1;
        /* A line of spaces is empty, unless it goes past the
         * indentation: the spaces after it are then content. Blanks at
         * the end of the stream, with no line break, are not a line. */
        if (ps_done(&text) && (indent < 0 || nb_spaces <= indent)) {
            if (!ps_done(&ps)) {
                nb_empty_lines++;
            }
            continue;
        }
        if (indent < 0) {
            indent = nb_spaces;
        }
        /* A non-empty line that does not reach the indentation of the
         * content, or the minimum indentation of the block, starts the next
         * data: the scalar ends before it. */
        if (nb_spaces < indent || nb_spaces < min_spaces) {
            break;
        }
        /* Older versions read a line of blanks as an empty line, and a line
         * that starts with '#' as a comment. */
        rest = text;
        ps_skip_yaml_blanks(&rest);
        if (!ps_done(&rest) && ps_peekc(rest) != '#') {
            *only_comments = false;
        }

        __ps_skip(&line, indent);
        is_text = ps_peekc(line) != ' ' && ps_peekc(line) != '\t';
        if (folded && prev_is_text && is_text) {
            sb_add_line_fold(out, nb_empty_lines);
        } else {
            /* The empty lines before the first line only add their
             * breaks. */
            if (nb_content_lines > 0) {
                sb_addc(out, '\n');
            }
            sb_addnc(out, nb_empty_lines, '\n');
        }
        sb_add_ps(out, line);
        nb_empty_lines = 0;
        prev_is_text = is_text;
        nb_content_lines++;
        end = (yaml_pos_t){
            .line_nb = line_nb,
            .col_nb = line.s_end - line_start + 1,
            .s = line.s_end,
        };
    }

    yaml_env_set_pos(env, end);
    *nb_trailing_lines = nb_empty_lines;

    return nb_content_lines;
}

/* Parse a block scalar, "|" (literal) or ">" (folded).
 *
 * \param[in] min_indent  Column that the content must reach, as for the
 *                        other data.
 */
static int t_yaml_env_parse_block_scalar(
    yaml_parse_t *nonnull env, const uint32_t min_indent,
    yaml_data_t *nonnull out
)
{
    /* the content is more indented than its parent node */
    int min_spaces = MAX((int)min_indent - 1, 0);
    yaml_block_scalar_header_t header;
    pstream_t header_line;
    int indent = -1;
    int nb_content_lines;
    int nb_trailing_lines;
    bool only_comments;
    SB_1k(buf);

    yaml_env_start_data(env, YAML_DATA_SCALAR, out);
    header_line = env->ps;
    RETHROW(yaml_env_parse_block_scalar_header(env, &header));
    header_line.s_end = env->ps.s;
    if (header.indent_indicator) {
        indent = MAX((int)min_indent - 2, 0) + header.indent_indicator;
    }

    nb_content_lines = yaml_env_read_block_scalar(
        env, min_spaces, indent, header.folded, &buf, &nb_trailing_lines,
        &only_comments
    );
    yaml_env_end_data(env, out);
    /* the last line break, unless the stream ends with the last line */
    if (nb_content_lines > 0 && header.chomping != YAML_CHOMPING_STRIP &&
        !ps_done(&env->ps))
    {
        sb_addc(&buf, '\n');
    }
    /* Older versions read the header as a string, the lines that start
     * with '#' after it as comments, and the lines of blanks as empty
     * lines. */
    if (only_comments) {
        yaml_span_report_change(
            &out->span,
            header.folded
                ? "'>' starts a block scalar; before, it was a string"
                : "'|' starts a block scalar; before, it was a string"
        );
    }
    /* "+" keeps the line breaks of the empty lines at the end, even with
     * no content line */
    if (header.chomping == YAML_CHOMPING_KEEP) {
        sb_addnc(&buf, nb_trailing_lines, '\n');
    }

    out->scalar.type = YAML_SCALAR_STRING;
    out->scalar.s = t_lstr_dup(LSTR_SB_V(&buf));
    t_yaml_env_pres_set_quoted(env);
    /* The packer writes the scalar on one line: the comment after the
     * header, from its '#', goes after the scalar. */
    if (env->pres && ps_skip_uptochr(&header_line, '#') >= 0) {
        t_yaml_env_pres_get_current_node(env->pres)->inline_comment =
            yaml_comment_ps_get_text(header_line);
    }

    /* A block scalar has no escapes: so that it can hold any text, such as
     * a shell command, a "$(" in it is text, not a variable. */
    return 0;
}

/* }}} */
/* }}} */
/* {{{ Flow seq */

static int t_yaml_env_parse_flow_key_data(
    yaml_parse_t *nonnull env, yaml_key_data_t *nonnull out
);

static void t_yaml_env_build_implicit_obj(
    yaml_parse_t *nonnull env, yaml_key_data_t *nonnull kd,
    yaml_data_t *nonnull out
)
{
    qv_t(yaml_key_data) fields;

    t_qv_init(&fields, 1);
    qv_append(&fields, *kd);

    yaml_env_start_data_with_pos(
        env, YAML_DATA_OBJ, kd->key_span.start, true, out
    );
    yaml_env_end_data_with_pos(env, kd->data.span.end, out);
    out->obj = t_new(yaml_obj_t, 1);
    out->obj->fields = fields;
}

/* A flow sequence begins with '[', ends with ']' and elements are separated
 * by ','.
 * Inside a flow sequence, block types (ie using indentation) are forbidden,
 * and values can only be:
 *  - a scalar
 *  - a value pair: `a: b`
 *  - a flow object: `{ ... }`
 *  - a flow seq: `[ ... ]`
 */
static int t_yaml_env_parse_flow_seq(yaml_parse_t *env, yaml_data_t *out)
{
    qv_t(yaml_data) datas;

    t_qv_init(&datas, 0);

    /* skip '[' */
    assert(ps_peekc(env->ps) == '[');
    yaml_env_start_data(env, YAML_DATA_SEQ, out);
    yaml_env_skipc(env);

    for (;;) {
        yaml_key_data_t kd;

        RETHROW(t_yaml_env_ltrim(env));
        if (ps_peekc(env->ps) == ']') {
            yaml_env_skipc(env);
            goto end;
        }

        if (ps_startswith_yaml_key(env->ps)) {
            int res;

            /* the element is an object of one key */
            yaml_env_report_key_change(env);
            RETHROW(yaml_env_enter_collection(env));
            res = t_yaml_env_parse_flow_key_data(env, &kd);
            env->depth--;
            RETHROW(res);
        } else {
            RETHROW(t_yaml_env_parse_flow_key_data(env, &kd));
        }
        if (kd.key.s) {
            yaml_data_t obj;

            p_clear(&obj, 1);
            t_yaml_env_build_implicit_obj(env, &kd, &obj);
            qv_append(&datas, obj);
        } else {
            qv_append(&datas, kd.data);
        }

        RETHROW(t_yaml_env_ltrim(env));
        switch (ps_peekc(env->ps)) {
        case ']':
            yaml_env_skipc(env);
            goto end;
        case ',':
            yaml_env_skipc(env);
            break;
        default:
            return yaml_env_set_err(
                env, YAML_ERR_WRONG_DATA,
                "expected another element of sequence"
            );
        }
    }

end:
    yaml_env_end_data(env, out);
    out->seq = t_new(yaml_seq_t, 1);
    out->seq->datas = datas;
    t_qv_init(&out->seq->pres_nodes, 0);

    return 0;
}

/* }}} */
/* {{{ Flow obj */

/* A flow sequence begins with '{', ends with '}' and elements are separated
 * by ','.
 * Inside a flow sequence, block types (ie using indentation) are forbidden,
 * and only value pairs are allowed: `key: <flow_data>`.
 */
static int t_yaml_env_parse_flow_obj(yaml_parse_t *env, yaml_data_t *out)
{
    qv_t(yaml_key_data) fields;
    qh_t(lstr) keys_hash;

    t_qv_init(&fields, 0);
    t_qh_init(lstr, &keys_hash, 0);

    /* skip '{' */
    assert(ps_peekc(env->ps) == '{');
    yaml_env_start_data(env, YAML_DATA_OBJ, out);
    yaml_env_skipc(env);

    for (;;) {
        yaml_key_data_t kd;

        RETHROW(t_yaml_env_ltrim(env));
        if (ps_peekc(env->ps) == '}') {
            yaml_env_skipc(env);
            goto end;
        }

        RETHROW(t_yaml_env_parse_flow_key_data(env, &kd));
        if (!kd.key.s) {
            return yaml_env_set_err_at(
                env, &kd.data.span, YAML_ERR_WRONG_DATA,
                "only key-value mappings are allowed inside an object"
            );
        } else if (qh_add(lstr, &keys_hash, &kd.key) < 0) {
            return yaml_env_set_err_at(
                env, &kd.key_span, YAML_ERR_BAD_KEY,
                "key is already declared in the object"
            );
        }
        qv_append(&fields, kd);

        RETHROW(t_yaml_env_ltrim(env));
        switch (ps_peekc(env->ps)) {
        case '}':
            yaml_env_skipc(env);
            goto end;
        case ',':
            yaml_env_skipc(env);
            break;
        default:
            return yaml_env_set_err(
                env, YAML_ERR_WRONG_DATA, "expected another element of object"
            );
        }
    }

end:
    yaml_env_end_data(env, out);
    out->obj = t_new(yaml_obj_t, 1);
    out->obj->fields = fields;

    return 0;
}

/* }}} */
/* {{{ Flow key-data */

static int
t_yaml_env_parse_flow_key_val(yaml_parse_t *env, yaml_key_data_t *out)
{
    yaml_key_data_t kd;
    bool is_merge_key;

    RETHROW(t_yaml_env_parse_key(
        env, &out->key, &out->key_span, NULL, &is_merge_key
    ));
    if (is_merge_key) {
        /* Standard YAML reads a merge key here: refuse it, rather than
         * read another meaning. A quoted "<<" is an ordinary key. */
        return yaml_env_set_err_at(
            env, &out->key_span, YAML_ERR_BAD_KEY,
            "merge key is only supported in a block object"
        );
    }

    RETHROW(t_yaml_env_ltrim(env));
    RETHROW(t_yaml_env_parse_flow_key_data(env, &kd));
    if (kd.key.s) {
        yaml_span_t span;

        /* This means the value was a key val mapping:
         *   a: b: c.
         * Place the ps on the end of the second key, to point to the second
         * colon. */
        span = kd.key_span;
        span.start = span.end;
        span.end.col_nb++;
        span.end.s++;
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_WRONG_DATA, "unexpected colon"
        );
    } else {
        out->data = kd.data;
    }

    return 0;
}

static int t_yaml_env_parse_anchor(
    yaml_parse_t *nonnull env, const uint32_t min_indent, bool in_flow,
    yaml_data_t *nonnull out
);
static int
t_yaml_env_parse_alias(yaml_parse_t *nonnull env, yaml_data_t *nonnull out);

/* Parse a data of a flow context that is not a key-value mapping. */
static int t_yaml_env_parse_flow_data(
    yaml_parse_t *nonnull env, yaml_data_t *nonnull out
)
{
    int res;

    switch (ps_peekc(env->ps)) {
    case '[':
        RETHROW(yaml_env_enter_collection(env));
        res = t_yaml_env_parse_flow_seq(env, out);
        env->depth--;
        return res;
    case '{':
        RETHROW(yaml_env_enter_collection(env));
        res = t_yaml_env_parse_flow_obj(env, out);
        env->depth--;
        return res;
    case '&':
        return t_yaml_env_parse_anchor(env, 0, true, out);
    case '*':
        return t_yaml_env_parse_alias(env, out);
    default:
        return t_yaml_env_parse_scalar(env, env->flow_min_indent, true, out);
    }
}

/* As inside a flow context, implicit key-value mappings are allowed, It is
 * easier to return a key_data object:
 *  * if a key:value mapping is parsed, a yaml_key_data_t object is returned.
 *  * otherwise, only out->data is filled, and out->key.s is set to NULL.
 */
static int
t_yaml_env_parse_flow_key_data(yaml_parse_t *env, yaml_key_data_t *out)
{
    p_clear(out, 1);

    RETHROW(t_yaml_env_ltrim(env));
    if (ps_done(&env->ps)) {
        return yaml_env_set_err(
            env, YAML_ERR_MISSING_DATA, "unexpected end of line"
        );
    }

    if (ps_startswith_yaml_key(env->ps)) {
        RETHROW(t_yaml_env_parse_flow_key_val(env, out));
        goto end;
    }

    out->key = LSTR_NULL_V;
    RETHROW(t_yaml_env_parse_flow_data(env, &out->data));

end:
    log_new_data(&out->data);
    return 0;
}

/* }}} */
/* {{{ Override */

/* Some data can have an "override" that modifies the previously parsed
 * content.
 * Only the data of an !include can have an override.
 * These overrides are specified by defining an object on a greater
 * indentation than the including object:
 *
 * - !include foo.yml
 *   a: 2
 *   b: 5
 *
 * or
 *
 * key: !include bar.yml
 *   c: ~
 *
 * All the fields of the override are then merged in the modified data.
 * The merge strategy is this one (only merge with the same yaml data type is
 * allowed):
 *  * for scalars, the override overwrites the original data.
 *  * for sequences, all data from the override are added.
 *  * for obj, matched keys means recursing the merge in the inner datas, and
 *    unmatched keys are added.
 */

/* {{{ Merging */

static void t_yaml_pres_override_add_node(
    const lstr_t path, const yaml_data_t *nullable data,
    qv_t(override_nodes) *nonnull nodes
)

{
    yaml__presentation_override_node__t *node;

    node = qv_growlen(nodes, 1);
    iop_init(yaml__presentation_override_node, node);
    node->path = path;
    if (data) {
        node->original_data = t_iop_new(yaml__data);
        t_yaml_data_to_iop(data, node->original_data);
    }
}

/* '!', '"', '.', '[' and '\\': the characters of the path syntax. */
static ctype_desc_t const ctype_path_special_g = {{
    0x00000000,
    0x00004006,
    0x18000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* Add a key to a presentation path. If the key holds a character of the
 * path syntax, quote it. Unquoted, the key "a.b" would take the path of
 * the key "b" in the object "a". */
static void sb_add_yaml_path_key(sb_t *nonnull path, lstr_t key)
{
    pstream_t ps = ps_initlstr(&key);

    sb_addc(path, '.');
    if (!ps_has_char_in_ctype(&ps, &ctype_path_special_g)) {
        sb_add_lstr(path, key);
        return;
    }
    sb_addc(path, '"');
    sb_add_slashes(path, key.s, key.len, "\"", "\"");
    sb_addc(path, '"');
}

/* Read a key of a presentation path, as sb_add_yaml_path_key() writes
 * it. */
static lstr_t t_ps_get_yaml_path_key(pstream_t *nonnull path)
{
    pstream_t ps_key;
    sb_t key;

    if (ps_skipc(path, '"') < 0) {
        ps_key = ps_get_cspan(path, &ctype_path_special_g);
        return LSTR_PS_V(&ps_key);
    }
    t_sb_init(&key, 32);
    while (!ps_done(path) && ps_peekc(*path) != '"') {
        if (ps_skipc(path, '\\') >= 0 && ps_done(path)) {
            break;
        }
        sb_addc(&key, __ps_getc(path));
    }
    IGNORE(ps_skipc(path, '"'));

    return LSTR_SB_V(&key);
}

static int t_yaml_env_merge_data(
    yaml_parse_t *nonnull env, const yaml_data_t *nonnull override,
    yaml_presentation_override_t *nullable pres, yaml_data_t *nonnull data
);

static int t_yaml_env_merge_key_data(
    yaml_parse_t *nonnull env, const yaml_key_data_t *nonnull override,
    yaml_presentation_override_t *nullable pres, yaml_obj_t *nonnull obj
)
{
    int prev_len = 0;

    /* A key "<<" has the same presentation path as a merge key, which the
     * included object can have. */
    if (lstr_equal(override->key, YAML_MERGE_KEY)) {
        return yaml_env_set_err_at(
            env, &override->key_span, YAML_ERR_BAD_KEY,
            "\"<<\" is not supported in an include override"
        );
    }

    tab_for_each_ptr(data_pair, &obj->fields) {
        if (lstr_equal(data_pair->key, override->key)) {
            if (pres) {
                prev_len = pres->path.len;

                sb_add_yaml_path_key(&pres->path, data_pair->key);
            }

            /* key found, recurse the merging of the inner data */
            RETHROW(t_yaml_env_merge_data(
                env, &override->data, pres, &data_pair->data
            ));
            if (pres) {
                sb_clip(&pres->path, prev_len);
            }
            return 0;
        }
    }

    /* key not found, add the pair to the object. */
    logger_trace(
        &_G.logger, 2,
        "merge new key from " YAML_POS_FMT " up to " YAML_POS_FMT,
        YAML_POS_ARG(override->key_span.start),
        YAML_POS_ARG(override->key_span.end)
    );
    qv_append(&obj->fields, *override);

    if (pres) {
        prev_len = pres->path.len;
        sb_add_yaml_path_key(&pres->path, override->key);
        t_yaml_pres_override_add_node(
            t_lstr_dup(LSTR_SB_V(&pres->path)), NULL, &pres->nodes
        );
        sb_clip(&pres->path, prev_len);
    }

    return 0;
}

static int t_yaml_env_merge_obj(
    yaml_parse_t *nonnull env, const yaml_obj_t *nonnull override,
    yaml_presentation_override_t *nullable pres, yaml_obj_t *nonnull obj
)
{
    /* XXX: O(n^2), not great but normal usecase would never override
     * every key of a huge object, so the tradeoff is fine.
     */
    tab_for_each_ptr(pair, &override->fields) {
        RETHROW(t_yaml_env_merge_key_data(env, pair, pres, obj));
    }

    return 0;
}

static int t_yaml_env_merge_seq(
    yaml_parse_t *nonnull env, const yaml_seq_t *nonnull override,
    const yaml_span_t *nonnull span,
    yaml_presentation_override_t *nullable pres, yaml_seq_t *nonnull seq
)
{
    logger_trace(
        &_G.logger, 2,
        "merging seq from " YAML_POS_FMT " up to " YAML_POS_FMT
        " by appending its datas",
        YAML_POS_ARG(span->start), YAML_POS_ARG(span->end)
    );

    if (pres) {
        int len = seq->datas.len;
        for (int i = 0; i < override->datas.len; i++) {
            lstr_t path = t_lstr_fmt("%pL[%d]", &pres->path, len + i);

            t_yaml_pres_override_add_node(path, NULL, &pres->nodes);
        }
    }

    /* Until a proper syntax is found, seq merge are only additive */
    qv_extend_tab(&seq->datas, &override->datas);
    qv_extend_tab(&seq->pres_nodes, &override->pres_nodes);

    return 0;
}

static void t_yaml_merge_data(
    const yaml_data_t *nonnull override,
    yaml_presentation_override_t *nullable pres, yaml_data_t *nonnull out
)
{
    if (pres) {
        lstr_t path = t_lstr_dup(LSTR_SB_V(&pres->path));

        t_yaml_pres_override_add_node(path, out, &pres->nodes);
    }

    logger_trace(
        &_G.logger, 2,
        "merging data from " YAML_POS_FMT " up to " YAML_POS_FMT,
        YAML_POS_ARG(override->span.start), YAML_POS_ARG(override->span.end)
    );
    *out = *override;
}

static int t_yaml_env_merge_data(
    yaml_parse_t *nonnull env, const yaml_data_t *nonnull override,
    yaml_presentation_override_t *nullable pres, yaml_data_t *nonnull data
)
{
    /* "nil" value is "unpackable" into anything (it can mean empty
     * array/object), so allow it to be overriden into anything. */
    if (data->type != override->type &&
        (data->type != YAML_DATA_SCALAR ||
         data->scalar.type != YAML_SCALAR_NULL))
    {
        const char *msg;

        /* XXX: This could be allowed, and implemented by completely replacing
         * the overridden data with the overriding one. However, the use-cases
         * are not clear, and it could hide errors, so reject it until a
         * valid use-case is found. */
        msg = t_fmt(
            "overridden data is %s and not %s", yaml_data_get_data_type(data),
            yaml_data_get_data_type(override)
        );
        return yaml_env_set_err_at(
            env, &override->span, YAML_ERR_INVALID_OVERRIDE, msg
        );
    }

    switch (data->type) {
    case YAML_DATA_SCALAR: {
        int prev_len = 0;

        if (pres) {
            prev_len = pres->path.len;

            sb_addc(&pres->path, '!');
        }

        t_yaml_merge_data(override, pres, data);

        if (pres) {
            sb_clip(&pres->path, prev_len);
        }
    } break;
    case YAML_DATA_SEQ:
        RETHROW(t_yaml_env_merge_seq(
            env, override->seq, &override->span, pres, data->seq
        ));
        break;
    case YAML_DATA_OBJ:
        RETHROW(t_yaml_env_merge_obj(env, override->obj, pres, data->obj));
        break;
    }

    return 0;
}

/* }}} */
/* {{{ Override */

/* Set variables in the AST.
 *
 * \param[in]      env   The parsing environment.
 * \param[in]      data  The data containing variables bindings.
 * \param[in,out]  variables  Information about unbound variables in the AST.
 * \param[out]     pres  Presentation details.
 */
static int t_yaml_env_set_variables(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    const yaml_data_t *nonnull var_bindings, qh_t(lstr) *nonnull vars_set,
    yaml_data_t *nonnull ast, yaml__presentation_include__t *nullable pres
)
{
    if (var_bindings->type != YAML_DATA_OBJ) {
        return yaml_env_set_err_at(
            env, &var_bindings->span, YAML_ERR_WRONG_DATA,
            "variable settings must be an object"
        );
    }

    if (pres) {
        qv_t(var_binding) bindings;

        t_qv_init(&bindings, var_bindings->obj->fields.len);

        RETHROW(t_yaml_env_replace_variables(
            env, subfile, var_bindings->obj, vars_set, ast, &bindings
        ));

        pres->variables = t_iop_new(yaml__presentation_variable_settings);
        pres->variables->bindings = IOP_TYPED_ARRAY_TAB(
            yaml__presentation_variable_binding, &bindings
        );
    } else {
        RETHROW(t_yaml_env_replace_variables(
            env, subfile, var_bindings->obj, vars_set, ast, NULL
        ));
    }

    return 0;
}

static int t_yaml_env_handle_override(
    yaml_parse_t *nonnull env, const yaml_parse_t *nonnull subfile,
    yaml_data_t *nonnull override, qh_t(lstr) *nonnull vars,
    yaml__presentation_include__t *nullable pres, yaml_data_t *nonnull out
)
{
    yaml_presentation_override_t *ov_pres = NULL;

    if (override->type == YAML_DATA_SCALAR &&
        override->scalar.type == YAML_SCALAR_NULL)
    {
        /* no overrides, standard '!include:foo.yml' case. */
        return 0;
    }

    if (override->type != YAML_DATA_OBJ) {
        return yaml_env_set_err_at(
            env, &override->span, YAML_ERR_WRONG_DATA,
            "override data after include must be an object"
        );
    }

    if (pres) {
        ov_pres = t_new(yaml_presentation_override_t, 1);
        t_qv_init(&ov_pres->nodes, 0);
        t_sb_init(&ov_pres->path, 1024);
    }

    /* If the first key of the obj is "variables", use it to set variables
     * in the AST. */
    /* TODO: this forbids overriding a "variables" field. This could be fixed
     * by adding a more explicit syntax in that case, for example:
     *
     * !include
     *   path: foo.yml
     *   variables: ...
     *   override: ...
     *
     * This "verbose" syntax would allow using variables in raw includes as
     * well:
     *
     * !include
     *   path: foo.json
     *   mode: raw
     *   variables: ...
     *
     * For the moment, it isn't a big deal however.
     */
    if (override->obj->fields.len > 0 &&
        lstr_equal(override->obj->fields.tab[0].key, LSTR("variables")))
    {
        yaml_obj_t *obj = override->obj;

        RETHROW(t_yaml_env_set_variables(
            env, subfile, &obj->fields.tab[0].data, vars, out, pres
        ));
        obj->fields.tab++;
        obj->fields.len--;
        if (obj->fields.len == 0) {
            return 0;
        }
    }

    RETHROW(t_yaml_env_merge_data(env, override, ov_pres, out));

    if (ov_pres) {
        pres->override = t_presentation_override_to_iop(ov_pres, override);
    }

    return 0;
}

/* }}} */
/* }}} */
/* {{{ Anchors and aliases */

/* Parse the name of an anchor or an alias, after its '&' or '*'. */
static int yaml_env_parse_anchor_name(
    yaml_parse_t *nonnull env, lstr_t *nonnull name, yaml_span_t *nonnull span
)
{
    /* ' ', '\t', '\r', '\n', ',', '[', ']', '{' and '}' */
    static const ctype_desc_t ctype_anchor_end = {{
        0x00002600,
        0x00001001,
        0x28000000,
        0x28000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    yaml_pos_t start = yaml_env_get_pos(env);
    yaml_error_t err_type;
    pstream_t ps_name;

    err_type = ps_peekc(env->ps) == '&' ? YAML_ERR_INVALID_ANCHOR
                                        : YAML_ERR_INVALID_ALIAS;
    yaml_env_skipc(env);
    ps_name = ps_get_cspan(&env->ps, &ctype_anchor_end);
    yaml_span_init(span, env, start, yaml_env_get_pos(env));
    if (ps_done(&ps_name)) {
        return yaml_env_set_err_at(
            env, span, err_type,
            "missing name, quote the value if it is a string"
        );
    }
    *name = LSTR_PS_V(&ps_name);

    return 0;
}

/* Copy the variables of a data into another use of the data: the copy of
 * an alias if \p in_alias is true. */
static void t_yaml_variable_dup(
    const yaml_variable_t *nonnull src, yaml_variable_t *nonnull dst,
    bool in_alias
)
{
    *dst = *src;
    dst->in_alias = src->in_alias || in_alias;
    t_qh_init(lstr, &dst->var_names, qh_len(lstr, &src->var_names));
    qh_for_each_key(lstr, name, &src->var_names) {
        qh_add(lstr, &dst->var_names, &name);
    }
}

/* Copy what gives the meaning of a scalar to another presentation node: its
 * quotes, without which the packer writes the string "true" as a boolean,
 * and the templates of its variables, without which it writes a variable
 * as a literal string. */
static void yaml_pres_node_copy_meaning(
    const yaml__presentation_node__t *nonnull src,
    yaml__presentation_node__t *nonnull dst
)
{
    dst->quoted |= src->quoted;
    if (src->tpl) {
        dst->tpl = src->tpl;
    }
}

static const yaml__presentation_node__t *nullable yaml_doc_pres_get_root_node(
    const yaml__document_presentation__t *nonnull pres
)
{
    tab_for_each_ptr(mapping, &pres->mappings) {
        if (lstr_equal(mapping->path, LSTR("!"))) {
            return &mapping->node;
        }
    }

    return NULL;
}

/* Get the presentation node that holds the meaning of a scalar, see
 * yaml_pres_node_copy_meaning(). The node of an included document only
 * holds the include: the meaning is in the root node of the included
 * file. */
static const yaml__presentation_node__t *nullable
yaml_data_get_meaning_node(const yaml_data_t *nonnull data)
{
    const yaml__presentation_node__t *node = data->presentation;

    while (node && node->included) {
        node = yaml_doc_pres_get_root_node(
            &node->included->document_presentation
        );
    }

    return node;
}

/* Copy a data, so that an alias can be modified, for example by an
 * override, without modifying its anchor. The presentation data stays with
 * the anchor, except what gives the meaning of a scalar, see
 * yaml_pres_node_copy_meaning().
 */
static void
t_yaml_data_dup_ast(const yaml_data_t *nonnull src, yaml_data_t *nonnull dst)
{
    const yaml__presentation_node__t *pres = yaml_data_get_meaning_node(src);

    *dst = *src;
    dst->presentation = NULL;
    if (pres && (pres->quoted || pres->tpl)) {
        dst->presentation = t_iop_new(yaml__presentation_node);
        yaml_pres_node_copy_meaning(pres, dst->presentation);
        /* The template of the meaning node also has the variables that an
         * include bound: in the copy, they are values. Build the template
         * of the copy from its data, which keeps only the variables that
         * stay. */
        dst->presentation->tpl = NULL;
        if (src->variable) {
            yaml__presentation_template__t *tpl;

            tpl = t_iop_new(yaml__presentation_template);
            tpl->original_value = src->scalar.s;
            tpl->variables_bitmap =
                IOP_TYPED_ARRAY_TAB(u8, &src->variable->var_bitmap);
            dst->presentation->tpl = tpl;
        }
    }
    if (src->variable) {
        dst->variable = t_new(yaml_variable_t, 1);
        t_yaml_variable_dup(src->variable, dst->variable, true);
    }

    switch (src->type) {
    case YAML_DATA_SCALAR:
        break;

    case YAML_DATA_SEQ:
        dst->seq = t_new(yaml_seq_t, 1);
        t_qv_init(&dst->seq->datas, src->seq->datas.len);
        t_qv_init(&dst->seq->pres_nodes, 0);
        tab_for_each_ptr(elem, &src->seq->datas) {
            t_yaml_data_dup_ast(elem, qv_growlen(&dst->seq->datas, 1));
        }
        break;

    case YAML_DATA_OBJ:
        dst->obj = t_new(yaml_obj_t, 1);
        t_qv_init(&dst->obj->fields, src->obj->fields.len);
        tab_for_each_ptr(kd, &src->obj->fields) {
            yaml_key_data_t *dst_kd = qv_growlen(&dst->obj->fields, 1);

            *dst_kd = *kd;
            dst_kd->key_presentation = NULL;
            t_yaml_data_dup_ast(&kd->data, &dst_kd->data);
        }
        break;
    }
}

/* Add the number of nodes of a data to nb_nodes, and the bytes of its text
 * to nb_bytes: its keys, its tags, its strings, and the text of its other
 * scalars. */
static void yaml_data_add_size(
    const yaml_data_t *nonnull data, int64_t *nonnull nb_nodes,
    int64_t *nonnull nb_bytes
)
{
    (*nb_nodes)++;
    *nb_bytes += data->tag.len;
    switch (data->type) {
    case YAML_DATA_SCALAR:
        if (data->scalar.type == YAML_SCALAR_STRING ||
            data->scalar.type == YAML_SCALAR_BYTES)
        {
            *nb_bytes += data->scalar.s.len;
        } else {
            /* the users of the AST can copy the text of a number */
            *nb_bytes += data->scalar.text.len;
        }
        break;
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            yaml_data_add_size(elem, nb_nodes, nb_bytes);
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            *nb_bytes += kd->key.len;
            yaml_data_add_size(&kd->data, nb_nodes, nb_bytes);
        }
        break;
    }
}

static bool yaml_data_has_variables(const yaml_data_t *nonnull data)
{
    if (data->variable) {
        return true;
    }
    switch (data->type) {
    case YAML_DATA_SCALAR:
        break;
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            if (yaml_data_has_variables(elem)) {
                return true;
            }
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            if (yaml_data_has_variables(&kd->data)) {
                return true;
            }
        }
        break;
    }

    return false;
}

/* An anchor can hold aliases, so nested aliases grow exponentially: a
 * document of a few lines could fill the memory ("billion laughs"). Bound
 * the number of nodes that the aliases of a document copy.
 *
 * A copy shares the text of the anchored data, but the users of the AST
 * copy it: the IOP unpacker and the packer. Bound these bytes too, else one
 * long string, number or tag with many aliases does the same. */
#define YAML_ALIAS_MAX_NODES 100000
#define YAML_ALIAS_MAX_BYTES (16 << 20)

/* Check the size that the aliases of the document copy, at \p span: an
 * alias, or the value of a variable that a copy uses. */
static int t_yaml_env_check_alias_size(
    yaml_parse_t *nonnull env, const yaml_span_t *nonnull span
)
{
    if (env->nb_alias_nodes > YAML_ALIAS_MAX_NODES) {
        return yaml_env_set_err_at(
            env, span, YAML_ERR_INVALID_ALIAS,
            t_fmt(
                "the aliases of the document copy more than %'d nodes",
                YAML_ALIAS_MAX_NODES
            )
        );
    }
    if (env->nb_alias_bytes > YAML_ALIAS_MAX_BYTES) {
        return yaml_env_set_err_at(
            env, span, YAML_ERR_INVALID_ALIAS,
            t_fmt(
                "the aliases of the document copy more than %'d MiB of text",
                YAML_ALIAS_MAX_BYTES >> 20
            )
        );
    }

    return 0;
}

/* Parse an alias, "*name": it gives a copy of the data of the anchor
 * "&name". */
static int
t_yaml_env_parse_alias(yaml_parse_t *nonnull env, yaml_data_t *nonnull out)
{
    const yaml_data_t *anchor;
    const yaml__presentation_node__t *meaning;
    yaml_data_t alias;
    yaml_span_t span;
    lstr_t name;

    assert(ps_peekc(env->ps) == '*');
    /* As in standard YAML, an alias has no tag: its data keeps the tag of
     * the anchored data. */
    if (out->tag.s) {
        return yaml_env_set_err_at(
            env, out->tag_span, YAML_ERR_INVALID_TAG,
            "an alias cannot have a tag"
        );
    }
    if (env->anchored_data == out) {
        return yaml_env_set_err(
            env, YAML_ERR_INVALID_ALIAS, "an alias cannot have an anchor"
        );
    }
    yaml_env_start_data(env, YAML_DATA_SCALAR, out);
    RETHROW(yaml_env_parse_anchor_name(env, &name, &span));

    anchor = qm_get_def_p_safe(yaml_data, &env->anchors, &name, NULL);
    if (!anchor) {
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_INVALID_ALIAS,
            t_fmt(
                "unknown anchor `%pL`, quote the value if it is a string",
                &name
            )
        );
    }
    yaml_span_report_change(
        &span, "'*' starts an alias; before, it was part of a string"
    );
    /* Where the variables are forbidden, such as in a flow collection, an
     * alias cannot copy some either. */
    if (env->flags & YAML_PARSE_FORBID_VARIABLES &&
        yaml_data_has_variables(anchor))
    {
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_FORBIDDEN_VAR,
            "cannot use variables in this context: the anchored data has "
            "variables"
        );
    }

    /* the copy nests the anchored data at the depth of the alias */
    if (env->depth + yaml_data_get_depth(anchor) > YAML_MAX_DEPTH) {
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_TOO_DEEP, t_yaml_too_deep_msg()
        );
    }
    yaml_data_add_size(anchor, &env->nb_alias_nodes, &env->nb_alias_bytes);
    RETHROW(t_yaml_env_check_alias_size(env, &span));

    t_yaml_data_dup_ast(anchor, &alias);
    yaml_env_end_data(env, out);
    /* an error on the alias, or on its tag, points to it */
    alias.span = out->span;
    if (alias.tag_span) {
        alias.tag_span = t_new(yaml_span_t, 1);
        *alias.tag_span = out->span;
    }
    /* the root node of the copy holds what gives the meaning of a scalar:
     * apply it to the node of the alias */
    meaning = alias.presentation;
    alias.presentation = out->presentation;
    *out = alias;
    /* Without presentation data, the anchored data of an included file
     * still has some: the sub-files always generate it. */
    if (env->pres && meaning) {
        yaml_pres_node_copy_meaning(
            meaning, t_yaml_env_pres_get_current_node(env->pres)
        );
    }

    return 0;
}

/* Parse an anchor, "&name", up to the data it names. Once that data is
 * parsed, record it with t_yaml_env_add_anchor(). */
static int
yaml_env_parse_anchor_start(yaml_parse_t *nonnull env, lstr_t *nonnull name)
{
    yaml_span_t span;
    pstream_t ps;

    assert(ps_peekc(env->ps) == '&');
    RETHROW(yaml_env_parse_anchor_name(env, name, &span));
    yaml_span_report_change(
        &span, "'&' starts an anchor; before, it was part of a string"
    );

    /* In standard YAML, an anchor before a key on its line names the key,
     * not the object: refuse it rather than read another meaning. A tag
     * can come between them: "&x !t k: 1". */
    ps = env->ps;
    ps_skip_yaml_blanks(&ps);
    if (ps_peekc(ps) == '!') {
        ps_skip_cspan(&ps, &ctype_isspace);
        ps_skip_yaml_blanks(&ps);
    }
    if (ps_startswith_yaml_key(ps)) {
        return yaml_env_set_err_at(
            env, &span, YAML_ERR_BAD_KEY,
            "an anchor on a key is not supported, quote the value if it is "
            "a string"
        );
    }

    return 0;
}

/* Record the data of an anchor. A later anchor with the same name replaces
 * it, as in standard YAML. */
static void t_yaml_env_add_anchor(
    yaml_parse_t *nonnull env, lstr_t name, const yaml_data_t *nonnull data
)
{
    qm_replace(yaml_data, &env->anchors, &name, *data);
}

/* Parse an anchor, "&name", and the data it names. */
static int t_yaml_env_parse_anchor(
    yaml_parse_t *nonnull env, const uint32_t min_indent, bool in_flow,
    yaml_data_t *nonnull out
)
{
    lstr_t name;

    /* An include replaces its data once the data is parsed: an anchor after
     * the include tag would name the data before the include. */
    if (out->tag.s && get_tag_type(out->tag) != YAML_TAG_TYPE_NONE) {
        return yaml_env_set_err(
            env, YAML_ERR_INVALID_INCLUDE, "put the anchor before the tag"
        );
    }
    /* as in standard YAML */
    if (env->anchored_data == out) {
        return yaml_env_set_err(
            env, YAML_ERR_INVALID_ANCHOR, "a value cannot have two anchors"
        );
    }

    RETHROW(yaml_env_parse_anchor_start(env, &name));
    env->anchored_data = out;
    if (in_flow) {
        RETHROW(t_yaml_env_ltrim(env));
        RETHROW(t_yaml_env_parse_flow_data(env, out));
    } else {
        RETHROW(t_yaml_env_parse_data(env, min_indent, out));
    }
    env->anchored_data = NULL;
    /* A tag before the anchor is applied after this function: apply it
     * now, so that the aliases copy the tagged data. */
    if (out->tag_span) {
        RETHROW(t_yaml_env_apply_tag(env, out));
    }
    t_yaml_env_add_anchor(env, name, out);

    return 0;
}

/* }}} */
/* {{{ Data */

/* XXX: out must have been initialized prior to the call */
static int t_yaml_env_parse_data(
    yaml_parse_t *env, const uint32_t min_indent, yaml_data_t *out
)
{
    uint32_t cur_indent;

    RETHROW(t_yaml_env_ltrim(env));
    cur_indent = yaml_env_get_column_nb(env);
    if (cur_indent < min_indent || ps_done(&env->ps)) {
        yaml_pos_t pos = yaml_env_get_pos(env);

        /* XXX: do not use prefix presentation details. Those have been filled
         * while searching for a data we did not found, and thus apply to the
         * next data, and not to this 'null' node. */
        yaml_env_start_data_with_pos(env, YAML_DATA_SCALAR, pos, false, out);
        yaml_env_end_data_with_pos(env, pos, out);
        out->scalar.type = YAML_SCALAR_NULL;
        /* An empty value has an empty text, not LSTR_NULL_V: as a variable
         * value, it gives an empty string in a template. */
        out->scalar.text = yaml_span_to_lstr(&out->span);

        if (env->flags & YAML_PARSE_GEN_PRES_DATA) {
            yaml__presentation_node__t *node;

            node = t_yaml_env_pres_get_current_node(env->pres);
            node->empty_null = true;
        }

        return 0;
    }

    if (ps_peekc(env->ps) == '&') {
        RETHROW(t_yaml_env_parse_anchor(env, min_indent, false, out));
    } else if (ps_peekc(env->ps) == '*') {
        RETHROW(t_yaml_env_parse_alias(env, out));
    } else if (ps_peekc(env->ps) == '|' || ps_peekc(env->ps) == '>') {
        RETHROW(t_yaml_env_parse_block_scalar(env, min_indent, out));
    } else if (ps_peekc(env->ps) == '!') {
        yaml_tag_type_t type = YAML_TAG_TYPE_NONE;

        RETHROW(t_yaml_env_parse_tag(env, min_indent, out, &type));
        switch (type) {
        case YAML_TAG_TYPE_INCLUDE:
            RETHROW(
                t_yaml_env_handle_include(env, min_indent + 1, false, out)
            );
            break;
        case YAML_TAG_TYPE_INCLUDERAW:
            RETHROW(
                t_yaml_env_handle_include(env, min_indent + 1, true, out)
            );
            break;
        case YAML_TAG_TYPE_NONE:
            break;
        }
    } else if (ps_startswith_yaml_seq_prefix(&env->ps)) {
        int res;

        RETHROW(yaml_env_enter_collection(env));
        res = t_yaml_env_parse_seq(env, cur_indent, out);
        env->depth--;
        RETHROW(res);
    } else if (ps_peekc(env->ps) == '[') {
        unsigned flags = env->flags;
        uint32_t flow_min_indent = env->flow_min_indent;
        int res;

        RETHROW(yaml_env_enter_collection(env));
        env->flags |= YAML_PARSE_FORBID_VARIABLES;
        env->flow_min_indent = min_indent;
        res = t_yaml_env_parse_flow_seq(env, out);
        env->flags = flags;
        env->depth--;
        env->flow_min_indent = flow_min_indent;
        RETHROW(res);
        if (out->seq->datas.len > 0) {
            t_yaml_env_pres_set_flow_mode(env);
        }
    } else if (ps_peekc(env->ps) == '{') {
        unsigned flags = env->flags;
        uint32_t flow_min_indent = env->flow_min_indent;
        int res;

        RETHROW(yaml_env_enter_collection(env));
        env->flags |= YAML_PARSE_FORBID_VARIABLES;
        env->flow_min_indent = min_indent;
        res = t_yaml_env_parse_flow_obj(env, out);
        env->flags = flags;
        env->depth--;
        env->flow_min_indent = flow_min_indent;
        RETHROW(res);
        if (out->obj->fields.len > 0) {
            t_yaml_env_pres_set_flow_mode(env);
        }
    } else if (ps_startswith_yaml_key(env->ps)) {
        int res;

        yaml_env_report_key_change(env);
        RETHROW(yaml_env_enter_collection(env));
        res = t_yaml_env_parse_obj(env, cur_indent, out);
        env->depth--;
        RETHROW(res);
    } else {
        RETHROW(t_yaml_env_parse_scalar(env, min_indent, false, out));
    }

    log_new_data(out);
    return 0;
}

/* }}} */
/* }}} */
/* {{{ Parser public API */
/* {{{ t_yaml_data_get_presentation */

qvector_t(pres_mapping, yaml__presentation_node_mapping__t);

static void t_add_mapping(
    const sb_t *nonnull sb_path,
    const yaml__presentation_node__t *nonnull node,
    qv_t(pres_mapping) *nonnull out
)
{
    yaml__presentation_node_mapping__t *mapping;

    mapping = qv_growlen(out, 1);
    iop_init(yaml__presentation_node_mapping, mapping);

    mapping->path = t_lstr_dup(LSTR_SB_V(sb_path));
    mapping->node = *node;
}

static void t_yaml_add_pres_mappings(
    const yaml_data_t *nonnull data, sb_t *path,
    qv_t(pres_mapping) *nonnull mappings
)
{
    if (data->presentation) {
        int prev_len = path->len;

        sb_addc(path, '!');
        t_add_mapping(path, data->presentation, mappings);
        sb_clip(path, prev_len);

        if (data->presentation->included || data->presentation->merge_key) {
            return;
        }
    }

    switch (data->type) {
    case YAML_DATA_SCALAR:
        break;

    case YAML_DATA_SEQ: {
        int prev_len = path->len;

        tab_enumerate_ptr(pos, val, &data->seq->datas) {
            sb_addf(path, "[%d]", pos);
            if (pos < data->seq->pres_nodes.len) {
                yaml__presentation_node__t *node;

                node = data->seq->pres_nodes.tab[pos];
                if (node) {
                    t_add_mapping(path, node, mappings);
                }
            }
            t_yaml_add_pres_mappings(val, path, mappings);
            sb_clip(path, prev_len);
        }
    } break;

    case YAML_DATA_OBJ: {
        int prev_len = path->len;

        tab_for_each_ptr(kv, &data->obj->fields) {
            sb_add_yaml_path_key(path, kv->key);
            if (kv->key_presentation) {
                t_add_mapping(path, kv->key_presentation, mappings);
            }
            t_yaml_add_pres_mappings(&kv->data, path, mappings);
            sb_clip(path, prev_len);
        }
    } break;
    }
}

void t_yaml_data_get_presentation(
    const yaml_data_t *nonnull data,
    yaml__document_presentation__t *nonnull pres
)
{
    qv_t(pres_mapping) mappings;
    SB_1k(path);

    iop_init(yaml__document_presentation, pres);
    t_qv_init(&mappings, 0);
    t_yaml_add_pres_mappings(data, &path, &mappings);
    pres->mappings =
        IOP_TYPED_ARRAY_TAB(yaml__presentation_node_mapping, &mappings);
}

/* }}} */

yaml_parse_t *t_yaml_parse_new(int flags)
{
    yaml_parse_t *env;

    env = t_new(yaml_parse_t, 1);
    env->flags = flags;
    t_sb_init(&env->err, 1024);
    t_qv_init(&env->subfiles, 0);
    t_qh_init(lstr, &env->unbounded_vars, 0);
    if (flags & YAML_PARSE_REPORT_CHANGES) {
        env->changes = qv_new(yaml_change);
    }
    t_qm_init(yaml_data, &env->anchors, 0);

    return env;
}

void yaml_parse_delete(yaml_parse_t **env)
{
    if (!(*env)) {
        return;
    }
    lstr_wipe(&(*env)->file_contents);
    qv_deep_clear(&(*env)->subfiles, yaml_parse_delete);
    /* The included files share the changes of the env that has the flag:
     * only that env deletes them, the others forget them. */
    if ((*env)->flags & YAML_PARSE_REPORT_CHANGES) {
        qv_delete(&(*env)->changes);
    }
    (*env)->changes = NULL;
}

void yaml_parse_attach_ps(yaml_parse_t *env, pstream_t ps)
{
    env->ps = ps;
    env->stream_end = ps.s_end;
    env->pos_newline = ps.s;
    env->line_number = 1;
}

void yaml_parse_set_fullpath(yaml_parse_t *nonnull env, lstr_t fullpath)
{
    env->fullpath = fullpath;
}

int t_yaml_parse_attach_file(
    yaml_parse_t *env, const char *filepath, const char *dirpath, sb_t *err
)
{
    char fullpath[PATH_MAX];
    char realpath[PATH_MAX];

    path_extend(fullpath, dirpath ?: "", "%s", filepath);
    path_simplify(fullpath);

    if (!env->rootdirpath && dirpath) {
        lstr_t lstr_dirpath = LSTR(dirpath);

        /* to work with path_relative_to, dirpath must end with a '/' */
        if (lstr_endswith(lstr_dirpath, LSTR("/"))) {
            env->rootdirpath = t_fmt("%pL", &lstr_dirpath);
        } else {
            env->rootdirpath = t_fmt("%pL/", &lstr_dirpath);
        }
    }

    /* detect includes that are not contained in the root directory */
    if (env->rootdirpath) {
        char relative_path[PATH_MAX];

        path_relative_to(relative_path, env->rootdirpath, fullpath);
        if (lstr_startswith(LSTR(relative_path), LSTR(".."))) {
            sb_setf(
                err,
                "cannot include subfile `%s`: "
                "only includes contained in the directory of the "
                "including file are allowed",
                filepath
            );
            return -1;
        }
    }

    if (lstr_init_from_file(
            &env->file_contents, fullpath, PROT_READ, MAP_SHARED
        ) < 0)
    {
        sb_setf(err, "cannot read file %s: %m", filepath);
        return -1;
    }

    env->filepath = t_strdup(filepath);

    /* Canonify to resolve symbolic links, and to make sure includes
     * are resolved relative to the real path to the file. */
    if (path_canonify(realpath, PATH_MAX, fullpath) < 0) {
        sb_setf(err, "cannot canonify path %s: %m", fullpath);
        return -1;
    }

    if (!strequal(realpath, fullpath)) {
        char realdirpath[PATH_MAX];

        path_dirname(realdirpath, PATH_MAX, realpath);
        env->rootdirpath = t_fmt("%s/", realdirpath);
        logger_trace(
            &_G.logger, 2,
            "include done through a symbolic link, root path is "
            "updated to `%s`",
            env->rootdirpath
        );
    }
    env->fullpath = t_lstr_dup(LSTR(realpath));
    yaml_parse_attach_ps(env, ps_initlstr(&env->file_contents));

    return 0;
}

static void set_unbound_variables_err(yaml_parse_t *env)
{
    SB_1k(buf);

    /* build list of unbound variable names */
    qh_for_each_key(lstr, name, &env->unbounded_vars) {
        if (buf.len > 0) {
            sb_adds(&buf, ", ");
        }
        sb_add_lstr(&buf, name);
    }

    /* TODO: maybe pretty printing the locations of the unbound variables
     * would be useful */
    sb_setf(
        &env->err,
        "the document is invalid: there are unbound variables: %pL", &buf
    );
}

int t_yaml_parse(yaml_parse_t *env, yaml_data_t *out, sb_t *out_err)
{
    pstream_t saved_ps = env->ps;
    yaml_span_t start_marker;
    yaml_span_t end_marker;
    bool has_start_marker;
    bool has_end_marker;
    bool on_marker_line = false;
    bool has_data;
    int res = 0;

    if (env->flags & YAML_PARSE_GEN_PRES_DATA) {
        env->pres = t_new(yaml_env_presentation_t, 1);
    }

    assert(env->ps.s && "yaml_parse_attach_ps/file must be called first");
    p_clear(out, 1);

    /* A single document is read, with an optional "---" before it, and an
     * optional "..." after it. */
    if (t_yaml_env_ltrim(env) < 0) {
        res = -1;
        goto end;
    }
    /* The comments before "---" and the ones after it are the prefix
     * comments of the root node. */
    has_start_marker =
        yaml_env_skip_document_marker(env, "---", &start_marker);
    if (has_start_marker) {
        pstream_t data_ps;

        ps_skip_yaml_blanks(&env->ps);
        on_marker_line = !ps_done(&env->ps) &&
                         !ps_startswith_yaml_line_break(env->ps) &&
                         ps_peekc(env->ps) != '#';

        /* As in standard YAML, a block collection cannot start on the line
         * of "---", even after a tag or an anchor. */
        data_ps = env->ps;
        while (ps_peekc(data_ps) == '!' || ps_peekc(data_ps) == '&') {
            ps_skip_cspan(&data_ps, &ctype_isspace);
            ps_skip_yaml_blanks(&data_ps);
        }
        if (on_marker_line && (ps_startswith_yaml_seq_prefix(&data_ps) ||
                               ps_startswith_yaml_key(data_ps)))
        {
            env->ps = data_ps;
            yaml_env_set_err(
                env, YAML_ERR_WRONG_DATA,
                "a block collection cannot start on the line of '---'"
            );
            res = -1;
            goto end;
        }
    }

    /* A marker line ends the document, even inside a block scalar or a
     * quoted string: parse the document up to it, then check what
     * follows. */
    env->ps.s_end = yaml_env_find_document_end(env);
    if (t_yaml_env_parse_data(env, 0, out) < 0 || t_yaml_env_ltrim(env) < 0) {
        res = -1;
        goto end;
    }
    env->ps.s_end = env->stream_end;

    has_end_marker = yaml_env_skip_document_marker(env, "...", &end_marker);
    if (has_end_marker) {
        /* a comment after "..." is not the inline comment of the last
         * node of the document */
        if (env->pres) {
            env->pres->last_node = NULL;
        }
        if (t_yaml_env_ltrim(env) < 0) {
            res = -1;
            goto end;
        }
    }
    if (!ps_done(&env->ps)) {
        yaml_env_set_err(
            env, YAML_ERR_EXTRA_DATA, "expected end of document"
        );
        res = -1;
        goto end;
    }
    /* Before, a marker was part of the string of a document that starts
     * on its line, such as "--- text" or "--- !tag", or of a document of
     * only "...". It made any other document invalid, except a marker line
     * in a multi-line flow collection, which was a string: such a document
     * is now an error. The span of the data cannot tell where the document
     * starts: an included document has the span of its file. */
    has_data = out->span.start.s != out->span.end.s;
    if (has_start_marker && !has_end_marker && (!has_data || on_marker_line))
    {
        yaml_span_report_change(
            &start_marker, "'---' starts a document; before, it was part "
                           "of a string"
        );
    }
    if (has_end_marker && !has_start_marker && !has_data) {
        yaml_span_report_change(
            &end_marker, "'...' ends a document; before, it was part of a "
                         "string"
        );
    }

    if (qh_len(lstr, &env->unbounded_vars) > 0 &&
        !(env->flags & YAML_PARSE_ALLOW_UNBOUND_VARIABLES))
    {
        set_unbound_variables_err(env);
        res = -1;
        goto end;
    }

end:
    if (res < 0) {
        sb_setsb(out_err, &env->err);
    }
    /* reset the stream to the input, so that it can be properly returned
     * by yaml_parse_get_stream(). */
    env->ps = saved_ps;
    return res;
}

/* Pretty print a message related to a parsed span.
 *
 * If the span is in an included file, each inclusion is printed first, with
 * the message \p include_msg.
 */
static void yaml_span_pretty_print(
    const yaml_span_t *nonnull span, lstr_t msg, lstr_t include_msg,
    sb_t *nonnull out
)
{
    pstream_t ps;
    bool one_liner;

    if (span->env->included) {
        yaml_span_pretty_print(
            &span->env->included->data.span, include_msg, include_msg, out
        );
        sb_addc(out, '\n');
    }

    if (span->env->filepath) {
        sb_addf(out, "%s:", span->env->filepath);
    } else {
        sb_adds(out, "<string>:");
    }
    sb_addf(out, YAML_POS_FMT ": %pL", YAML_POS_ARG(span->start), &msg);

    one_liner = span->end.line_nb == span->start.line_nb &&
                span->end.col_nb != span->start.col_nb;

    /* get the full line including pos_start */
    ps.s = span->start.s;
    ps.s -= span->start.col_nb - 1;

    /* find the end of the line */
    ps.s_end = one_liner ? span->end.s - 1 : ps.s;
    while (ps.s_end < span->env->stream_end && *ps.s_end != '\n') {
        ps.s_end++;
    }
    if (ps_len(&ps) == 0) {
        return;
    }

    /* print the whole line */
    sb_addf(out, "\n%*pM\n", PS_FMT_ARG(&ps));

    /* then display some indications or where the issue is */
    if (span->start.col_nb > 1) {
        sb_addnc(out, span->start.col_nb - 1, ' ');
    }
    if (one_liner) {
        assert(span->end.col_nb > span->start.col_nb);
        sb_addnc(out, span->end.col_nb - span->start.col_nb, '^');
    } else {
        sb_adds(out, "^ starting here");
    }
}

void yaml_parse_pretty_print_err(
    const yaml_span_t *nonnull span, lstr_t error_msg, sb_t *nonnull out
)
{
    yaml_span_pretty_print(
        span, error_msg, LSTR("error in included file"), out
    );
}

void yaml_span_report_change(
    const yaml_span_t *nonnull span, const char *nonnull msg
)
{
    /* A span of an AST that code built has no parsing env. */
    if (span->env && span->env->changes) {
        qv_append(
            span->env->changes, ((yaml_change_t){.span = *span, .msg = msg})
        );
    }
}

int yaml_parse_print_changes(
    const yaml_parse_t *nonnull env, sb_t *nonnull out
)
{
    assert(env->changes && "YAML_PARSE_REPORT_CHANGES must be set");
    tab_for_each_ptr(change, env->changes) {
        yaml_span_pretty_print(
            &change->span, LSTR(change->msg), LSTR("in included file"), out
        );
        sb_addc(out, '\n');
    }

    return env->changes->len;
}

/* }}} */
/* {{{ Packer */
/* {{{ Packing types */
/* {{{ yaml_pack_variable_t */

typedef struct yaml_pack_variable_t yaml_pack_variable_t;

/** Deduced value of a variable. */
struct yaml_pack_variable_t {
    /* Name of the variable */
    lstr_t name;

    /* If NULL, variable's value has not been deduced yet. */
    const yaml_data_t *nullable deduced_value;

    /* Original value used for the variable. Only set if the variable was
     * used in strings, see PresentationVariableBinding::value */
    lstr_t original_value;

    /* Whether the weak comparison took a value of another type, such as
     * the string "1.5" for the number 1.5. The value then stays: the
     * string "1.50" of the text of the number would change that use. */
    bool weak_match;

    /* Chaining to a new variable, created in result of a conflict.
     *
     * If the variable is used in multiple places, but deduced values do
     * not match, the conflict resolution will add new variables to hold
     * the different values.
     * These new variables must not match any existing names in any active
     * vars map, and must be reusable if multiple deduce values matches.
     *
     * For example:
     *  Resolving [ $(foo), $(foo), <$(foo)>] with [ 1, 2, <2> ] should yield:
     *   [ $(foo), $(foo~1), <$(foo~1)> ]
     *   and
     *     $(foo): 1
     *     $(foo~1): 2
     *
     * Chaining the conflicts directly in the original variable object makes
     * it easier to resolve them rather than adding them directly in the
     * active_vars map.
     */
    yaml_pack_variable_t *nullable conflict;
};

qvector_t(pack_var, yaml_pack_variable_t *nonnull);

/* Mapping from variable name, to deduced value */
qm_kvec_t(
    active_vars, lstr_t, yaml_pack_variable_t, qhash_lstr_hash,
    qhash_lstr_equal
);

qvector_t(active_vars, qm_t(active_vars));

/* }}} */
/* {{{ yaml_pack_override_t */

/* Node to override, when packing. */
typedef struct yaml_pack_override_node_t {
    /* Data related to the override.
     *
     * When beginning to pack an override, this is set to the original data,
     * the one replaced by the override on parsing.
     * When the AST is packed, this data is retrieved and the overridden data
     * is swapped and stored here.
     * Then, the override data is packed using those datas.
     */
    const yaml_data_t *nullable data;

    /* If the data has been found and retrieved. If false, the data has either
     * not yet been found while packing the AST, or the node has disappeared
     * from the AST.
     */
    bool found;
} yaml_pack_override_node_t;

qm_kvec_t(
    override_nodes, lstr_t, yaml_pack_override_node_t, qhash_lstr_hash,
    qhash_lstr_equal
);

/* Description of an override, used when packing.
 *
 * This object is used to properly pack overrides. It is the equivalent of
 * a yaml.PresentationOverride, but with a qm instead of an array, so that
 * nodes that were overridden can easily find the original value to repack.
 */
typedef struct yaml_pack_override_t {
    /* Mappings of absolute paths to override pack nodes.
     *
     * The paths are not the same as the ones in the presentation IOP. They
     * are absolute path, from the root document and not from the override's
     * root.
     *
     * This is needed in order to handle overrides of included data. The
     * path in the included data is relative from the root of its file, which
     * may be different from the path of the override nodes (for example,
     * if the override was done in a file that included a file including the
     * current file.
     * */
    qm_t(override_nodes) nodes;

    /** List of the absolute paths.
     *
     * Used to iterate on the nodes in the right order when repacking the
     * override objet.
     */
    qv_t(lstr) ordered_paths;

    /* Original override presentation object.
     */
    const yaml__presentation_override__t *nonnull presentation;
} yaml_pack_override_t;
qvector_t(pack_override, yaml_pack_override_t);

/* }}} */
/* {{{ yaml_pack_env_t */

#define YAML_STD_INDENT 2

/* State describing the state of the packing "cursor".
 *
 * This is used to properly insert newlines & indentations between every key,
 * sequence, data, comments, etc.
 */
typedef enum yaml_pack_state_t {
    /* Clean state for writing. This state is required before writing any
     * new data. */
    PACK_STATE_CLEAN,

    /* On sequence dash, ie the "-" of a new sequence element. */
    PACK_STATE_ON_DASH,

    /* On object key, ie the ":" of a new object key. */
    PACK_STATE_ON_KEY,

    /* On a newline */
    PACK_STATE_ON_NEWLINE,

    /* After having wrote data. */
    PACK_STATE_AFTER_DATA,
} yaml_pack_state_t;

qm_kvec_t(
    path_to_checksum, lstr_t, uint64_t, qhash_lstr_hash, qhash_lstr_equal
);

typedef struct yaml_pack_env_t {
    /* Write callback + priv data. */
    yaml_pack_writecb_f *write_cb;
    void *priv;

    /* Current packing state.
     *
     * Used to prettify the output by correctly transitioning between states.
     */
    yaml_pack_state_t state;

    /* Indent level (in number of spaces). */
    int indent_lvl;

    /* Set while the packer writes the variables and the override of an
     * include, which only the parser reads. */
    bool in_include_settings;

    /* Presentation data, if provided. */
    const yaml_presentation_t *nullable pres;

    /* Path from the root document.
     *
     * When packing the root document, this is equivalent to the current path.
     * However, when packing a subfile, this includes the path from the
     * including document.
     * To get the current path only, see yaml_pack_env_get_curpath.
     *
     * Absolute paths are used for overrides through includes, see
     * yaml_pack_override_t::absolute_path.
     */
    sb_t absolute_path;

    /* Start of current path being packed.
     *
     * This is the index of the start of the current path in the
     * absolute_path buffer.
     */
    unsigned current_path_pos;

    /* Error buffer. */
    sb_t err;

    /* Path to the output directory. */
    lstr_t outdirpath;

    /* Flags to use when creating subfiles. */
    unsigned file_flags;

    /* Mode to use when creating subfiles. */
    mode_t file_mode;

    /* Bitfield of yaml_pack_flags_t elements. */
    unsigned flags;

    /* Packed subfiles.
     *
     * Associates paths to created subfiles with a checksum of the file's
     * content. This is used to handle shared subfiles.
     */
    qm_t(path_to_checksum) *nullable subfiles;

    /** Information about overridden values.
     *
     * This is a *stack* of currently active overrides. The last element
     * is the most recent override, and matching overridden values should thus
     * be done in reverse order.
     */
    qv_t(pack_override) overrides;

    /** Information about substituted variables.
     *
     * This is a *stack* of currently active variables (i.e., variable names
     * that are handled by an override). The last element is the most recent
     * override, and matching variable values should thus be done in reverse
     * order.
     */
    qv_t(active_vars) active_vars;
} yaml_pack_env_t;

/* }}} */
/* }}} */
/* {{{ Utils */

static int t_yaml_pack_data(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data
);

static int do_write(yaml_pack_env_t *env, const void *_buf, int len)
{
    const uint8_t *buf = _buf;
    int pos = 0;

    while (pos < len) {
        int res;

        /* only a callback that sets errno asks to be called again */
        errno = 0;
        res = (*env->write_cb)(env->priv, buf + pos, len - pos, &env->err);
        if (res < 0) {
            if (ERR_RW_RETRIABLE(errno)) {
                continue;
            }
            return -1;
        }
        pos += res;
    }
    return len;
}

static int do_indent(yaml_pack_env_t *env)
{
    static lstr_t spaces = LSTR_IMMED("                                    ");
    int todo = env->indent_lvl;

    while (todo > 0) {
        int res;

        /* only a callback that sets errno asks to be called again */
        errno = 0;
        res = (*env->write_cb)(
            env->priv, spaces.s, MIN(spaces.len, todo), &env->err
        );
        if (res < 0) {
            if (ERR_RW_RETRIABLE(errno)) {
                continue;
            }
            return -1;
        }
        todo -= res;
    }

    env->state = PACK_STATE_CLEAN;

    return env->indent_lvl;
}

#define WRITE(data, len)                                                     \
    do {                                                                     \
        res += RETHROW(do_write(env, data, len));                            \
    } while (0)
#define PUTS(s) WRITE(s, strlen(s))
#define PUTLSTR(s) WRITE(s.data, s.len)

#define INDENT()                                                             \
    do {                                                                     \
        res += RETHROW(do_indent(env));                                      \
    } while (0)

#define GOTO_STATE(state)                                                    \
    do {                                                                     \
        res += RETHROW(yaml_pack_goto_state(env, PACK_STATE_##state));       \
    } while (0)

static int
yaml_pack_goto_state(yaml_pack_env_t *env, yaml_pack_state_t new_state)
{
    int res = 0;

    switch (env->state) {
    case PACK_STATE_CLEAN:
        switch (new_state) {
        case PACK_STATE_ON_NEWLINE:
            PUTS("\n");
            break;
        case PACK_STATE_AFTER_DATA:
        case PACK_STATE_CLEAN:
        case PACK_STATE_ON_DASH:
        case PACK_STATE_ON_KEY:
            break;
        };
        break;

    case PACK_STATE_ON_DASH:
        switch (new_state) {
        case PACK_STATE_CLEAN:
        case PACK_STATE_ON_KEY:
        case PACK_STATE_ON_DASH:
            /* a key or seq dash is put on the same line as the seq dash */
            PUTS(" ");
            break;
        case PACK_STATE_ON_NEWLINE:
            PUTS("\n");
            break;
        case PACK_STATE_AFTER_DATA:
            break;
        };
        break;

    case PACK_STATE_ON_KEY:
        switch (new_state) {
        case PACK_STATE_CLEAN:
            PUTS(" ");
            break;
        case PACK_STATE_ON_NEWLINE:
            PUTS("\n");
            break;
        case PACK_STATE_ON_DASH:
        case PACK_STATE_ON_KEY:
            /* a seq dash or a new key is put on a newline after the key */
            PUTS("\n");
            INDENT();
            break;
        case PACK_STATE_AFTER_DATA:
            break;
        };
        break;

    case PACK_STATE_ON_NEWLINE:
        switch (new_state) {
        case PACK_STATE_CLEAN:
        case PACK_STATE_ON_DASH:
        case PACK_STATE_ON_KEY:
            INDENT();
            break;
        case PACK_STATE_ON_NEWLINE:
        case PACK_STATE_AFTER_DATA:
            break;
        };
        break;

    case PACK_STATE_AFTER_DATA:
        switch (new_state) {
        case PACK_STATE_ON_NEWLINE:
            PUTS("\n");
            break;
        case PACK_STATE_CLEAN:
            PUTS(" ");
            break;
        case PACK_STATE_ON_DASH:
        case PACK_STATE_ON_KEY:
            PUTS("\n");
            INDENT();
            break;
        case PACK_STATE_AFTER_DATA:
            break;
        };
        break;
    }

    env->state = new_state;

    return res;
}

static int yaml_pack_tag(yaml_pack_env_t *nonnull env, const lstr_t tag)
{
    int res = 0;

    if (tag.s) {
        GOTO_STATE(CLEAN);
        PUTS("!");
        PUTLSTR(tag);
        env->state = PACK_STATE_AFTER_DATA;
    }

    return res;
}

static yaml_pack_override_node_t *nullable
yaml_pack_env_find_override(yaml_pack_env_t *nonnull env)
{
    t_scope;
    lstr_t abspath;

    if (env->overrides.len == 0) {
        return NULL;
    }

    abspath = LSTR_SB_V(&env->absolute_path);
    tab_for_each_pos_rev(ov_pos, &env->overrides) {
        yaml_pack_override_t *override = &env->overrides.tab[ov_pos];
        int qm_pos;

        qm_pos = qm_find(override_nodes, &override->nodes, &abspath);
        if (qm_pos >= 0) {
            return &override->nodes.values[qm_pos];
        }
    }

    return NULL;
}

const yaml_presentation_t *nonnull
t_yaml_doc_pres_to_map(const yaml__document_presentation__t *nonnull doc_pres)
{
    yaml_presentation_t *pres = t_new(yaml_presentation_t, 1);

    t_qm_init(yaml_pres_node, &pres->nodes, 0);
    tab_for_each_ptr(mapping, &doc_pres->mappings) {
        int res;

        res = qm_add(
            yaml_pres_node, &pres->nodes, &mapping->path, &mapping->node
        );
        assert(res >= 0);
    }

    return pres;
}

static int t_yaml_pack_data_with_doc_pres(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    const yaml__document_presentation__t *nonnull doc_pres
)
{
    const yaml_presentation_t *pres;
    unsigned current_path_pos;
    int res;

    pres = t_yaml_doc_pres_to_map(doc_pres);

    current_path_pos = env->absolute_path.len;

    SWAP(const yaml_presentation_t *, pres, env->pres);
    SWAP(unsigned, current_path_pos, env->current_path_pos);

    res = t_yaml_pack_data(env, data);

    SWAP(unsigned, current_path_pos, env->current_path_pos);
    SWAP(const yaml_presentation_t *, pres, env->pres);

    return res;
}

/* }}} */
/* {{{ Presentation */

/* XXX: need a prototype declaration to specify the __attr_printf__ */
static int yaml_pack_env_push_path(
    yaml_pack_env_t *nullable env, const char *fmt, ...
) __attr_printf__(2, 3);

static int
yaml_pack_env_push_path(yaml_pack_env_t *nullable env, const char *fmt, ...)
{
    int prev_len;
    va_list args;

    if (!env->pres) {
        return 0;
    }

    prev_len = env->absolute_path.len;
    va_start(args, fmt);
    sb_addvf(&env->absolute_path, fmt, args);
    va_end(args);

    return prev_len;
}

static int
yaml_pack_env_push_path_key(yaml_pack_env_t *nonnull env, lstr_t key)
{
    int prev_len;

    if (!env->pres) {
        return 0;
    }

    prev_len = env->absolute_path.len;
    sb_add_yaml_path_key(&env->absolute_path, key);

    return prev_len;
}

static void
yaml_pack_env_pop_path(yaml_pack_env_t *nullable env, int prev_len)
{
    if (!env->pres) {
        return;
    }

    sb_clip(&env->absolute_path, prev_len);
}

static lstr_t yaml_pack_env_get_curpath(const yaml_pack_env_t *nonnull env)
{
    return LSTR_PTR_V(
        env->absolute_path.data + env->current_path_pos,
        env->absolute_path.data + env->absolute_path.len
    );
}

static const yaml__presentation_node__t *nullable
yaml_pack_env_get_pres_node(yaml_pack_env_t *nonnull env)
{
    lstr_t path = yaml_pack_env_get_curpath(env);

    assert(env->pres);
    return qm_get_def_safe(yaml_pres_node, &env->pres->nodes, &path, NULL);
}

static int
yaml_pack_empty_lines(yaml_pack_env_t *nonnull env, uint8_t nb_lines)
{
    int res = 0;

    if (nb_lines == 0) {
        return 0;
    }

    GOTO_STATE(ON_NEWLINE);
    for (uint8_t i = 0; i < nb_lines; i++) {
        PUTS("\n");
    }

    return res;
}

static int yaml_pack_pres_node_prefix(
    yaml_pack_env_t *nonnull env,
    const yaml__presentation_node__t *nullable node
)
{
    int res = 0;

    if (!node) {
        return 0;
    }

    res += yaml_pack_empty_lines(env, node->empty_lines);

    if (node->prefix_comments.len == 0) {
        return 0;
    }
    GOTO_STATE(ON_NEWLINE);
    tab_for_each_entry(comment, &node->prefix_comments) {
        GOTO_STATE(CLEAN);

        PUTS("# ");
        PUTLSTR(comment);
        PUTS("\n");
        env->state = PACK_STATE_ON_NEWLINE;
    }

    return res;
}

static int yaml_pack_pres_node_inline(
    yaml_pack_env_t *nonnull env,
    const yaml__presentation_node__t *nullable node
)
{
    int res = 0;

    if (node && node->inline_comment.len > 0) {
        GOTO_STATE(CLEAN);
        PUTS("# ");
        PUTLSTR(node->inline_comment);
        PUTS("\n");
        env->state = PACK_STATE_ON_NEWLINE;
    }

    return res;
}

/* }}} */
/* {{{ Pack scalar */

/* ints:   sign, 20 digits, and NUL -> 22
 * double: sign, digit, dot, 17 digits, e, sign, up to 3 digits NUL -> 25
 */
#define IBUF_LEN 25

/* Whether a reader can take an unquoted string as a boolean, a null, a
 * number or a date: the parser itself, YAML 1.2 readers, or YAML 1.1
 * readers.
 *
 * \p s must not be empty.
 */
static bool yaml_string_is_ambiguous(const lstr_t s)
{
    /* the YAML 1.1 booleans, and its value key */
    static const lstr_t yaml_1_1_keywords[] = {
        LSTR_IMMED("y"),  LSTR_IMMED("yes"), LSTR_IMMED("n"),
        LSTR_IMMED("no"), LSTR_IMMED("on"),  LSTR_IMMED("off"),
        LSTR_IMMED("="),
    };
    pstream_t ps = ps_initlstr(&s);
    yaml_scalar_t scalar;

    if (yaml_parse_special_scalar(s, &scalar) >= 0 ||
        yaml_parse_numeric_scalar(s, &scalar) >= 0)
    {
        return true;
    }
    carray_for_each_ptr(keyword, yaml_1_1_keywords) {
        if (lstr_ascii_iequal(s, *keyword)) {
            return true;
        }
    }

    /* numbers, dates and times, "+.inf" or "-.inf" */
    if (ps_skipc(&ps, '+') >= 0 || ps_skipc(&ps, '-') >= 0) {
        /* the Go readers drop each '_' of a number: "+_1" is 1 */
        while (ps_skipc(&ps, '_') >= 0) {
        }
        if (ps_peekc(ps) == '.') {
            return true;
        }
    } else {
        IGNORE(ps_skipc(&ps, '.'));
    }
    return isdigit(ps_peekc(ps));
}

static bool yaml_string_must_be_quoted(
    const lstr_t s, const yaml__presentation_node__t *nullable pres,
    bool in_flow, bool standard
)
{
    /* '%', ',', '@', ']', '`' and '}' cannot start a plain scalar in
     * standard YAML, and '?' cannot in a flow collection. The parser accepts
     * them all. Quote '?' in block context too: it is simpler. */
    static ctype_desc_t const yaml_std_invalid_start = {{
        0x00000000,
        0x80001020,
        0x20000001,
        0x20000001,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    /* ',', '[', ']', '{' and '}' */
    static ctype_desc_t const yaml_flow_indicators = {{
        0x00000000,
        0x00001000,
        0x28000000,
        0x28000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    /* '!', '&', '*', '-', '"', '\'', '.', '|' and '>' have special YAML
     * meaning.
     * Technically, '-' is only forbidden if followed by a space,
     * but it is simpler that way.
     * Also forbid starting with '[' or '{'. In YAML, this indicates inline
     * JSON, which we do not handle in our parser, but would render the YAML
     * invalid for other parsers.
     */
    static ctype_desc_t const yaml_invalid_raw_string_start = {{
        0x00000000,
        0x400064c6,
        0x08000000,
        0x18000000,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};
    /* printable ascii characters minus ':' and '#'. Also should be
     * followed by space to be forbidden, but simpler that way. DEL is not
     * printable: YAML forbids it. */
    static ctype_desc_t const yaml_raw_string_contains = {{
        0x00000000,
        0xfbfffff7,
        0xffffffff,
        0x7fffffff,
        0x00000000,
        0x00000000,
        0x00000000,
        0x00000000,
    }};

    if (s.len == 0) {
        return true;
    }

    if (pres && pres->quoted) {
        return true;
    }

    /* If string is a template, only quote if the template contains an
     * escaped var */
    if (pres && pres->tpl) {
        if (pres->tpl->variables_bitmap.len > 0) {
            return true;
        }
    } else {
        /* If not a template, use of '$(' must be escaped, and thus quoted. */
        if (lstr_contains(s, LSTR("$("))) {
            return true;
        }
    }

    /* cannot start with those characters */
    if (ctype_desc_contains(&yaml_invalid_raw_string_start, s.s[0])) {
        return true;
    }
    /* cannot contain those characters */
    if (!lstr_match_ctype(s, &yaml_raw_string_contains)) {
        return true;
    }
    /* cannot start or end with a space */
    if (lstr_startswith(s, LSTR(" ")) || lstr_endswith(s, LSTR(" "))) {
        return true;
    }
    /* the parser reads "null" in any letter case */
    if (lstr_equal(s, LSTR("~")) || lstr_ascii_iequal(s, LSTR("null"))) {
        return true;
    }
    /* In standard mode, also quote these strings:
     *  - a string that a reader takes as another type;
     *  - a string that standard YAML forbids unquoted;
     *  - "<<", which a standard reader takes as a merge key.
     */
    if (standard && (yaml_string_is_ambiguous(s) ||
                     ctype_desc_contains(&yaml_std_invalid_start, s.s[0]) ||
                     lstr_equal(s, YAML_MERGE_KEY)))
    {
        return true;
    }
    if (in_flow) {
        pstream_t ps = ps_initlstr(&s);

        if (ps_has_char_in_ctype(&ps, &yaml_flow_indicators)) {
            return true;
        }
    }

    return false;
}

/* Whether a non-ASCII code point can be written as is in a quoted string.
 * The C1 controls, the line and paragraph separators, and the characters
 * that YAML does not allow in a document are escaped. The caller writes
 * U+FFFD in place of a surrogate.
 */
static bool yaml_non_ascii_char_is_printable(int c)
{
    return c >= 0xa0 &&                  /* C1 controls */
           c != 0x2028 && c != 0x2029 && /* line, paragraph separators */
           c != 0xfeff &&                /* byte order mark */
           c != 0xfffe && c != 0xffff;   /* non-characters */
}

static int yaml_pack_quoted_string(
    yaml_pack_env_t *env, lstr_t val,
    const yaml__presentation_node__t *nullable pres
)
{
    int res = 0;
    bool standard = env->flags & YAML_PACK_STANDARD;
    pstream_t ps;
    qv_t(u8) bitmap;
    qv_t(u8) *var_bitmap = NULL;
    int var_pos = 0;

    if (pres && pres->tpl) {
        qv_init_static_tab(&bitmap, &pres->tpl->variables_bitmap);
        var_bitmap = &bitmap;
    }

    ps = ps_initlstr(&val);
    PUTS("\"");
    while (!ps_done(&ps)) {
        /* r:32-126 -s:'\\"$' */
        static ctype_desc_t const safe_chars = {{
            0x00000000,
            0xffffffeb,
            0xefffffff,
            0x7fffffff,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
        }};
        const uint8_t *p = ps.b;
        pstream_t uc_start;
        size_t nbchars;
        int c;

        nbchars = ps_skip_span(&ps, &safe_chars);
        WRITE(p, nbchars);

        if (ps_done(&ps)) {
            break;
        }

        /* Assume broken utf-8 is mixed latin1. ps_getuc() decodes some
         * invalid sequences to values above U+10FFFF: they are broken
         * too. */
        uc_start = ps;
        c = ps_getuc(&ps);
        if (unlikely(c < 0 || c > UNICODE_CODEPOINT_MAX)) {
            ps = uc_start;
            c = ps_getc(&ps);
        } else if (standard && 0xd800 <= c && c <= 0xdfff) {
            /* A surrogate is not valid Unicode: libyaml and the Go libraries
             * refuse it, even escaped. Write U+FFFD in its place. */
            PUTS("\xef\xbf\xbd");
            continue;
        } else if (standard && yaml_non_ascii_char_is_printable(c)) {
            char utf8[4];

            /* Encode the character again: the input can use a longer form
             * than UTF-8 allows. */
            WRITE(utf8, __pstrputuc(utf8, c));
            continue;
        }
        switch (c) {
        case '$':
            if (ps_peekc(ps) != '(') {
                PUTS("$");
                break;
            }
            ps_skip(&ps, 1);

            /* If in a template, we need to quote '$'. Otherwise, we must
             * keep it as is if it is a variable */
            if (var_bitmap) {
                var_pos++;

                if (var_bitmap_test_bit(var_bitmap, var_pos - 1)) {
                    PUTS("$(");
                    break;
                }
            }
            if (standard) {
                PUTS("\\u0024(");
            } else {
                PUTS("\\$(");
            }
            break;
        case '"':
            PUTS("\\\"");
            break;
        case '\\':
            PUTS("\\\\");
            break;
        case '\a':
            PUTS("\\a");
            break;
        case '\b':
            PUTS("\\b");
            break;
        case '\e':
            PUTS("\\e");
            break;
        case '\f':
            PUTS("\\f");
            break;
        case '\n':
            PUTS("\\n");
            break;
        case '\r':
            PUTS("\\r");
            break;
        case '\t':
            PUTS("\\t");
            break;
        case '\v':
            PUTS("\\v");
            break;
        default: {
            char ibuf[IBUF_LEN];

            /* Above U+FFFF, write a surrogate pair, as IOP JSON does. No
             * released parser reads "\U", and the parsers of 2024.6 and
             * later read a pair. */
            WRITE(ibuf, unicode_escape(ibuf, c));
        } break;
        }
    }
    PUTS("\"");

    return res;
}

/* In a flow collection, ',', '[', ']', '{' and '}' end an unquoted string:
 * set \p in_flow there. */
static int yaml_pack_string(
    yaml_pack_env_t *env, lstr_t val,
    const yaml__presentation_node__t *nullable pres, bool in_flow
)
{
    if (!yaml_string_must_be_quoted(
            val, pres, in_flow, env->flags & YAML_PACK_STANDARD
        ))
    {
        return do_write(env, val.s, val.len);
    }

    return yaml_pack_quoted_string(env, val, pres);
}

/* Quote a key that the parser would not read back as the same key. */
static int
yaml_pack_key(yaml_pack_env_t *nonnull env, const yaml_key_data_t *nonnull kd)
{
    lstr_t key = kd->key;

    if (kd->is_merge_key) {
        return do_write(env, key.s, key.len);
    }
    /* An unquoted "<<" would read back as a merge key. In standard mode, a
     * key that a reader could take as another type is quoted too. */
    if (key.len == 0 || !lstr_match_ctype(key, &ctype_yaml_key_chars) ||
        !yaml_key_is_valid(key) || lstr_equal(key, YAML_MERGE_KEY) ||
        (env->flags & YAML_PACK_STANDARD && yaml_string_is_ambiguous(key)))
    {
        return yaml_pack_quoted_string(env, key, NULL);
    }

    return do_write(env, key.s, key.len);
}

/* XXX: If modifying this function, changes must be reflected in
 * t_yaml_scalar_to_string.
 */
static int yaml_pack_scalar(
    yaml_pack_env_t *nonnull env, const yaml_scalar_t *nonnull scalar,
    const yaml__presentation_node__t *nullable pres, bool in_flow
)
{
    int res = 0;
    char ibuf[IBUF_LEN];

    if (unlikely(
            scalar->type == YAML_SCALAR_NULL && pres && pres->empty_null
        ))
    {
        if (env->state == PACK_STATE_ON_NEWLINE) {
            /* This can happen if the previous data had an inline comment
             * for example. Do not do anything and stay in state ON_NEWLINE,
             * moving to state AFTER_DATA would add another invalid newline.
             */
            return 0;
        }
        /* Empty null scalar. Do not write anything, and mark the state as
         * AFTER_DATA. */
        goto end;
    }

    GOTO_STATE(CLEAN);

    switch (scalar->type) {
    case YAML_SCALAR_STRING:
        /* The parser reads the text of a number or a boolean back with that
         * text, so a string made of that text stays plain where only the
         * parser reads it: a variable that a string field and a number
         * field share then reads back in both. */
        if (env->in_include_settings && scalar->text.s &&
            lstr_equal(scalar->text, scalar->s))
        {
            WRITE(scalar->s.s, scalar->s.len);
            break;
        }
        res += yaml_pack_string(env, scalar->s, pres, in_flow);
        break;

    case YAML_SCALAR_DOUBLE: {
        int inf = isinf(scalar->d);

        if (inf == 1) {
            PUTS(".Inf");
        } else if (inf == -1) {
            PUTS("-.Inf");
        } else if (isnan(scalar->d)) {
            PUTS(".NaN");
        } else {
            char buf[YAML_DOUBLE_LEN];
            lstr_t d = yaml_format_double(scalar->d, buf);

            WRITE(d.s, d.len);
        }
    } break;

    case YAML_SCALAR_UINT:
        WRITE(ibuf, sprintf(ibuf, "%ju", scalar->u));
        break;

    case YAML_SCALAR_INT:
        WRITE(ibuf, sprintf(ibuf, "%jd", scalar->i));
        break;

    case YAML_SCALAR_BOOL:
        if (scalar->b) {
            PUTS("true");
        } else {
            PUTS("false");
        }
        break;

    case YAML_SCALAR_NULL:
        PUTS("~");
        break;

    case YAML_SCALAR_BYTES: {
        SB_1k(sb);

        sb_add_lstr_b64(&sb, scalar->s, -1);
        res += yaml_pack_string(env, LSTR_SB_V(&sb), pres, in_flow);
    } break;
    }

end:
    env->state = PACK_STATE_AFTER_DATA;

    return res;
}

/* }}} */
/* {{{ Pack sequence */

static int
t_yaml_pack_seq(yaml_pack_env_t *nonnull env, const yaml_seq_t *nonnull seq)
{
    int res = 0;

    tab_for_each_pos(pos, &seq->datas) {
        const yaml__presentation_node__t *node = NULL;
        const yaml_data_t *data = &seq->datas.tab[pos];
        yaml_pack_override_node_t *override = NULL;
        int path_len = 0;

        if (env->pres) {
            path_len = yaml_pack_env_push_path(env, "[%d]", pos);
            node = yaml_pack_env_get_pres_node(env);
        } else if (pos < seq->pres_nodes.len && seq->pres_nodes.tab[pos]) {
            node = seq->pres_nodes.tab[pos];
        }

        override = yaml_pack_env_find_override(env);
        if (override && likely(!override->data)) {
            /* The node was added by an override. Save it in the override
             * data, and ignore the node. */
            logger_trace(
                &_G.logger, 2, "not packing overridden data in path `%*pM`",
                LSTR_FMT_ARG(yaml_pack_env_get_curpath(env))
            );
            override->data = data;
            override->found = true;
            goto next;
        }

        res += yaml_pack_pres_node_prefix(env, node);

        GOTO_STATE(ON_DASH);
        PUTS("-");

        env->indent_lvl += YAML_STD_INDENT;
        res += yaml_pack_pres_node_inline(env, node);
        res += RETHROW(t_yaml_pack_data(env, data));
        env->indent_lvl -= YAML_STD_INDENT;

    next:
        yaml_pack_env_pop_path(env, path_len);
    }

    if (res == 0) {
        /* XXX: This can happen if all elements come from an override: in
         * that case, pack an empty array. */
        GOTO_STATE(CLEAN);
        PUTS("[]");
        env->state = PACK_STATE_AFTER_DATA;
        return res;
    }

    return res;
}

/* }}} */
/* {{{ Pack object */

static int t_yaml_pack_key_data(
    yaml_pack_env_t *nonnull env, const yaml_key_data_t *nonnull kd
)
{
    int res = 0;
    int path_len = 0;
    const yaml__presentation_node__t *node;
    yaml_pack_override_node_t *override = NULL;

    if (env->pres) {
        path_len = yaml_pack_env_push_path_key(env, kd->key);
        node = yaml_pack_env_get_pres_node(env);
    } else {
        node = kd->key_presentation;
    }

    override = yaml_pack_env_find_override(env);
    if (override && likely(!override->data)) {
        /* The node was added by an override. Save it in the override
         * data, and ignore the node. */
        logger_trace(
            &_G.logger, 2, "not packing overridden data in path `%*pM`",
            LSTR_FMT_ARG(yaml_pack_env_get_curpath(env))
        );
        override->data = &kd->data;
        override->found = true;
        goto end;
    }

    res += yaml_pack_pres_node_prefix(env, node);

    GOTO_STATE(ON_KEY);
    res += RETHROW(yaml_pack_key(env, kd));
    PUTS(":");

    /* for scalars, we put the inline comment after the value:
     *  key: val # comment
     */
    env->indent_lvl += YAML_STD_INDENT;
    res += yaml_pack_pres_node_inline(env, node);
    res += RETHROW(t_yaml_pack_data(env, &kd->data));
    env->indent_lvl -= YAML_STD_INDENT;

end:
    yaml_pack_env_pop_path(env, path_len);

    return res;
}

qm_kvec_t(
    key_to_data, lstr_t, const yaml_data_t *nullable, qhash_lstr_hash,
    qhash_lstr_equal
);
qvector_t(elems, qm_t(key_to_data));
qvector_t(qv_kd, qv_t(yaml_key_data));

static void t_merge_elems_to_data(
    qv_t(qv_kd) *nonnull objs, bool has_only_merge_key,
    yaml_data_t *nonnull out
)
{
    yaml_data_t merge_data;
    qv_t(yaml_key_data) *last_elem = NULL;

    assert(objs->len > 0);

    if (!has_only_merge_key && objs->len > 0) {
        last_elem = &objs->tab[objs->len - 1];
        objs->len--;
    }

    if (objs->len == 1) {
        t_yaml_data_new_obj2(&merge_data, &objs->tab[0]);
    } else {
        t_yaml_data_new_seq(&merge_data, objs->len);
        tab_for_each_ptr(kds, objs) {
            yaml_data_t data;

            t_yaml_data_new_obj2(&data, kds);
            yaml_seq_add_data(&merge_data, data);
        }
    }

    t_yaml_data_new_obj(out, last_elem ? last_elem->len + 1 : 1);
    yaml_obj_add_field(out, YAML_MERGE_KEY, merge_data);
    /* the only key that the packer writes as a merge key */
    out->obj->fields.tab[0].is_merge_key = true;
    if (last_elem) {
        qv_extend_tab(&out->obj->fields, last_elem);
    }
}

static void t_yaml_build_obj_with_merge_keys(
    const yaml_obj_t *nonnull obj,
    const yaml__presentation_merge_key__t *nonnull pres,
    yaml_data_t *nonnull out
)
{
    qv_t(yaml_key_data) *fields = NULL;
    qm_t(key_to_data) ast_map;
    qv_t(elems) elems;
    qv_t(qv_kd) objs;
    bool has_only_merge_key = pres->has_only_merge_key;

    /* Build key => data for current AST. */
    t_qm_init(key_to_data, &ast_map, obj->fields.len);
    tab_for_each_ptr(kd, &obj->fields) {
        int pos;

        pos = qm_add(key_to_data, &ast_map, &kd->key, &kd->data);
        assert(pos >= 0);
    }

    /* Build map of key => data for every element. If original data is
     * missing, get it from the AST. */
    t_qv_init(&elems, pres->elements.len);
    tab_for_each_ptr(elem, &pres->elements) {
        qm_t(key_to_data) *map = qv_growlen(&elems, 1);

        t_qm_init(key_to_data, map, elem->keys.len);
        tab_for_each_ptr(elem_key, &elem->keys) {
            const yaml_data_t *elem_data = NULL;
            int ast_pos;
            int pos;

            /* make sure key still exists in AST. Otherwise, it means the ast
             * was modified since the presentation generation, so ignore this
             * key. */
            ast_pos = qm_find_safe(key_to_data, &ast_map, &elem_key->key);
            if (ast_pos < 0) {
                continue;
            }

            if (elem_key->original_data) {
                yaml_data_t *_elem_data = t_new(yaml_data_t, 1);

                t_iop_data_to_yaml(elem_key->original_data, _elem_data);
                elem_data = _elem_data;
            } else {
                SWAP(const yaml_data_t *, elem_data, ast_map.values[ast_pos]);
            }
            pos = qm_add(key_to_data, map, &elem_key->key, elem_data);
            assert(pos >= 0);
        }
    }

    /* Then, iterate on every element but the last one. For every field,
     * get the earliest value of this field by looking in the elements in
     * increasing order. Repeat.
     */
    t_qv_init(&objs, elems.len);
    for (int pos = 0; pos < elems.len; pos++) {
        const yaml__presentation_merge_key_elem__t *elem;
        qm_t(key_to_data) *elem_map = &elems.tab[pos];

        qm_for_each_key_value_p(key_to_data, key, value, elem_map) {
            for (int pos2 = pos + 1; pos2 < elems.len; pos2++) {
                qm_t(key_to_data) *map2 = &elems.tab[pos2];
                int map_pos;

                map_pos = qm_find_safe(key_to_data, map2, &key);
                if (map_pos >= 0) {
                    SWAP(
                        const yaml_data_t *nullable, *value,
                        map2->values[map_pos]
                    );
                    break;
                }
            }
        }

        /* Build an object with those values */
        elem = &pres->elements.tab[pos];
        fields = qv_growlen(&objs, 1);
        t_qv_init(fields, elem->keys.len);
        tab_for_each_ptr(key, &elem->keys) {
            const yaml_data_t *nullable val;

            val = qm_get_def(key_to_data, elem_map, &key->key, NULL);
            if (val) {
                yaml_key_data_t *kd = qv_growlen(fields, 1);

                p_clear(kd, 1);
                kd->key = key->key;
                kd->data = *val;
            }
        }
        if (fields->len == 0) {
            qv_remove_last(&objs);
            if (pos == elems.len - 1 && !has_only_merge_key) {
                has_only_merge_key = true;
            }
        }
    }

    /* If some values are left, it means the AST changed before repack. Add
     * it to the last element if inlined, or create a a new inlined one. */
    tab_for_each_ptr(obj_kd, &obj->fields) {
        const yaml_data_t *value;

        value = qm_get_def(key_to_data, &ast_map, &obj_kd->key, NULL);
        if (value) {
            yaml_key_data_t *kd;

            if (has_only_merge_key) {
                fields = qv_growlen(&objs, 1);
                t_qv_init(fields, 0);
                has_only_merge_key = false;
            } else {
                fields = &objs.tab[objs.len - 1];
            }

            kd = qv_growlen(fields, 1);
            p_clear(kd, 1);
            kd->key = obj_kd->key;
            kd->data = *value;
        }
    }

    t_merge_elems_to_data(&objs, has_only_merge_key, out);
}

/* Whether the packer writes the merge key that the presentation data
 * records. The parser applies the sources of a merge key last-wins, but
 * YAML 1.1 readers first-wins: in standard mode, if two sources set the
 * same key, write the merged object. Both apply the keys after the merge
 * key last. */
static bool yaml_pack_keeps_merge_key(
    const yaml_pack_env_t *nonnull env,
    const yaml__presentation_node__t *nullable pres
)
{
    t_scope;
    const yaml__presentation_merge_key__t *merge_key;
    int nb_sources;
    qh_t(lstr) keys;

    if (!pres || !pres->merge_key) {
        return false;
    }
    if (!(env->flags & YAML_PACK_STANDARD)) {
        return true;
    }

    merge_key = pres->merge_key;
    nb_sources = merge_key->elements.len;
    /* the last element holds the keys after the merge key */
    if (!merge_key->has_only_merge_key) {
        nb_sources--;
    }
    t_qh_init(lstr, &keys, 0);
    for (int i = 0; i < nb_sources; i++) {
        tab_for_each_ptr(elem_key, &merge_key->elements.tab[i].keys) {
            if (qh_add(lstr, &keys, &elem_key->key) < 0) {
                return false;
            }
        }
    }

    return true;
}

static int t_yaml_pack_obj(
    yaml_pack_env_t *nonnull env, const yaml_obj_t *nonnull obj,
    const yaml__presentation_node__t *nullable pres
)
{
    int res = 0;

    if (obj->fields.len == 0) {
        goto empty;
    } else if (unlikely(yaml_pack_keeps_merge_key(env, pres))) {
        yaml_data_t data;

        t_yaml_build_obj_with_merge_keys(obj, pres->merge_key, &data);

        res += RETHROW(t_yaml_pack_data_with_doc_pres(
            env, &data, pres->merge_key->presentation
        ));
    } else if (unlikely(env->pres && pres && pres->merge_key)) {
        yaml_data_t data;

        /* Standard mode writes the merged object: see
         * yaml_pack_keeps_merge_key(). The presentation of its content is
         * under its merge key. The keys after the merge key keep theirs,
         * since their paths do not change, but the keys of the sources lose
         * theirs. */
        t_yaml_data_new_obj(&data, obj->fields.len);
        qv_extend_tab(&data.obj->fields, &obj->fields);
        res += RETHROW(t_yaml_pack_data_with_doc_pres(
            env, &data, pres->merge_key->presentation
        ));
    } else {
        tab_for_each_ptr(pair, &obj->fields) {
            res += RETHROW(t_yaml_pack_key_data(env, pair));
        }

        if (res == 0) {
            /* XXX: This can happen if all keys come from an override: in
             * that case, pack an empty object. */
            goto empty;
        }
    }

    return res;

empty:
    GOTO_STATE(CLEAN);
    PUTS("{}");
    env->state = PACK_STATE_AFTER_DATA;
    return res;
}

/* }}} */
/* {{{ Pack flow */

static int yaml_pack_flow_data(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    bool can_omit_brackets
);

static int yaml_pack_flow_seq(
    yaml_pack_env_t *nonnull env, const yaml_seq_t *nonnull seq
)
{
    int res = 0;

    if (seq->datas.len == 0) {
        PUTS("[]");
        return res;
    }

    PUTS("[ ");
    tab_for_each_pos(pos, &seq->datas) {
        const yaml_data_t *data = &seq->datas.tab[pos];
        int path_len;

        if (pos > 0) {
            PUTS(", ");
        }
        path_len = yaml_pack_env_push_path(env, "[%d]", pos);
        res += RETHROW(yaml_pack_flow_data(env, data, true));
        yaml_pack_env_pop_path(env, path_len);
    }
    PUTS(" ]");

    return res;
}

/* can_omit_brackets is used to prevent the packing of a single key object
 * inside an object:
 *   a: b: v
 * which is not valid.
 */
static int yaml_pack_flow_obj(
    yaml_pack_env_t *nonnull env, const yaml_obj_t *nonnull obj,
    bool can_omit_brackets
)
{
    int res = 0;
    bool omit_brackets;

    if (obj->fields.len == 0) {
        PUTS("{}");
        return res;
    }

    omit_brackets = can_omit_brackets && obj->fields.len == 1;
    if (!omit_brackets) {
        PUTS("{ ");
    }
    tab_for_each_pos(pos, &obj->fields) {
        const yaml_key_data_t *kd = &obj->fields.tab[pos];
        int path_len;

        if (pos > 0) {
            PUTS(", ");
        }
        res += RETHROW(yaml_pack_key(env, kd));
        PUTS(": ");
        path_len = yaml_pack_env_push_path_key(env, kd->key);
        res += RETHROW(yaml_pack_flow_data(env, &kd->data, false));
        yaml_pack_env_pop_path(env, path_len);
    }
    if (!omit_brackets) {
        PUTS(" }");
    }

    return res;
}

static int yaml_pack_flow_data(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    bool can_omit_brackets
)
{
    int res = 0;

    /* This is guaranteed by the yaml_data_can_use_flow_mode check. */
    assert(!data->tag.s);

    switch (data->type) {
    case YAML_DATA_SCALAR: {
        const yaml__presentation_node__t *node;

        if (env->pres) {
            int path_len = yaml_pack_env_push_path(env, "!");

            node = yaml_pack_env_get_pres_node(env);
            yaml_pack_env_pop_path(env, path_len);
        } else {
            node = data->presentation;
        }
        res += RETHROW(yaml_pack_scalar(env, &data->scalar, node, true));
    } break;
    case YAML_DATA_SEQ:
        res += RETHROW(yaml_pack_flow_seq(env, data->seq));
        break;
    case YAML_DATA_OBJ:
        res += RETHROW(yaml_pack_flow_obj(env, data->obj, can_omit_brackets));
        break;
    }
    env->state = PACK_STATE_CLEAN;

    return res;
}

/* }}} */
/* {{{ Flow packable helpers */

static bool
yaml_env_path_contains_overrides(const yaml_pack_env_t *nonnull env)
{
    t_scope;
    lstr_t abspath;

    abspath = LSTR_SB_V(&env->absolute_path);
    tab_for_each_ptr(override, &env->overrides) {
        qm_for_each_key(override_nodes, key, &override->nodes) {
            if (lstr_startswith(key, abspath)) {
                return true;
            }
        }
    }

    return false;
}

static bool yaml_data_contains_tags(
    const yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data
)
{
    if (data->tag.s) {
        return true;
    }

    switch (data->type) {
    case YAML_DATA_SCALAR:
        /* The packer writes binary data with the "!bin" tag, except in
         * standard mode. */
        return data->scalar.type == YAML_SCALAR_BYTES &&
               !(env->flags & YAML_PACK_STANDARD);
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            if (yaml_data_contains_tags(env, elem)) {
                return true;
            }
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            if (yaml_data_contains_tags(env, &kd->data)) {
                return true;
            }
        }
        break;
    }

    return false;
}

/** Make sure the data can be packed using flow mode.
 *
 * Flow mode is incompatible with the use of tags. If any data inside the
 * provided data has tags, flow mode cannot be used.
 */
static bool yaml_env_data_can_use_flow_mode(
    const yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data
)
{
    /* If the flow data contains overrides, it cannot be packed into flow
     * mode. This isn't a hard limitation, but not implemented for the moment
     * because:
     *  * the use case seems limited
     *  * this would complicate the flow packing a lot, as it only handles
     *    the presentation of the scalars (quotes), not the comments or the
     *    overrides.
     */
    if (yaml_env_path_contains_overrides(env)) {
        return false;
    }

    /* Recursing through the data to find out if it can be packed in a certain
     * way isn't ideal... This is acceptable here because flow data are
     * usually very small, and in the worst case, the whole data is in flow
     * mode, so we only go through the data twice.
     */
    if (yaml_data_contains_tags(env, data)) {
        return false;
    }

    return true;
}

/* }}} */
/* {{{ Pack override */

static void t_iop_pres_override_to_pack_override(
    const yaml_pack_env_t *nonnull env,
    const yaml__presentation_override__t *nonnull pres,
    yaml_pack_override_t *out
)
{
    p_clear(out, 1);

    out->presentation = pres;
    t_qm_init(override_nodes, &out->nodes, pres->nodes.len);
    t_qv_init(&out->ordered_paths, pres->nodes.len);

    tab_for_each_ptr(node, &pres->nodes) {
        yaml_pack_override_node_t pack_node;
        yaml_data_t *data = NULL;
        lstr_t path;
        int res;

        if (node->original_data) {
            data = t_new(yaml_data_t, 1);
            t_iop_data_to_yaml(node->original_data, data);
        }
        p_clear(&pack_node, 1);
        pack_node.data = data;

        path = t_lstr_fmt("%pL%pL", &env->absolute_path, &node->path);
        res = qm_add(override_nodes, &out->nodes, &path, pack_node);
        assert(res >= 0);

        qv_append(&out->ordered_paths, path);
    }
}

static void t_set_data_from_path(
    const yaml_data_t *nonnull data, pstream_t path, bool new,
    yaml_data_t *nonnull out
)
{
    if (ps_peekc(path) == '!' || ps_len(&path) == 0) {
        /* The ps_len == 0 can happen for added datas. The path ends with
         * [%d] or .%s, to mark the seq elem/obj key as the node being added.
         */
        *out = *data;
    } else if (ps_peekc(path) == '[') {
        yaml_data_t new_data;

        ps_skipc(&path, '.');
        /* We do not care about the index, because it is relative to the
         * overridden AST, not relevant here. Here, we only want to create
         * a sequence holding all our elements. */
        ps_skip_afterchr(&path, ']');

        if (new) {
            t_yaml_data_new_seq(out, 1);
        } else {
            /* This assert should not fail unless the presentation data was
             * malignly crafted. As it is created from a parsed AST, there
             * cannot be mixed data types through common path.
             * If this assert fails, it means the override contains paths
             * such as:
             *
             * .foo.bar
             * .foo[0]
             *
             * ie .foo is both an object and a sequence.
             */
            if (!expect(out->type == YAML_DATA_SEQ)) {
                return;
            }
        }

        t_set_data_from_path(data, path, true, &new_data);
        yaml_seq_add_data(out, new_data);
    } else if (ps_peekc(path) == '.') {
        yaml_data_t new_data;
        lstr_t key;

        ps_skipc(&path, '.');
        key = t_ps_get_yaml_path_key(&path);

        if (new) {
            t_yaml_data_new_obj(out, 1);
        } else {
            /* see related expect in the seq case */
            if (!expect(out->type == YAML_DATA_OBJ)) {
                return;
            }

            tab_for_each_ptr(kd, &out->obj->fields) {
                if (lstr_equal(kd->key, key)) {
                    t_set_data_from_path(data, path, false, &kd->data);
                    return;
                }
            }
        }

        t_set_data_from_path(data, path, true, &new_data);
        yaml_obj_add_field(out, key, new_data);
    }
}

static void t_build_override_data(
    const yaml_pack_override_t *nonnull override, yaml_data_t *nonnull out
)
{
    /* Iterate on the ordered paths, to make sure the data is recreated
     * in the right order. */
    assert(override->ordered_paths.len == override->presentation->nodes.len);
    tab_for_each_pos(pos, &override->ordered_paths) {
        const yaml_pack_override_node_t *node;
        pstream_t ps;

        node = qm_get_p_safe(
            override_nodes, &override->nodes,
            &override->ordered_paths.tab[pos]
        );

        if (unlikely(!node->found)) {
            /* This can happen if an overrided node is no longer present
             * in the AST. In that case, ignore it.  */
            continue;
        }
        assert(node->data);

        /* Use the relative path here, to properly reconstruct the data. */
        ps = ps_initlstr(&override->presentation->nodes.tab[pos].path);
        t_set_data_from_path(node->data, ps, false, out);
    }
}

/* }}} */
/* {{{ Pack include */
/* {{{ Subfile sharing handling */

enum subfile_status_t {
    SUBFILE_TO_CREATE,
    SUBFILE_TO_REUSE,
    SUBFILE_TO_IGNORE,
};

/* check if data can be packed in the subfile given from its relative path
 * from the env outdir */
static enum subfile_status_t t_check_subfile(
    yaml_pack_env_t *nonnull env, uint64_t checksum,
    const char *nonnull relative_path
)
{
    char fullpath[PATH_MAX];
    lstr_t path;
    uint32_t pos;

    /* compute new outdir */
    path_extend(fullpath, env->outdirpath.s, "%s", relative_path);
    path = LSTR(fullpath);

    assert(env->subfiles);
    pos = qm_put(path_to_checksum, env->subfiles, &path, checksum, 0);
    if (pos & QHASH_COLLISION) {
        pos &= ~QHASH_COLLISION;
        if (env->subfiles->values[pos] == checksum) {
            return SUBFILE_TO_REUSE;
        } else {
            return SUBFILE_TO_IGNORE;
        }
    } else {
        env->subfiles->keys[pos] = t_lstr_dup(path);
        return SUBFILE_TO_CREATE;
    }
}

static const char *nullable t_find_right_path(
    yaml_pack_env_t *nonnull env, sb_t *nonnull contents, lstr_t initial_path,
    bool *nonnull reuse
)
{
    const char *ext;
    char *path;
    lstr_t base;
    int counter = 1;
    uint64_t checksum;

    /* TODO: it would be more efficient to compute the checksum as the
     * contents buffer is filled. */
    /* TODO: use full 256bits hash to prevent collision? */
    checksum = sha2_hash_64(contents->data, contents->len);

    path = t_fmt("%pL", &initial_path);
    path_simplify(path);

    ext = path_ext(path);
    base = ext ? LSTR_PTR_V(path, ext) : LSTR(path);

    /* check base.ext, base~1.ext, etc until either the file does not exist,
     * or the data to pack is identical to the data packed in the subfile. */
    for (;;) {
        switch (t_check_subfile(env, checksum, path)) {
        case SUBFILE_TO_CREATE:
            *reuse = false;
            return path;

        case SUBFILE_TO_REUSE:
            logger_trace(&_G.logger, 2, "subfile `%s` reused", path);
            *reuse = true;
            return path;

        case SUBFILE_TO_IGNORE:
            logger_trace(
                &_G.logger, 2,
                "should have reused subfile `%s`, but the packed "
                "data is different",
                path
            );
            break;
        }

        if (ext) {
            path = t_fmt("%pL~%d%s", &base, counter++, ext);
        } else {
            path = t_fmt("%pL~%d", &base, counter++);
        }
    }
}

/* }}} */
/* {{{ Include node packing */

/* Generation presentation for include data to hide the '~', and generate:
 *  !include:path
 * instead of:
 *  !include:path ~
 */
static yaml__document_presentation__t *nonnull
t_gen_default_include_presentation(void)
{
    yaml__presentation_node_mapping__t *mapping;
    yaml__document_presentation__t *pres;

    mapping = t_iop_new(yaml__presentation_node_mapping);
    mapping->path = LSTR("!");
    mapping->node.empty_null = true;

    pres = t_iop_new(yaml__document_presentation);
    pres->mappings =
        IOP_TYPED_ARRAY(yaml__presentation_node_mapping, mapping, 1);

    return pres;
}

/* Pack the include tag and its settings: its variables and its
 * override. */
static int t_yaml_pack_include_settings(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    const yaml__document_presentation__t *nonnull dpres
)
{
    bool in_include_settings = env->in_include_settings;
    int res;

    env->in_include_settings = true;
    res = t_yaml_pack_data_with_doc_pres(env, data, dpres);
    env->in_include_settings = in_include_settings;

    return res;
}

/* Pack the "!include(raw)?:<path>" node, with the right presentation. */
static int t_yaml_pack_include_path(
    yaml_pack_env_t *nonnull env,
    const yaml__document_presentation__t *nonnull dpres, bool raw,
    lstr_t include_path, yaml_data_t *nonnull data
)
{
    if (raw) {
        data->tag = t_lstr_fmt("includeraw:%pL", &include_path);
    } else {
        data->tag = t_lstr_fmt("include:%pL", &include_path);
    }

    if (dpres->mappings.len == 0) {
        dpres = t_gen_default_include_presentation();
    }

    return t_yaml_pack_include_settings(env, data, dpres);
}

/* write raw contents directly into the given filepath. */
static int yaml_pack_write_raw_file(
    const yaml_pack_env_t *nonnull env, const char *nonnull filepath,
    const lstr_t contents, sb_t *nonnull err
)
{
    t_scope;
    const char *fullpath;
    char fulldirpath[PATH_MAX];
    file_t *file;

    fullpath = t_fmt("%pL/%s", &env->outdirpath, filepath);

    path_dirname(fulldirpath, PATH_MAX, fullpath);
    if (mkdir_p(fulldirpath, 0755) < 0) {
        sb_sets(err, "could not create output directory: %m");
        return -1;
    }

    file = file_open(fullpath, env->file_flags, env->file_mode);
    if (!file) {
        sb_setf(err, "cannot open output file `%s`: %m", fullpath);
        return -1;
    }

    if (file_write(file, contents.s, contents.len) < 0) {
        sb_setf(err, "cannot write in output file: %m");
        return -1;
    }

    IGNORE(file_close(&file));
    return 0;
}

/* }}} */
/* {{{ Pack subfile */

static int write_nothing(void *b, const void *buf, int len, sb_t *err)
{
    return len;
}

static int t_yaml_pack_subfile_in_sb(
    yaml_pack_env_t *nonnull env,
    const yaml__presentation_include__t *nonnull inc,
    const yaml_data_t *nonnull data, bool no_subfiles, sb_t *nonnull out,
    sb_t *nonnull err
)
{
    yaml_pack_env_t *subenv = t_yaml_pack_env_new();

    if (!no_subfiles) {
        const char *fullpath;
        char dirpath[PATH_MAX];

        fullpath = t_fmt("%pL/%pL", &env->outdirpath, &inc->path);
        path_dirname(dirpath, PATH_MAX, fullpath);

        RETHROW(t_yaml_pack_env_set_outdir(subenv, dirpath, err));
    }

    t_yaml_pack_env_set_presentation(subenv, &inc->document_presentation);

    sb_setsb(&subenv->absolute_path, &env->absolute_path);
    subenv->current_path_pos = subenv->absolute_path.len;
    yaml_pack_env_set_flags(subenv, env->flags);

    subenv->overrides = env->overrides;
    subenv->active_vars = env->active_vars;

    /* Make sure the subfiles qm is shared, so that if this subfile
     * also generate other subfiles, it is properly handled. */
    subenv->subfiles = env->subfiles;

    if (no_subfiles) {
        /* Go through the AST as if the file was packed, but do not actually
         * write anything. This allows properly recreating the overrides. */
        RETHROW(t_yaml_pack(subenv, data, &write_nothing, NULL, err));
    } else {
        RETHROW(t_yaml_pack_sb(subenv, data, out, err));

        /* always ends with a newline when packing for a file */
        if (out->len > 0 && out->data[out->len - 1] != '\n') {
            sb_addc(out, '\n');
        }
    }

    return 0;
}

static bool yaml_data_can_be_packed_raw(const yaml_data_t *nonnull data)
{
    if (data->type != YAML_DATA_SCALAR) {
        return false;
    }

    switch (data->scalar.type) {
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_BYTES:
        return true;

    default:
        return false;
    }
}

static int t_yaml_pack_included_subfile(
    yaml_pack_env_t *nonnull env,
    const yaml__presentation_include__t *nonnull inc,
    const yaml_data_t *nonnull subdata, bool *nonnull raw,
    const char *nonnull *nonnull path
)
{
    bool reuse;
    bool no_subfiles = env->flags & YAML_PACK_NO_SUBFILES;
    int res = 0;
    SB_1k(contents);
    SB_1k(err);

    if (!env->subfiles) {
        env->subfiles = t_qm_new(path_to_checksum, 0);
    }

    /* if the YAML data to dump is not a string, it changed and can no longer
     * be packed raw. */
    *raw = inc->raw;
    if (*raw) {
        *raw = yaml_data_can_be_packed_raw(subdata);
    }

    if (*raw) {
        sb_set_lstr(&contents, subdata->scalar.s);
    } else {
        /* Pack the subdata, but in a sb, not in the subfile directly. As the
         * subfile can be shared by multiple includes, we need to ensure
         * the contents are the same to share the same filename, or use
         * another one.
         *
         * Additionally, as packing the subfiles might have side-effects on
         * the current env (mainly, overrides packed in this env depends on
         * the packing of the subdata), it is not possible to do some sort
         * of AST comparison to detect shared subfiles.
         */
        if (t_yaml_pack_subfile_in_sb(
                env, inc, subdata, no_subfiles, &contents, &err
            ) < 0)
        {
            sb_setf(
                &env->err, "cannot pack subfile `%pL`: %pL", &inc->path, &err
            );
            return -1;
        }
    }

    *path = t_find_right_path(env, &contents, inc->path, &reuse);
    if (!reuse) {
        logger_trace(
            &_G.logger, 2, "writing %ssubfile %s", raw ? "raw " : "", *path
        );
        if (likely(!no_subfiles) &&
            yaml_pack_write_raw_file(env, *path, LSTR_SB_V(&contents), &err) <
                0)
        {
            sb_setf(
                &env->err, "error when writing subfile `%s`: %pL", *path, &err
            );
            return -1;
        }
    }

    return res;
}

static void t_build_variable_settings(
    const yaml__presentation_variable_settings__t *var_pres,
    qm_t(active_vars) *nonnull vars, yaml_data_t *nonnull out
)
{
    yaml_data_t data;

    assert(var_pres->bindings.len == qm_len(active_vars, vars));
    t_yaml_data_new_obj(&data, var_pres->bindings.len);

    /* Iterate on the array and not the qm, to recreate the variable settings
     * in the right order. */
    tab_for_each_ptr(binding, &var_pres->bindings) {
        const yaml_pack_variable_t *var;

        var = qm_get_p(active_vars, vars, &binding->var_name);
        while (var) {
            if (var->deduced_value) {
                yaml_obj_add_field(&data, var->name, *var->deduced_value);
            }
            var = var->conflict;
        }
    }

    if (data.obj->fields.len > 0) {
        yaml_obj_add_field(out, LSTR("variables"), data);
    }
}

static int t_yaml_pack_include_with_override(
    yaml_pack_env_t *nonnull env,
    const yaml__presentation_include__t *nonnull inc,
    const yaml_data_t *nonnull subdata
)
{
    yaml_pack_override_t *override = NULL;
    qm_t(active_vars) vars;
    bool raw;
    const char *path;
    yaml_data_t settings;

    /* add current override if it exists, so that it is used when the subdata
     * is packed. */
    if (inc->override) {
        override = qv_growlen0(&env->overrides, 1);
        t_iop_pres_override_to_pack_override(env, inc->override, override);
    }
    if (inc->variables) {
        t_qm_init(active_vars, &vars, inc->variables->bindings.len);

        tab_for_each_ptr(binding, &inc->variables->bindings) {
            yaml_pack_variable_t var = {
                .name = binding->var_name,
                .original_value = binding->value,
            };

            qm_add(active_vars, &vars, &binding->var_name, var);
        }
        qv_append(&env->active_vars, vars);
    }

    /* Pack the contents of the subfile. Retrieve whether it is a raw include
     * or not, and the exact path (after collision resolution).
     */
    RETHROW(t_yaml_pack_included_subfile(env, inc, subdata, &raw, &path));

    /* Create an object from possible variables and overrides */
    if (inc->variables || override) {

        t_yaml_data_new_obj(
            &settings, override ? override->ordered_paths.len + 1 : 1
        );

        if (inc->variables) {
            t_build_variable_settings(inc->variables, &vars, &settings);
            qv_remove_last(&env->active_vars);
        }

        if (override) {
            qv_remove_last(&env->overrides);
            t_build_override_data(override, &settings);
        }
    } else {
        yaml_data_set_null(&settings);
    }

    return t_yaml_pack_include_path(
        env, &inc->include_presentation, raw, LSTR(path), &settings
    );
}

/* }}} */

static int t_yaml_pack_included_data(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    const yaml__presentation_node__t *nonnull node
)
{
    const yaml__presentation_include__t *inc;

    inc = node->included;
    /* Write include node & override if:
     *  * an outdir is set
     *  * NO_SUBFILES is set, meaning we are recreating the file as is.
     */
    if (env->outdirpath.len > 0 || env->flags & YAML_PACK_NO_SUBFILES) {
        return t_yaml_pack_include_with_override(env, inc, data);
    } else {
        const yaml_presentation_t *saved_pres = env->pres;
        unsigned current_path_pos = env->absolute_path.len;
        int res;

        /* Inline the contents of the included data directly in the current
         * stream. This is as easy as just packing data, but we need to also
         * use the presentation data from the included files. To do so, the
         * current_path must be reset. */
        SWAP(unsigned, current_path_pos, env->current_path_pos);
        env->pres = t_yaml_doc_pres_to_map(&inc->document_presentation);

        res = t_yaml_pack_data(env, data);

        env->pres = saved_pres;
        SWAP(unsigned, current_path_pos, env->current_path_pos);

        return res;
    }
}

/* }}} */
/* {{{ Variables */

static yaml_pack_variable_t *nullable
t_yaml_env_find_var(yaml_pack_env_t *nonnull env, lstr_t var_name)
{
    tab_for_each_pos_rev(var_pos, &env->active_vars) {
        const qm_t(active_vars) *vars = &env->active_vars.tab[var_pos];
        yaml_pack_variable_t *var;

        var = qm_get_def_p_safe(active_vars, vars, &var_name, NULL);
        if (!var) {
            continue;
        }

        return var;
    }

    return NULL;
}

static yaml_pack_variable_t *nullable
t_find_var(yaml_pack_env_t *nonnull env, lstr_t name)
{
    tab_for_each_pos_rev(var_pos, &env->active_vars) {
        const qm_t(active_vars) *vars = &env->active_vars.tab[var_pos];
        yaml_pack_variable_t *var;

        var = qm_get_def_p_safe(active_vars, vars, &name, NULL);
        if (var) {
            return var;
        }
    }

    return NULL;
}

/* Whether the string \p str is the text of the number or the boolean
 * \p data, as yaml.Data.text keeps it: the parser reads that text back as
 * \p data. */
static bool yaml_data_is_string_of_text(
    const yaml_data_t *nonnull str, const yaml_data_t *nonnull data
)
{
    lstr_t text = data->scalar.text;

    if (str->type != YAML_DATA_SCALAR ||
        str->scalar.type != YAML_SCALAR_STRING ||
        data->type != YAML_DATA_SCALAR || data->tag.s || !text.s)
    {
        return false;
    }
    switch (data->scalar.type) {
    case YAML_SCALAR_DOUBLE:
    case YAML_SCALAR_UINT:
    case YAML_SCALAR_BOOL:
        return lstr_equal(str->scalar.s, text);
    case YAML_SCALAR_INT:
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_BYTES:
    case YAML_SCALAR_NULL:
        return false;
    }

    return false;
}

/* Whether the string \p str is the text that the weak comparison gives for
 * the number or the boolean \p data, such as "3" for 3. Written plain, this
 * text reads back as \p data in a field of its type.
 *
 * Unlike yaml_data_is_string_of_text(), a negative integer counts: the IOP
 * unpacker refuses it in a string field, but a template takes its text.
 */
static bool yaml_data_is_string_of_value(
    const yaml_data_t *nonnull str, const yaml_data_t *nonnull data
)
{
    t_scope;

    if (str->type != YAML_DATA_SCALAR ||
        str->scalar.type != YAML_SCALAR_STRING || str->tag.s ||
        data->type != YAML_DATA_SCALAR || data->tag.s)
    {
        return false;
    }
    switch (data->scalar.type) {
    case YAML_SCALAR_DOUBLE:
    case YAML_SCALAR_UINT:
    case YAML_SCALAR_INT:
    case YAML_SCALAR_BOOL:
        return lstr_equal(
            str->scalar.s, t_yaml_scalar_to_string(&data->scalar)
        );
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_BYTES:
    case YAML_SCALAR_NULL:
        return false;
    }

    return false;
}

/* Get the string \p str with its own text, so that the packer writes it
 * plain in the settings of an include, see yaml_pack_scalar(). */
static const yaml_data_t *nonnull
t_yaml_string_with_text(const yaml_data_t *nonnull str)
{
    yaml_data_t *out;

    if (lstr_equal(str->scalar.text, str->scalar.s)) {
        return str;
    }
    out = t_dup(str, 1);
    out->scalar.text = out->scalar.s;

    return out;
}

/* Whether the finite double \p dbl and the integer or the string \p other
 * have the same "%.17g" text, such as "2" for 2.0: both an integer field and
 * a double field read that text. */
static bool yaml_data_is_double_text(
    const yaml_data_t *nonnull dbl, const yaml_data_t *nonnull other
)
{
    t_scope;
    lstr_t dbl_text;

    if (dbl->type != YAML_DATA_SCALAR ||
        dbl->scalar.type != YAML_SCALAR_DOUBLE || dbl->tag.s ||
        !isfinite(dbl->scalar.d) || other->type != YAML_DATA_SCALAR ||
        other->tag.s)
    {
        return false;
    }
    dbl_text = t_lstr_fmt("%.17g", dbl->scalar.d);
    switch (other->scalar.type) {
    case YAML_SCALAR_INT:
    case YAML_SCALAR_UINT:
        return lstr_equal(t_yaml_scalar_to_string(&other->scalar), dbl_text);
    case YAML_SCALAR_STRING:
        return lstr_equal(other->scalar.s, dbl_text);
    case YAML_SCALAR_DOUBLE:
    case YAML_SCALAR_BOOL:
    case YAML_SCALAR_BYTES:
    case YAML_SCALAR_NULL:
        return false;
    }

    return false;
}

/* Whether \p data is the value of \p var. If \p data is the string of the
 * text of that value, it becomes the value of \p var.
 *
 * A reader that knows the IOP types can turn a number in a string field
 * into the string of its text, see yaml.Data.text, and a template such as
 * "<$(x)>" gives that text too. A use of the same variable in a field of
 * another type keeps the number: take both as one value. Keep the string,
 * written plain, so that both fields read the value back.
 *
 * A number from an IOP value has no text. A string field or a template
 * that comes first then gives the string of its value, such as "3" for 3.
 * Keep that string written plain too: quoted, the number field cannot read
 * it back.
 *
 * In the same way, an integer field and a double field read the double 2.0
 * written "2": take the integer or the string "2" and the double as one
 * value, and keep the integer or the string.
 */
static bool t_yaml_pack_variable_take_value(
    yaml_pack_variable_t *nonnull var, const yaml_data_t *nonnull data
)
{
    const yaml_data_t *value = var->deduced_value;

    if (!var->weak_match && yaml_data_is_string_of_text(data, value)) {
        var->deduced_value = t_yaml_string_with_text(data);
        return true;
    }
    if (yaml_data_is_string_of_text(value, data) ||
        yaml_data_is_string_of_value(value, data))
    {
        var->deduced_value = t_yaml_string_with_text(value);
        return true;
    }
    if (!var->weak_match && yaml_data_is_double_text(value, data)) {
        var->deduced_value = data->scalar.type == YAML_SCALAR_STRING
                                 ? t_yaml_string_with_text(data)
                                 : data;
        return true;
    }
    if (yaml_data_is_double_text(data, value)) {
        if (value->scalar.type == YAML_SCALAR_STRING) {
            var->deduced_value = t_yaml_string_with_text(value);
        }
        return true;
    }
    if (yaml_data_equals(value, data, false)) {
        var->weak_match |= !yaml_data_equals(value, data, true);
        return true;
    }

    return false;
}

static void t_resolve_var_conflict(
    yaml_pack_env_t *nonnull env, yaml_pack_variable_t *nonnull var,
    const yaml_data_t *nonnull data, lstr_t *nonnull new_name
)
{
    lstr_t orig_var_name = var->name;
    yaml_pack_variable_t *next_var = var->conflict;
    unsigned cnt = 1;

    /* try to match to existant conflict resolution, or get to the end
     * of the chain */
    while (next_var) {
        if (t_yaml_pack_variable_take_value(next_var, data)) {
            *new_name = next_var->name;
            return;
        }
        var = next_var;
        next_var = next_var->conflict;
        cnt++;
    }

    for (;;) {
        lstr_t var_name = t_lstr_fmt("%pL~%d", &orig_var_name, cnt++);

        if (t_find_var(env, var_name)) {
            /* This name actually exists in a surrounding env, do not use it.
             */
            continue;
        }
        var->conflict = t_new(yaml_pack_variable_t, 1);
        var->conflict->name = var_name;
        var->conflict->deduced_value = data;
        *new_name = var_name;
        break;
    }
}

static int t_apply_variable_value(
    yaml_pack_env_t *nonnull env, lstr_t var_name,
    const yaml_data_t *nonnull data, lstr_t *nonnull new_name
)
{
    yaml_pack_variable_t *var;

    var = t_find_var(env, var_name);
    if (!var) {
        return -1;
    }

    if (var->deduced_value) {
        if (!t_yaml_pack_variable_take_value(var, data)) {
            t_resolve_var_conflict(env, var, data, new_name);
            return 0;
        }
    } else {
        var->deduced_value = data;
    }

    logger_trace(
        &_G.logger, 2, "deduced value for variable `%pL` to %s", &var_name,
        yaml_data_get_type(data, false)
    );
    *new_name = LSTR_NULL_V;
    return 0;
}

static lstr_t t_yaml_format_variable(lstr_t name)
{
    return t_lstr_fmt("$(%pL)", &name);
}

/* Apply the original values of the variables to the template.
 * If the result is equal to ast_value, the variables did not change (*), and
 * their original values can thus be used.
 *
 * (*) Theorically, the variables can change while the template result stays
 * the same, through some symmetric modifications. This is quite out of the
 * scope we want to handle.
 */
static int t_apply_original_var_values(
    yaml_pack_env_t *nonnull env, const lstr_t ast_value,
    qv_t(u8) *nonnull var_bitmap, lstr_t *nonnull tpl
)
{
    t_SB_1k(buf);
    pstream_t ps;
    pstream_t sub;
    qv_t(pack_var) matched_vars;
    int var_pos = 0;

    ps = ps_initlstr(tpl);
    t_qv_init(&matched_vars, 1);

    for (;;) {
        lstr_t name;
        yaml_pack_variable_t *var;
        pstream_t cpy;

        /* copy up to next '$' */
        if (ps_get_ps_chr(&ps, '$', &sub) < 0) {
            /* no next '$', copy everything and stop */
            sb_add_ps(&buf, ps);
            break;
        }
        sb_add_ps(&buf, sub);
        if (!ps_has(&ps, 2) || ps.s[1] != '(') {
            ps_skip(&ps, 1);
            sb_addc(&buf, '$');
            continue;
        }

        var_pos += 1;
        if (!var_bitmap_test_bit(var_bitmap, var_pos - 1)) {
            sb_addc(&buf, ps_getc(&ps));
            continue;
        }

        cpy = ps;
        ps_skip(&ps, 2);
        name = ps_parse_variable_name(&ps);
        if (!name.s) {
            return -1;
        }
        var = t_yaml_env_find_var(env, name);
        if (!var || !var->original_value.s) {
            if (env->flags & YAML_PACK_ALLOW_UNBOUND_VARIABLES) {
                sb_add(&buf, cpy.p, ps.s - cpy.s);
                continue;
            }
            return -1;
        }

        sb_add_lstr(&buf, var->original_value);
        qv_append(&matched_vars, var);
    }

    if (!lstr_equal(ast_value, LSTR_SB_V(&buf))) {
        return -1;
    }

    /* The strings matches. Apply the original value as the deduced value for
     * all used variables */
    tab_for_each_entry(var, &matched_vars) {
        yaml_data_t *data;
        lstr_t new_name;

        assert(var->original_value.s);
        data = t_new(yaml_data_t, 1);
        yaml_data_set_string(data, var->original_value);

        RETHROW(t_apply_variable_value(env, var->name, data, &new_name));
        if (new_name.s) {
            /* Even though the string did not change, the value has
             * conflicted, and a new name must used. Replace in the template
             * the old name with a variable using the new name. */
            *tpl = t_tpl_set_variable(
                *tpl, var->name, t_yaml_format_variable(new_name), var_bitmap
            );
        }
    }

    logger_trace(
        &_G.logger, 2,
        "template `%pL` did not change: re-use same "
        "values for variables used",
        tpl
    );

    return 0;
}

/* Deduce value of a variable inside a string. The template can be:
 *
 * - a raw variable: a: $(var)
 * - a templated string with a single variable: a: "a_$(var)_b"
 * - a templated string with multiple variables: a: "$(var)_$(foo)"
 *
 * This function handles the first two cases. The last one is not attempted.
 * Even if it can be done in some cases, there are cases that can only be
 * resolved through complex regex-style matching, and there are ambiguous
 * cases, such as:
 *  * template: "$(foo)_$(bar)"
 *  * value: "a_b_c_d_e"
 */
int yaml_deduce_var_in_string(
    lstr_t tpl, lstr_t value, const qv_t(u8) *nonnull bitmap,
    lstr_t *nonnull var_name, lstr_t *nonnull var_value
)
{
    pstream_t tpl_ps = ps_initlstr(&tpl);
    pstream_t val_ps = ps_initlstr(&value);
    lstr_t name;
    int var_pos = 0;

    /* advance both streams until the variable or a mismatch is found */
    while (!ps_done(&tpl_ps)) {
        int c = ps_getc(&tpl_ps);

        if (c == '$' && ps_peekc(tpl_ps) == '(') {
            if (bitmap->len == 0 ||
                (var_pos < bitmap->len * 8 && TST_BIT(bitmap->tab, var_pos)))
            {
                /* var found */
                ps_skip(&tpl_ps, 1);
                break;
            }
            var_pos++;
        }

        if (ps_done(&val_ps)) {
            return -1;
        } else if (c != ps_getc(&val_ps)) {
            return -1;
        }
    }

    /* capture name of variable */
    name = ps_parse_variable_name(&tpl_ps);
    if (!name.s) {
        return -1;
    }

    /* check if the rest of the template after the variable matches
     * the value. If not, it means either the value changed, or there are
     * multiple variables. */
    value = LSTR_PS_V(&val_ps);
    if (!lstr_endswith(value, LSTR_PS_V(&tpl_ps))) {
        return -1;
    }
    value.len -= ps_len(&tpl_ps);

    *var_name = name;
    *var_value = value;
    return 0;
}

/* Deduce values for active variables, by comparing the original string
 * containing variables, with the value of the AST.
 *
 * If all variables cannot be deduced, -1 is returned, and the original string
 * with variables is not used.
 */
static int t_deduce_variable_values(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    const u8__array_t *nonnull variables_bitmap, lstr_t *nonnull var_string
)
{
    lstr_t new_name;
    qv_t(u8) var_bitmap;

    t_qv_init(&var_bitmap, 0);
    qv_extend_tab(&var_bitmap, variables_bitmap);

    if (data->type == YAML_DATA_SCALAR &&
        data->scalar.type == YAML_SCALAR_STRING)
    {
        lstr_t var_name;
        lstr_t var_value;
        yaml_data_t *var_data;

        /* First, use the original values of variables to see if the value is
         * still the same. This allows repacking in the same way if the value
         * did not change, without trying to deduce changes that are very
         * rare. */
        if (t_apply_original_var_values(
                env, data->scalar.s, &var_bitmap, var_string
            ) >= 0)
        {
            return 0;
        }

        /* Otherwise, try to deduce variable values, but the implementation is
         * limited. */
        if (yaml_deduce_var_in_string(
                *var_string, data->scalar.s, &var_bitmap, &var_name,
                &var_value
            ) < 0)
        {
            return -1;
        }
        var_data = t_new(yaml_data_t, 1);
        yaml_data_set_string(var_data, var_value);

        RETHROW(t_apply_variable_value(env, var_name, var_data, &new_name));
        if (new_name.s) {
            /* The value has conflicted, and a new name must used. Replace
             * the old name with a variable using the new name */
            new_name = t_yaml_format_variable(new_name);
            *var_string = t_tpl_set_variable(
                *var_string, var_name, new_name, &var_bitmap
            );
        }
    } else {
        /* If data is not a string, it should be matched on a template
         * containing only the variable, ie "$(name)". */
        pstream_t tpl_ps = ps_initlstr(var_string);
        lstr_t name;

        if (ps_skipc(&tpl_ps, '$') < 0 || ps_skipc(&tpl_ps, '(') < 0) {
            return -1;
        }
        name = ps_parse_variable_name(&tpl_ps);
        if (!name.s || !ps_done(&tpl_ps)) {
            return -1;
        }

        RETHROW(t_apply_variable_value(env, name, data, &new_name));
        if (new_name.s) {
            *var_string = t_yaml_format_variable(new_name);
        }
    }

    return 0;
}

/* }}} */
/* {{{ Pack data */

/* Replace the class tag of an object with a "_class" key, as in IOP JSON.
 *
 * A tagged null, an instance of the class with no field, becomes an object
 * with only the "_class" key. Any other data keeps its tag. An object that
 * already has a "_class" key is an error, as in the IOP unpacker.
 */
static const yaml_data_t *nullable t_yaml_data_with_class_field(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data
)
{
    yaml_data_t *out;
    yaml_data_t class_name;

    if (data->type != YAML_DATA_OBJ &&
        (data->type != YAML_DATA_SCALAR ||
         data->scalar.type != YAML_SCALAR_NULL))
    {
        return data;
    }
    if (data->type == YAML_DATA_OBJ) {
        tab_for_each_ptr(kd, &data->obj->fields) {
            if (lstr_equal(kd->key, LSTR("_class"))) {
                sb_setf(
                    &env->err,
                    "the type cannot be given by both the tag `!%pL` and a "
                    "`_class` key",
                    &data->tag
                );
                return NULL;
            }
        }
    }

    out = t_new(yaml_data_t, 1);
    t_yaml_data_new_obj(
        out, data->type == YAML_DATA_OBJ ? data->obj->fields.len + 1 : 1
    );
    yaml_data_set_string(&class_name, data->tag);
    yaml_obj_add_field(out, LSTR("_class"), class_name);
    if (data->type == YAML_DATA_OBJ) {
        qv_extend_tab(&out->obj->fields, &data->obj->fields);
    }
    out->presentation = data->presentation;

    return out;
}

static int t_yaml_pack_data(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data
)
{
    const yaml__presentation_node__t *node;
    const yaml__presentation_node__t *inline_node;
    yaml_pack_override_node_t *override = NULL;
    bool is_overridden = false;
    int res = 0;

    if (env->pres) {
        int path_len = yaml_pack_env_push_path(env, "!");

        node = yaml_pack_env_get_pres_node(env);
        override = yaml_pack_env_find_override(env);
        /* This should only be a replace, as additions can only be done
         * on keys or seq indicators. So *override should be not NULL, but
         * as a user can write its own presentation data, we cannot assert
         * it. */
        if (override && likely(override->data)) {
            logger_trace(
                &_G.logger, 2, "packing non-overriden data in path `%*pM`",
                LSTR_FMT_ARG(yaml_pack_env_get_curpath(env))
            );
            SWAP(const yaml_data_t *, data, override->data);
            override->found = true;
            is_overridden = true;
        }
        yaml_pack_env_pop_path(env, path_len);
    } else {
        node = data->presentation;
    }

    /* If the node was included from another file, and we are packing files,
     * dump it in a new file. */
    if (unlikely(node && node->included)) {
        return t_yaml_pack_included_data(env, data, node);
    }

    if (node) {
        res += yaml_pack_pres_node_prefix(env, node);

        if (node->tpl) {
            lstr_t tpl = node->tpl->original_value;

            if (t_deduce_variable_values(
                    env, data, &node->tpl->variables_bitmap, &tpl
                ) >= 0)
            {
                yaml_data_t *new_data = t_new(yaml_data_t, 1);

                yaml_data_set_string(new_data, tpl);
                data = new_data;
            } else {
                logger_trace(
                    &_G.logger, 2,
                    "change to template `%pL` not handled: template is lost",
                    &node->tpl->original_value
                );
                /* presentation applies to the template. If losing the
                 * template, lose the presentation. */
                node = NULL;
            }
        }
    }

    if (env->flags & YAML_PACK_STANDARD && data->tag.s &&
        get_tag_type(data->tag) == YAML_TAG_TYPE_NONE)
    {
        if (is_overridden && data->type == YAML_DATA_SCALAR &&
            data->scalar.type == YAML_SCALAR_NULL)
        {
            yaml_data_t *null = t_new(yaml_data_t, 1);

            /* An override replaces a null, but merges into an object: the
             * null that it replaced stays an untagged null. Its tag has no
             * effect on the value. */
            *null = *data;
            null->tag = LSTR_NULL_V;
            data = null;
        } else {
            data = t_yaml_data_with_class_field(env, data);
            THROW_ERR_UNLESS(data);
        }
    }

    if (unlikely(
            data->type == YAML_DATA_SCALAR &&
            data->scalar.type == YAML_SCALAR_BYTES
        ))
    {
        /* In standard mode, binary data is written as a Base64 string with
         * no tag, as in IOP JSON: the type of the IOP field gives its
         * meaning. The Go libraries decode "!!binary" to raw bytes, so a
         * tool that writes their output again loses the Base64.
         * TODO: a bytes scalar should not have a set tag, to check */
        if (!(env->flags & YAML_PACK_STANDARD)) {
            res += yaml_pack_tag(env, LSTR("bin"));
        }
    } else {
        res += yaml_pack_tag(env, data->tag);
    }

    inline_node = node;
    if (node && node->flow_mode && yaml_env_data_can_use_flow_mode(env, data))
    {
        GOTO_STATE(CLEAN);
        res += yaml_pack_flow_data(env, data, false);
        env->state = PACK_STATE_AFTER_DATA;
    } else {
        /* A block collection starts on the next line: write its inline
         * comment first, on the line of its key or of its "-". An alias of a
         * block collection has such a comment: "key: *x # c". */
        if ((data->type == YAML_DATA_SEQ && data->seq->datas.len > 0) ||
            (data->type == YAML_DATA_OBJ && data->obj->fields.len > 0))
        {
            res += yaml_pack_pres_node_inline(env, inline_node);
            inline_node = NULL;
        }
        switch (data->type) {
        case YAML_DATA_SCALAR: {
            res += RETHROW(yaml_pack_scalar(env, &data->scalar, node, false));
        } break;
        case YAML_DATA_SEQ:
            res += RETHROW(t_yaml_pack_seq(env, data->seq));
            break;
        case YAML_DATA_OBJ:
            res += RETHROW(t_yaml_pack_obj(env, data->obj, node));
            break;
        }
    }
    res += yaml_pack_pres_node_inline(env, inline_node);

    return res;
}

#undef WRITE
#undef PUTS
#undef PUTLSTR
#undef INDENT

/* }}} */
/* }}} */
/* {{{ Packer public API */

/** Initialize a new YAML packing context. */
yaml_pack_env_t *nonnull t_yaml_pack_env_new(void)
{
    yaml_pack_env_t *env = t_new(yaml_pack_env_t, 1);

    env->state = PACK_STATE_ON_NEWLINE;
    env->file_flags = FILE_WRONLY | FILE_CREATE | FILE_TRUNC;
    env->file_mode = 0644;
    env->outdirpath = LSTR_EMPTY_V;

    t_sb_init(&env->absolute_path, 1024);
    t_sb_init(&env->err, 1024);
    t_qv_init(&env->overrides, 0);
    t_qv_init(&env->active_vars, 0);

    return env;
}

void yaml_pack_env_set_flags(yaml_pack_env_t *nonnull env, unsigned flags)
{
    env->flags = flags;
}

int t_yaml_pack_env_set_outdir(
    yaml_pack_env_t *nonnull env, const char *nonnull dirpath,
    sb_t *nonnull err
)
{
    char canonical_path[PATH_MAX];

    if (mkdir_p(dirpath, 0755) < 0) {
        sb_sets(err, "could not create output directory: %m");
        return -1;
    }

    /* Should not fail because any errors should have been caught by
     * mkdir_p first. */
    if (!expect(path_canonify(canonical_path, PATH_MAX, dirpath) >= 0)) {
        sb_setf(
            err, "cannot compute path to output directory `%s`: %m", dirpath
        );
        return -1;
    }

    env->outdirpath = t_lstr_dup(LSTR(canonical_path));

    return 0;
}

void yaml_pack_env_set_file_mode(yaml_pack_env_t *nonnull env, mode_t mode)
{
    env->file_mode = mode;
}

void t_yaml_pack_env_set_presentation(
    yaml_pack_env_t *nonnull env,
    const yaml__document_presentation__t *nonnull pres
)
{
    env->pres = t_yaml_doc_pres_to_map(pres);
}

int t_yaml_pack(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    yaml_pack_writecb_f *nonnull writecb, void *nullable priv,
    sb_t *nullable err
)
{
    int res;

    env->write_cb = writecb;
    env->priv = priv;

    res = t_yaml_pack_data(env, data);
    if (res < 0 && err) {
        sb_setsb(err, &env->err);
    }

    return res;
}

static inline int
sb_write(void *nonnull b, const void *nonnull buf, int len, sb_t *nonnull err)
{
    sb_add(b, buf, len);
    return len;
}

int t_yaml_pack_sb(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    sb_t *nonnull sb, sb_t *nullable err
)
{
    return t_yaml_pack(env, data, &sb_write, sb, err);
}

typedef struct yaml_pack_file_ctx_t {
    file_t *file;
} yaml_pack_file_ctx_t;

static int
iop_ypack_write_file(void *priv, const void *data, int len, sb_t *err)
{
    yaml_pack_file_ctx_t *ctx = priv;

    if (file_write(ctx->file, data, len) < 0) {
        sb_setf(err, "cannot write in output file: %m");
        return -1;
    }

    return len;
}

int t_yaml_pack_file(
    yaml_pack_env_t *nonnull env, const char *nonnull filename,
    const yaml_data_t *nonnull data, sb_t *nonnull err
)
{
    char path[PATH_MAX];
    yaml_pack_file_ctx_t ctx;
    int res;

    if (env->outdirpath.len > 0) {
        filename = t_fmt("%pL/%s", &env->outdirpath, filename);
    }

    /* Make sure the outdirpath is the full dirpath, even if it was set
     * before. */
    path_dirname(path, PATH_MAX, filename);
    RETHROW(t_yaml_pack_env_set_outdir(env, path, err));

    p_clear(&ctx, 1);
    ctx.file = file_open(filename, env->file_flags, env->file_mode);
    if (!ctx.file) {
        sb_setf(err, "cannot open output file `%s`: %m", filename);
        return -1;
    }

    res = t_yaml_pack(env, data, &iop_ypack_write_file, &ctx, err);
    if (res < 0) {
        IGNORE(file_close(&ctx.file));
        return res;
    }

    /* End the file with a newline, as the packing ends immediately after
     * the last value. */
    if (env->state != PACK_STATE_ON_NEWLINE) {
        file_puts(ctx.file, "\n");
    }

    if (file_close(&ctx.file) < 0) {
        sb_setf(err, "cannot close output file `%s`: %m", filename);
        return -1;
    }

    return 0;
}

/* }}} */
/* {{{ AST helpers public API */

#define SET_SCALAR(data, scalar_type)                                        \
    do {                                                                     \
        p_clear(data, 1);                                                    \
        data->type = YAML_DATA_SCALAR;                                       \
        data->scalar.type = YAML_SCALAR_##scalar_type;                       \
    } while (0)

void yaml_data_set_string(yaml_data_t *data, lstr_t str)
{
    SET_SCALAR(data, STRING);
    data->scalar.s = str;
}

void yaml_data_set_double(yaml_data_t *data, double d)
{
    SET_SCALAR(data, DOUBLE);
    data->scalar.d = d;
}

void yaml_data_set_uint(yaml_data_t *data, uint64_t u)
{
    SET_SCALAR(data, UINT);
    data->scalar.u = u;
}

void yaml_data_set_int(yaml_data_t *data, int64_t i)
{
    SET_SCALAR(data, INT);
    data->scalar.i = i;
}

void yaml_data_set_bool(yaml_data_t *data, bool b)
{
    SET_SCALAR(data, BOOL);
    data->scalar.b = b;
}

void yaml_data_set_null(yaml_data_t *data)
{
    SET_SCALAR(data, NULL);
}

void yaml_data_set_bytes(yaml_data_t *data, lstr_t bytes)
{
    SET_SCALAR(data, BYTES);
    data->scalar.s = bytes;
}

void t_yaml_data_new_seq(yaml_data_t *data, int capacity)
{
    p_clear(data, 1);
    data->type = YAML_DATA_SEQ;
    data->seq = t_new(yaml_seq_t, 1);
    t_qv_init(&data->seq->datas, capacity);
}

void yaml_seq_add_data(yaml_data_t *data, yaml_data_t val)
{
    assert(data->type == YAML_DATA_SEQ);
    qv_append(&data->seq->datas, val);
}

void t_yaml_data_new_obj(yaml_data_t *data, int capacity)
{
    p_clear(data, 1);
    data->type = YAML_DATA_OBJ;
    data->obj = t_new(yaml_obj_t, 1);
    t_qv_init(&data->obj->fields, capacity);
}

void t_yaml_data_new_obj2(yaml_data_t *data, qv_t(yaml_key_data) *fields)
{
    p_clear(data, 1);
    data->type = YAML_DATA_OBJ;
    data->obj = t_new(yaml_obj_t, 1);
    data->obj->fields = *fields;
}

void yaml_obj_add_field(yaml_data_t *data, lstr_t key, yaml_data_t val)
{
    yaml_key_data_t *kd;

    assert(data->type == YAML_DATA_OBJ);
    kd = qv_growlen0(&data->obj->fields, 1);
    kd->key = key;
    kd->data = val;
}

/* }}} */
/* {{{ Module */

static int yaml_initialize(void *arg)
{
    return 0;
}

static int yaml_shutdown(void)
{
    return 0;
}

MODULE_DEFINE(yaml) {
    /* There is an implicit dependency on "log" */
}

/* }}} */
