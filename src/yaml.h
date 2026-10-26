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

#ifndef IS_LIB_COMMON_YAML_H
#define IS_LIB_COMMON_YAML_H

#include <lib-common/container-qvector.h>
#include <lib-common/container-qhash.h>
#include <lib-common/core/yaml.iop.h>

/* {{{ AST types definitions */

typedef struct yaml_data_t yaml_data_t;
typedef struct yaml_scalar_t yaml_scalar_t;
typedef struct yaml_obj_t yaml_obj_t;
typedef struct yaml_seq_t yaml_seq_t;
typedef struct yaml_parse_t yaml_parse_t;
typedef struct yaml_variable_t yaml_variable_t;
qvector_t(yaml_pres_node, yaml__presentation_node__t *nullable);

/* All possible types for YAML scalar values */
typedef enum yaml_scalar_type_t {
    /* raw string, or delimited with "" */
    YAML_SCALAR_STRING,
    /* floating-point number */
    YAML_SCALAR_DOUBLE,
    /* integer >= 0 */
    YAML_SCALAR_UINT,
    /* integer < 0 */
    YAML_SCALAR_INT,
    /* true or false */
    YAML_SCALAR_BOOL,
    /* ~ or null */
    YAML_SCALAR_NULL,
    /* binary string, declared with !bin */
    YAML_SCALAR_BYTES,
} yaml_scalar_type_t;

/* Position in the parsed string */
typedef struct yaml_pos_t {
    uint32_t line_nb;
    uint32_t col_nb;
    /* Pointer to this position in the string. Very useful for informative
     * logs and errors */
    const char *s;
} yaml_pos_t;

/* Substring delimited by two positions in the parsed string. */
typedef struct yaml_span_t {
    /* Position in the parsed string where the data started */
    yaml_pos_t start;
    /* Position in the parsed string where the data ended */
    yaml_pos_t end;

    /* Related parsing context */
    const yaml_parse_t *nonnull env;
} yaml_span_t;

#define YAML_POS_FMT "%u:%u"
#define YAML_POS_ARG(p) p.line_nb, p.col_nb

struct yaml_scalar_t {
    union {
        lstr_t s;
        double d;
        uint64_t u;
        int64_t i;
        bool b;
    };
    yaml_scalar_type_t type;

    /* The text, in the document, of a non-string scalar, such as "007" for
     * the number 7. The text of a tagged scalar starts at its tag.
     * LSTR_NULL_V for a string that the parser read as a string, and for a
     * scalar built with the yaml_data_set_*() helpers. A scalar converted
     * from yaml.Data takes yaml.Data.text. A string made of a number can
     * keep the text of the number. */
    lstr_t text;
};

typedef enum yaml_data_type_t {
    /* Scalar value */
    YAML_DATA_SCALAR,
    /* Sequence, ie array of data */
    YAML_DATA_SEQ,
    /* Object, ie list of (string, data) pairs */
    YAML_DATA_OBJ
} yaml_data_type_t;

struct yaml_data_t {
    yaml_span_t span;
    union {
        yaml_scalar_t scalar;
        yaml_seq_t *seq;
        yaml_obj_t *obj;
    };
    yaml_data_type_t type;

    /* LSTR_NULL_V if untyped */
    lstr_t tag;
    yaml_span_t *nullable tag_span;

    yaml__presentation_node__t *nullable presentation;
    yaml_variable_t *nullable variable;
};
qvector_t(yaml_data, yaml_data_t);
qm_kvec_t(yaml_data, lstr_t, yaml_data_t, qhash_lstr_hash, qhash_lstr_equal);

typedef struct yaml_key_data_t {
    lstr_t key;
    yaml_data_t data;

    yaml_span_t key_span;
    yaml__presentation_node__t *nullable key_presentation;

    /* Set only by the packer, on the merge key that it rebuilds from
     * presentation data. Any other "<<" key is an ordinary key. */
    bool is_merge_key;
} yaml_key_data_t;
qvector_t(yaml_key_data, yaml_key_data_t);

struct yaml_obj_t {
    qv_t(yaml_key_data) fields;
};

