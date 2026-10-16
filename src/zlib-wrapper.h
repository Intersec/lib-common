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

#ifndef IS_LIB_COMMON_ZLIB_WRAPPER_H
#define IS_LIB_COMMON_ZLIB_WRAPPER_H

#include <zlib.h>
#include <lib-common/core.h>
#include <lib-common/str-outbuf.h>

#if __has_feature(nullability)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic error "-Wnullability-completeness"
#  if __has_warning("-Wnullability-completeness-on-arrays")
#    pragma GCC diagnostic ignored "-Wnullability-completeness-on-arrays"
#  endif
#endif

/** Maximum size of the input of sb_add_compressed().
 *
 * The function compresses the whole input in memory. A larger input is a
 * programming error: compress it in a stream instead.
 */
#define SB_ADD_COMPRESSED_MAX (100U << 20)

/** Add compressed data in the string buffer.
 *
 * Takes the chunk of data pointed by @p data and @p dlen and add it
 * compressed using zlib in the sb_t @p out.
 *
 * @param out     output buffer
 * @param data    source data
 * @param dlen    size of the data pointed by @p data.
 * @param level   compression level
 * @param do_gzip if true compresses using 'gzip', else use 'deflate'
 *
 * @return the number of bytes added to @p out, or a negative zlib error:
 * Z_BUF_ERROR if @p dlen is above SB_ADD_COMPRESSED_MAX, or if @p out
 * cannot hold the compressed data. On error, @p out is left unchanged.
 */
ssize_t sb_add_compressed(
    sb_t *nonnull out, const void *nonnull data, size_t dlen, int level,
    bool do_gzip
);

/** Add compressed data to an outbuf: see sb_add_compressed(). */
static inline ssize_t ob_add_compressed(
    outbuf_t *nonnull ob, const void *nonnull data, size_t dlen, int level,
    bool do_gzip
)
{
    int oldlen;
    sb_t *out = outbuf_sb_start(ob, &oldlen);
    ssize_t res = sb_add_compressed(out, data, dlen, level, do_gzip);

    outbuf_sb_end(ob, oldlen);
    return res;
}

/** Add uncompressed data to a string buffer.
 *
 * Takes the compressed chunk of data pointed to by @p data and @p dlen, and
 * adds it uncompressed to the sb_t @p out.
 *
 * The chunk must hold exactly one compressed stream: bytes after the end of
 * the stream are an error. The output size is limited, so that a small
 * chunk from an untrusted source cannot fill the memory.
 *
 * @param out      output buffer
 * @param data     source data
 * @param dlen     size of the data pointed to by @p data.
 * @param max_len  maximum size of the uncompressed data. If @p out cannot
 *                 hold @p max_len more bytes, the function uses the largest
 *                 size that @p out can hold.
 * @param do_gzip  if true, the data is in the gzip format, else in the
 *                 zlib format (RFC 1950)
 *
 * @return the number of bytes added to @p out, or a negative zlib error:
 * Z_BUF_ERROR if the uncompressed data is larger than @p max_len,
 * Z_DATA_ERROR if the chunk is not exactly one valid compressed stream. On
 * error, @p out is left unchanged.
 */
ssize_t sb_add_uncompressed(
    sb_t *nonnull out, const void *nonnull data, size_t dlen, size_t max_len,
    bool do_gzip
);

#if __has_feature(nullability)
#  pragma GCC diagnostic pop
#endif

#endif
