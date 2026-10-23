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

#ifndef IS_LIB_COMMON_IOP_YAML_H
#define IS_LIB_COMMON_IOP_YAML_H

#include <lib-common/yaml.h>
#include <lib-common/file.h>
#include "core/core.iop.h"

typedef struct iop_env_t iop_env_t;
typedef struct iop_env_ctx_t iop_env_ctx_t;

/* {{{ Parsing */

/** Convert IOP-YAML to an IOP C structure using the t_pool().
 *
 * This function allow to unpack an IOP structure encoded in YAML format in
 * one call. This is equivalent to:
 *
 * This function cannot be used to unpack a class; use `t_iop_yunpack_ptr_ps`
 * instead.
 *
 * \param[in]  iop_env_ctx The IOP environment.
 * \param[in]  ps          The pstream_t to parse.
 * \param[in]  st          The IOP structure description.
 * \param[out] out         Pointer on the IOP structure to write.
 * \param[in]  flags       Bitfield of iop_unpack_flags_t elements. See
 *                         documentation of iop_unpack_flags_t to find out
 *                         which flags are handled.
 * \param[out] pres        If non NULL, it will be set to YAML presentation
 *                         data of the parsed YAML. See yaml.h for details.
 * \param[out] err         If the unpacking fails, this pointer is set to a
 *                         description of the error, allocated on the t_scope.
 */
__must_check__ int t_iop_yunpack_ps(
    const iop_env_ctx_t *nonnull iop_env_ctx, pstream_t *nonnull ps,
    const iop_struct_t *nonnull st, void *nonnull out, unsigned flags,
    yaml__document_presentation__t * nonnull * nullable pres,
    sb_t *nonnull out_err
);

/** Convert IOP-YAML to an IOP C structure using the t_pool().
 *
 * This function acts exactly as `t_iop_yunpack_ps` but allocates
 * (or reallocates) the destination structure.
 *
 * This function MUST be used to unpack a class instead of `t_iop_yunpack_ps`,
 * because the size of a class is not known before unpacking it (this could be
 * a child).
 */
__must_check__ int t_iop_yunpack_ptr_ps(
    const iop_env_ctx_t *nonnull iop_env_ctx, pstream_t *nonnull ps,
    const iop_struct_t *nonnull st, void *nullable *nonnull out,
    unsigned flags, yaml__document_presentation__t * nonnull * nullable pres,
    sb_t *nonnull out_err
);

/** Convert a YAML file into an IOP C structure using the t_pool().
 *
 * See t_iop_junpack_ps.
 */
__must_check__ int t_iop_yunpack_file(
    const iop_env_ctx_t *nonnull iop_env_ctx, const char *nonnull filename,
    const iop_struct_t *nonnull st, void *nonnull out, unsigned flags,
    yaml__document_presentation__t * nonnull * nullable pres,
    sb_t *nonnull out_err
);

/** Convert a YAML file into an IOP C structure using the t_pool().
 *
 * See t_iop_junpack_ptr_ps.
 */
__must_check__ int t_iop_yunpack_ptr_file(
    const iop_env_ctx_t *nonnull iop_env_ctx, const char *nonnull filename,
    const iop_struct_t *nonnull st, void *nullable *nonnull out,
    unsigned flags, yaml__document_presentation__t * nonnull * nullable pres,
    sb_t *nonnull out_err
);

/** Convert a YAML data into an IOP C structure using the t_pool().
 *
 * This function can be used if the YAML data has already been parsed. If
 * that is not the case, you should use the others t_iop_yunpack functions
 * instead.
 */
__must_check__ int t_iop_yunpack_yaml_data(
    const iop_env_ctx_t *nonnull iop_env_ctx, const yaml_data_t *nonnull data,
    const iop_struct_t *nonnull st, void *nonnull out, unsigned flags,
    sb_t *nonnull out_err
);

/** Convert a YAML data into an IOP C structure using the t_pool().
 *
 * See t_iop_yunpack_yaml_data.
 */
__must_check__ int t_iop_yunpack_ptr_yaml_data(
    const iop_env_ctx_t *nonnull iop_env_ctx, const yaml_data_t *nonnull data,
    const iop_struct_t *nonnull st, void *nullable *nonnull out,
    unsigned flags, sb_t *nonnull out_err
);

/* }}} */
/* {{{ Generating YAML */

/** Convert an IOP C structure to IOP-YAML.
 *
 * See iop_ypack. This function can be used to provide specific packing flags.
 * *DO NOT USE THIS*. Use iop_ypack instead.
 */
void t_iop_sb_ypack_with_flags(
    sb_t *nonnull sb, const iop_struct_t *nonnull st,
    const void *nonnull value,
    const yaml__document_presentation__t *nullable pres, unsigned flags
);

