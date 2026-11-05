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

#include <lib-common/iop.h>
#include <lib-common/iop-json.h>
#include <lib-common/iop-yaml.h>
#include <lib-common/parseopt.h>

static struct {
    const char *dso_path;
    const char *type_name;
    const char *output_path;
    bool json_input;
    bool raw_mode;
    bool standard;
    bool check_compat;
    bool delete_input_files;
    bool help;
} opts_g;

/* {{{ Helpers */

static const iop_struct_t *nullable get_iop_type(
    const iop_env_ctx_t *nonnull iop_env_ctx, const lstr_t name,
    sb_t *nonnull err
)
{
    const iop_struct_t *st;

    st = iop_env_ctx_get_struct(iop_env_ctx, name);
    if (!st) {
        sb_setf(err, "unknown IOP type `%pL`", &name);
        return NULL;
    }

    return st;
}

/* Get the IOP type name of a document, from its tag or from its "_class"
 * field. */
static lstr_t yaml_data_get_type_name(const yaml_data_t *nonnull data)
{
    if (data->tag.s || data->type != YAML_DATA_OBJ) {
        return data->tag;
    }
    tab_for_each_ptr(kd, &data->obj->fields) {
        if (lstr_equal(kd->key, LSTR("_class")) &&
            kd->data.type == YAML_DATA_SCALAR &&
            kd->data.scalar.type == YAML_SCALAR_STRING)
        {
            return kd->data.scalar.s;
        }
    }

    return LSTR_NULL_V;
}

/* Get the IOP type of a document, from its tag or from its "_class"
 * field. */
static const iop_struct_t *nullable get_document_type(
    const iop_env_ctx_t *nonnull iop_env_ctx, const yaml_data_t *nonnull data,
    sb_t *nonnull err
)
{
    lstr_t type_name = yaml_data_get_type_name(data);

    if (!type_name.s) {
        sb_setf(
            err, "cannot find the IOP type of the document: give it with "
                 "`-t`, or start the document with a tag or a `_class` field"
        );
        return NULL;
    }

    return get_iop_type(iop_env_ctx, type_name, err);
}

/* }}} */
/* {{{ Parsing and packing */

/* Parse a document, and unpack it into its IOP type.
 *
 * \param[in,out] st     The IOP type of the document. If it is NULL and a
 *                       DSO is given, it is set from the document.
 * \param[out]    value  The IOP value, if \p st is set.
 */
static int t_parse_yaml(
    yaml_parse_t *env, const iop_env_ctx_t *nonnull iop_env_ctx,
    const char *nullable filename, const iop_dso_t *nullable dso,
    const iop_struct_t * nullable * nonnull st, void *nullable *nonnull value,
    yaml_data_t *nonnull data, sb_t *nonnull err
)
{
    *value = NULL;
    RETHROW(t_yaml_parse(env, data, err));
    if (!*st && dso) {
        *st = get_document_type(iop_env_ctx, data, err);
        if (!*st) {
            if (filename) {
                sb_prependf(err, "%s: ", filename);
            }
            return -1;
        }
    }

    if (*st) {
        RETHROW(
            t_iop_yunpack_ptr_yaml_data(iop_env_ctx, data, *st, value, 0, err)
        );
    }

    return 0;
}

static int yaml_pack_write_stdout(
    void *nullable priv, const void *nonnull buf, int len, sb_t *err
)
{
    return printf("%.*s", len, (const char *)buf);
}

static int pack_yaml(
    yaml_data_t *nonnull data,
    const yaml__document_presentation__t *nullable pres, sb_t *nonnull err
)
{
    t_scope;
    yaml_pack_env_t *pack_env;
    int res = 0;
    unsigned flags = YAML_PACK_ALLOW_UNBOUND_VARIABLES;

    if (opts_g.standard) {
        flags |= YAML_PACK_STANDARD;
    }
    pack_env = t_yaml_pack_env_new();
    if (opts_g.raw_mode) {
        /* use an empty document presentation to prevent any presentation
         * data stored in the AST from being used. */
        yaml__document_presentation__t empty_pres;

        iop_init(yaml__document_presentation, &empty_pres);
        t_yaml_pack_env_set_presentation(pack_env, &empty_pres);
    } else if (pres) {
        t_yaml_pack_env_set_presentation(pack_env, pres);
    }

    if (opts_g.output_path) {
        yaml_pack_env_set_flags(pack_env, flags);
        res = t_yaml_pack_file(pack_env, opts_g.output_path, data, err);
    } else {
        flags |= YAML_PACK_NO_SUBFILES;
        yaml_pack_env_set_flags(pack_env, flags);
        res = t_yaml_pack(pack_env, data, yaml_pack_write_stdout, NULL, err);
        printf("\n");
    }

    return res;
}

