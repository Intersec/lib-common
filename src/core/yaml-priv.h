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

#ifndef IS_LIB_COMMON_CORE_YAML_PRIV_H
#define IS_LIB_COMMON_CORE_YAML_PRIV_H

#include <lib-common/yaml.h>

/* Internals of the YAML parser and packer. Only yaml.c and its tests use
 * them.
 */

qm_kvec_t(
    yaml_pres_node, lstr_t, const yaml__presentation_node__t *nonnull,
    qhash_lstr_hash, qhash_lstr_equal
);

/* This is a yaml.DocumentPresentation transformed into a hashmap. */
typedef struct yaml_presentation_t {
    qm_t(yaml_pres_node) nodes;
} yaml_presentation_t;

bool yaml_data_equals(
    const yaml_data_t *nonnull d1, const yaml_data_t *nonnull d2, bool strong
);

const yaml_presentation_t *nonnull t_yaml_doc_pres_to_map(
    const yaml__document_presentation__t *nonnull doc_pres
);

int yaml_deduce_var_in_string(
    lstr_t tpl, lstr_t value, const qv_t(u8) *nonnull bitmap,
    lstr_t *nonnull var_name, lstr_t *nonnull var_value
);

/* Set the path of the document that \p env parses. The parser resolves the
 * relative includes from the directory of this path.
 */
void yaml_parse_set_fullpath(yaml_parse_t *nonnull env, lstr_t fullpath);

#endif /* IS_LIB_COMMON_CORE_YAML_PRIV_H */