struct yaml_seq_t {
    qv_t(yaml_data) datas;

    qv_t(yaml_pres_node) pres_nodes;
};

/** Return a description of the data's type.
 *
 * The description will be formatted in this style:
 *  "a scalar"
 *  "a tagged object"
 *  ...
 */
const char *nonnull
yaml_data_get_type(const yaml_data_t *nonnull data, bool ignore_tag);

/** Return a lstr set to the contents described by the span. */
lstr_t yaml_span_to_lstr(const yaml_span_t *nonnull span);

/* }}} */
/* {{{ Parsing */

typedef enum yaml_parse_flags_t {
    /** Save presentation data when parsing.
     *
     * The presentation data can then be retrieved using
     * t_yaml_data_get_presentation.
     */
    YAML_PARSE_GEN_PRES_DATA = 1 << 0,

    /** Forbid use of variables. */
    YAML_PARSE_FORBID_VARIABLES = 1 << 1,

    /** Allow unset variables in the parsed AST.
     *
     * YAML documents can have variables, that can be set by other including
     * YAML documents. Usually, when parsing a yaml file for consumption,
     * we need to AST to be complete, and thus to have all variables be
     * properly set.
     *
     * However, when manipulating the YAML files themselves, keeping the
     * variables unbound is required. This flag activates this behavior,
     * and do not reject documents with unbound variables.
     *
     * \warning Do not use this flag if the parsed YAML data is to be
     * interpreted.
     */
    YAML_PARSE_ALLOW_UNBOUND_VARIABLES = 1 << 2,

    /** Report the constructs that older versions of this parser read
     * differently.
     *
     * The parser follows standard YAML for some constructs that older
     * versions read another way:
     *  * a single-quoted string: the quotes were part of the value.
     *  * a single-quoted key, such as "'a': 1": the key and its value
     *    were one string.
     *  * a key with '.', '/', '$' or '+' that starts an object, such as
     *    "app.kubernetes.io/name: x": the key and its value were one
     *    string.
     *  * a '#' after a non-space character in a plain scalar: it started a
     *    comment.
     *  * the escape sequences "\xHH", "\0", "\N", "\_", "\L",
     *    "\P", "\U", and a backslash before a space or a tab: they gave
     *    a byte, an octal escape, or were kept as is.
     *  * an escape sequence that gives "$(" in a string with a variable,
     *    such as "\x24(a) $(b)": it was a variable too.
     *  * an anchor "&name" or an alias "*name": it was part of a string.
     *  * a block scalar header "|" or ">" with no content line, or with
     *    lines that all start with '#': it was a string, and these lines
     *    were comments.
     *  * an escaped line break in a double-quoted string: the backslash and
     *    the line break were kept.
     *  * a "---" before a document on one line, or a document of only
     *    "...": the marker was part of the string.
     *
     * With this flag, the parser records each of these constructs in the
     * document and in its included files. The IOP unpacker also records
     * the strings in bytes fields: older versions took them as is; now,
     * they are decoded from Base64, as in IOP JSON. Get them with
     * yaml_parse_print_changes(). Use it to check that a document keeps
     * its meaning after an upgrade.
     */
    YAML_PARSE_REPORT_CHANGES = 1 << 3,
} yaml_parse_flags_t;

/** Create a new YAML parsing object.
 *
 * \param[in]  flags  bitfield of yaml_parse_flags_t elements.
 */
yaml_parse_t *nonnull t_yaml_parse_new(int flags);

/** Delete a YAML parsing object.
 *
 * This function *must* be called once parsing is done, as even though the
 * yaml_parse_t object is t_pool allocated, it might have assets that needs
 * proper deallocations (for example, mmap'ed included files).
 */
void yaml_parse_delete(yaml_parse_t * nullable * nonnull self);

/** Attach a pstream_t to the yaml_parse_t object.
 *
 * The stream will be used when t_yaml_parse is called. In error messages,
 * it will be referred as "<string>".
 */
void yaml_parse_attach_ps(yaml_parse_t *nonnull self, pstream_t ps);