/* }}} */
/* {{{ Reformatting */
/* {{{ Numbers and booleans in the string fields */

static void yaml_data_set_string_fields(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    yaml_data_t *nonnull data
);

/* Get the type of an object of a field of type \p st: a class field can
 * hold a subclass, which the tag or the "_class" key of the object gives. */
static const iop_struct_t *nonnull yaml_data_get_struct(
    const iop_env_ctx_t *nonnull iop_env_ctx,
    const yaml_data_t *nullable data, const iop_struct_t *nonnull st
)
{
    lstr_t type_name = data ? yaml_data_get_type_name(data) : LSTR_NULL_V;

    if (type_name.s) {
        st = iop_env_ctx_get_struct(iop_env_ctx, type_name) ?: st;
    }

    return st;
}

static const yaml_data_t *nullable
yaml_data_get_field(const yaml_data_t *nullable data, lstr_t key)
{
    if (!data || data->type != YAML_DATA_OBJ) {
        return NULL;
    }
    tab_for_each_ptr(kd, &data->obj->fields) {
        if (lstr_equal(kd->key, key)) {
            return &kd->data;
        }
    }

    return NULL;
}

/* Whether \p data is a number or a boolean. After a successful unpack, a
 * string field never holds a negative integer. */
static bool yaml_data_is_number_or_bool(const yaml_data_t *nonnull data)
{
    if (data->type != YAML_DATA_SCALAR) {
        return false;
    }
    switch (data->scalar.type) {
    case YAML_SCALAR_DOUBLE:
    case YAML_SCALAR_UINT:
    case YAML_SCALAR_BOOL:
        return true;
    case YAML_SCALAR_INT:
    case YAML_SCALAR_STRING:
    case YAML_SCALAR_NULL:
    case YAML_SCALAR_BYTES:
        return false;
    }

    return false;
}

static void yaml_data_set_field_strings(
    const iop_env_ctx_t *nonnull iop_env_ctx,
    const iop_field_t *nonnull fdesc, yaml_data_t *nonnull data
)
{
    if (fdesc->repeat == IOP_R_REPEATED && data->type == YAML_DATA_SEQ) {
        tab_for_each_ptr(elem, &data->seq->datas) {
            yaml_data_set_field_strings(iop_env_ctx, fdesc, elem);
        }
        return;
    }

    switch (fdesc->type) {
    case IOP_T_STRING:
        if (yaml_data_is_number_or_bool(data)) {
            data->scalar.type = YAML_SCALAR_STRING;
            data->scalar.s = data->scalar.text;
        }
        break;
    case IOP_T_STRUCT:
    case IOP_T_UNION:
        yaml_data_set_string_fields(iop_env_ctx, fdesc->u1.st_desc, data);
        break;
    default:
        break;
    }
}

/* The overrides and the merge keys keep the values that they replace as IOP
 * yaml.Data values. The functions below do the same walk on that type. */

static void iop_data_set_string_fields(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    yaml__data__t *nonnull data
);

static lstr_t iop_data_get_type_name(const yaml__data__t *nonnull data)
{
    if (data->tag.s || !IOP_UNION_IS(yaml__data_value, &data->value, obj)) {
        return data->tag;
    }
    tab_for_each_ptr(kd, &data->value.obj.fields) {
        const yaml__data_value__t *value = &kd->data.value;

        if (lstr_equal(kd->key, LSTR("_class")) &&
            IOP_UNION_IS(yaml__data_value, value, scalar) &&
            IOP_UNION_IS(yaml__scalar_value, &value->scalar, s))
        {
            return value->scalar.s;
        }
    }

    return LSTR_NULL_V;
}

static void iop_data_set_field_strings(
    const iop_env_ctx_t *nonnull iop_env_ctx,
    const iop_field_t *nonnull fdesc, yaml__data__t *nonnull data
)
{
    if (fdesc->repeat == IOP_R_REPEATED &&
        IOP_UNION_IS(yaml__data_value, &data->value, seq))
    {
        tab_for_each_ptr(elem, &data->value.seq.datas) {
            iop_data_set_field_strings(iop_env_ctx, fdesc, elem);
        }
        return;
    }

    switch (fdesc->type) {
    case IOP_T_STRING:
        /* only an untagged number or boolean has a text, except a negative
         * integer */
        if (data->text.s) {
            *IOP_UNION_SET(yaml__scalar_value, &data->value.scalar, s) =
                data->text;
        }
        break;
    case IOP_T_STRUCT:
    case IOP_T_UNION:
        iop_data_set_string_fields(iop_env_ctx, fdesc->u1.st_desc, data);
        break;
    default:
        break;
    }
}