/** Pack an IOP C structure to IOP-YAML in a sb_t, with IOP and YAML
 * packing flags.
 *
 * See t_iop_sb_ypack(), which uses IOP_JPACK_SKIP_DEFAULT,
 * IOP_JPACK_SKIP_EMPTY_ARRAYS, IOP_JPACK_SKIP_EMPTY_STRUCTS and
 * IOP_JPACK_SKIP_OPTIONAL_CLASS_NAMES, and no YAML flag.
 *
 * \param[in] flags       Bitfield of iop_jpack_flags elements. The YAML
 *                        packer reads IOP_JPACK_SKIP_PRIVATE and the 4
 *                        flags above.
 * \param[in] yaml_flags  Bitfield of yaml_pack_flags_t elements, for example
 *                        YAML_PACK_STANDARD to write standard YAML.
 */
void t_iop_sb_ypack_with_yaml_flags(
    sb_t *nonnull sb, const iop_struct_t *nonnull st,
    const void *nonnull value,
    const yaml__document_presentation__t *nullable pres, unsigned flags,
    unsigned yaml_flags
);

/** Pack an IOP C structure to IOP-YAML in a sb_t.
 *
 * See iop_ypack().
 */
/* XXX: this is t_ function as the sb may be t_ allocated, and this would
 * prevent declaring a new t_scope inside the function, which we need. */
void t_iop_sb_ypack(
    sb_t *nonnull sb, const iop_struct_t *nonnull st,
    const void *nonnull value,
    const yaml__document_presentation__t *nullable pres
);

/** Pack an IOP C structure in an IOP-YAML file.
 *
 * \param[in]  filename   The file in which the value is packed.
 * \param[in]  file_mode  The mode to use when opening the file.
 * \param[in]  st         IOP structure description.
 * \param[in]  value      Pointer on the IOP structure to pack.
 * \param[in]  presentation  Optional presentation details for YAML repacking.
 *                           This is created when parsing YAML, and can be
 *                           used to repack the object with the same
 *                           presentation.
 * \param[out] err        Buffer filled in case of error.
 */
int iop_ypack_file(
    const char *nonnull filename, mode_t file_mode,
    const iop_struct_t *nonnull st, const void *nonnull value,
    const yaml__document_presentation__t *nullable presentation,
    sb_t *nonnull err
);

#define iop_ypack_file(filename, st, value, presentation, err)               \
    (iop_ypack_file)((filename), 0644, (st), (value), (presentation), (err))

/** Pack an IOP C structure in an IOP-YAML file with custom pack flags.
 *
 * Same as iop_ypack_file, but lets the caller control the IOP pack flags
 * mask. Use with caution: the flags applied by default in iop_ypack_file
 * are chosen to keep the output safe and stable; the caller takes
 * responsibility for whichever subset it picks here.
 */
int iop_ypack_file_with_flags(
    const char *nonnull filename, mode_t file_mode,
    const iop_struct_t *nonnull st, const void *nonnull value,
    const yaml__document_presentation__t *nullable presentation,
    unsigned flags, sb_t *nonnull err
);

/** Convert an IOP C structure into a YAML data AST. */
void t_iop_to_yaml_data(
    const iop_struct_t *nonnull desc, const void *nonnull value,
    yaml_data_t *nonnull data
);

/* }}} */
/* {{{ Various helpers */

/** Convert JSON subfiles to a YAML document presentation.
 *
 * This helper can be used to convert an IOP-JSON document into an IOP-YAML
 * one. IOP-JSON only handles includes as "presentation data". This function
 * can be used to convert those includes into a YAML document presentation,
 * so that the repacked YAML data will keep the same includes and subfiles.
 *
 * If type IOP struct definition that is referenced by the IOP path is
 * provided with \p st, the generated presentation will use proper includes:
 *   includeraw for strings, and include for the rest.
 */
yaml__document_presentation__t *t_build_yaml_pres_from_json_subfiles(
    const iop_env_ctx_t *nonnull iop_env_ctx,
    const iop_json_subfile__array_t *nonnull subfiles,
    const iop_struct_t *nullable st, const void *nullable value
);

/** Extract the list of subfiles from a YAML presentation.
 *
 * This helper can be used to get the list of subfiles inclused in a YAML
 * document presentation, relative to the main YAML file.
 *
 * \param[in]  pres      The YAML presentation.
 * \param[out] subfiles  The list of subfiles.
 */
void t_yaml_pres_get_flat_subfiles(
    const yaml__document_presentation__t *pres, qv_t(lstr) *subfiles
);

/* }}} */

MODULE_DECLARE(iop_yaml);

#endif