/** Attach a file to the yaml_parse_t object.
 *
 * The file will be mmap'ed and used when t_yaml_parse is called.
 * `yaml_parse_delete` *must* be called to free the mmap.
 *
 * dirpath can be used to resolve relative imports. If set, \p filepath
 * will be resolved relative to \p dirpath. If LSTR_NULL_V, \p filepath
 * is resolved as is (so relative to the current working directory).
 */
int t_yaml_parse_attach_file(
    yaml_parse_t *nonnull self, const char *nonnull filepath,
    const char *nullable dirpath, sb_t *nonnull err
);

/** Parse a YAML stream into a yaml data object.
 *
 * `yaml_parse_attach_ps` or `yaml_parse_attach_file` must have been called
 * first.
 *
 * Although the resulting YAML data is t_pool allocated, it will depend
 * on data stored in the yaml_parse_t object. Therefore, the filetime of
 * the YAML data *must* be contained within the lifetime of the YAML parse
 * object.
 *
 * \param[in]   self          A YAML parsing object.
 * \param[out]  out           The YAML data parsed.
 * \param[out]  err        Error buffer filled in case of error.
 * \return -1 on error, 0 otherwise.
 */
int t_yaml_parse(
    yaml_parse_t *nonnull self, yaml_data_t *nonnull out, sb_t *nonnull err
);

/** Print the constructs that older versions of the parser read differently.
 *
 * Each construct is printed in the format of
 * yaml_parse_pretty_print_err(), followed by a newline.
 *
 * \warning the flag YAML_PARSE_REPORT_CHANGES must have been used when
 * parsing.
 *
 * \return the number of constructs printed.
 */
int yaml_parse_print_changes(
    const yaml_parse_t *nonnull self, sb_t *nonnull out
);

/** Report a construct that older versions of the parser read differently.
 *
 * For the users of the AST that give it a meaning, such as the IOP
 * unpacker. Nothing is reported unless the document was parsed with the
 * flag YAML_PARSE_REPORT_CHANGES.
 *
 * \param[in] msg  How the meaning changed. It must live until
 *                 yaml_parse_print_changes() is called.
 */
void yaml_span_report_change(
    const yaml_span_t *nonnull span, const char *nonnull msg
);

/** Pretty print an error message related to a parsed span.
 *
 * The generated error message will look like this:
 *
 * if the span is on a single line:
 *  <filename>:<line>:<col>: <error_msg>
 *  <line of span in parsed stream>
 *      ^^^^^^^
 *
 * if the span is on multiple lines:
 *  <filename>:<line>:<col>: <error_msg>
 *  <first line of span in parsed stream>
 *      ^ starting here
 */
void yaml_parse_pretty_print_err(
    const yaml_span_t *nonnull span, lstr_t error_msg, sb_t *nonnull out
);

/** Copy the presentation data associated with a parsed YAML data.
 *
 * This presentation data can then be used when repacking, to reformat the
 * YAML document properly. It includes comments, includes, newlines, etc.
 *
 * The generated presentation depends on the lifetime of the environment used
 * to parse \p data. If you need it to outlive the parsing env, it must be
 * duplicated.
 *
 * \warning the flag YAML_PARSE_GEN_PRES_DATA must have been used when
 * parsing the object.
 */
void t_yaml_data_get_presentation(
    const yaml_data_t *nonnull data,
    yaml__document_presentation__t *nonnull pres
);

/* }}} */
/* {{{ Packing */

typedef struct yaml_pack_env_t yaml_pack_env_t;
/** Callback that writes the packed YAML.
 *
 * Write the first bytes of \p buf, up to \p len, and return how many were
 * written. On error, return -1 and set \p err. To be called again with the
 * same data, also set errno to EINTR or EAGAIN, as write() does.
 */
typedef int(yaml_pack_writecb_f)(
    void *nullable priv, const void *nonnull buf, int len, sb_t *nonnull err
);

/** Create a new YAML packing context. */
yaml_pack_env_t *nonnull t_yaml_pack_env_new(void);