static void iop_data_set_string_fields(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    yaml__data__t *nonnull data
)
{
    lstr_t type_name;

    if (!IOP_UNION_IS(yaml__data_value, &data->value, obj)) {
        return;
    }
    type_name = iop_data_get_type_name(data);
    if (type_name.s) {
        st = iop_env_ctx_get_struct(iop_env_ctx, type_name) ?: st;
    }

    tab_for_each_ptr(kd, &data->value.obj.fields) {
        const iop_field_t *fdesc;

        if (iop_field_find_by_name(st, kd->key, NULL, &fdesc) >= 0) {
            iop_data_set_field_strings(iop_env_ctx, fdesc, &kd->data);
        }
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

/* Read a key of a presentation path, after its '.', and find its field in
 * \p st, and its value in \p data. A key that holds a character of the path
 * syntax is not an IOP field name: the lookup fails, and the caller gives
 * up. */
static int ps_get_yaml_path_field(
    pstream_t *nonnull path, const iop_struct_t *nonnull st,
    const yaml_data_t * nullable * nonnull data,
    const iop_field_t * nullable * nonnull fdesc
)
{
    pstream_t ps_key = ps_get_cspan(path, &ctype_path_special_g);
    lstr_t key = LSTR_PS_V(&ps_key);

    *data = yaml_data_get_field(*data, key);

    return iop_field_find_by_name(st, key, NULL, fdesc);
}

/* In the original value of an override node of the object \p data, of type
 * \p st, make each number or boolean of a string field a string of its
 * text. An override keeps an original value only for a scalar that it
 * replaces, so its path, such as ".a.b!", leads to a field. Follow the path
 * in \p data too: the object of a class field gives its class. Give up on a
 * path that the types do not follow. */
static void iop_override_node_set_strings(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    const yaml_data_t *nullable data,
    yaml__presentation_override_node__t *nonnull node
)
{
    pstream_t path = ps_initlstr(&node->path);
    const iop_field_t *fdesc = NULL;

    if (!node->original_data) {
        return;
    }
    while (ps_skipc(&path, '.') >= 0) {
        if (fdesc) {
            if (fdesc->type != IOP_T_STRUCT && fdesc->type != IOP_T_UNION) {
                return;
            }
            st = yaml_data_get_struct(iop_env_ctx, data, fdesc->u1.st_desc);
        }
        if (ps_get_yaml_path_field(&path, st, &data, &fdesc) < 0) {
            return;
        }
    }
    if (!fdesc || ps_skipc(&path, '!') < 0 || !ps_done(&path)) {
        return;
    }

    iop_data_set_field_strings(iop_env_ctx, fdesc, node->original_data);
}

/* Whether a path of the presentation of a merge key leads to the node of
 * one of its sources: ".<<!" or ".<<[n]!". */
static bool yaml_path_is_merge_key_source(lstr_t path)
{
    pstream_t ps = ps_initlstr(&path);

    if (ps_skipstr(&ps, ".<<") < 0) {
        return false;
    }
    if (ps_skipc(&ps, '[') >= 0) {
        ps_skip_span(&ps, &ctype_isdigit);
        if (ps_skipc(&ps, ']') < 0) {
            return false;
        }
    }

    return ps_skipc(&ps, '!') >= 0 && ps_done(&ps);
}

/* In the original values that the overrides of an include, or the keys of
 * a merge key, replaced in the object \p data, of type \p st, make each
 * number or boolean of a string field a string of its text. The packer
 * writes them back, for example in the included files. */
static void yaml_pres_node_set_strings(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    const yaml_data_t *nonnull data, yaml__presentation_node__t *nonnull pnode
)
{
    if (pnode->included) {
        if (pnode->included->override) {
            tab_for_each_ptr(node, &pnode->included->override->nodes) {
                iop_override_node_set_strings(iop_env_ctx, st, data, node);
            }
        }
        /* The root node of the included file is out of the AST. It can
         * hold a merge key, or another include with its overrides. */
        tab_for_each_ptr(
            mapping, &pnode->included->document_presentation.mappings
        )
        {
            if (lstr_equal(mapping->path, LSTR("!"))) {
                yaml_pres_node_set_strings(
                    iop_env_ctx, st, data, &mapping->node
                );
            }
        }
    }
    if (pnode->merge_key) {
        tab_for_each_ptr(elem, &pnode->merge_key->elements) {
            tab_for_each_ptr(key, &elem->keys) {
                const iop_field_t *fdesc;

                if (key->original_data &&
                    iop_field_find_by_name(st, key->key, NULL, &fdesc) >= 0)
                {
                    iop_data_set_field_strings(
                        iop_env_ctx, fdesc, key->original_data
                    );
                }
            }
        }
        /* The nodes of the sources are out of the AST too, such as an
         * include with overrides in a merge sequence:
         *   <<:
         *     - !include:a.yml
         *       k: v
         */
        if (pnode->merge_key->presentation) {
            tab_for_each_ptr(
                mapping, &pnode->merge_key->presentation->mappings
            )
            {
                if (yaml_path_is_merge_key_source(mapping->path)) {
                    yaml_pres_node_set_strings(
                        iop_env_ctx, st, data, &mapping->node
                    );
                }
            }
        }
    }
}

/* In the string fields of an object of type \p st, make each number or
 * boolean a string of its text. Do the same in the original values of its
 * overrides and merge keys.
 *
 * The IOP unpacker takes the text of such a value for a string field, but
 * the packer writes a number in its canonical form: the reformat would
 * change "1.50" into "1.5".
 */
static void yaml_data_set_string_fields(
    const iop_env_ctx_t *nonnull iop_env_ctx, const iop_struct_t *nonnull st,
    yaml_data_t *nonnull data
)
{
    if (data->type != YAML_DATA_OBJ) {
        return;
    }
    /* the class of the object, or the tag of a struct or a union */
    st = yaml_data_get_struct(iop_env_ctx, data, st);
    if (data->presentation) {
        yaml_pres_node_set_strings(iop_env_ctx, st, data, data->presentation);
    }

    tab_for_each_ptr(kd, &data->obj->fields) {
        const iop_field_t *fdesc;

        if (iop_field_find_by_name(st, kd->key, NULL, &fdesc) >= 0) {
            yaml_data_set_field_strings(iop_env_ctx, fdesc, &kd->data);
        }
    }
}

/* }}} */
/* {{{ Dropping the struct tags (--standard) */

/* Whether \p tag names a struct or a union, not a class. */
static bool
yaml_tag_names_struct(const iop_env_ctx_t *nonnull iop_env_ctx, lstr_t tag)
{
    const iop_struct_t *st;

    if (!tag.s) {
        return false;
    }
    st = iop_env_ctx_get_struct(iop_env_ctx, tag);

    return st && !iop_struct_is_class(st);
}

/* Drop the tags that name a struct or a union in a value that the
 * presentation keeps, as yaml_data_drop_struct_tags() does in the AST. */
static void iop_data_drop_struct_tags(
    const iop_env_ctx_t *nonnull iop_env_ctx, yaml__data__t *nonnull data
)
{
    if (yaml_tag_names_struct(iop_env_ctx, data->tag)) {
        data->tag = LSTR_NULL_V;
    }
    if (IOP_UNION_IS(yaml__data_value, &data->value, seq)) {
        tab_for_each_ptr(elem, &data->value.seq.datas) {
            iop_data_drop_struct_tags(iop_env_ctx, elem);
        }
    } else if (IOP_UNION_IS(yaml__data_value, &data->value, obj)) {
        tab_for_each_ptr(kd, &data->value.obj.fields) {
            iop_data_drop_struct_tags(iop_env_ctx, &kd->data);
        }
    }
}

/* In the original values that the overrides of an include, or the keys of
 * a merge key, replaced, drop the struct tags: the packer writes these
 * values back, for example in the included files. */
static void yaml_pres_node_drop_struct_tags(
    const iop_env_ctx_t *nonnull iop_env_ctx,
    yaml__presentation_node__t *nonnull pnode
)
{
    if (pnode->included) {
        if (pnode->included->override) {
            tab_for_each_ptr(node, &pnode->included->override->nodes) {
                if (node->original_data) {
                    iop_data_drop_struct_tags(
                        iop_env_ctx, node->original_data
                    );
                }
            }
        }
        /* the root node of the included file is out of the AST */
        tab_for_each_ptr(
            mapping, &pnode->included->document_presentation.mappings
        )
        {
            if (lstr_equal(mapping->path, LSTR("!"))) {
                yaml_pres_node_drop_struct_tags(iop_env_ctx, &mapping->node);
            }
        }
    }
    if (pnode->merge_key) {
        tab_for_each_ptr(elem, &pnode->merge_key->elements) {
            tab_for_each_ptr(key, &elem->keys) {
                if (key->original_data) {
                    iop_data_drop_struct_tags(
                        iop_env_ctx, key->original_data
                    );
                }
            }
        }
        /* so are the nodes of the sources */
        if (pnode->merge_key->presentation) {
            tab_for_each_ptr(
                mapping, &pnode->merge_key->presentation->mappings
            )
            {
                if (yaml_path_is_merge_key_source(mapping->path)) {
                    yaml_pres_node_drop_struct_tags(
                        iop_env_ctx, &mapping->node
                    );
                }
            }
        }
    }
}

/* The standard packer writes the tag of an object as a "_class" key, which
 * only a class can have. Drop the tags that name a struct or a union: the
 * IOP unpacker accepts such a tag only on a value of that type, so the tag
 * does not change the meaning. */
static void yaml_data_drop_struct_tags(
    const iop_env_ctx_t *nonnull iop_env_ctx, yaml_data_t *nonnull data
)
{
    if (yaml_tag_names_struct(iop_env_ctx, data->tag)) {
        data->tag = LSTR_NULL_V;
    }

    if (data->presentation) {
        yaml_pres_node_drop_struct_tags(iop_env_ctx, data->presentation);
    }

    switch (data->type) {
    case YAML_DATA_SCALAR:
        break;
    case YAML_DATA_SEQ:
        tab_for_each_ptr(elem, &data->seq->datas) {
            yaml_data_drop_struct_tags(iop_env_ctx, elem);
        }
        break;
    case YAML_DATA_OBJ:
        tab_for_each_ptr(kd, &data->obj->fields) {
            yaml_data_drop_struct_tags(iop_env_ctx, &kd->data);
        }
        break;
    }
}

/* }}} */

static void delete_input_file(const char *filename)
{
    if (unlink(filename) < 0) {
        fprintf(stderr, "warning: cannot delete `%s`: %m\n", filename);
    } else {
        fprintf(stdout, "input file `%s` deleted\n", filename);
    }
}

static qh_t(lstr) *t_get_repacked_yaml_pres_subfiles(
    const char *main_file, const yaml__document_presentation__t *pres
)
{
    qv_t(lstr) yaml_subfiles;
    qh_t(lstr) *res;

    t_qv_init(&yaml_subfiles, 16);
    t_yaml_pres_get_flat_subfiles(pres, &yaml_subfiles);

    res = t_qh_new(lstr, yaml_subfiles.len);

    if (yaml_subfiles.len) {
        char main_file_dir[PATH_MAX];

        path_dirname(main_file_dir, sizeof(main_file_dir), main_file);

        tab_for_each_entry(subfile, &yaml_subfiles) {
            char subfile_path[PATH_MAX];
            lstr_t subfile_lstr;

            path_extend(
                subfile_path, main_file_dir, "%*pM", LSTR_FMT_ARG(subfile)
            );
            path_simplify(subfile_path);

            subfile_lstr = t_lstr_dups(subfile_path, -1);
            qh_add(lstr, res, &subfile_lstr);
        }
    }

    return res;
}

static int repack_yaml(
    const iop_env_ctx_t *nonnull iop_env_ctx, const char *nullable filename,
    const iop_dso_t *nullable dso, const iop_struct_t *nullable st,
    sb_t *nonnull err
)
{
    t_scope;
    yaml_parse_t *env;
    yaml_data_t data;
    void *value;
    lstr_t file = LSTR_NULL_V;
    int res = 0;
    unsigned flags = YAML_PARSE_GEN_PRES_DATA;

    if (!dso && !st) {
        /* no IOP validation, so variables can be unbound */
        flags |= YAML_PARSE_ALLOW_UNBOUND_VARIABLES;
    }

    env = t_yaml_parse_new(flags);
    if (filename) {
        if (t_yaml_parse_attach_file(env, filename, NULL, err) < 0) {
            res = -1;
            goto end;
        }
    } else {
        if (lstr_init_from_fd(&file, 0, PROT_READ, MAP_SHARED) < 0) {
            sb_setf(err, "cannot read from stdin: %m");
            res = -1;
            goto end;
        }
        yaml_parse_attach_ps(env, ps_initlstr(&file));
    }

    if (t_parse_yaml(
            env, iop_env_ctx, filename, dso, &st, &value, &data, err
        ) < 0)
    {
        res = -1;
        goto end;
    }

    if (st && opts_g.raw_mode) {
        lstr_t tag = data.tag;

        /* Write the IOP value instead of the parsed document. The parsed
         * AST does not know the IOP types: a number in a string field, such
         * as "mnc: 01", would be written "mnc: 1". The AST of the IOP value
         * has no tag on a struct: keep the tag of the document, so that its
         * type is still known. */
        t_iop_to_yaml_data(st, value, &data);
        if (!data.tag.s) {
            data.tag = tag;
        }
    } else if (st) {
        yaml_data_set_string_fields(iop_env_ctx, st, &data);
    }
    if (st && opts_g.standard) {
        yaml_data_drop_struct_tags(iop_env_ctx, &data);
    }
    res = pack_yaml(&data, NULL, err);

end:
    lstr_wipe(&file);
    yaml_parse_delete(&env);
    return res;
}

static int repack_json(
    const iop_env_ctx_t *nonnull iop_env_ctx, const char *nullable filename,
    const iop_struct_t *nonnull st, sb_t *nonnull err
)
{
    t_scope;
    lstr_t file = LSTR_NULL_V;
    void *value = NULL;
    yaml__document_presentation__t *pres;
    qv_t(iop_json_subfile) subfiles;
    iop_json_subfile__array_t subfiles_array;
    yaml_data_t data;
    int res = 0;

    t_qv_init(&subfiles, 0);

    /* Unpack json */
    if (filename) {
        RETHROW(t_iop_junpack_ptr_file(
            iop_env_ctx, filename, st, &value, 0, &subfiles, err
        ));
    } else {
        pstream_t ps;

        if (lstr_init_from_fd(&file, 0, PROT_READ, MAP_SHARED) < 0) {
            sb_setf(err, "cannot read from stdin: %m");
            res = -1;
            goto end;
        }
        ps = ps_initlstr(&file);
        if (t_iop_junpack_ptr_ps(iop_env_ctx, &ps, st, &value, 0, err) < 0) {
            res = -1;
            goto end;
        }
    }

    /* Pack yaml */
    subfiles_array = IOP_TYPED_ARRAY_TAB(iop_json_subfile, &subfiles);
    pres = t_build_yaml_pres_from_json_subfiles(
        iop_env_ctx, &subfiles_array, st, value
    );

    t_iop_to_yaml_data(st, value, &data);
    res = pack_yaml(&data, pres, err);
    if (res < 0) {
        goto end;
    }

    /* Delete input files? */
    if (filename && opts_g.output_path && opts_g.delete_input_files) {
        char json_dir[PATH_MAX];
        qh_t(lstr) *done_subfiles;

        path_dirname(json_dir, sizeof(json_dir), filename);
        /* The yaml subfiles replace the json subfiles of the same path */
        done_subfiles =
            t_get_repacked_yaml_pres_subfiles(opts_g.output_path, pres);

        /* Delete the main json file */
        delete_input_file(filename);

        /* Delete the other json subfiles, once each: a file can be included
         * several times */
        tab_for_each_ptr(subfile, &subfiles_array) {
            char subfile_path[PATH_MAX];
            lstr_t subfile_lstr;

            snprintf(
                subfile_path, sizeof(subfile_path), "%s/%*pM", json_dir,
                LSTR_FMT_ARG(subfile->file_path)
            );
            path_simplify(subfile_path);

            subfile_lstr = t_lstr_dups(subfile_path, -1);
            if (qh_add(lstr, done_subfiles, &subfile_lstr) >= 0) {
                delete_input_file(subfile_path);
            }
        }
    }

end:
    lstr_wipe(&file);
    return res;
}

static int parse_and_repack(
    const iop_env_t *nonnull iop_env, const char *nullable filename,
    const iop_dso_t *nullable dso, sb_t *nonnull err
)
{
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    const iop_struct_t *st = NULL;

    if (opts_g.type_name) {
        st = RETHROW_PN(
            get_iop_type(iop_env_ctx, LSTR(opts_g.type_name), err)
        );
    }

    if (opts_g.json_input) {
        return repack_json(iop_env_ctx, filename, st, err);
    } else {
        return repack_yaml(iop_env_ctx, filename, dso, st, err);
    }
}

/* }}} */
/* {{{ Compatibility check */

/* Check that a document and its included files keep their meaning with
 * this version of the parser.
 *
 * The constructs are printed even when the document does not unpack into
 * its IOP type.
 *
 * \param[out] err  Set on error.
 * \return the number of constructs that older versions of the parser read
 *         differently.
 */
static int check_compat(
    const iop_env_ctx_t *nonnull iop_env_ctx, const char *nonnull filename,
    const iop_dso_t *nullable dso, const iop_struct_t *nullable st,
    sb_t *nonnull err
)
{
    t_scope;
    yaml_parse_t *env;
    yaml_data_t data;
    void *value;
    SB_1k(changes);
    unsigned flags = YAML_PARSE_REPORT_CHANGES;
    int res = 0;

    if (!dso && !st) {
        /* no IOP validation, so variables can be unbound */
        flags |= YAML_PARSE_ALLOW_UNBOUND_VARIABLES;
    }

    env = t_yaml_parse_new(flags);
    if (t_yaml_parse_attach_file(env, filename, NULL, err) < 0) {
        goto end;
    }

    /* With a DSO, check that the document still unpacks into its type.
     * The IOP unpacker reports changes too, such as the strings in bytes
     * fields. On an error, the changes found before it are still printed:
     * they can explain the error. The caller prints the error. */
    if (t_parse_yaml(
            env, iop_env_ctx, filename, dso, &st, &value, &data, err
        ) < 0)
    {
        const char *rest = NULL;

        /* Name the file of an error that has no position, such as an
         * unbound variable. A file name can start the text of an error,
         * so check the ':' after it. */
        if (!strstart(err->data, filename, &rest) || *rest != ':') {
            sb_prependf(err, "%s: ", filename);
        }
    }

    res = yaml_parse_print_changes(env, &changes);
    printf("%.*s", changes.len, changes.data);

end:
    yaml_parse_delete(&env);
    return res;
}

static int check_compat_files(
    const iop_env_t *nonnull iop_env, int nb_files,
    char *nonnull *nonnull files, const iop_dso_t *nullable dso
)
{
    iop_env_ctx_scope(iop_env, iop_env_ctx);
    const iop_struct_t *st = NULL;
    int nb_changes = 0;
    bool has_errors = false;
    SB_1k(err);

    if (opts_g.type_name) {
        st = get_iop_type(iop_env_ctx, LSTR(opts_g.type_name), &err);
        if (!st) {
            fprintf(stderr, "%.*s\n", err.len, err.data);
            return 2;
        }
    }

    for (int i = 0; i < nb_files; i++) {
        sb_reset(&err);
        nb_changes += check_compat(iop_env_ctx, files[i], dso, st, &err);
        /* The changes of a file can explain its error: write them first,
         * even when stdout is a pipe. */
        fflush(stdout);
        if (err.len > 0) {
            fprintf(stderr, "%.*s\n", err.len, err.data);
            has_errors = true;
        }
    }

    if (nb_changes > 0) {
        fprintf(
            stderr,
            "%d construct(s) change meaning with this version, "
            "see above\n",
            nb_changes
        );
    }

    return has_errors ? 2 : nb_changes > 0 ? 1 : 0;
}

/* }}} */
/* {{{ Main */

static const char *description[] = {
    "Validate & reformat a YAML document.",
    "",
    "If a file is not provided, the input is read from stdin.",
    "",
    "If an IOP dso is provided, the input will be validated as a serialized ",
    "IOP struct. The IOP type can be provided with the `-t` option. If not ",
    "provided, and the input is in YAML, the document must start with the ",
    "name of the IOP type as a tag, or have a `_class` field that names ",
    "it.",
    "",
    "The input can be provided in JSON, using the `-j` flag. Both a DSO ",
    "path and an IOP type name are required in that case.",
    "",
    "When no output is specified, the input stream is reformatted and ",
    "written on stdout. In that case, included subfiles are not recreated.",
    "If an output file is specified (`-o`), the whole document will be ",
    "written, including subfiles. It is a good idea to thus always output ",
    "in a subdirectory, to avoid writing subfiles everywhere.",
    "",
    "With `--raw`, the whole document is written without any ",
    "presentation details: the YAML AST, without includes, comments, ",
    "etc. With `-d`, it writes the IOP value instead: the fields come in ",
    "the order of the type, without the default values.",
    "",
    "With `--standard`, the output is standard YAML that other YAML ",
    "readers, such as PyYAML or Helm, read as the IOP parser does: a ",
    "class is a `_class` key, and ambiguous strings are quoted. Without ",
    "`-d`, the tag of a struct or a union is a `_class` key too, which ",
    "the IOP unpacker refuses: with `-d`, the tags of the structs and the ",
    "unions are dropped. Without `--raw`, the include tags, the variables ",
    "and the merge keys of the input stay. The output without this option ",
    "can still be read by older versions.",
    "",
    "With `--check-compat`, the IOP-YAML files are only checked: each ",
    "construct that older versions of the parser read differently is ",
    "printed, in the files and in their included files. This mode takes ",
    "one file or more, and does not read stdin. Give only the files that ",
    "the product loads, since their included files are checked with ",
    "them. The exit status is 0 if the files keep their meaning, 1 if ",
    "some constructs change meaning, and 2 on error. ",
    "With `-d`, the documents are also unpacked into their IOP type, ",
    "given with `-t` or named by a tag or a `_class` field. Only then are ",
    "the strings in `bytes` fields reported: the IOP type tells which ",
    "fields are `bytes`. Only `-d` and `-t` apply in this mode: the other ",
    "options are ignored.",
    "",
    "Here are a few examples:",
    "",
    "# reformat the input",
    "$ yamlfmt <input.yml ",
    "",
    "# validate an IOP-YAML input with the type provided in the file",
    "$ yamlfmt -d iop.so input.yml",
    "",
    "# validate an IOP-YAML input with an explicit type",
    "$ yamlfmt -d iop.so -t pkg.MyStruct input.yml",
    "",
    "# Convert an IOP-JSON input into a YAML document",
    "$ yamlfmt -d iop.so -t pkg.MyStruct -j input.json",
    "",
    "# Convert an IOP-JSON input into a YAML document, and output it and ",
    "# all the included subfiles in a new directory, deleting the input ",
    "# file (and included subfiles)",
    "$ yamlfmt -d iop.so -t pkg.MyStruct -j input.json --delete -o "
    "out/doc.yml",
    "",
    "# Output the raw AST of a YAML document",
    "$ yamlfmt --raw doc.yml",
    "",
    "# Output the whole document as standard YAML, for example for Helm",
    "$ yamlfmt -d iop.so --raw --standard doc.yml",
    "",
    "# Check that the IOP-YAML configurations of two environments keep ",
    "# their meaning",
    "$ yamlfmt -d iop.so --check-compat prod/etc/product.yml "
    "preprod/etc/product.yml",
    "",
    NULL
};

int main(int argc, char **argv)
{
    iop_env_t *iop_env;
    iop_dso_t *dso = NULL;
    const char *filename = NULL;
    const char *arg0;
    popt_t options[] = {
        OPT_FLAG('h', "help", &opts_g.help, "show help"),
        OPT_STR('d', "dso", &opts_g.dso_path, "Path to IOP dso file"),
        OPT_FLAG('j', "json", &opts_g.json_input, "Unpack the input as JSON"),
        OPT_STR('t', "type", &opts_g.type_name, "Name of the IOP type"),
        OPT_STR(
            'o', "output", &opts_g.output_path, "Path to the output file"
        ),
        OPT_FLAG(
            'r', "raw", &opts_g.raw_mode,
            "Format without any presentation details."
        ),
        OPT_FLAG(
            's', "standard", &opts_g.standard,
            "Write standard YAML, for other YAML readers."
        ),
        OPT_FLAG(
            0, "check-compat", &opts_g.check_compat,
            "Only report the constructs that changed meaning."
        ),
        OPT_FLAG(
            0, "delete", &opts_g.delete_input_files,
            "Delete input files (if in JSON format only)."
        ),
        OPT_END(),
    };
    SB_1k(err);
    int ret = EXIT_SUCCESS;
    int err_status = EXIT_FAILURE;

    arg0 = NEXTARG(argc, argv);
    /* With --check-compat, the status 1 means that constructs change
     * meaning: an error exits with 2, a usage error too, even if parseopt()
     * stops before it reads the option. */
    for (int i = 0; i < argc; i++) {
        if (strequal(argv[i], "--check-compat")) {
            err_status = 2;
        }
    }
    argc = parseopt(argc, argv, options, 0);
    if (argc < 0 || opts_g.help || (opts_g.check_compat && argc == 0) ||
        (!opts_g.check_compat && argc > 1))
    {
        makeusage(
            opts_g.help ? EXIT_SUCCESS : err_status, arg0, "[<file>...]",
            description, options
        );
    }

    if (argc >= 1) {
        filename = argv[0];
    }

    if (!opts_g.check_compat && opts_g.json_input &&
        (!opts_g.dso_path || !opts_g.type_name))
    {
        fprintf(stderr, "both `-d` and `-t` are required with JSON input\n");
        return EXIT_FAILURE;
    }

    iop_env = iop_env_new();

    if (opts_g.dso_path) {
        dso = iop_dso_open(iop_env, opts_g.dso_path, &err);
        if (!dso) {
            fprintf(
                stderr, "cannot open dso `%s`: %pL\n", opts_g.dso_path, &err
            );
            ret = err_status;
            goto end;
        }
    }

    if (opts_g.check_compat) {
        ret = check_compat_files(iop_env, argc, argv, dso);
        goto end;
    }

    if (parse_and_repack(iop_env, filename, dso, &err) < 0) {
        fprintf(stderr, "%.*s\n", err.len, err.data);
        ret = EXIT_FAILURE;
        goto end;
    }

end:
    iop_dso_close(&dso);
    iop_env_delete(&iop_env);
    return ret;
}

/* }}} */