typedef enum yaml_pack_flags_t {
    /** Do not recreate subfiles when packing.
     *
     * When repacking, the behavior is different whether we are packing into
     * a file or not:
     * * When packing into a file, included subfiles are recreated, and
     *   "!include" datas are properly written.
     * * Otherwise, the included data is inlined in the written output, and
     *   the "!include" datas are lost.
     *
     * Sometimes however, we want to keep the "!include" datas, but avoid
     * recreating all the subfiles. This is the case for example when
     * reformating a document: we want to print out the document reformatted,
     * with its proper includes, but avoid recreating the subfiles.
     *
     * This flag activates this behavior: it writes the "!include" data, but
     * do not attempt to recreate subfiles.
     */
    YAML_PACK_NO_SUBFILES = 1 << 0,

    /** Allow unbound variables when repacking.
     *
     * This is supposed to be used when a document has been parsed with the
     * YAML_PARSE_ALLOW_UNBOUND_VARIABLES flag. It ensures that if variables
     * are not found when repacking, there are still properly repacked as
     * unbound variables.
     */
    YAML_PACK_ALLOW_UNBOUND_VARIABLES = 1 << 1,

    /** Write a document that standard YAML readers read as the parser does.
     *
     * The output targets YAML 1.1 readers, such as PyYAML and the Go
     * libraries of Kubernetes, and YAML 1.2 readers:
     *
     *  * a class tag is written as a "_class" key, as in IOP JSON. The
     *    packer takes each tag of an object as a class tag: the tag of a
     *    struct or a union gives a "_class" key that the IOP unpacker
     *    refuses. The IOP packer writes a tag on a class only;
     *  * binary data is written as a Base64 string with no tag, as in IOP
     *    JSON: the type of the IOP field gives its meaning. The Go
     *    libraries decode "!!binary" to raw bytes, so a tool that writes
     *    their output again loses the Base64. To pack a document that has
     *    raw includes into string fields, pack its IOP value, not its
     *    parsed AST;
     *  * a string or a key that a reader could take as a boolean, a null, a
     *    number or a date is quoted ("yes", "on", "n", "0123",
     *    "2024-01-01", ...);
     *  * a string that standard YAML forbids unquoted, but that the parser
     *    accepts, is quoted ("@/var/run/a.ctl", "%Y", ...);
     *  * the printable non-ASCII characters are written as is, not escaped.
     *    A surrogate, which is not valid Unicode, is written as U+FFFD:
     *    libyaml and the Go libraries refuse it, even escaped;
     *  * a "$(" that is not a variable is written "\u0024(".
     *
     * The include tags are kept when the packer writes the included files,
     * or with YAML_PACK_NO_SUBFILES. Other readers do not resolve them, and
     * PyYAML rejects them. Otherwise, as t_yaml_pack_sb() does by default,
     * the packer writes the included data inline.
     *
     * With presentation data, the variables and the merge keys of the
     * parsed document are kept too: other readers take a variable as a
     * string. They apply the sources of a merge key first-wins, and the
     * parser last-wins. If two sources set the same key, the packer writes
     * the merged object. With the presentation data of
     * t_yaml_pack_env_set_presentation(), the keys of these sources then
     * lose their comments, and the packer writes the data of their
     * includes and variables.
     */
    YAML_PACK_STANDARD = 1 << 2,
} yaml_pack_flags_t;

/** Set YAML packing flags.
 *
 * \param[in]  flags  bitfield of yaml_pack_flags_t elements.
 */
void yaml_pack_env_set_flags(yaml_pack_env_t *nonnull env, unsigned flags);

/** Set the output directory.
 *
 * Files, including subfiles, will be created inside this directory.
 * This function must be called in order for included subfiles to be recreated
 * properly.
 *
 * \param[in]   env         The packing environment.
 * \param[in]   dirpath     The path to the directory where files will be
 *                          written. If non-existent, it will be created with
 *                          permission 0755.
 * \param[out]  err         Error buffer, filled iff -1 is returned.
 */
int t_yaml_pack_env_set_outdir(
    yaml_pack_env_t *nonnull env, const char *nonnull dirpath,
    sb_t *nonnull err
);

/** Set the mode to use when creating files.
 *
 * Files, including subfiles, will be created with this mode.
 * By default, 0644 is used.
 *
 * \param[in]   env         The packing environment.
 * \param[in]   file_mode   Mode to use when creating files.
 */
void yaml_pack_env_set_file_mode(yaml_pack_env_t *nonnull env, mode_t mode);

/** Set the presentation data to use when packing.
 *
 * When repacking YAML data, presentation data can be used to reformat it
 * properly: with comments, newlines, includes, etc.
 *
 * If the YAML data was generated with a yaml_parse_env using the
 * YAML_PARSE_GEN_PRES_DATA flag, the presentation data is included in the
 * YAML data and will be used when repacking.
 * However, if the YAML data is deserialized into an another format, then
 * reserialized into new YAML data, the presentation data is lost. To still
 * reformat the document properly, the presentation data can be extract from
 * the parsed data through t_yaml_data_get_presentation, and then reused when
 * packing with this helper.
 */
void t_yaml_pack_env_set_presentation(
    yaml_pack_env_t *nonnull env,
    const yaml__document_presentation__t *nonnull pres
);

/** Pack a YAML data.
 *
 * The callback \p writecb will be called for every buffer than must be
 * written.
 *
 * Unless you need to write a custom writer, you probably want to use
 * yaml_pack_sb or yaml_pack_file instead.
 *
 * \param[in]  env           Packing environment.
 * \param[in]  data          The YAML data to pack.
 * \param[in]  presentation  Presentation data to reformat the document
 *                           properly. If NULL, the presentation data that may
 *                           be present in \p data is used.
 * \param[in]  writecb       Callback called on every buffer that must be
 *                           written.
 * \param[in]  data          Private data passed to \p writecb.
 * \param[out] err           Buffer filled in case of error.
 */
int t_yaml_pack(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    yaml_pack_writecb_f *nonnull writecb, void *nullable priv,
    sb_t *nullable err
);

/** Pack a YAML data into a YAML string.
 *
 * This function can only fail if set_outdir has been called, which will lead
 * to subfiles being recreated. If set_outdir has not been called however,
 * this function does not fail.
 */
int t_yaml_pack_sb(
    yaml_pack_env_t *nonnull env, const yaml_data_t *nonnull data,
    sb_t *nonnull sb, sb_t *nullable err
);

/** Pack a YAML data into a YAML file.
 *
 * \warning t_yaml_pack_env_set_outdir *must* have been called first.
 *
 * \param[in]  filename   The file in which the value is packed.
 * \param[in]  file_flags The flags to use when opening the file
 *                        (\ref enum file_flags).
 * \param[in]  file_mode  The mode to use when opening the file.
 */
int t_yaml_pack_file(
    yaml_pack_env_t *nonnull env, const char *nonnull filename,
    const yaml_data_t *nonnull data, sb_t *nonnull err
);

/* }}} */
/* {{{ Packing helpers */

void yaml_data_set_string(yaml_data_t *nonnull data, lstr_t str);
void yaml_data_set_double(yaml_data_t *nonnull data, double d);
void yaml_data_set_uint(yaml_data_t *nonnull data, uint64_t u);
void yaml_data_set_int(yaml_data_t *nonnull data, int64_t i);
void yaml_data_set_bool(yaml_data_t *nonnull data, bool b);
void yaml_data_set_null(yaml_data_t *nonnull data);
void yaml_data_set_bytes(yaml_data_t *data, lstr_t bytes);

void t_yaml_data_new_seq(yaml_data_t *nonnull data, int capacity);
void yaml_seq_add_data(yaml_data_t *nonnull data, yaml_data_t val);

void t_yaml_data_new_obj(yaml_data_t *nonnull data, int nb_fields_capacity);

/** Add a field to an object.
 *
 * A key "<<" is an ordinary key: the packer writes it quoted. Merge keys
 * come only from the presentation data of a parsed document.
 */
void yaml_obj_add_field(
    yaml_data_t *nonnull data, lstr_t key, yaml_data_t val
);

void t_yaml_data_new_obj2(
    yaml_data_t *nonnull data, qv_t(yaml_key_data) *nonnull fields
);

/* }}} */

MODULE_DECLARE(yaml);

#endif /* IS_LIB_COMMON_YAML_H */
