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

#include <sys/file.h>
#include <lib-common/unix.h>
#include <lib-common/datetime.h>

#include <lib-common/http.h>
#include <lib-common/net/hpack.h>
#include <lib-common/http2.h>

#include <lib-common/iop.h>
#include <lib-common/core/core.iop.h>

#include <lib-common/file.h>

#include <openssl/ssl.h>

#include "httptokens.h"

static struct {
    logger_t logger;
    unsigned http2_conn_count;
    unsigned httpc_query_count;
    int ssl_keylog_fd;
    char *ssl_keylog_file_path;
} http_g = {
#define _G http_g
    .logger = LOGGER_INIT_INHERITS(NULL, "http"),
    .ssl_keylog_fd = -1,
    .ssl_keylog_file_path = NULL,
};

/*
 * rfc 2616 TODO list:
 *
 * ETags
 * Range requests
 *
 * Automatically transform chunked-encoding to C-L for HTTP/1.0
 *
 */

enum http_parse_code {
    PARSE_MISSING_DATA = 1,
    PARSE_OK = 0,
    PARSE_ERROR = -1,
};

struct http_date {
    time_t date;
    char buf[sizeof("Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n")];
};
static __thread struct http_date date_cache_g;

/* "()<>@,;:\<>/[]?={} \t" + 1..31 + DEL  */
static ctype_desc_t const http_non_token = {{
    0xffffffff,
    0xfc009301,
    0x38000001,
    0xa8000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

static void httpd_mark_query_answered(httpd_query_t *q);

static void httpd_trigger_destroy(httpd_trigger_t *cb, unsigned delta)
{
    assert(cb->refcnt >= delta);

    cb->refcnt -= delta;
    if (cb->refcnt == 0) {
        lstr_wipe(&cb->auth_realm);
        if (cb->destroy) {
            cb->destroy(cb);
        } else {
            p_delete(&cb);
        }
    }
}

httpd_trigger_t *httpd_trigger_dup(httpd_trigger_t *cb)
{
    cb->refcnt += 2;
    return cb;
}

void httpd_trigger_delete(httpd_trigger_t **cbp)
{
    if (*cbp) {
        httpd_trigger_destroy(*cbp, 2);
        *cbp = NULL;
    }
}

void httpd_trigger_persist(httpd_trigger_t *cb)
{
    cb->refcnt |= 1;
}

void httpd_trigger_loose(httpd_trigger_t *cb)
{
    httpd_trigger_destroy(cb, cb->refcnt & 1);
}

static int httpd_trigger_basic_auth_anonymous(
    httpd_trigger_t *nonnull cb, httpd_query_t *nonnull q, pstream_t user,
    pstream_t pw
)
{
    return 0;
}

static int httpd_trigger_bearer_auth_anonymous(
    httpd_trigger_t *nonnull cb, httpd_query_t *nonnull q, pstream_t token
)
{
    return 0;
}

void httpd_trigger_set_anonymous(httpd_trigger_t *cb)
{
    httpd_trigger_set_auth(
        cb, &httpd_trigger_basic_auth_anonymous,
        &httpd_trigger_bearer_auth_anonymous, NULL
    );
}

/* zlib helpers {{{ */

#define HTTP_ZLIB_BUFSIZ (64 << 10)

static void http_zlib_stream_reset(z_stream *s)
{
    s->next_in = s->next_out = NULL;
    s->avail_in = s->avail_out = 0;
}

#define http_zlib_inflate_init(w)                                            \
    ({                                                                       \
        typeof(*(w)) *_w = (w);                                              \
                                                                             \
        if (_w->zs.state == NULL) {                                          \
            if (inflateInit2(&_w->zs, MAX_WBITS + 32) != Z_OK)               \
                logger_panic(&_G.logger, "zlib error");                      \
        }                                                                    \
        http_zlib_stream_reset(&_w->zs);                                     \
        _w->compressed = true;                                               \
    })

#define http_zlib_reset(w)                                                   \
    ({                                                                       \
        typeof(*(w)) *_w = (w);                                              \
                                                                             \
        if (_w->compressed) {                                                \
            http_zlib_stream_reset(&_w->zs);                                 \
            inflateReset(&_w->zs);                                           \
            _w->compressed = false;                                          \
        }                                                                    \
    })

#define http_zlib_wipe(w)                                                    \
    ({                                                                       \
        typeof(*(w)) *_w = (w);                                              \
                                                                             \
        if (_w->zs.state)                                                    \
            inflateEnd(&_w->zs);                                             \
        _w->compressed = false;                                              \
    })

static int
http_zlib_inflate(z_stream *s, int *clen, sb_t *out, pstream_t *in, int flush)
{
    int rc;

    s->next_in = (Bytef *)in->s;
    s->avail_in = ps_len(in);

    for (;;) {
        size_t sz = MAX(HTTP_ZLIB_BUFSIZ, s->avail_in * 4);

        s->next_out = (Bytef *)sb_grow(out, sz);
        s->avail_out = sb_avail(out);

        rc = inflate(s, flush ? Z_FINISH : Z_SYNC_FLUSH);
        switch (rc) {
        case Z_BUF_ERROR:
        case Z_OK:
        case Z_STREAM_END:
            __sb_fixlen(out, (char *)s->next_out - out->data);
            if (*clen >= 0) {
                *clen -= (char *)s->next_in - in->s;
            }
            __ps_skip_upto(in, s->next_in);
            break;
        default:
            return rc;
        }

        if (rc == Z_STREAM_END && ps_len(in)) {
            return Z_STREAM_ERROR;
        }
        if (rc == Z_BUF_ERROR) {
            if (s->avail_in) {
                continue;
            }
            if (flush) {
                return Z_STREAM_ERROR;
            }
            return 0;
        }
        return 0;
    }
}

/* }}} */
/* RFC 2616 helpers {{{ */

#define PARSE_RETHROW(e)                                                     \
    ({                                                                       \
        int __e = (e);                                                       \
        if (unlikely(__e)) {                                                 \
            return __e;                                                      \
        }                                                                    \
    })

static inline void http_skipspaces(pstream_t *ps)
{
    while (ps->s < ps->s_end && (ps->s[0] == ' ' || ps->s[0] == '\t')) {
        ps->s++;
    }
}

/* rfc 2616, §2.2: Basic rules */
static inline int
http_getline(pstream_t *ps, unsigned max_len, pstream_t *out)
{
    const char *p = memmem(ps->s, ps_len(ps), "\r\n", 2);

    if (unlikely(!p)) {
        *out = ps_initptr(NULL, NULL);
        if (ps_len(ps) > max_len) {
            return PARSE_ERROR;
        }
        return PARSE_MISSING_DATA;
    }
    *out = ps_initptr(ps->s, p);
    return __ps_skip_upto(ps, p + 2);
}

/* rfc 2616, §3.3.1: Full Date */
static char const *const days[7] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat",
};
static char const *const months[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
};

static inline void http_update_date_cache(struct http_date *out, time_t now)
{
    if (out->date != now) {
        struct tm tm;

        gmtime_r(&now, &tm);
        sprintf(
            out->buf, "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n",
            days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon],
            tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec
        );
    }
}

void httpd_put_date_hdr(outbuf_t *ob, const char *hdr, time_t now)
{
    struct tm tm;

    gmtime_r(&now, &tm);
    ob_addf(
        ob, "%s: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n", hdr,
        days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon], tm.tm_year + 1900,
        tm.tm_hour, tm.tm_min, tm.tm_sec
    );
}

/* rfc 2616: §4.2: Message Headers */

/* FIXME: deal with quotes and similar stuff in 'ps' */
static ALWAYS_INLINE bool http_hdr_equals(pstream_t ps, const char *v)
{
    /* HTTP tokens are compared case-insensitively with ASCII rules;
     * lstr_ascii_iequal() folds case the ASCII way, independent of the
     * process locale (unlike tolower()). */
    return lstr_ascii_iequal(LSTR_PS_V(&ps), LSTR(v));
}

static bool http_hdr_contains(pstream_t ps, const char *v)
{
    pstream_t tmp = ps_initptr(NULL, NULL);

    while (ps_get_ps_chr(&ps, ',', &tmp) == 0) {
        ps_trim(&tmp);
        __ps_skip(&ps, 1);

        if (http_hdr_equals(tmp, v)) {
            return true;
        }
    }
    ps_trim(&ps);
    return http_hdr_equals(ps, v);
}

/* rfc 2616: §5.1: Request Line */

static int t_urldecode(httpd_qinfo_t *rq, pstream_t ps)
{
    char *buf = t_new_raw(char, ps_len(&ps) + 1);
    char *p = buf;

    rq->vars = ps_initptr(NULL, NULL);

    while (!ps_done(&ps)) {
        int c = __ps_getc(&ps);

        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            c = RETHROW(ps_hexdecode(&ps));
        }
        if (c == '?') {
            *p++ = '\0';
            rq->vars = ps;
            break;
        }
        if (unlikely(c == '\0')) {
            /* A decoded NUL (e.g. %00) would truncate the path when it is
             * later used as a C string (path_simplify2, ps_initstr below),
             * silently bypassing suffix checks. Reject the request. */
            return -1;
        }
        *p++ = c;
    }
    *p++ = '\0';

    path_simplify2(buf, true);
    rq->prefix = ps_initptr(NULL, NULL);
    rq->query = ps_initstr(buf);
    return 0;
}

static int ps_get_ver(pstream_t *ps)
{
    int i = ps_geti(ps);

    PS_WANT(i >= 0 && i < 128);
    return i;
}

static int
t_http_parse_request_line(pstream_t *ps, unsigned max_len, httpd_qinfo_t *req)
{
    pstream_t line, method, uri;

    do {
        PARSE_RETHROW(http_getline(ps, max_len, &line));
    } while (ps_len(&line) == 0);

    PS_CHECK(ps_get_ps_chr(&line, ' ', &method));
    __ps_skip(&line, 1);

    switch (http_get_token_ps(method)) {
#define CASE(c)                                                              \
    case HTTP_TK_##c:                                                        \
        req->method = HTTP_METHOD_##c;                                       \
        break
        CASE(CONNECT);
        CASE(DELETE);
        CASE(GET);
        CASE(HEAD);
        CASE(OPTIONS);
        CASE(POST);
        CASE(PUT);
        CASE(TRACE);
        CASE(PATCH);
    default:
        req->method = HTTP_METHOD_ERROR;
        return PARSE_ERROR;
#undef CASE
    }

    uri = ps_initptr(NULL, NULL);
    PS_CHECK(ps_get_ps_chr(&line, ' ', &uri));
    __ps_skip(&line, 1);

    if (ps_skipstr(&uri, "http://") == 0 || ps_skipstr(&uri, "https://") == 0)
    {
        PS_CHECK(ps_get_ps_chr(&uri, '/', &req->host));
    } else {
        p_clear(&req->host, 1);
        if (uri.s[0] != '/' && !ps_memequal(&uri, "*", 1)) {
            return PARSE_ERROR;
        }
    }
    RETHROW(t_urldecode(req, uri));
    PS_CHECK(ps_skipstr(&line, "HTTP/"));
    if (ps_len(&line) == 0 || !isdigit(line.b[0])) {
        return PARSE_ERROR;
    }
    req->http_version = RETHROW(ps_get_ver(&line)) << 8;
    if (ps_getc(&line) != '.' || ps_len(&line) == 0 || !isdigit(line.b[0])) {
        return PARSE_ERROR;
    }
    req->http_version |= RETHROW(ps_get_ver(&line));
    return ps_len(&line) ? PARSE_ERROR : 0;
}

/* RFC 7230 3.2 / 3.1.2: a header field value and the status reason phrase
 * may contain VCHAR, SP, HTAB and obs-text, but no other control character.
 * An embedded CTL (NUL, CR, LF, ...) enables header/response splitting and
 * request smuggling, so such a value must be rejected. This set is every
 * CTL except HTAB (0x09), plus DEL (0x7f): word 0 = 0..0x1f minus bit 9,
 * word 3 bit 31 = 0x7f. */
static ctype_desc_t const http_invalid_value_chars = {{
    0xfffffdff,
    0x00000000,
    0x00000000,
    0x80000000,
    0x00000000,
    0x00000000,
    0x00000000,
    0x00000000,
}};

/* rfc 2616: §6.1: Status Line */

static inline int
http_parse_status_line(pstream_t *ps, unsigned max_len, httpc_qinfo_t *qi)
{
    pstream_t line, code;

    PARSE_RETHROW(http_getline(ps, max_len, &line));

    if (ps_skipstr(&line, "HTTP/")) {
        return PARSE_ERROR;
    }
    if (ps_len(&line) == 0 || !isdigit(line.b[0])) {
        return PARSE_ERROR;
    }
    qi->http_version = RETHROW(ps_get_ver(&line)) << 8;
    if (ps_getc(&line) != '.' || ps_len(&line) == 0 || !isdigit(line.b[0])) {
        return PARSE_ERROR;
    }
    qi->http_version |= RETHROW(ps_get_ver(&line));
    if (ps_skipc(&line, ' ') < 0) {
        return PARSE_ERROR;
    }

    if (ps_get_ps_chr(&line, ' ', &code) || ps_len(&code) != 3) {
        return PARSE_ERROR;
    }
    __ps_skip(&line, 1);

    qi->code = ps_geti(&code);
    if ((int)qi->code < 100 || (int)qi->code >= 600) {
        return PARSE_ERROR;
    }
    qi->reason = line;
    if (ps_has_char_in_ctype(&qi->reason, &http_invalid_value_chars)) {
        return PARSE_ERROR;
    }
    return PARSE_OK;
}

#undef PARSE_RETHROW

static void http_chunk_patch(outbuf_t *ob, char *buf, unsigned len)
{
    if (len == 0) {
        sb_shrink(&ob->sb, 12);
        ob->length -= 12;
        ob->sb_trailing -= 12;
    } else {
        buf[0] = '\r';
        buf[1] = '\n';
        buf[2] = __str_digits_lower[(len >> 28) & 0xf];
        buf[3] = __str_digits_lower[(len >> 24) & 0xf];
        buf[4] = __str_digits_lower[(len >> 20) & 0xf];
        buf[5] = __str_digits_lower[(len >> 16) & 0xf];
        buf[6] = __str_digits_lower[(len >> 12) & 0xf];
        buf[7] = __str_digits_lower[(len >> 8) & 0xf];
        buf[8] = __str_digits_lower[(len >> 4) & 0xf];
        buf[9] = __str_digits_lower[(len >> 0) & 0xf];
        buf[10] = '\r';
        buf[11] = '\n';
    }
}

#define CLENGTH_RESERVE 12

static void
http_clength_patch(outbuf_t *ob, char s[static CLENGTH_RESERVE], unsigned len)
{
    (sprintf)(s, "%10d\r", len);
    s[CLENGTH_RESERVE - 1] = '\n';
}

/* }}} */
/* HTTPS helpers {{{ */

ALWAYS_INLINE static int ssl_add_verify_file(SSL_CTX *ctx, lstr_t path)
{
    return SSL_CTX_load_verify_locations(ctx, path.s, NULL) == 1 ? 0 : -1;
}

#if OPENSSL_VERSION_IS(>, 1, 1, 0)

static int ssl_open_keylog_file(void)
{
    if (_G.ssl_keylog_fd >= 0) {
        return 0;
    }

    /* Give read and write permission for user only. */
    _G.ssl_keylog_fd = open(
        _G.ssl_keylog_file_path, O_CREAT | O_WRONLY | O_APPEND,
        S_IRUSR | S_IWUSR
    );

    if (_G.ssl_keylog_fd < 0) {
        return -1;
    }

    return 0;
}

static void ssl_keylog_cb(const SSL *ssl, const char *line)
{
    /* This callback is called when TLS key is generated or received, so it is
     * for example called systematically at handshake. It will store the key
     * for debugging purposes allowing us to decode exchanges. */

    /* If _G.ssl_keylog_file_path is NULL, ssl_keylog_cb is not called. */
    assert(_G.ssl_keylog_file_path);

    if (ssl_open_keylog_file() < 0) {
        logger_trace(
            &_G.logger, 1,
            "error when trying to open file from "
            "env var 'SSLKEYLOGFILE' value '%s': %m",
            _G.ssl_keylog_file_path
        );
        return;
    }

    if (flock(_G.ssl_keylog_fd, LOCK_EX) < 0) {
        logger_trace(
            &_G.logger, 1, "error when locking SSL key log file:  `%m`"
        );
        return;
    }

    if ((write(_G.ssl_keylog_fd, line, strlen(line)) < 0) ||
        (write(_G.ssl_keylog_fd, "\n", 1) < 0))
    {
        logger_trace(&_G.logger, 1, "error when writing SSL key: `%m`");
    }

    flock(_G.ssl_keylog_fd, LOCK_UN);
}

static void set_ssl_keylog_cb(SSL_CTX *ssl_ctx)
{
    if (!_G.ssl_keylog_file_path) {
        return;
    }

    if (ssl_open_keylog_file() < 0) {
        logger_error(
            &_G.logger,
            "error when trying to open file from "
            "env var 'SSLKEYLOGFILE' value '%s': %m",
            _G.ssl_keylog_file_path
        );
        return;
    }

    SSL_CTX_set_keylog_callback(ssl_ctx, ssl_keylog_cb);
}

#endif

static void close_ssl_keylog_file(void)
{
    if (p_close(&_G.ssl_keylog_fd) < 0) {
        logger_error(
            &_G.logger, "error when closing file `%s`: `%m`",
            _G.ssl_keylog_file_path
        );
    }
}

/* }}} */
/* HTTPD Queries {{{ */

/*
 * HTTPD queries refcounting holds:
 *  - 1 for the fact that it has an owner.
 *  - 1 for the fact it hasn't been answered yet.
 *  - 1 for the fact it hasn't been parsed yet.
 * Hence it's obj_retained() on creation, always.
 */

httpd_qinfo_t *httpd_qinfo_dup(const httpd_qinfo_t *info)
{
    httpd_qinfo_t *res;
    size_t len = sizeof(info);
    void *p;
    intptr_t offs;

    len += sizeof(info->hdrs[0]) * info->hdrs_len;
    len += ps_len(&info->host);
    len += ps_len(&info->prefix);
    len += ps_len(&info->query);
    len += ps_len(&info->vars);
    len += ps_len(&info->hdrs_ps);

    res = p_new_extra(httpd_qinfo_t, len);
    memcpy(res, info, offsetof(httpd_qinfo_t, host));
    res->hdrs = (void *)&res[1];
    p = res->hdrs + res->hdrs_len;
    res->host.s = p;
    res->host.s_end = p = mempcpy(p, info->host.s, ps_len(&info->host));
    res->prefix.s = p;
    res->prefix.s_end = p = mempcpy(p, info->prefix.s, ps_len(&info->prefix));
    res->query.s = p;
    res->query.s_end = p = mempcpy(p, info->query.s, ps_len(&info->query));
    res->vars.s = p;
    res->vars.s_end = p = mempcpy(p, info->vars.s, ps_len(&info->vars));
    res->hdrs_ps.s = p;
    res->hdrs_ps.s_end = mempcpy(p, info->hdrs_ps.s, ps_len(&info->hdrs_ps));

    offs = res->hdrs_ps.s - info->hdrs_ps.s;
    for (int i = 0; i < res->hdrs_len; i++) {
        http_qhdr_t *lhs = &res->hdrs[i];
        const http_qhdr_t *rhs = &info->hdrs[i];

        lhs->wkhdr = rhs->wkhdr;
        lhs->key = ps_initptr(rhs->key.s + offs, rhs->key.s_end + offs);
        lhs->val = ps_initptr(rhs->val.s + offs, rhs->val.s_end + offs);
    }
    return res;
}

static httpd_query_t *httpd_query_create(httpd_t *w, httpd_trigger_t *cb)
{
    httpd_query_t *q;

    if (cb) {
        q = obj_new_of_class(httpd_query, cb->query_cls);
    } else {
        q = obj_new(httpd_query);
    }

    if (w->queries == 0) {
        q->ob = &w->ob;
    }
    /* ensure refcount is 3: owned, unanwsered, unparsed */
    obj_retain(q);
    obj_retain(q);
    q->owner = w;
    dlist_add_tail(&w->query_list, &q->query_link);
    if (cb) {
        q->trig_cb = httpd_trigger_dup(cb);
    }
    return q;
}

static ALWAYS_INLINE void httpd_query_detach(httpd_query_t *q)
{
    httpd_t *w = q->owner;

    if (w) {
        if (!q->own_ob) {
            q->ob = NULL;
        }
        dlist_remove(&q->query_link);
        if (q->parsed) {
            w->queries--;
        }
        w->queries_done -= q->answered;
        q->owner = NULL;
        obj_release(&q);
    }
}

static httpd_query_t *httpd_query_init(httpd_query_t *q)
{
    sb_init(&q->payload);
    q->http_version = HTTP_1_1;
    return q;
}

static void httpd_query_wipe(httpd_query_t *q)
{
    if (q->trig_cb) {
        if (q->trig_cb->on_query_wipe) {
            q->trig_cb->on_query_wipe(q);
        }
        httpd_trigger_delete(&q->trig_cb);
    }
    if (q->own_ob) {
        ob_delete(&q->ob);
    }
    httpd_qinfo_delete(&q->qinfo);
    sb_wipe(&q->payload);
    httpd_query_detach(q);
}

static void httpd_query_on_data_bufferize(httpd_query_t *q, pstream_t ps)
{
    size_t plen = ps_len(&ps);

    if (unlikely(plen + q->payload.len > q->payload_max_size)) {
        httpd_reject(
            q, REQUEST_ENTITY_TOO_LARGE, "payload is larger than %d octets",
            q->payload_max_size
        );
        return;
    }
    sb_add(&q->payload, ps.s, plen);
}

void httpd_bufferize(httpd_query_t *q, unsigned maxsize)
{
    const httpd_qinfo_t *inf = q->qinfo;

    q->payload_max_size = maxsize;
    q->on_data = &httpd_query_on_data_bufferize;
    /* Reuse the Content-Length parsed (and validated) by the request parser
     * rather than re-parsing the header value here. A value of -1 means no
     * (usable) Content-Length, so there is nothing to pre-grow. */
    if (!inf || inf->content_length < 0) {
        return;
    }
    if (unlikely((unsigned)inf->content_length > maxsize)) {
        httpd_reject(
            q, REQUEST_ENTITY_TOO_LARGE, "payload is larger than %d octets",
            maxsize
        );
    } else {
        sb_grow(&q->payload, inf->content_length);
    }
}

OBJ_VTABLE(httpd_query) {
    cls->init = httpd_query_init;
    cls->wipe = httpd_query_wipe;
}

/*---- low level httpd_query reply functions ----*/

outbuf_t *
httpd_reply_hdrs_start(httpd_query_t *q, int code, bool force_uncacheable)
{
    outbuf_t *ob = httpd_get_ob(q);

    http_update_date_cache(&date_cache_g, lp_getsec());

    assert(!q->hdrs_started && !q->hdrs_done);

    q->answer_code = code;
    ob_addf(
        ob, "HTTP/1.%d %d %*pM\r\n", HTTP_MINOR(q->http_version), code,
        LSTR_FMT_ARG(http_code_to_str(code))
    );
    ob_add(ob, date_cache_g.buf, sizeof(date_cache_g.buf) - 1);
    ob_adds(ob, "Accept-Encoding: identity, gzip, deflate\r\n");

    /* XXX: For CORS purposes, allow all origins for now */
    ob_adds(ob, "Access-Control-Allow-Origin: *\r\n");

    if (q->owner && q->owner->connection_close) {
        if (!q->conn_close) {
            ob_adds(ob, "Connection: close\r\n");
            q->conn_close = true;
        }
    }
    if (force_uncacheable) {
        ob_adds(
            ob, "Cache-Control: no-store, no-cache, must-revalidate\r\n"
                "Pragma: no-cache\r\n"
        );
    }
    q->hdrs_started = true;
    return ob;
}

void httpd_reply_hdrs_done(httpd_query_t *q, int clen, bool chunked)
{
    outbuf_t *ob = httpd_get_ob(q);

    assert(!q->hdrs_done);
    q->hdrs_done = true;

    if (q->answer_code == HTTP_CODE_NO_CONTENT ||
        (q->answer_code >= 100 && q->answer_code < 199))
    {
        /* rfc 7230: §3.3.2
         * A server MUST NOT send a Content-Length header field in any
         * response with a status code of 1xx (Informational) or 204 (No
         * Content).
         */
        assert(clen <= 0);
        ob_adds(ob, "\r\n");
        return;
    }

    if (clen >= 0) {
        ob_addf(ob, "Content-Length: %d\r\n\r\n", clen);
        return;
    }

    if (chunked) {
        if (likely(q->http_version != HTTP_1_0)) {
            q->chunked = true;
            ob_adds(ob, "Transfer-Encoding: chunked\r\n");
            /* XXX: no \r\n because http_chunk_patch adds it */
        } else {
            /* FIXME: we aren't allowed to fallback to the non chunked case
             *        here because it would break assumptions from the caller
             *        that it can stream the answer with returns in the event
             *        loop
             */
            if (!q->conn_close) {
                ob_adds(ob, "Connection: close\r\n");
                q->conn_close = true;
            }
            if (q->owner) {
                q->owner->connection_close = true;
            }
            ob_adds(ob, "\r\n");
        }
    } else {
        q->clength_hack = true;
        ob_adds(ob, "Content-Length: ");
        q->chunk_hdr_offs = ob_reserve(ob, CLENGTH_RESERVE);
        ob_adds(ob, "\r\n");
        q->chunk_prev_length = ob->length;
    }
}

void httpd_reply_chunk_done_(httpd_query_t *q, outbuf_t *ob)
{
    assert(q->chunk_started);
    q->chunk_started = false;
    http_chunk_patch(
        ob, ob->sb.data + q->chunk_hdr_offs, ob->length - q->chunk_prev_length
    );
}

__attribute__((format(printf, 4, 0))) static void httpd_notify_status(
    httpd_t *w, httpd_query_t *q, int handler, const char *fmt, va_list va
);

/* Notify a status whose format takes no argument.
 *
 * A va_list can only be started by a variadic function, hence this wrapper:
 * handing over one that was merely declared is undefined, and on aarch64 it
 * is a struct passed by value, so the compiler does reject it.
 */
__attribute__((format(printf, 4, 5))) static void httpd_notify_statusf(
    httpd_t *nullable w, httpd_query_t *q, int handler, const char *fmt, ...
)
{
    va_list va;

    va_start(va, fmt);
    httpd_notify_status(w, q, handler, fmt, va);
    va_end(va);
}

static void httpd_trace_query_result(httpd_query_t *q)
{
    if (q->qinfo && logger_is_traced(&_G.logger, 1)) {
        lstr_t answer_code = http_code_to_str(q->answer_code);

        logger_trace(
            &_G.logger, 1, "query `%*pM` finished (%d - %*pM)",
            PS_FMT_ARG(&q->qinfo->query), q->answer_code,
            LSTR_FMT_ARG(answer_code)
        );

        logger_trace(
            &_G.logger, 2, "query header was:\n%*pM",
            PS_FMT_ARG(&q->qinfo->hdrs_ps)
        );

        logger_trace(
            &_G.logger, 3, "query payload was:\n%*pM", SB_FMT_ARG(&q->payload)
        );
    }
}

void httpd_reply_done(httpd_query_t *q)
{
    outbuf_t *ob = httpd_get_ob(q);

    assert(q->hdrs_done && !q->answered && !q->chunk_started);
    if (q->chunked) {
        ob_adds(ob, "\r\n0\r\n\r\n");
    }
    if (q->clength_hack) {
        http_clength_patch(
            ob, ob->sb.data + q->chunk_hdr_offs,
            ob->length - q->chunk_prev_length
        );
        q->clength_hack = false;
    }
    httpd_notify_statusf(q->owner, q, HTTPD_QUERY_STATUS_ANSWERED, "");
    httpd_trace_query_result(q);
    httpd_mark_query_answered(q);
}

static void httpd_set_mask(httpd_t *w);

void httpd_signal_write(httpd_query_t *q)
{
    httpd_t *w = q->owner;

    if (w) {
        assert(q->hdrs_done && !q->answered && !q->chunk_started);
        httpd_set_mask(w);
    }
}

/*---- high level httpd_query reply functions ----*/

static ALWAYS_INLINE void httpd_query_reply_100continue_(httpd_query_t *q)
{
    if (q->answered || q->hdrs_started) {
        return;
    }
    if (q->expect100cont) {
        ob_addf(
            httpd_get_ob(q), "HTTP/1.%d 100 Continue\r\n\r\n",
            HTTP_MINOR(q->http_version)
        );
        q->expect100cont = false;
    }
}

void httpd_reply_202accepted(httpd_query_t *q)
{
    if (q->answered || q->hdrs_started) {
        return;
    }

    httpd_reply_hdrs_start(q, HTTP_CODE_ACCEPTED, false);
    httpd_reply_hdrs_done(q, 0, false);
    httpd_reply_done(q);
}

void httpd_reject_(httpd_query_t *q, int code, const char *fmt, ...)
{
    va_list ap;
    outbuf_t *ob;

    if (q->answered || q->hdrs_started) {
        return;
    }

    ob = httpd_reply_hdrs_start(q, code, false);
    ob_adds(ob, "Content-Type: text/html\r\n");
    httpd_reply_hdrs_done(q, -1, false);

    ob_addf(
        ob, "<html><body><h1>%d - %*pM</h1><p>", code,
        LSTR_FMT_ARG(http_code_to_str(code))
    );
    va_start(ap, fmt);
    ob_addvf(ob, fmt, ap);
    va_end(ap);
    ob_adds(ob, "</p></body></html>\r\n");

    va_start(ap, fmt);
    httpd_notify_status(q->owner, q, HTTPD_QUERY_STATUS_ANSWERED, fmt, ap);
    va_end(ap);
    httpd_reply_done(q);
}

void httpd_reject_unauthorized(httpd_query_t *q, lstr_t auth_realm)
{
    const lstr_t body = LSTR(
        "<html><body>"
        "<h1>401 - Authentication required</h1>"
        "</body></html>\r\n"
    );
    outbuf_t *ob;

    if (q->answered || q->hdrs_started) {
        return;
    }

    ob = httpd_reply_hdrs_start(q, HTTP_CODE_UNAUTHORIZED, false);
    ob_adds(ob, "Content-Type: text/html\r\n");
    ob_addf(
        ob, "WWW-Authenticate: Basic realm=\"%*pM\"\r\n",
        LSTR_FMT_ARG(auth_realm)
    );
    httpd_reply_hdrs_done(q, body.len, false);
    ob_add(ob, body.s, body.len);

    httpd_notify_statusf(q->owner, q, HTTP_CODE_UNAUTHORIZED, "");
    httpd_reply_done(q);
}

static void httpc_set_sni(SSL *ssl, const lstr_t tls_server_name)
{
    t_scope;

    const char *tls_server_name_s;

    if (tls_server_name.len == 0) {
        return;
    }

    /* guarantee string given to SSL_set_tlsext_host_name is
     * NULL terminated */
    tls_server_name_s = t_dupz(tls_server_name.s, tls_server_name.len);
    if (SSL_set_tlsext_host_name(ssl, tls_server_name_s) == 1) {
        logger_trace(&http_g.logger, 1, "set SNI to %s", tls_server_name_s);
    } else {
        logger_error(
            &http_g.logger, "failed to set SNI to %s", tls_server_name_s
        );
    }
}

/* }}} */
/* HTTPD Triggers {{{ */

static httpd_trigger_node_t *
httpd_trigger_node_new(httpd_trigger_node_t *parent, lstr_t path)
{
    httpd_trigger_node_t *node;
    uint32_t pos;

    pos = qm_put(http_path, &parent->childs, &path, NULL, 0);
    if (pos & QHASH_COLLISION) {
        return parent->childs.values[pos & ~QHASH_COLLISION];
    }

    parent->childs.values[pos] = node =
        p_new_extra(httpd_trigger_node_t, path.len + 1);
    qm_init_cached(http_path, &node->childs);
    memcpy(node->path, path.s, path.len + 1);

    /* Ensure the key point to a valid string since path may be deallocated */
    parent->childs.keys[pos] = LSTR_INIT_V(node->path, path.len);
    return node;
}

static void httpd_trigger_node_wipe(httpd_trigger_node_t *node);
GENERIC_DELETE(httpd_trigger_node_t, httpd_trigger_node);

static void httpd_trigger_node_wipe(httpd_trigger_node_t *node)
{
    httpd_trigger_delete(&node->cb);
    qm_deep_wipe(http_path, &node->childs, IGNORE, httpd_trigger_node_delete);
}

bool httpd_trigger_register_flags(
    httpd_trigger_node_t *n, const char *path, httpd_trigger_t *cb,
    bool overwrite
)
{
    if (!cb->basic_auth && !cb->bearer_auth) {
        logger_panic(
            &_G.logger,
            "trigger `%s` registered without authentication callbacks: call "
            "httpd_trigger_set_auth() or httpd_trigger_set_anonymous() first",
            path
        );
    }

    while (*path == '/') {
        path++;
    }
    while (*path) {
        const char *q = strchrnul(path, '/');
        lstr_t s = LSTR_INIT(path, q - path);

        n = httpd_trigger_node_new(n, s);
        while (*q == '/') {
            q++;
        }
        path = q;
    }
    if (!overwrite && n->cb) {
        return false;
    }
    httpd_trigger_delete(&n->cb);
    n->cb = httpd_trigger_dup(cb);
    if (unlikely(cb->query_cls == NULL)) {
        cb->query_cls = obj_class(httpd_query);
    }
    return true;
}

static bool httpd_trigger_unregister__(
    httpd_trigger_node_t *n, const char *path, httpd_trigger_t *what,
    bool *res
)
{
    while (*path == '/') {
        path++;
    }

    if (!*path) {
        if (!what || n->cb == what) {
            httpd_trigger_delete(&n->cb);
            *res = true;
        } else {
            *res = false;
        }
    } else {
        const char *q = strchrnul(path, '/');
        lstr_t s = LSTR_INIT(path, q - path);
        int pos = qm_find(http_path, &n->childs, &s);

        if (pos < 0) {
            return false;
        }
        if (httpd_trigger_unregister__(n->childs.values[pos], q, what, res)) {
            httpd_trigger_node_delete(&n->childs.values[pos]);
            qm_del_at(http_path, &n->childs, pos);
        }
    }
    return qm_len(http_path, &n->childs) == 0;
}

bool httpd_trigger_unregister_(
    httpd_trigger_node_t *n, const char *path, httpd_trigger_t *what
)
{
    bool res = false;

    httpd_trigger_unregister__(n, path, what, &res);
    return res;
}

/* XXX: assumes path is canonical wrt '/' and starts with one */
static httpd_trigger_t *
httpd_trigger_resolve(httpd_trigger_node_t *n, httpd_qinfo_t *req)
{
    httpd_trigger_t *res = n->cb;
    const char *p = req->query.s;
    const char *q = req->query.s_end;

    req->prefix = ps_initptr(p, p);
    while (p++ < q) {
        lstr_t s;
        int pos;

        s.s = p;
        p = memchr(p, '/', q - p) ?: q;
        s.len = p - s.s;
        pos = qm_find(http_path, &n->childs, &s);
        if (pos < 0) {
            break;
        }
        n = n->childs.values[pos];
        if (n->cb) {
            res = n->cb;
            req->query.s = req->prefix.s_end = p;
        }
    }
    return res;
}

/* }}} */
/* HTTPD Parser {{{ */

static inline void t_ps_get_http_var_parse_elem(pstream_t elem, lstr_t *out)
{
    if (memchr(elem.p, '%', ps_len(&elem))) {
        sb_t sb;

        t_sb_init(&sb, ps_len(&elem));
        sb_add_lstr_urldecode(&sb, LSTR_PS_V(&elem));
        *out = lstr_init_(sb.data, sb.len, MEM_STACK);
    } else {
        *out = LSTR_PS_V(&elem);
    }
}

int t_ps_get_http_var(pstream_t *ps, lstr_t *key, lstr_t *value)
{
    pstream_t key_ps, value_ps;

    RETHROW(ps_get_ps_chr_and_skip(ps, '=', &key_ps));
    THROW_ERR_IF(ps_done(&key_ps));

    if (ps_get_ps_chr_and_skip(ps, '&', &value_ps) < 0) {
        RETHROW(ps_get_ps(ps, ps_len(ps), &value_ps));
    }

    t_ps_get_http_var_parse_elem(key_ps, key);
    t_ps_get_http_var_parse_elem(value_ps, value);

    return 0;
}

__attribute__((format(printf, 4, 0))) static void httpd_notify_status(
    httpd_t *w, httpd_query_t *q, int handler, const char *fmt, va_list va
)
{
    if (!q->status_sent) {
        q->status_sent = true;

        if (w && w->on_status) {
            (*w->on_status)(w, q, handler, fmt, va);
        }
    }
}

static void httpd_http2_set_mask(httpd_t *w);

static void httpd_set_mask(httpd_t *w)
{
    int mask;

    /* XXX: upstream httpd objects (for http2 server) have no fd (ev). */
    if (!w->ev) {
        httpd_http2_set_mask(w);
        return;
    }

    if (w->queries >= w->cfg->pipeline_depth ||
        w->ob.length >= (int)w->cfg->outbuf_max_size ||
        w->state == HTTP_PARSER_CLOSE)
    {
        mask = 0;
    } else {
        mask = POLLIN;
    }

    if (!ob_is_empty(&w->ob)) {
        mask |= POLLOUT;
    }

    if (w->ssl) {
        if (SSL_want_read(w->ssl)) {
            mask |= POLLIN;
        }
        if (SSL_want_write(w->ssl)) {
            mask |= POLLOUT;
        }
    }

    el_fd_set_mask(w->ev, mask);
}

static void httpd_flush_answered(httpd_t *w)
{
    dlist_for_each_entry(httpd_query_t, q, &w->query_list, query_link) {
        if (q->own_ob) {
            ob_merge_delete(&w->ob, &q->ob);
            q->own_ob = false;
        }
        if (!q->answered) {
            q->ob = &w->ob;
            break;
        }
        if (likely(q->parsed)) {
            httpd_query_detach(q);
        }
    }
    httpd_set_mask(w);
}

static void httpd_query_done(httpd_t *w, httpd_query_t *q)
{
    struct timeval now;

    lp_gettv(&now);
    q->query_sec = now.tv_sec;
    q->query_usec = now.tv_usec;
    q->parsed = true;
    w->queries++;
    httpd_flush_answered(w);
    if (w->connection_close) {
        w->state = HTTP_PARSER_CLOSE;
    } else {
        w->state = HTTP_PARSER_IDLE;
    }
    w->chunk_length = 0;
    obj_release(&q);
}

static void httpd_mark_query_answered(httpd_query_t *q)
{
    assert(!q->answered);
    q->answered = true;
    q->on_data = NULL;
    q->on_done = NULL;
    q->on_ready = NULL;
    if (q->owner) {
        httpd_t *w = q->owner;

        w->queries_done++;
        if (dlist_is_first(&w->query_list, &q->query_link)) {
            httpd_flush_answered(w);
        }
    }
    q->expect100cont = false;
    obj_release(&q);
}

qvector_t(qhdr, http_qhdr_t);
static void httpd_do_any(httpd_t *w, httpd_query_t *q, httpd_qinfo_t *req);
static void httpd_do_trace(httpd_t *w, httpd_query_t *q, httpd_qinfo_t *req);

static int httpd_parse_idle(httpd_t *w, pstream_t *ps)
{
    t_scope;
    size_t start = w->chunk_length > 4 ? w->chunk_length - 4 : 0;
    httpd_qinfo_t req;
    const uint8_t *p;
    pstream_t buf;
    int clen = -1;
    bool chunked = false;
    bool has_clen = false;
    bool has_te = false;
    httpd_query_t *q;
    qv_t(qhdr) hdrs;
    httpd_trigger_t *cb = NULL;
    struct timeval now;

    if ((p = memmem(ps->s + start, ps_len(ps) - start, "\r\n\r\n", 4)) ==
        NULL)
    {
        if (ps_len(ps) > w->cfg->header_size_max) {
            q = httpd_query_create(w, NULL);
            httpd_reject(
                q, FORBIDDEN, "Headers exceed %d octets",
                w->cfg->header_size_max
            );
            goto unrecoverable_error;
        }
        w->chunk_length = ps_len(ps);
        return PARSE_MISSING_DATA;
    }

    if (--w->max_queries == 0) {
        w->connection_close = true;
    }

    http_zlib_reset(w);
    req.hdrs_ps = ps_initptr(ps->s, p + 4);

    switch (t_http_parse_request_line(ps, w->cfg->header_line_max, &req)) {
    case PARSE_ERROR:
        q = httpd_query_create(w, NULL);
        httpd_reject(q, BAD_REQUEST, "Invalid request line");
        goto unrecoverable_error;

    case PARSE_MISSING_DATA:
        return PARSE_MISSING_DATA;

    default:
        break;
    }

    if ((unsigned)req.method < countof(w->cfg->roots)) {
        cb = httpd_trigger_resolve(&w->cfg->roots[req.method], &req);
    }
    q = httpd_query_create(w, cb);
    q->received_hdr_length = ps_len(&req.hdrs_ps);
    q->http_version = req.http_version;
    q->qinfo = &req;
    buf = __ps_get_ps_upto(ps, p + 2);
    __ps_skip_upto(ps, p + 4);
    switch (req.http_version) {
    case HTTP_1_0:
        /* TODO: support old-style Keep-Alive ? */
        w->connection_close = true;
        break;
    case HTTP_1_1:
        break;
    default:
        httpd_reject(
            q, NOT_IMPLEMENTED,
            "This server requires an HTTP/1.1 compatible client"
        );
        goto unrecoverable_error;
    }

    lp_gettv(&now);
    q->query_sec = now.tv_sec;
    q->query_usec = now.tv_usec;
    t_qv_init(&hdrs, 64);

    while (!ps_done(&buf)) {
        http_qhdr_t *qhdr = qv_growlen(&hdrs, 1);

        /* TODO: normalize, make "lists" */
        qhdr->key = ps_get_cspan(&buf, &http_non_token);
        if (ps_len(&qhdr->key) == 0 || __ps_getc(&buf) != ':') {
            httpd_reject(
                q, BAD_REQUEST,
                "Header name is empty or not followed by a colon"
            );
            goto unrecoverable_error;
        }
        qhdr->val.s = buf.s;
        for (;;) {
            ps_skip_afterchr(&buf, '\r');
            if (__ps_getc(&buf) != '\n') {
                httpd_reject(
                    q, BAD_REQUEST, "CR is not followed by a LF in headers"
                );
                goto unrecoverable_error;
            }
            qhdr->val.s_end = buf.s - 2;
            if (ps_done(&buf)) {
                break;
            }
            if (buf.s[0] == '\t' || buf.s[0] == ' ') {
                /* rfc 7230 3.2.4: obsolete line folding (obs-fold) must be
                 * rejected by a server (a request-smuggling vector), not
                 * silently stitched back into a single value. */
                httpd_reject(
                    q, BAD_REQUEST, "obsolete line folding is not allowed"
                );
                goto unrecoverable_error;
            }
            break;
        }
        ps_trim(&qhdr->val);
        if (ps_has_char_in_ctype(&qhdr->val, &http_invalid_value_chars)) {
            httpd_reject(q, BAD_REQUEST, "control character in header value");
            goto unrecoverable_error;
        }

        switch ((qhdr->wkhdr = http_wkhdr_from_ps(qhdr->key))) {
        case HTTP_WKHDR_HOST:
            if (ps_len(&req.host) == 0) {
                req.host = qhdr->val;
            }
            qv_shrink(&hdrs, 1);
            break;

        case HTTP_WKHDR_EXPECT:
            /* RFC 7231 5.1.1: a server must ignore this expectation in an
             * HTTP/1.0 request. The HTTP/2 bridge cannot send a 1xx
             * response. */
            q->expect100cont |= req.http_version == HTTP_1_1 &&
                                !w->use_http2 &&
                                http_hdr_equals(qhdr->val, "100-continue");
            break;

        case HTTP_WKHDR_CONNECTION:
            w->connection_close |= http_hdr_contains(qhdr->val, "close");
            break;

        case HTTP_WKHDR_TRANSFER_ENCODING:
            if (has_te) {
                /* rfc 7230 3.3.3: multiple Transfer-Encoding fields make the
                 * final coding (and thus the framing) ambiguous. A second
                 * "identity" would also cancel an earlier "chunked" and slip
                 * past the Transfer-Encoding/Content-Length exclusivity check
                 * below (request smuggling). */
                httpd_reject(q, BAD_REQUEST, "Duplicate Transfer-Encoding");
                goto unrecoverable_error;
            }
            has_te = true;
            /* rfc 2616: §4.4: != "identity" means chunked encoding */
            switch (http_get_token_ps(qhdr->val)) {
            case HTTP_TK_IDENTITY:
                chunked = false;
                break;
            case HTTP_TK_CHUNKED:
                chunked = true;
                break;
            default:
                /* rfc 7230 3.3.3: a Transfer-Encoding whose final coding is
                 * not "chunked" must be rejected and the connection closed,
                 * otherwise the message framing is ambiguous (smuggling). */
                httpd_reject(
                    q, NOT_IMPLEMENTED,
                    "Transfer-Encoding %*pM is unimplemented",
                    (int)ps_len(&qhdr->val), qhdr->val.s
                );
                goto unrecoverable_error;
            }
            break;

        case HTTP_WKHDR_CONTENT_LENGTH:
            if (has_clen) {
                /* rfc 7230 3.3.3: multiple Content-Length fields make the
                 * body length ambiguous (request smuggling). */
                httpd_reject(q, BAD_REQUEST, "Duplicate Content-Length");
                goto unrecoverable_error;
            }
            has_clen = true;
            errno = 0;
            clen = memtoip(qhdr->val.b, ps_len(&qhdr->val), &p);
            /* Content-Length must be 1*DIGIT (rfc 7230 3.3.2): reject a
             * leading sign or other non-digit, trailing garbage, an empty
             * value, or an out-of-range value (memtoip saturates). */
            if (p != qhdr->val.b_end || errno == ERANGE || clen < 0 ||
                ps_len(&qhdr->val) == 0 || qhdr->val.s[0] < '0' ||
                qhdr->val.s[0] > '9')
            {
                httpd_reject(q, BAD_REQUEST, "Content-Length is unparseable");
                goto unrecoverable_error;
            }
            break;

        case HTTP_WKHDR_CONTENT_ENCODING:
            switch (http_get_token_ps(qhdr->val)) {
            case HTTP_TK_DEFLATE:
            case HTTP_TK_GZIP:
            case HTTP_TK_X_GZIP:
                http_zlib_inflate_init(w);
                qv_shrink(&hdrs, 1);
                break;
            default:
                http_zlib_reset(w);
                break;
            }
            break;

        default:
            break;
        }
    }

    if (chunked && has_clen) {
        /* rfc 7230 3.3.3: a message with both Transfer-Encoding and
         * Content-Length must be rejected: intermediaries may disagree on
         * the body length, which enables request smuggling. */
        httpd_reject(
            q, BAD_REQUEST,
            "Transfer-Encoding and Content-Length are exclusive"
        );
        goto unrecoverable_error;
    }

    if (chunked) {
        /* rfc 2616: §4.4: if chunked, then ignore any Content-Length */
        w->chunk_length = clen = 0;
        w->state = HTTP_PARSER_CHUNK_HDR;
    } else {
        w->chunk_length = clen < 0 ? 0 : clen;
        w->state = HTTP_PARSER_BODY;
    }
    req.hdrs = hdrs.tab;
    req.hdrs_len = hdrs.len;
    req.content_length = clen;

    switch (req.method) {
    case HTTP_METHOD_TRACE:
        httpd_do_trace(w, q, &req);
        break;
    case HTTP_METHOD_POST:
    case HTTP_METHOD_PUT:
    case HTTP_METHOD_PATCH:
        if (clen < 0) {
            httpd_reject(q, LENGTH_REQUIRED, "");
            goto unrecoverable_error;
        }
        /* FALLTHROUGH */
    default:
        httpd_do_any(w, q, &req);
        break;
    }
    if (q->qinfo == &req) {
        q->qinfo = NULL;
    }
    httpd_query_reply_100continue_(q);
    return PARSE_OK;

unrecoverable_error:
    if (q->qinfo == &req) {
        q->qinfo = NULL;
    }
    w->connection_close = true;
    httpd_query_done(w, q);
    return PARSE_ERROR;
}

static inline int
httpd_flush_data(httpd_t *w, httpd_query_t *q, pstream_t *ps, bool done)
{
    q->received_body_length += ps_len(ps);

    if (q->on_data) {
        if (w->compressed && !ps_done(ps)) {
            t_scope;
            sb_t zbuf;

            t_sb_init(&zbuf, HTTP_ZLIB_BUFSIZ);
            if (http_zlib_inflate(&w->zs, &w->chunk_length, &zbuf, ps, done))
            {
                goto zlib_error;
            }
            q->on_data(q, ps_initsb(&zbuf));
            return PARSE_OK;
        }
        q->on_data(q, *ps);
    }
    w->chunk_length -= ps_len(ps);
    ps->b = ps->b_end;
    return PARSE_OK;

zlib_error:
    httpd_reject(q, BAD_REQUEST, "Invalid compressed data");
    w->connection_close = true;
    httpd_query_done(w, q);
    return PARSE_ERROR;
}

static int httpd_parse_body(httpd_t *w, pstream_t *ps)
{
    httpd_query_t *q =
        dlist_last_entry(&w->query_list, httpd_query_t, query_link);
    ssize_t plen = ps_len(ps);

    q->expect100cont = false;
    assert(w->chunk_length >= 0);
    if (plen >= w->chunk_length) {
        pstream_t tmp = __ps_get_ps(ps, w->chunk_length);

        RETHROW(httpd_flush_data(w, q, &tmp, true));
        if (q->on_done) {
            q->on_done(q);
        }
        httpd_query_done(w, q);
        return PARSE_OK;
    }

    if (plen >= w->cfg->on_data_threshold) {
        RETHROW(httpd_flush_data(w, q, ps, false));
    }
    return PARSE_MISSING_DATA;
}

/*
 * rfc 2616: §3.6.1: Chunked Transfer Coding
 *
 * - All chunked extensions are stripped (support is optional)
 * - trailer headers are ignored, as:
 *   + Clients must specifically ask for them (we won't)
 *   + or ignoring them should not modify behaviour (so we do ignore them).
 */
static int httpd_parse_chunk_hdr(httpd_t *w, pstream_t *ps)
{
    httpd_query_t *q =
        dlist_last_entry(&w->query_list, httpd_query_t, query_link);
    const char *orig = ps->s;
    pstream_t line, hex;
    uint64_t len = 0;
    int res;

    q->expect100cont = false;
    res = http_getline(ps, w->cfg->header_line_max, &line);
    if (res > 0) {
        return res;
    }
    if (res < 0) {
        goto cancel_query;
    }
    http_skipspaces(&line);
    hex = ps_get_span(&line, &ctype_ishexdigit);
    http_skipspaces(&line);
    if (unlikely(ps_len(&line)) != 0 && unlikely(line.s[0] != ';')) {
        goto cancel_query;
    }
    if (unlikely(ps_len(&hex) == 0) || unlikely(ps_len(&hex) > 16)) {
        goto cancel_query;
    }
    for (const char *s = hex.s; s < hex.s_end; s++) {
        len = (len << 4) | __str_digit_value[*s + 128];
    }
    if (unlikely(len > INT32_MAX)) {
        /* A chunk size that does not fit in a signed 32-bit int would wrap to
         * a negative chunk length and make the body parser read out of
         * bounds. */
        goto cancel_query;
    }
    w->chunk_length = len;
    w->state = len ? HTTP_PARSER_CHUNK : HTTP_PARSER_CHUNK_TRAILER;
    q->received_body_length += ps->s - orig;
    return PARSE_OK;

cancel_query:
    httpd_reject(q, BAD_REQUEST, "Chunked header is unparseable");
    w->connection_close = true;
    httpd_query_done(w, q);
    return PARSE_ERROR;
}

/* Get the part of the input that belongs to the data of the current chunk.
 *
 * The CR of the CRLF that ends the chunk may already be in the input: it is
 * not data. The inflate may leave a part of the data for the next read, so
 * skip the input only up to the start of the returned stream after the flush.
 */
static pstream_t http_chunk_data(pstream_t ps, int chunk_length)
{
    __ps_clip(&ps, MIN(ps_len(&ps), (size_t)chunk_length));
    return ps;
}

static int httpd_parse_chunk(httpd_t *w, pstream_t *ps)
{
    httpd_query_t *q =
        dlist_last_entry(&w->query_list, httpd_query_t, query_link);
    ssize_t plen = ps_len(ps);

    assert(w->chunk_length >= 0);
    if (plen >= (ssize_t)w->chunk_length + 2) {
        pstream_t tmp = __ps_get_ps(ps, w->chunk_length);

        if (ps_skipstr(ps, "\r\n")) {
            httpd_reject(q, BAD_REQUEST, "Chunked header is unparseable");
            w->connection_close = true;
            httpd_query_done(w, q);
            return PARSE_ERROR;
        }
        RETHROW(httpd_flush_data(w, q, &tmp, false));
        w->state = HTTP_PARSER_CHUNK_HDR;
        return PARSE_OK;
    }
    if (plen >= w->cfg->on_data_threshold) {
        pstream_t data = http_chunk_data(*ps, w->chunk_length);

        RETHROW(httpd_flush_data(w, q, &data, false));
        __ps_skip_upto(ps, data.s);
    }
    return PARSE_MISSING_DATA;
}

static int httpd_parse_chunk_trailer(httpd_t *w, pstream_t *ps)
{
    httpd_query_t *q =
        dlist_last_entry(&w->query_list, httpd_query_t, query_link);
    const char *orig = ps->s;
    pstream_t line;

    do {
        int res = (http_getline(ps, w->cfg->header_line_max, &line));

        if (res < 0) {
            httpd_reject(q, BAD_REQUEST, "Trailer headers are unparseable");
            w->connection_close = true;
            httpd_query_done(w, q);
            return PARSE_ERROR;
        }
        if (res > 0) {
            return res;
        }
    } while (ps_len(&line));

    q->received_body_length += ps->s - orig;
    if (q->on_done) {
        q->on_done(q);
    }
    httpd_query_done(w, q);
    return PARSE_OK;
}

static int httpd_parse_close(httpd_t *w, pstream_t *ps)
{
    ps->b = ps->b_end;
    return PARSE_MISSING_DATA;
}

static int (*httpd_parsers[])(httpd_t *w, pstream_t *ps) = {
    [HTTP_PARSER_IDLE] = httpd_parse_idle,
    [HTTP_PARSER_BODY] = httpd_parse_body,
    [HTTP_PARSER_CHUNK_HDR] = httpd_parse_chunk_hdr,
    [HTTP_PARSER_CHUNK] = httpd_parse_chunk,
    [HTTP_PARSER_CHUNK_TRAILER] = httpd_parse_chunk_trailer,
    [HTTP_PARSER_CLOSE] = httpd_parse_close,
};

/* }}} */
/* HTTPD {{{ */

httpd_cfg_t *httpd_cfg_init(httpd_cfg_t *cfg)
{
    core__httpd_cfg__t iop_cfg;

    p_clear(cfg, 1);

    dlist_init(&cfg->httpd_list);
    dlist_init(&cfg->http2_httpd_list);
    cfg->httpd_cls = obj_class(httpd);

    iop_init(core__httpd_cfg, &iop_cfg);
    /* Default configuration must succeed. */
    httpd_cfg_from_iop(cfg, &iop_cfg);

    for (int i = 0; i < countof(cfg->roots); i++) {
        qm_init_cached(http_path, &cfg->roots[i].childs);
    }
    return cfg;
}

static void httpd_cfg_tls_wipe(httpd_cfg_t *cfg)
{
    if (cfg->ssl_ctx) {
        close_ssl_keylog_file();
        SSL_CTX_free(cfg->ssl_ctx);
        cfg->ssl_ctx = NULL;
    }
}

static int httpd_ssl_alpn_select_protocol_cb(
    SSL *ssl, const unsigned char **out, unsigned char *outlen,
    const unsigned char *in, unsigned int inlen, void *arg
)
{
    http_mode_t mode = (intptr_t)arg;
    const byte *http2_found = NULL;
    const byte *http1_1_found = NULL;
    const byte *http1_0_found = NULL;
    bool look_for_h2 = mode == HTTP_MODE_USE_HTTP2_ONLY;
    pstream_t ps;
    const byte *chosen;

    /* XXX: This cb is invoked for clients that propose multiple protocols
     * (e.g., h2, http/1.1). Currently, we don't support HTTP version
     * negotiation so, in HTTP/2 (TLS) mode, we look for h2 only. */

    /* XXX: alpn protocol-list is a string of 8-bit length-prefixed byte
     * substrings. */
    ps = ps_init(in, inlen);
    while (!ps_done(&ps)) {
        int len = __ps_getc(&ps);

        if (!ps_has(&ps, len)) {
            break;
        }
        if (look_for_h2) {
            if (len == 2 && ps_startswithstr(&ps, "h2")) {
                http2_found = ps.b - 1;
                break;
            }
        } else {
            /* look for http/1.x */
            if (len == 8 && ps_startswithstr(&ps, "http/1.1")) {
                http1_1_found = ps.b - 1;
                break;
            }
            if (len == 8 && ps_startswithstr(&ps, "http/1.0")) {
                http1_0_found = ps.b - 1;
                break;
            }
        }
        __ps_skip(&ps, len);
    }
    chosen = http2_found ?: http1_1_found ?: http1_0_found;
    if (chosen) {
        *out = chosen + 1;
        *outlen = *chosen;
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

int httpd_cfg_from_iop(httpd_cfg_t *cfg, const core__httpd_cfg__t *iop_cfg)
{
    THROW_ERR_UNLESS(expect(!cfg->ssl_ctx));
    cfg->outbuf_max_size = iop_cfg->outbuf_max_size;
    cfg->pipeline_depth = iop_cfg->pipeline_depth;
    cfg->noact_delay = iop_cfg->noact_delay;
    cfg->max_queries = iop_cfg->max_queries;
    cfg->max_conns = iop_cfg->max_conns_in;
    cfg->on_data_threshold = iop_cfg->on_data_threshold;
    cfg->header_line_max = iop_cfg->header_line_max;
    cfg->header_size_max = iop_cfg->header_size_max;

    if (iop_cfg->tls) {
        SSL_CTX *ctx;
        core__tls_cert_and_key__t *data;
        SB_1k(errbuf);
        int flags;

        data = IOP_UNION_GET(core__tls_cfg, iop_cfg->tls, data);
        if (!data) {
            /* If a keyname has been provided in the configuration, it
             * should have been replaced by the actual TLS data. */
            logger_panic(&_G.logger, "TLS data are not provided");
        }

        flags = iop_cfg->check_client_cert
                    ? SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT
                    : SSL_VERIFY_NONE;

        ctx = ssl_ctx_new_tls(
            TLS_server_method(), data->key, data->cert, flags, NULL, &errbuf
        );
        httpd_cfg_set_ssl_ctx(cfg, ctx);
        if (!cfg->ssl_ctx) {
            logger_fatal(
                &_G.logger, "couldn't initialize SSL_CTX: %*pM",
                SB_FMT_ARG(&errbuf)
            );
        }

        {
            /* see man SSL_CTX_set_session_id_context
             * If the session id context is not set on an SSL/TLS server and
             * client certificates are used, stored sessions will not be
             * reused but a fatal error will be flagged and the handshake will
             * fail.
             */
            byte session[SHA1_DIGEST_SIZE];

            iop_hash_sha1(&core__httpd_cfg__s, iop_cfg, session, 0);
            SSL_CTX_set_session_id_context(
                cfg->ssl_ctx, session, SHA1_DIGEST_SIZE
            );
        }

        if (iop_cfg->check_client_cert) {
            if (iop_cfg->ca_file.s) {
                char path[PATH_MAX] = "/tmp/tls-cert-XXXXXX";
                int ret;

                ret = write_in_tmp_file(
                    path, iop_cfg->ca_file.s, iop_cfg->ca_file.len, &errbuf
                );
                if (ret < 0) {
                    httpd_cfg_tls_wipe(cfg);
                    logger_error(
                        &_G.logger, "tls: failed to dump certificate: %*pM",
                        SB_FMT_ARG(&errbuf)
                    );
                    return -1;
                }

                ret = ssl_add_verify_file(cfg->ssl_ctx, LSTR(path));
                unlink(path);

                if (ret < 0) {
                    httpd_cfg_tls_wipe(cfg);
                    logger_error(
                        &_G.logger, "tls: failed to load certificate"
                    );
                    return -1;
                }
            } else {
                SSL_CTX_set_default_verify_paths(cfg->ssl_ctx);
            }
        }

#if OPENSSL_VERSION_IS(>, 1, 1, 0)
        set_ssl_keylog_cb(cfg->ssl_ctx);
#endif

        if (OPT_ISSET(iop_cfg->check_cert_depth)) {
            SSL_CTX_set_verify_depth(
                cfg->ssl_ctx, OPT_VAL(iop_cfg->check_cert_depth)
            );
        }
    }

    return 0;
}

void httpd_cfg_wipe(httpd_cfg_t *cfg)
{
    for (int i = 0; i < countof(cfg->roots); i++) {
        httpd_trigger_node_wipe(&cfg->roots[i]);
    }
    httpd_cfg_tls_wipe(cfg);
    assert(dlist_is_empty(&cfg->httpd_list));
    assert(dlist_is_empty(&cfg->http2_httpd_list));
    assert(!cfg->nb_conns);
}

void httpd_cfg_set_ssl_ctx(httpd_cfg_t *nonnull cfg, SSL_CTX *nullable ctx)
{
    httpd_cfg_tls_wipe(cfg);

    cfg->ssl_ctx = ctx;
    if (ctx) {
        SSL_CTX_set_alpn_select_cb(
            cfg->ssl_ctx, &httpd_ssl_alpn_select_protocol_cb,
            (void *)cfg->mode
        );
    }
}

static httpd_t *httpd_init(httpd_t *w)
{
    dlist_init(&w->query_list);
    dlist_init(&w->httpd_link);
    sb_init(&w->ibuf);
    ob_init(&w->ob);
    w->state = HTTP_PARSER_IDLE;
    return w;
}

static void httpd_wipe(httpd_t *w)
{
    if (w->on_status) {
        dlist_for_each(it, &w->query_list) {
            httpd_notify_statusf(
                w, dlist_entry(it, httpd_query_t, query_link),
                HTTPD_QUERY_STATUS_CANCEL, "Query cancelled"
            );
        }
    }
    if (w->on_disconnect) {
        (*w->on_disconnect)(w);
    }
    el_unregister(&w->ev);
    sb_wipe(&w->ibuf);
    ob_wipe(&w->ob);
    http_zlib_wipe(w);
    dlist_for_each(it, &w->query_list) {
        httpd_query_detach(dlist_entry(it, httpd_query_t, query_link));
    }
    if (!w->use_http2) {
        assert(w->cfg->nb_conns > 0);
        w->cfg->nb_conns--;
    }
    dlist_remove(&w->httpd_link);
    httpd_cfg_delete(&w->cfg);
    lstr_wipe(&w->peer_address);
    SSL_free(w->ssl);
    w->ssl = NULL;
}

OBJ_VTABLE(httpd) {
    cls->init = httpd_init;
    cls->wipe = httpd_wipe;
}

void httpd_close_gently(httpd_t *w)
{
    w->connection_close = true;
    if (w->state == HTTP_PARSER_IDLE) {
        w->state = HTTP_PARSER_CLOSE;
        /* let the event loop maybe destroy us later, not now */
        el_fd_set_mask(w->ev, POLLOUT);
    }
}

/** Parse HTTP header and look for the Authorization field. If not found, the
 * \a v parameter is set to ps_initptr(NULL, NULL). */
static void httpd_get_auth_header(const httpd_qinfo_t *info, pstream_t *v)
{
    for (int i = info->hdrs_len; i-- > 0;) {
        const http_qhdr_t *hdr = info->hdrs + i;

        if (hdr->wkhdr != HTTP_WKHDR_AUTHORIZATION) {
            continue;
        }
        *v = hdr->val;
        ps_skipspaces(v);
        return;
    }
    *v = ps_initptr(NULL, NULL);
}

static int httpd_get_bearer_auth(pstream_t auth, pstream_t *bearer_token)
{
    int len;

    if (!ps_len(&auth)) {
        *bearer_token = ps_initptr(NULL, NULL);
        return 0;
    }

    PS_CHECK(ps_skipcasestr(&auth, "bearer"));
    ps_trim(&auth);

    len = ps_len(&auth);
    THROW_ERR_IF(!len);
    *bearer_token = ps_initptr(auth.s, ps_end(&auth));
    return 0;
}

static int
t_httpd_get_basic_auth(pstream_t auth, pstream_t *user, pstream_t *pw)
{
    char *colon;
    int len;
    sb_t sb;

    if (!ps_len(&auth)) {
        *pw = *user = ps_initptr(NULL, NULL);
        return 0;
    }

    PS_CHECK(ps_skipcasestr(&auth, "basic"));
    ps_trim(&auth);

    len = ps_len(&auth);
    t_sb_init(&sb, len + 1);
    PS_CHECK(sb_add_unb64(&sb, auth.s, len));
    colon = strchr(sb.data, ':');
    THROW_ERR_IF(!colon);

    *user = ps_initptr(sb.data, colon);
    *colon++ = '\0';
    *pw = ps_initptr(colon, sb_end(&sb));
    return 0;
}

int t_httpd_qinfo_get_basic_auth(
    const httpd_qinfo_t *info, pstream_t *user, pstream_t *pw
)
{
    pstream_t auth;

    httpd_get_auth_header(info, &auth);
    return t_httpd_get_basic_auth(auth, user, pw);
}

int httpd_qinfo_get_bearer_auth(
    const httpd_qinfo_t *info, pstream_t *bearer_token
)
{
    pstream_t auth;

    httpd_get_auth_header(info, &auth);
    return httpd_get_bearer_auth(auth, bearer_token);
}

static int parse_qvalue(pstream_t *ps)
{
    int res;

    /* is there a ';' ? */
    if (ps_skipc(ps, ';') < 0) {
        return 1000;
    }
    ps_skipspaces(ps);

    /* parse q= */
    RETHROW(ps_skipc(ps, 'q'));
    ps_skipspaces(ps);
    RETHROW(ps_skipc(ps, '='));
    ps_skipspaces(ps);

    /* slopily parse 1[.000] || 0[.nnn] */
    switch (ps_getc(ps)) {
    case '0':
        res = 0;
        break;
    case '1':
        res = 1;
        break;
    default:
        return -1;
    }
    if (ps_skipc(ps, '.') == 0) {
        for (int i = 0; i < 3; i++) {
            if (ps_has(ps, 1) && isdigit(ps->s[0])) {
                res = 10 * res + __ps_getc(ps) - '0';
            } else {
                res *= 10;
            }
        }
        if (res > 1000) {
            res = 1000;
        }
    } else {
        res *= 1000;
    }
    ps_skipspaces(ps);
    return res;
}

static int parse_accept_enc(pstream_t ps)
{
    int res_valid = 0, res_rej = 0, res_star = 0;
    int q;
    pstream_t v;

    ps_skipspaces(&ps);
    while (!ps_done(&ps)) {
        bool is_star = false;

        if (*ps.s == '*') {
            is_star = true;
            __ps_skip(&ps, 1);
        } else {
            v = ps_get_cspan(&ps, &http_non_token);
        }
        ps_skipspaces(&ps);
        q = RETHROW(parse_qvalue(&ps));
        switch (ps_getc(&ps)) {
        case ',':
            ps_skipspaces(&ps);
            break;
        case -1:
            break;
        default:
            return -1;
        }

        if (is_star) {
            res_star = q ? HTTPD_ACCEPT_ENC_ANY : 0;
        } else {
            switch (http_get_token_ps(v)) {
            case HTTP_TK_X_GZIP:
            case HTTP_TK_GZIP:
                if (q) {
                    res_valid |= HTTPD_ACCEPT_ENC_GZIP;
                } else {
                    res_rej |= HTTPD_ACCEPT_ENC_GZIP;
                }
                break;
            case HTTP_TK_X_COMPRESS:
            case HTTP_TK_COMPRESS:
                if (q) {
                    res_valid |= HTTPD_ACCEPT_ENC_COMPRESS;
                } else {
                    res_rej |= HTTPD_ACCEPT_ENC_COMPRESS;
                }
                break;
            case HTTP_TK_DEFLATE:
                if (q) {
                    res_valid |= HTTPD_ACCEPT_ENC_DEFLATE;
                } else {
                    res_rej |= HTTPD_ACCEPT_ENC_DEFLATE;
                }
                break;
            default: /* Ignore "identity" or non RFC Accept-Encodings */
                break;
            }
        }
    }

    return (res_valid | res_star) & ~res_rej;
}

int httpd_qinfo_accept_enc_get(const httpd_qinfo_t *info)
{
    int res = 0;

    for (int i = info->hdrs_len; i-- > 0;) {
        const http_qhdr_t *hdr = info->hdrs + i;

        if (hdr->wkhdr != HTTP_WKHDR_ACCEPT_ENCODING) {
            continue;
        }

        if ((res = parse_accept_enc(hdr->val)) >= 0) {
            return res;
        }
        /* ignore malformed header */
    }
    return 0;
}

static int httpd_check_credentials(httpd_query_t *q, httpd_qinfo_t *req)
{
    t_scope;
    pstream_t auth, user, pw, token;
    httpd_trigger_t *cb = q->trig_cb;
    int res;

    /* Find the authentication header in HTTP header. */
    httpd_get_auth_header(req, &auth);

    if (cb->basic_auth && t_httpd_get_basic_auth(auth, &user, &pw) == 0) {
        /* Empty credentials or user/password found with basic authentication.
         */
        res = (*cb->basic_auth)(cb, q, user, pw);
    } else if (cb->bearer_auth && httpd_get_bearer_auth(auth, &token) == 0) {
        /* Empty credentials or token found with bearer authentication. */
        res = (*cb->bearer_auth)(cb, q, token);
    } else {
        /* Invalid authentication header, so reject request. */
        httpd_reject(q, BAD_REQUEST, "invalid Authentication header");
        return -1;
    }

    /* The reject does nothing if the callback already replied. */
    if (res < 0) {
        httpd_reject_unauthorized(q, cb->auth_realm);
    }
    return res;
}

static void httpd_do_any(httpd_t *w, httpd_query_t *q, httpd_qinfo_t *req)
{
    httpd_trigger_t *cb = q->trig_cb;

    if (ps_memequal(&req->query, "*", 1)) {
        httpd_reject(q, NOT_FOUND, "'*' not found");
        return;
    }

    if (cb) {
        /* Execute cb->cb if parsing and credentials are ok so far. Test the
         * result too: a refused query whose reply is only started is not
         * answered yet. */
        if (likely(httpd_check_credentials(q, req) >= 0 && !q->answered)) {
            (*cb->cb)(cb, q, req);
        } else {
            /* Checking credentials failed, so return now and give no chance
             * to execute code at the end of this function. */
            return;
        }
    } else {
        int method = req->method;
        lstr_t ms = http_method_str[method];
        httpd_trigger_node_t *n = &w->cfg->roots[method];

        if (n->cb || qm_len(http_path, &n->childs)) {
            SB_1k(escaped);

            sb_add_lstr_xmlescape(&escaped, LSTR_PS_V(&req->query));
            httpd_reject(
                q, NOT_FOUND, "%*pM %*pM HTTP/1.%d", LSTR_FMT_ARG(ms),
                SB_FMT_ARG(&escaped), HTTP_MINOR(req->http_version)
            );
        } else if (method == HTTP_METHOD_OPTIONS) {
            /* For CORS purposes, handle OPTIONS if not handled above */
            outbuf_t *ob =
                httpd_reply_hdrs_start(q, HTTP_CODE_NO_CONTENT, false);

            ob_adds(
                ob, "Access-Control-Allow-Methods: "
                    "POST, GET, OPTIONS\r\n"
            );
            ob_adds(
                ob, "Access-Control-Allow-Headers: "
                    "Authorization, Content-Type\r\n"
            );

            httpd_reply_hdrs_done(q, 0, false);
            httpd_reply_done(q);
        } else {
            httpd_reject(
                q, NOT_IMPLEMENTED, "no handler for %*pM", LSTR_FMT_ARG(ms)
            );
        }
    }
}

static void httpd_do_trace(httpd_t *w, httpd_query_t *q, httpd_qinfo_t *req)
{
    httpd_reject(q, METHOD_NOT_ALLOWED, "TRACE method is not allowed");
}

static void httpd_do_close(httpd_t **wp)
{
    httpd_t *w = *wp;
    if (!dlist_is_empty(&w->query_list)) {
        httpd_query_t *q;
        q = dlist_last_entry(&w->query_list, httpd_query_t, query_link);
        if (!q->parsed) {
            obj_release(&q);
            if (!q->answered) {
                obj_release(&q);
            }
        }
    }
    obj_delete(wp);
}

static int httpd_on_event(el_t evh, int fd, short events, data_t priv)
{
    httpd_t *w = priv.ptr;
    pstream_t ps;

    if (events == EL_EVENTS_NOACT) {
        goto close;
    }

    if (events & POLLIN) {
        int ret;

        ret = w->ssl ? ssl_sb_read(&w->ibuf, w->ssl, 0)
                     : sb_read(&w->ibuf, fd, 0);
        if (ret <= 0) {
            if (ret == 0 || !ERR_RW_RETRIABLE(errno)) {
                goto close;
            }
            goto write;
        }

        ps = ps_initsb(&w->ibuf);
        do {
            ret = (*httpd_parsers[w->state])(w, &ps);
        } while (ret == PARSE_OK);
        sb_skip_upto(&w->ibuf, ps.s);
    }

write: {
    int oldlen = w->ob.length;
    int ret;

    ret = w->ssl ? ob_write_with(&w->ob, fd, ssl_writev, w->ssl)
                 : ob_write(&w->ob, fd);
    if (ret < 0 && !ERR_RW_RETRIABLE(errno)) {
        goto close;
    }

    if (!dlist_is_empty(&w->query_list)) {
        httpd_query_t *query =
            dlist_first_entry(&w->query_list, httpd_query_t, query_link);
        if (!query->answered && query->on_ready != NULL &&
            oldlen >= query->ready_threshold &&
            w->ob.length < query->ready_threshold)
        {
            (*query->on_ready)(query);
        }
    }
}

    if (unlikely(w->state == HTTP_PARSER_CLOSE) && w->queries == 0 &&
        ob_is_empty(&w->ob))
    {
        /* XXX We call shutdown(…, SHUT_RW) to force TCP to flush our writing
         * buffer and protect our responses against a TCP RST which could be
         * emitted by close() if there is some pending data in the read buffer
         * (think about pipelining). */
        shutdown(fd, SHUT_WR);
        goto close;
    }

    /* w->state == (HTTP_PARSER_IDLE | HTTP_PARSER_CLOSE):
     *   queries > 0 means pending answer, client isn't lagging, we are.
     *
     * w->state != (HTTP_PARSER_IDLE | HTTP_PARSER_CLOSE):
     *   queries is always > 0: the query being parsed has been created.
     *   So for this case, pending requests without answers exist iff
     *   queries > 1.
     */
    if (((w->state == HTTP_PARSER_IDLE || w->state == HTTP_PARSER_CLOSE) &&
         w->queries > 0) ||
        ((w->state != HTTP_PARSER_IDLE && w->state != HTTP_PARSER_CLOSE) &&
         w->queries > 1))
    {
        el_fd_watch_activity(w->ev, POLLINOUT, 0);
    } else if (ob_is_empty(&w->ob)) {
        el_fd_watch_activity(w->ev, POLLINOUT, w->cfg->noact_delay);
    }

    httpd_set_mask(w);
    return 0;

close:
    httpd_do_close(&w);
    return 0;
}

static int httpd_tls_handshake(el_t evh, int fd, short events, data_t priv)
{
    httpd_t *w = priv.ptr;

    if (events == EL_EVENTS_NOACT) {
        goto error;
    }

    switch (ssl_do_handshake(w->ssl, evh, fd, NULL)) {
    case SSL_HANDSHAKE_SUCCESS:
        el_fd_set_mask(evh, POLLIN);
        el_fd_set_hook(evh, httpd_on_event);
        break;
    case SSL_HANDSHAKE_PENDING:
        break;
    case SSL_HANDSHAKE_CLOSED:
        obj_delete(&w);
        break;
    case SSL_HANDSHAKE_ERROR: {
        t_scope;

        logger_error(
            &_G.logger,
            "server `%*pM`: ssl handshake error from client `%*pM`",
            LSTR_FMT_ARG(t_httpd_get_server_address(w)),
            LSTR_FMT_ARG(httpd_get_peer_address(w))
        );
        goto error;
    }
    }

    return 0;

error:
    obj_delete(&w);
    return -1;
}

static int
httpd_spawn_as_http2(int sockfd, sockunion_t *peer_su, httpd_cfg_t *cfg);

static int httpd_on_accept(el_t evh, int fd, short events, data_t priv)
{
    httpd_cfg_t *cfg = priv.ptr;
    int sock;
    sockunion_t su;

    while ((sock = acceptx_get_addr(fd, O_NONBLOCK, &su)) >= 0) {
        if (cfg->nb_conns >= cfg->max_conns) {
            logger_warning(
                &_G.logger,
                "refused incoming connection: "
                "tcp connection limit %u reached",
                cfg->max_conns
            );
            close(sock);
        } else if (cfg->mode == HTTP_MODE_USE_HTTP2_ONLY) {
            return httpd_spawn_as_http2(sock, &su, cfg);
        } else {
            httpd_spawn(sock, cfg)->peer_su = su;
        }
    }
    return 0;
}

el_t httpd_listen(sockunion_t *su, httpd_cfg_t *cfg)
{
    int fd;

    fd = listenx(-1, su, 1, SOCK_STREAM, IPPROTO_TCP, O_NONBLOCK);
    if (fd < 0) {
        return NULL;
    }
    return el_fd_register(
        fd, true, POLLIN, httpd_on_accept, httpd_cfg_retain(cfg)
    );
}

static void http2_close_servers(httpd_cfg_t *cfg);

void httpd_unlisten(el_t *ev)
{
    if (*ev) {
        httpd_cfg_t *cfg = el_unregister(ev).ptr;

        dlist_for_each(it, &cfg->httpd_list) {
            httpd_close_gently(dlist_entry(it, httpd_t, httpd_link));
        }
        http2_close_servers(cfg);
        httpd_cfg_delete(&cfg);
    }
}

httpd_t *httpd_spawn(int fd, httpd_cfg_t *cfg)
{
    httpd_t *w = obj_new_of_class(httpd, cfg->httpd_cls);
    el_fd_f *el_cb = cfg->ssl_ctx ? &httpd_tls_handshake : &httpd_on_event;

    cfg->nb_conns++;
    w->cfg = httpd_cfg_retain(cfg);
    w->ev = el_fd_register(fd, true, POLLIN, el_cb, w);
    w->max_queries = cfg->max_queries;
    if (cfg->ssl_ctx) {
        w->ssl = SSL_new(cfg->ssl_ctx);
        assert(w->ssl);
        SSL_set_fd(w->ssl, fd);
        SSL_set_accept_state(w->ssl);
    }

    el_fd_watch_activity(w->ev, POLLINOUT, w->cfg->noact_delay);
    dlist_add_tail(&cfg->httpd_list, &w->httpd_link);
    if (w->on_accept) {
        (*w->on_accept)(w);
    }
    return w;
}

static lstr_t t_httpd_http2_ctx_get_sock_address(httpd_http2_ctx_t *ctx);
static lstr_t t_httpd_http2_ctx_get_peer_address(httpd_http2_ctx_t *ctx);

lstr_t httpd_get_peer_address(httpd_t *w)
{
    if (!w->peer_address.len) {
        t_scope;

        if (w->http2_ctx) {
            w->peer_address =
                lstr_dup(t_httpd_http2_ctx_get_peer_address(w->http2_ctx));
        } else {
            w->peer_address = lstr_dup(t_addr_fmt_lstr(&w->peer_su));
        }
    }
    return lstr_dupc(w->peer_address);
}

lstr_t t_httpd_get_server_address(httpd_t *w)
{
    if (w->http2_ctx) {
        return t_httpd_http2_ctx_get_sock_address(w->http2_ctx);
    } else {
        return t_get_sock_address(el_fd_get_fd(w->ev));
    }
}

/* }}} */
/* HTTPC Parsers {{{ */

static httpc_qinfo_t *httpc_qinfo_dup(const httpc_qinfo_t *info)
{
    httpc_qinfo_t *res;
    size_t len = sizeof(info);
    void *p;
    intptr_t offs;

    len += sizeof(info->hdrs[0]) * info->hdrs_len;
    len += ps_len(&info->reason);
    len += ps_len(&info->hdrs_ps);

    res = p_new_extra(httpc_qinfo_t, len);
    memcpy(res, info, offsetof(httpc_qinfo_t, hdrs_ps));
    res->hdrs = (void *)&res[1];
    p = res->hdrs + res->hdrs_len;
    res->reason.s = p;
    res->reason.s_end = p = mempcpy(p, info->reason.s, ps_len(&info->reason));
    res->hdrs_ps.s = p;
    res->hdrs_ps.s_end = mempcpy(p, info->hdrs_ps.s, ps_len(&info->hdrs_ps));

    offs = res->hdrs_ps.s - info->hdrs_ps.s;
    for (int i = 0; i < res->hdrs_len; i++) {
        http_qhdr_t *lhs = &res->hdrs[i];
        const http_qhdr_t *rhs = &info->hdrs[i];

        lhs->wkhdr = rhs->wkhdr;
        lhs->key = ps_initptr(rhs->key.s + offs, rhs->key.s_end + offs);
        lhs->val = ps_initptr(rhs->val.s + offs, rhs->val.s_end + offs);
    }
    return res;
}

static void httpc_trace_query_on_done(httpc_query_t *q)
{
    if (!q->qinfo || !logger_is_traced(&_G.logger, 1)) {
        return;
    }

    logger_trace(
        &_G.logger, 1, "reason of answer on client's side: `%*pM`",
        PS_FMT_ARG(&q->qinfo->reason)
    );

    logger_trace(
        &_G.logger, 2, "header of answer on client's side:\n%*pM",
        PS_FMT_ARG(&q->qinfo->hdrs_ps)
    );

    logger_trace(
        &_G.logger, 3, "payload on client's side:\n%*pM",
        SB_FMT_ARG(&q->payload)
    );
}

static void httpc_query_on_done(httpc_query_t *q, int status)
{
    httpc_t *w = q->owner;

    if (expect(w)) {
        if (--w->queries < w->cfg->pipeline_depth && w->max_queries &&
            w->busy && w->is_connected)
        {
            obj_vcall(w, set_ready, false);
        }
    }
    dlist_remove(&q->query_link);
    httpc_trace_query_on_done(q);
    /* XXX: call the httpc_t's notifier first to ensure qinfo is still set */
    if (w && w->on_query_done) {
        (*w->on_query_done)(w, q, status);
    }
    (*q->on_done)(q, status);
}
#define httpc_query_abort(q) httpc_query_on_done(q, HTTPC_STATUS_ABORT)

static int httpc_query_ok(httpc_query_t *q)
{
    httpc_t *w = q->owner;

    httpc_query_on_done(q, HTTPC_STATUS_OK);
    if (expect(w)) {
        w->chunk_length = 0;
        w->state = HTTP_PARSER_IDLE;
    }
    return PARSE_OK;
}

static inline void httpc_qinfo_delete(httpc_qinfo_t **infop)
{
    p_delete(infop);
}

static int httpc_parse_idle(httpc_t *w, pstream_t *ps)
{
    t_scope;
    size_t start = w->chunk_length > 4 ? w->chunk_length - 4 : 0;
    httpc_qinfo_t req;
    const uint8_t *p;
    pstream_t buf;
    qv_t(qhdr) hdrs;
    httpc_query_t *q;
    bool chunked = false, conn_close = false;
    bool has_te = false, has_clen = false;
    int clen = -1, res;

    if (ps_len(ps) > 0 && dlist_is_empty(&w->query_list)) {
        logger_trace(
            &_G.logger, 0, "UHOH spurious data from the HTTP server: %*pM",
            (int)ps_len(ps), ps->s
        );
        return PARSE_ERROR;
    }

    if ((p = memmem(ps->s + start, ps_len(ps) - start, "\r\n\r\n", 4)) ==
        NULL)
    {
        if (ps_len(ps) > w->cfg->header_size_max) {
            return PARSE_ERROR;
        }
        w->chunk_length = ps_len(ps);
        return PARSE_MISSING_DATA;
    }

    http_zlib_reset(w);
    req.hdrs_ps = ps_initptr(ps->s, p + 4);
    res = http_parse_status_line(ps, w->cfg->header_line_max, &req);
    if (res) {
        return res;
    }

    buf = __ps_get_ps_upto(ps, p + 2);
    __ps_skip_upto(ps, p + 4);
    t_qv_init(&hdrs, 64);

    q = dlist_first_entry(&w->query_list, httpc_query_t, query_link);

    while (!ps_done(&buf)) {
        http_qhdr_t *qhdr = qv_growlen(&hdrs, 1);

        /* TODO: normalize, make "lists" */
        qhdr->key = ps_get_cspan(&buf, &http_non_token);
        if (ps_len(&qhdr->key) == 0 || __ps_getc(&buf) != ':') {
            return PARSE_ERROR;
        }
        qhdr->val.s = buf.s;
        for (;;) {
            ps_skip_afterchr(&buf, '\r');
            if (__ps_getc(&buf) != '\n') {
                return PARSE_ERROR;
            }
            qhdr->val.s_end = buf.s - 2;
            if (ps_done(&buf)) {
                break;
            }
            if (buf.s[0] == '\t' || buf.s[0] == ' ') {
                /* rfc 7230 3.2.4: reject obsolete line folding (obs-fold). */
                return PARSE_ERROR;
            }
            break;
        }
        ps_trim(&qhdr->val);
        if (ps_has_char_in_ctype(&qhdr->val, &http_invalid_value_chars)) {
            return PARSE_ERROR;
        }

        switch ((qhdr->wkhdr = http_wkhdr_from_ps(qhdr->key))) {
        case HTTP_WKHDR_CONNECTION:
            conn_close |= http_hdr_contains(qhdr->val, "close");
            w->connection_close |= conn_close;
            break;

        case HTTP_WKHDR_TRANSFER_ENCODING:
            /* RFC 7231 § 4.3.6: A client MUST ignore any Transfer-Encoding
             * header fields received in a successful response to CONNECT.
             */
            if (q->is_connect && req.code == HTTP_CODE_OK) {
                break;
            }
            if (has_te) {
                /* rfc 7230 3.3.3: multiple Transfer-Encoding fields make the
                 * framing ambiguous; a second "identity" would also cancel an
                 * earlier "chunked" and slip past the exclusivity check below
                 * (response splitting). */
                return PARSE_ERROR;
            }
            has_te = true;

            /* rfc 2616: §4.4: != "identity" means chunked encoding */
            switch (http_get_token_ps(qhdr->val)) {
            case HTTP_TK_IDENTITY:
                chunked = false;
                break;
            case HTTP_TK_CHUNKED:
                chunked = true;
                break;
            default:
                return PARSE_ERROR;
            }
            break;

        case HTTP_WKHDR_CONTENT_LENGTH:
            /* RFC 7231 § 4.3.6: A client MUST ignore any Content-Length
             * header fields received in a successful response to CONNECT.
             */
            if (q->is_connect && req.code == HTTP_CODE_OK) {
                break;
            }
            if (has_clen) {
                /* rfc 7230 3.3.3: multiple Content-Length fields make the
                 * body length ambiguous (response splitting). */
                return PARSE_ERROR;
            }
            has_clen = true;
            /* memtoip() would accept a leading sign here;
             * Content-Length is 1*DIGIT (rfc 7230 3.3.2). */
            if (ps_len(&qhdr->val) == 0 || qhdr->val.s[0] < '0' ||
                qhdr->val.s[0] > '9')
            {
                return PARSE_ERROR;
            }
            errno = 0;
            clen = memtoip(qhdr->val.b, ps_len(&qhdr->val), &p);
            /* memtoip() flags overflow via errno. */
            if (p != qhdr->val.b_end || errno != 0) {
                return PARSE_ERROR;
            }
            break;

        case HTTP_WKHDR_CONTENT_ENCODING:
            switch (http_get_token_ps(qhdr->val)) {
            case HTTP_TK_DEFLATE:
            case HTTP_TK_GZIP:
            case HTTP_TK_X_GZIP:
                http_zlib_inflate_init(w);
                qv_shrink(&hdrs, 1);
                break;
            default:
                http_zlib_reset(w);
                break;
            }
            break;

        default:
            break;
        }
    }

    if (chunked && has_clen) {
        /* rfc 7230 3.3.3: Transfer-Encoding overrides Content-Length; the
         * combination is treated as an error (response splitting). */
        return PARSE_ERROR;
    }

    if (chunked) {
        /* rfc 2616: §4.4: if chunked, then ignore any Content-Length */
        w->chunk_length = 0;
        w->state = HTTP_PARSER_CHUNK_HDR;
    } else {
        if (clen < 0 && req.code == HTTP_CODE_NO_CONTENT) {
            /* rfc 2616: §4.4: support no Content-Length */
            w->chunk_length = 0;
        } else if (clen < 0 && req.code == HTTP_CODE_OK && q->is_connect) {
            /* RFC 7231 § 6.3.1:
             * For CONNECT, no payload is allowed because the successful
             * result is a tunnel, which begins immediately after the 200
             * response header section.
             */
            w->chunk_length = 0;
        } else {
            /* or followed by close */
            w->chunk_length = clen;
        }
        w->state = HTTP_PARSER_BODY;
    }
    req.hdrs = hdrs.tab;
    req.hdrs_len = hdrs.len;

    if (req.code >= 100 && req.code < 200) {
        w->state = HTTP_PARSER_IDLE;

        /* rfc 2616: §10.1: A client MUST be prepared to accept one or more
         * 1xx status responses prior to a regular response.
         *
         * Since HTTP/1.0 did not define any 1xx status codes, servers MUST
         * NOT send a 1xx response to an HTTP/1.0 client except under
         * experimental conditions
         */
        if (req.http_version == HTTP_1_0) {
            return PARSE_ERROR;
        } else if (req.code != HTTP_CODE_CONTINUE) {
            return PARSE_OK;
        }

        if (q->expect100cont) {
            /* Temporary set the qinfo to the 100 Continue header.
             */
            q->qinfo = &req;
            (*q->on_100cont)(q);
            q->qinfo = NULL;
        }
        q->expect100cont = false;

        return PARSE_OK;
    }

    if (q->expect100cont && (req.code >= 200 && req.code < 300)) {
        return HTTPC_STATUS_EXP100CONT;
    }

    q->received_hdr_length = ps_len(&req.hdrs_ps);
    q->qinfo = httpc_qinfo_dup(&req);
    if (q->on_hdrs) {
        RETHROW((*q->on_hdrs)(q));
    }
    if (conn_close) {
        w->max_queries = 0;
        if (!w->busy) {
            obj_vcall(w, set_busy);
        }
        dlist_for_each_entry_continue(q, &w->query_list, query_link) {
            httpc_query_abort(q);
        }
        ob_wipe(&w->ob);
        ob_init(&w->ob);
    }

    return PARSE_OK;
}

static inline int
httpc_flush_data(httpc_t *w, httpc_query_t *q, pstream_t *ps, bool done)
{
    q->received_body_length += ps_len(ps);

    if (w->compressed && !ps_done(ps)) {
        t_scope;
        sb_t zbuf;

        t_sb_init(&zbuf, HTTP_ZLIB_BUFSIZ);
        if (http_zlib_inflate(&w->zs, &w->chunk_length, &zbuf, ps, done)) {
            return PARSE_ERROR;
        }
        RETHROW(q->on_data(q, ps_initsb(&zbuf)));
    } else {
        RETHROW(q->on_data(q, *ps));
        if (w->chunk_length >= 0) {
            w->chunk_length -= ps_len(ps);
        }
        ps->b = ps->b_end;
    }
    return PARSE_OK;
}

static int httpc_parse_body(httpc_t *w, pstream_t *ps)
{
    httpc_query_t *q =
        dlist_first_entry(&w->query_list, httpc_query_t, query_link);
    ssize_t plen = ps_len(ps);

    if (plen >= w->chunk_length && w->chunk_length >= 0) {
        pstream_t tmp = __ps_get_ps(ps, w->chunk_length);

        RETHROW(httpc_flush_data(w, q, &tmp, true));
        return httpc_query_ok(q);
    }
    if (plen >= w->cfg->on_data_threshold) {
        RETHROW(httpc_flush_data(w, q, ps, false));
    }
    return PARSE_MISSING_DATA;
}

static int httpc_parse_chunk_hdr(httpc_t *w, pstream_t *ps)
{
    httpc_query_t *q =
        dlist_first_entry(&w->query_list, httpc_query_t, query_link);
    const char *orig = ps->s;
    pstream_t line, hex;
    uint64_t len = 0;
    int res;

    res = http_getline(ps, w->cfg->header_line_max, &line);
    if (res) {
        return res;
    }
    http_skipspaces(&line);
    hex = ps_get_span(&line, &ctype_ishexdigit);
    http_skipspaces(&line);
    if (unlikely(ps_len(&line)) != 0 && unlikely(line.s[0] != ';')) {
        return PARSE_ERROR;
    }
    if (unlikely(ps_len(&hex) == 0) || unlikely(ps_len(&hex) > 16)) {
        return PARSE_ERROR;
    }
    for (const char *s = hex.s; s < hex.s_end; s++) {
        len = (len << 4) | __str_digit_value[*s + 128];
    }
    if (unlikely(len > INT32_MAX)) {
        /* A chunk size that does not fit in a signed 32-bit int would wrap to
         * a negative chunk length and make the body parser read out of
         * bounds. */
        return PARSE_ERROR;
    }
    w->chunk_length = len;
    w->state = len ? HTTP_PARSER_CHUNK : HTTP_PARSER_CHUNK_TRAILER;
    q->received_body_length += ps->s - orig;
    return PARSE_OK;
}

static int httpc_parse_chunk(httpc_t *w, pstream_t *ps)
{
    httpc_query_t *q =
        dlist_first_entry(&w->query_list, httpc_query_t, query_link);
    ssize_t plen = ps_len(ps);

    assert(w->chunk_length >= 0);
    if (plen >= (ssize_t)w->chunk_length + 2) {
        pstream_t tmp = __ps_get_ps(ps, w->chunk_length);

        if (ps_skipstr(ps, "\r\n")) {
            return PARSE_ERROR;
        }
        RETHROW(httpc_flush_data(w, q, &tmp, false));
        w->state = HTTP_PARSER_CHUNK_HDR;
        return PARSE_OK;
    }
    if (plen >= w->cfg->on_data_threshold) {
        pstream_t data = http_chunk_data(*ps, w->chunk_length);

        RETHROW(httpc_flush_data(w, q, &data, false));
        __ps_skip_upto(ps, data.s);
    }
    return PARSE_MISSING_DATA;
}

static int httpc_parse_chunk_trailer(httpc_t *w, pstream_t *ps)
{
    httpc_query_t *q =
        dlist_first_entry(&w->query_list, httpc_query_t, query_link);
    const char *orig = ps->s;
    pstream_t line;

    do {
        int res = http_getline(ps, w->cfg->header_line_max, &line);

        if (res) {
            return res;
        }
    } while (ps_len(&line));

    q->received_body_length += ps->s - orig;
    return httpc_query_ok(q);
}

static int (*httpc_parsers[])(httpc_t *w, pstream_t *ps) = {
    [HTTP_PARSER_IDLE] = httpc_parse_idle,
    [HTTP_PARSER_BODY] = httpc_parse_body,
    [HTTP_PARSER_CHUNK_HDR] = httpc_parse_chunk_hdr,
    [HTTP_PARSER_CHUNK] = httpc_parse_chunk,
    [HTTP_PARSER_CHUNK_TRAILER] = httpc_parse_chunk_trailer,
};

/* }}} */
/* HTTPC {{{ */

int httpc_cfg_tls_init(httpc_cfg_t *cfg, sb_t *err)
{
    SSL_CTX *ctx;
    int flags;

    assert(cfg->ssl_ctx == NULL);

    flags = cfg->check_server_cert ? SSL_VERIFY_PEER : SSL_VERIFY_NONE;
    ctx = ssl_ctx_new_tls(
        TLS_client_method(), cfg->client_tls_key, cfg->client_tls_cert, flags,
        NULL, err
    );

    httpc_cfg_set_ssl_ctx(cfg, ctx);
    return cfg->ssl_ctx ? 0 : -1;
}

void httpc_cfg_tls_wipe(httpc_cfg_t *cfg)
{
    if (cfg->ssl_ctx) {
        close_ssl_keylog_file();
        SSL_CTX_free(cfg->ssl_ctx);
        cfg->ssl_ctx = NULL;
    }
}

int httpc_cfg_tls_add_verify_file(httpc_cfg_t *cfg, lstr_t path)
{
    return ssl_add_verify_file(cfg->ssl_ctx, path);
}

httpc_cfg_t *httpc_cfg_init(httpc_cfg_t *cfg)
{
    core__httpc_cfg__t iop_cfg;

    p_clear(cfg, 1);

    cfg->httpc_cls = obj_class(httpc);
    iop_init(core__httpc_cfg, &iop_cfg);
    /* Default configuration cannot fail */
    IGNORE(httpc_cfg_from_iop(cfg, &iop_cfg));

    return cfg;
}

int httpc_cfg_from_iop(httpc_cfg_t *cfg, const core__httpc_cfg__t *iop_cfg)
{
    cfg->pipeline_depth = iop_cfg->pipeline_depth;
    cfg->noact_delay = iop_cfg->noact_delay;
    cfg->max_queries = iop_cfg->max_queries;
    cfg->on_data_threshold = iop_cfg->on_data_threshold;
    cfg->header_line_max = iop_cfg->header_line_max;
    cfg->header_size_max = iop_cfg->header_size_max;
    cfg->tls_server_name = lstr_dup(iop_cfg->tls_server_name);

    if (iop_cfg->proxy_url.len) {
        if (parse_http_url(iop_cfg->proxy_url.s, true, &cfg->proxy_url) < 0) {
            return logger_error(
                &_G.logger, "invalid proxy URL `%pL'", &cfg->proxy_url
            );
        }
        cfg->use_proxy = true;
    }

    /* TODO: remove the http_mode enum and use flag(s) instead. */
    if (iop_cfg->use_http2) {
        cfg->http_mode = HTTP_MODE_USE_HTTP2_ONLY;
    }

    if (iop_cfg->tls_on) {
        SB_1k(err);
        core__tls_cert_and_key__t *data;

        if (iop_cfg->tls_client) {
            data = IOP_UNION_GET(core__tls_cfg, iop_cfg->tls_client, data);
            if (!data) {
                /* If a keyname has been provided in the configuration, it
                 * should have been replaced by the actual TLS data. */
                logger_panic(&_G.logger, "mTLS client data are not provided");
            }
            cfg->client_tls_cert = lstr_dup(data->cert);
            cfg->client_tls_key = lstr_dup(data->key);
        }

        cfg->check_server_cert = iop_cfg->check_server_cert;

        if (httpc_cfg_tls_init(cfg, &err) < 0) {
            logger_error(&_G.logger, "tls: init: %*pM", SB_FMT_ARG(&err));
            return -1;
        }

        if (cfg->check_server_cert) {
            if (iop_cfg->tls_cert.s) {
                char path[PATH_MAX] = "/tmp/tls-cert-XXXXXX";
                int ret;

                ret = write_in_tmp_file(
                    path, iop_cfg->tls_cert.s, iop_cfg->tls_cert.len, &err
                );
                if (ret < 0) {
                    httpc_cfg_tls_wipe(cfg);
                    logger_error(
                        &_G.logger, "tls: failed to dump certificate: %*pM",
                        SB_FMT_ARG(&err)
                    );
                    return -1;
                }

                ret = ssl_add_verify_file(cfg->ssl_ctx, LSTR(path));
                unlink(path);

                if (ret < 0) {
                    httpc_cfg_tls_wipe(cfg);
                    logger_error(
                        &_G.logger, "tls: failed to load certificate"
                    );
                    return -1;
                }
            } else {
                SSL_CTX_set_default_verify_paths(cfg->ssl_ctx);
            }
        }

#if OPENSSL_VERSION_IS(>, 1, 1, 0)
        set_ssl_keylog_cb(cfg->ssl_ctx);
#endif

        if (OPT_ISSET(iop_cfg->check_cert_depth)) {
            SSL_CTX_set_verify_depth(
                cfg->ssl_ctx, OPT_VAL(iop_cfg->check_cert_depth)
            );
        }
    }

    return 0;
}

void httpc_cfg_wipe(httpc_cfg_t *cfg)
{
    lstr_wipe(&cfg->client_tls_cert);
    lstr_wipe(&cfg->client_tls_key);
    lstr_wipe(&cfg->tls_server_name);

    httpc_close_http2_pool(cfg);
    httpc_cfg_tls_wipe(cfg);
}

void httpc_cfg_set_ssl_ctx(httpc_cfg_t *nonnull cfg, SSL_CTX *nullable ctx)
{
    httpc_cfg_tls_wipe(cfg);
    cfg->ssl_ctx = ctx;
    /* XXX: Currently, we only propose h2 protocol in HTTP/2 (TLS) mode */
    if (ctx && cfg->http_mode == HTTP_MODE_USE_HTTP2_ONLY) {
        const byte alpn[] = "\x02h2";
        unsigned int alpnlen = strlen((char *)alpn);

        if (SSL_CTX_set_alpn_protos(cfg->ssl_ctx, alpn, alpnlen) != 0) {
            logger_error(&_G.logger, "unable to set SSL ALPN protocols");
        }
    }
}

httpc_pool_t *httpc_pool_init(httpc_pool_t *pool)
{
    p_clear(pool, 1);
    dlist_init(&pool->ready_list);
    dlist_init(&pool->busy_list);
    return pool;
}

void httpc_pool_close_clients(httpc_pool_t *pool)
{
    dlist_t lst = DLIST_INIT(lst);

    dlist_splice(&lst, &pool->busy_list);
    dlist_splice(&lst, &pool->ready_list);
    dlist_for_each_entry(httpc_t, w, &lst, pool_link) {
        obj_release(&w);
    }
}

void httpc_pool_wipe(httpc_pool_t *pool, bool wipe_conns)
{
    dlist_t l = DLIST_INIT(l);

    dlist_splice(&l, &pool->busy_list);
    dlist_splice(&l, &pool->ready_list);
    dlist_for_each_entry(httpc_t, w, &l, pool_link) {
        if (wipe_conns) {
            obj_release(&w);
        } else {
            httpc_pool_detach(w, true);
        }
    }
    lstr_wipe(&pool->name);
    lstr_wipe(&pool->host);
    qv_wipe(&pool->resolved);
    httpc_cfg_delete(&pool->cfg);
}

void httpc_pool_detach(httpc_t *w, bool full_detach)
{
    if (!w->pool) {
        assert(dlist_is_empty(&w->pool_link));
        return;
    }

    if (!dlist_is_empty(&w->pool_link)) {
        /* connection still fully attached to pool */
        w->pool->len--;
        if (w->pool->len_global) {
            (*w->pool->len_global)--;
        }
        dlist_remove(&w->pool_link);
    }

    if (full_detach) {
        /* XXX in case of partial detach it is the responsibility of the
         * caller to reset w->pool later (usually the time to cancel pending
         * queries)
         */
        w->pool = NULL;
    }
}

/* httpc_pool_detach() also takes open connections out of the pool, in
 * httpc_pool_wipe() and httpc_pool_attach(): only a closing connection calls
 * on_conn_close.
 */
static void httpc_pool_detach_closing(httpc_t *w)
{
    httpc_pool_t *pool = w->pool;

    httpc_pool_detach(w, false);
    if (pool && w->is_connected && pool->on_conn_close) {
        (*pool->on_conn_close)(pool, w);
    }
}

void httpc_pool_attach(httpc_t *w, httpc_pool_t *pool)
{
    httpc_pool_detach(w, true);
    w->pool = pool;
    pool->len++;
    if (pool->len_global) {
        (*pool->len_global)++;
    }
    if (w->busy) {
        dlist_add(&pool->busy_list, &w->pool_link);
    } else {
        dlist_add(&pool->ready_list, &w->pool_link);
        if (pool->on_ready) {
            (*pool->on_ready)(pool, w);
        }
    }
}

httpc_t *httpc_pool_launch(httpc_pool_t *pool)
{
    if (pool->resolve_on_connect) {
        t_scope;
        const char *what = pool->name.s ?: "httpc pool";
        lstr_t host = pool->host;
        pstream_t ps_host;
        in_port_t port;

        if (pool->cfg->use_proxy) {
            host = t_lstr_fmt(
                "%s:%d", pool->cfg->proxy_url.host, pool->cfg->proxy_url.port
            );
        } else {
            assert(pool->host.s);
        }

        if (addr_parse(ps_initlstr(&host), &ps_host, &port, -1) < 0) {
            logger_warning(
                &_G.logger, "unable to parse %s address `%pL`", what, &host
            );
            return NULL;
        }

        qv_clear(&pool->resolved);
        if (addr_info_all(&pool->resolved, AF_UNSPEC, ps_host, port) < 0) {
            logger_warning(
                &_G.logger, "unable to resolve %s address `%pL`", what, &host
            );
            return NULL;
        }

        /* XXX resolved_idx is advanced on connect error (see
         * httpc_on_connect_error()), so that the pool sticks to a working
         * address and fails over to the next one on connection failure. */
        pool->su =
            pool->resolved.tab[pool->resolved_idx % pool->resolved.len];
    }

    return httpc_connect_as(&pool->su, pool->su_src, pool->cfg, pool);
}

static inline bool httpc_pool_reach_limit(httpc_pool_t *pool)
{
    return (
        pool->len >= pool->max_len ||
        (pool->len_global && *pool->len_global >= pool->max_len_global)
    );
}

static bool httpc_pool_is_connecting(httpc_pool_t *pool)
{
    dlist_for_each_entry(httpc_t, w, &pool->busy_list, pool_link) {
        if (w->is_connected || w->connection_close) {
            /* This connection is in the busy list either because its queue is
             * full or is closing, we cannot consider it.
             */
            continue;
        }
        /* This connection is already connecting. */
        return true;
    }

    return false;
}

httpc_t *httpc_pool_get(httpc_pool_t *pool)
{
    httpc_t *httpc;

    if (!httpc_pool_has_ready(pool)) {
        if (httpc_pool_reach_limit(pool)) {
            return NULL;
        }

        /* Before launching a new connection check if another connection isn't
         * already in progress.
         */
        if (pool->cfg->pipeline_depth == 1) {
            /* In case the HTTP client is configured in HTTP/1.0 compatible
             * mode, we assume that each call to `httpc_pool_get` is made for
             * a different query and thus we want to launch as many
             * connections as possible.
             */
            httpc_pool_launch(pool);
            return NULL;
        }

        if (!httpc_pool_is_connecting(pool)) {
            /* No connection is currently connecting, launch one. */
            httpc_pool_launch(pool);
        }

        return NULL;
    }

    httpc = dlist_first_entry(&pool->ready_list, httpc_t, pool_link);
    dlist_move_tail(&pool->ready_list, &httpc->pool_link);
    return httpc;
}

bool httpc_pool_has_ready(httpc_pool_t *nonnull pool)
{
    return !dlist_is_empty(&pool->ready_list);
}

bool httpc_pool_can_query(httpc_pool_t *nonnull pool)
{
    return httpc_pool_has_ready(pool) || !httpc_pool_reach_limit(pool);
}

static httpc_t *httpc_init(httpc_t *w)
{
    dlist_init(&w->query_list);
    dlist_init(&w->pool_link);
    sb_init(&w->ibuf);
    ob_init(&w->ob);
    w->state = HTTP_PARSER_IDLE;
    return w;
}

static void http2c_ctx_unregister(http2c_ctx_t * nullable * nonnull ctxp);

static void httpc_wipe(httpc_t *w)
{
    if (w->ev || w->http2_ctx) {
        obj_vcall(w, disconnect);
    }
    sb_wipe(&w->ibuf);
    http_zlib_wipe(w);
    ob_wipe(&w->ob);
    httpc_cfg_delete(&w->cfg);
    SSL_free(w->ssl);
}

static void httpc_disconnect(httpc_t *w)
{
    w->is_connected = false;
    httpc_pool_detach(w, false);
    http2c_ctx_unregister(&w->http2_ctx);
    el_unregister(&w->ev);
    dlist_for_each(it, &w->query_list) {
        httpc_query_abort(dlist_entry(it, httpc_query_t, query_link));
    }
    w->pool = NULL;
}

/* A closing connection leaves its pool in two steps: it first leaves the
 * lists and the count, and keeps w->pool until its queries are ended. The
 * end of a query must not put such a connection back into the lists: the
 * count would then lose it a second time.
 */
static bool httpc_is_in_pool(const httpc_t *w)
{
    return !dlist_is_empty(&w->pool_link);
}

static void httpc_set_ready(httpc_t *w, bool first)
{
    httpc_pool_t *pool = w->pool;

    assert(w->busy);
    w->is_connected = true;
    w->busy = false;
    if (httpc_is_in_pool(w)) {
        dlist_move(&pool->ready_list, &w->pool_link);
        if (pool->on_ready) {
            (*pool->on_ready)(pool, w);
        }
    }
}

static void httpc_set_busy(httpc_t *w)
{
    httpc_pool_t *pool = w->pool;

    assert(!w->busy);
    w->busy = true;
    if (httpc_is_in_pool(w)) {
        dlist_move(&pool->busy_list, &w->pool_link);
    }
}

OBJ_VTABLE(httpc) {
    cls->init = httpc_init;
    cls->disconnect = httpc_disconnect;
    cls->wipe = httpc_wipe;
    cls->set_ready = httpc_set_ready;
    cls->set_busy = httpc_set_busy;
}

void httpc_close_gently(httpc_t *w)
{
    w->connection_close = true;
    if (!w->busy) {
        obj_vcall(w, set_busy);
    }
    /* let the event loop maybe destroy us later, not now */
    el_fd_set_mask(w->ev, POLLOUT);
}

static void httpc_http2_set_mask(httpc_t *w);

static void httpc_set_mask(httpc_t *w)
{
    int mask = POLLIN;

    if (w->connected_as_http2) {
        httpc_http2_set_mask(w);
        return;
    }
    if (!ob_is_empty(&w->ob)) {
        mask |= POLLOUT;
    }
    el_fd_set_mask(w->ev, mask);
}

static int httpc_on_event(el_t evh, int fd, short events, data_t priv)
{
    httpc_t *w = priv.ptr;
    httpc_query_t *q;
    pstream_t ps;
    int res, st = HTTPC_STATUS_INVALID;

    if (events == EL_EVENTS_NOACT) {
        if (!dlist_is_empty(&w->query_list)) {
            q = dlist_first_entry(&w->query_list, httpc_query_t, query_link);
            if (q->expect100cont) {
                /* rfc 2616: §8.2.3: the client SHOULD NOT wait
                 * for an indefinite period before sending the request body
                 */
                (*q->on_100cont)(q);
                q->expect100cont = false;
                el_fd_watch_activity(evh, POLLINOUT, w->cfg->noact_delay);
                return 0;
            }
        }
        st = HTTPC_STATUS_TIMEOUT;
        goto close;
    }

    if (events & POLLIN) {
        res = w->ssl ? ssl_sb_read(&w->ibuf, w->ssl, 0)
                     : sb_read(&w->ibuf, fd, 0);
        if (res < 0) {
            if (!ERR_RW_RETRIABLE(errno)) {
                goto close;
            }
            goto write;
        }

        ps = ps_initsb(&w->ibuf);
        if (res == 0) {
            if (w->chunk_length >= 0 || w->state != HTTP_PARSER_BODY) {
                goto close;
            }
            assert(!dlist_is_empty(&w->query_list));
            /* rfc 2616: §4.4: support no Content-Length followed by close */
            w->chunk_length = ps_len(&ps);
        }

        do {
            res = (*httpc_parsers[w->state])(w, &ps);
        } while (res == PARSE_OK);
        if (res < 0) {
            st = res;
            goto close;
        }
        sb_skip_upto(&w->ibuf, ps.s);
    }

    if (unlikely(w->connection_close)) {
        if (dlist_is_empty(&w->query_list) && ob_is_empty(&w->ob)) {
            goto close;
        }
    }
write:
    res = w->ssl ? ob_write_with(&w->ob, fd, ssl_writev, w->ssl)
                 : ob_write(&w->ob, fd);
    if (res < 0 && !ERR_RW_RETRIABLE(errno)) {
        goto close;
    }
    httpc_set_mask(w);
    return 0;

close:
    httpc_pool_detach_closing(w);
    if (!dlist_is_empty(&w->query_list)) {
        q = dlist_first_entry(&w->query_list, httpc_query_t, query_link);
        if (q->qinfo || st == HTTPC_STATUS_TIMEOUT) {
            httpc_query_on_done(q, st);
        }
    }
    obj_vcall(w, disconnect);
    obj_delete(&w);
    return 0;
}

static void httpc_on_connect_error(httpc_t *w, int errnum)
{
    if (w->pool && w->pool->resolved.len) {
        /* Fail over: the next launch will try the next resolved address. */
        w->pool->resolved_idx =
            (w->pool->resolved_idx + 1) % w->pool->resolved.len;
    }

    if (w->pool && w->pool->on_connect_error) {
        (*w->pool->on_connect_error)(w, errnum);
    } else if (w->on_connect_error) {
        (*w->on_connect_error)(w, errnum);
    }

    obj_vcall(w, disconnect);
    obj_delete(&w);
}

static int httpc_tls_handshake(el_t evh, int fd, short events, data_t priv)
{
    httpc_t *w = priv.ptr;
    X509 *cert;

    if (events == EL_EVENTS_NOACT) {
        httpc_on_connect_error(w, ETIMEDOUT);
        return -1;
    }

    switch (ssl_do_handshake(w->ssl, evh, fd, NULL)) {
    case SSL_HANDSHAKE_SUCCESS:
        cert = SSL_get_peer_certificate(w->ssl);
        if (unlikely(cert == NULL)) {
            httpc_on_connect_error(w, ECONNREFUSED);
            return -1;
        }
        X509_free(cert);
        httpc_set_mask(w);
        el_fd_set_hook(evh, httpc_on_event);
        obj_vcall(w, set_ready, true);
        break;
    case SSL_HANDSHAKE_PENDING:
        break;
    case SSL_HANDSHAKE_CLOSED:
        httpc_on_connect_error(w, errno);
        break;
    case SSL_HANDSHAKE_ERROR: {
        t_scope;

        logger_error(
            &_G.logger,
            "client `%*pM`: ssl handshake error with server `%*pM`",
            LSTR_FMT_ARG(t_get_sock_address(fd)),
            LSTR_FMT_ARG(t_get_peer_address(fd))
        );
        httpc_on_connect_error(w, errno);
        return -1;
    }
    }

    return 0;
}

/* {{{ CONNECT */

typedef struct httpc_connect_query_t {
    httpc_query_t q;
    httpc_t *w;
    SSL *ssl;
} httpc_connect_query_t;

static httpc_connect_query_t *
httpc_connect_query_init(httpc_connect_query_t *p)
{
    p_clear(p, 1);
    httpc_query_init(&p->q);
    httpc_bufferize(&p->q, 8 << 10);
    return p;
}

static void httpc_connect_query_wipe(httpc_connect_query_t *p)
{
    httpc_query_wipe(&p->q);
    SSL_free(p->ssl);
}

GENERIC_NEW(httpc_connect_query_t, httpc_connect_query);
GENERIC_DELETE(httpc_connect_query_t, httpc_connect_query);

static void httpc_send_connect_cb(httpc_query_t *q, httpc_status_t status)
{
    httpc_connect_query_t *p = container_of(q, httpc_connect_query_t, q);

    if (status != HTTPC_STATUS_OK || q->qinfo->code != HTTP_CODE_OK) {
        httpc_close_gently(p->w);
    } else {
        /* restore memory ownership */
        p->w->ssl = p->ssl;
        p->ssl = NULL;

        el_fd_set_hook(p->w->ev, &httpc_tls_handshake);
        el_fd_mark_fired(p->w->ev);
    }
    httpc_connect_query_delete(&p);
}

static void httpc_send_connect(httpc_t *w)
{
    httpc_connect_query_t *p = httpc_connect_query_new();
    httpc_query_t *q = &p->q;

    p->w = w;
    /* transfer memory ownership */
    p->ssl = w->ssl;
    w->ssl = NULL;

    q->on_done = &httpc_send_connect_cb;
    httpc_query_attach(q, w);

    httpc_query_start(q, HTTP_METHOD_CONNECT, w->pool->host, LSTR_NULL_V);
    if (strlen(w->cfg->proxy_url.user)) {
        lstr_t user = LSTR(w->cfg->proxy_url.user);
        lstr_t pass = LSTR(w->cfg->proxy_url.pass);

        httpc_query_hdrs_add_proxy_auth(q, user, pass);
    }
    httpc_query_hdrs_adds(q, "Proxy-Connection: Keep-Alive");
    httpc_query_hdrs_done(q, -1, false);
    httpc_query_done(q);
}

/* }}} */

static int httpc_on_connect(el_t evh, int fd, short events, data_t priv)
{
    httpc_t *w = priv.ptr;
    int res;

    if (events == EL_EVENTS_NOACT) {
        httpc_on_connect_error(w, ETIMEDOUT);
        return -1;
    }

    res = socket_connect_status(fd);
    if (res > 0) {
        if (w->cfg->ssl_ctx) {
            w->ssl = SSL_new(w->cfg->ssl_ctx);
            assert(w->ssl);
            httpc_set_sni(w->ssl, w->cfg->tls_server_name);
            SSL_set_fd(w->ssl, fd);
            SSL_set_connect_state(w->ssl);
            if (!w->cfg->use_proxy) {
                el_fd_set_hook(evh, &httpc_tls_handshake);
            } else {
                el_fd_set_hook(evh, httpc_on_event);
                httpc_send_connect(w);
                httpc_set_mask(w);
            }
        } else {
            el_fd_set_hook(evh, httpc_on_event);
            httpc_set_mask(w);
            obj_vcall(w, set_ready, true);
        }
    } else if (res < 0) {
        httpc_on_connect_error(w, errno);
    }
    return res;
}

httpc_t *
httpc_connect(const sockunion_t *su, httpc_cfg_t *cfg, httpc_pool_t *pool)
{
    return httpc_connect_as(su, NULL, cfg, pool);
}

static httpc_t *httpc_connect_as_http2(
    const sockunion_t *su, const sockunion_t *nullable su_src,
    httpc_cfg_t *cfg, httpc_pool_t *pool
);

httpc_t *httpc_connect_as(
    const sockunion_t *su, const sockunion_t *nullable su_src,
    httpc_cfg_t *cfg, httpc_pool_t *pool
)
{
    httpc_t *w;
    int fd;

    if (cfg->http_mode == HTTP_MODE_USE_HTTP2_ONLY) {
        return httpc_connect_as_http2(su, su_src, cfg, pool);
    }
    fd = RETHROW_NP(connectx_as(
        -1, su, 1, su_src, SOCK_STREAM, IPPROTO_TCP, O_NONBLOCK, 0
    ));
    w = obj_new_of_class(httpc, cfg->httpc_cls);
    w->cfg = httpc_cfg_retain(cfg);
    w->ev = el_fd_register(fd, true, POLLOUT, &httpc_on_connect, w);
    w->max_queries = cfg->max_queries;
    el_fd_watch_activity(w->ev, POLLINOUT, w->cfg->noact_delay);
    w->busy = true;
    if (pool) {
        httpc_pool_attach(w, pool);
    }
    return w;
}

httpc_t *httpc_spawn(int fd, httpc_cfg_t *cfg, httpc_pool_t *pool)
{
    httpc_t *w = obj_new_of_class(httpc, cfg->httpc_cls);

    w->cfg = httpc_cfg_retain(cfg);
    w->ev = el_fd_register(fd, true, POLLIN, &httpc_on_event, w);
    w->max_queries = cfg->max_queries;
    el_fd_watch_activity(w->ev, POLLINOUT, w->cfg->noact_delay);
    httpc_set_mask(w);
    if (pool) {
        httpc_pool_attach(w, pool);
    }
    return w;
}

/* }}} */
/* HTTPC Queries {{{ */

void httpc_query_init(httpc_query_t *q)
{
    p_clear(q, 1);
    dlist_init(&q->query_link);
    sb_init(&q->payload);
}

#define clear_fields_range_(type_t, v, f1, f2)                               \
    ({                                                                       \
        type_t *__v = (v);                                                   \
        size_t off1 = offsetof(type_t, f1);                                  \
        size_t off2 = offsetof(type_t, f2);                                  \
        memset((uint8_t *)__v + off1, 0, off2 - off1);                       \
    })
#define clear_fields_range(v, f1, f2)                                        \
    clear_fields_range_(typeof(*(v)), v, f1, f2)

void httpc_query_reset(httpc_query_t *q)
{
    dlist_remove(&q->query_link);
    httpc_qinfo_delete(&q->qinfo);
    sb_reset(&q->payload);
    q->owner = NULL;

    clear_fields_range(q, chunk_hdr_offs, on_hdrs);
}

void httpc_query_wipe(httpc_query_t *q)
{
    dlist_remove(&q->query_link);
    httpc_qinfo_delete(&q->qinfo);
    sb_wipe(&q->payload);
}

void httpc_query_attach(httpc_query_t *q, httpc_t *w)
{
    assert((w->ev || w->connected_as_http2) && w->max_queries > 0);
    assert(!q->hdrs_started && !q->hdrs_done);
    q->id = ++_G.httpc_query_count;
    q->owner = w;
    dlist_add_tail(&w->query_list, &q->query_link);
    if (--w->max_queries == 0) {
        w->connection_close = true;
        if (!w->busy) {
            obj_vcall(w, set_busy);
        }
    }
    if (++w->queries >= w->cfg->pipeline_depth && !w->busy) {
        obj_vcall(w, set_busy);
    }
}

static int httpc_query_on_data_bufferize(httpc_query_t *q, pstream_t ps)
{
    size_t plen = ps_len(&ps);

    if (unlikely(plen + q->payload.len > q->payload_max_size)) {
        return HTTPC_STATUS_TOOLARGE;
    }
    sb_add(&q->payload, ps.s, plen);
    return 0;
}

void httpc_bufferize(httpc_query_t *q, unsigned maxsize)
{
    q->payload_max_size = maxsize;
    q->on_data = &httpc_query_on_data_bufferize;
}

void httpc_query_start_flags(
    httpc_query_t *q, http_method_t m, lstr_t host, lstr_t uri,
    bool httpc_encode_url
)
{
    httpc_t *w = q->owner;
    outbuf_t *ob = &w->ob;
    int encode_at = 0;

    assert(!q->hdrs_started && !q->hdrs_done);

    ob_add(ob, http_method_str[m].s, http_method_str[m].len);
    ob_adds(ob, " ");
    if (w->cfg->use_proxy) {
        const char *s;

        if (m == HTTP_METHOD_CONNECT) {
            /* RFC 9110 § 9.3.6:
             * CONNECT uses a special form of request target, unique to this
             * method, consisting of only the host and port number of the
             * tunnel destination, separated by a colon.
             */
            ob_addf(ob, "%*pM", LSTR_FMT_ARG(host));
        } else if (lstr_ascii_istartswith(uri, LSTR("http://"))) {
            uri.s += 7;
            uri.len -= 7;
            ob_add(ob, "http://", 7);
            s = memchr(uri.s, '/', uri.len);
            encode_at = (s) ? s - uri.s : uri.len;
        } else if (lstr_ascii_istartswith(uri, LSTR("https://"))) {
            uri.s += 8;
            uri.len -= 8;
            ob_add(ob, "https://", 8);
            s = memchr(uri.s, '/', uri.len);
            encode_at = (s) ? s - uri.s : uri.len;
        } else {
            /* Path must be made absolute for HTTP 1.0 proxies */
            ob_addf(ob, "http://%*pM", LSTR_FMT_ARG(host));
            if (unlikely(!uri.len || uri.s[0] != '/')) {
                ob_adds(ob, "/");
            }
        }
    } else {
        assert(
            !lstr_startswith(uri, LSTR("http://")) &&
            !lstr_startswith(uri, LSTR("https://"))
        );
    }
    if (httpc_encode_url) {
        ob_add(ob, uri.s, encode_at);
        ob_add_urlencode(ob, uri.s + encode_at, uri.len - encode_at);
    } else {
        ob_add(ob, uri.s, uri.len);
    }
    ob_addf(
        ob,
        " HTTP/1.1\r\n"
        "Host: %*pM\r\n",
        LSTR_FMT_ARG(host)
    );
    http_update_date_cache(&date_cache_g, lp_getsec());
    ob_add(ob, date_cache_g.buf, sizeof(date_cache_g.buf) - 1);
    ob_adds(ob, "Accept-Encoding: identity, gzip, deflate\r\n");
    if (w->connection_close) {
        ob_adds(ob, "Connection: close\r\n");
    }
    q->hdrs_started = true;
    q->is_connect = m == HTTP_METHOD_CONNECT;
}

void httpc_query_hdrs_done(httpc_query_t *q, int clen, bool chunked)
{
    outbuf_t *ob = &q->owner->ob;

    assert(!q->hdrs_done);
    q->hdrs_done = true;

    if (q->expect100cont) {
        ob_adds(ob, "Expect: 100-continue\r\n");
    }
    if (clen >= 0) {
        ob_addf(ob, "Content-Length: %d\r\n\r\n", clen);
        return;
    }
    if (chunked) {
        q->chunked = true;
        ob_adds(ob, "Transfer-Encoding: chunked\r\n");
        /* XXX: no \r\n because http_chunk_patch adds it */
    } else {
        q->clength_hack = true;
        ob_adds(ob, "Content-Length: ");
        q->chunk_hdr_offs = ob_reserve(ob, CLENGTH_RESERVE);
        ob_adds(ob, "\r\n");
        q->chunk_prev_length = ob->length;
    }
}

void httpc_query_chunk_done_(httpc_query_t *q, outbuf_t *ob)
{
    assert(q->chunk_started);
    q->chunk_started = false;
    http_chunk_patch(
        ob, ob->sb.data + q->chunk_hdr_offs, ob->length - q->chunk_prev_length
    );
}

void httpc_query_done(httpc_query_t *q)
{
    httpc_t *w = q->owner;
    outbuf_t *ob = &w->ob;

    assert(q->hdrs_done && !q->query_done && !q->chunk_started);
    if (q->chunked) {
        ob_adds(ob, "\r\n0\r\n\r\n");
    }
    if (q->clength_hack) {
        http_clength_patch(
            ob, ob->sb.data + q->chunk_hdr_offs,
            ob->length - q->chunk_prev_length
        );
        q->clength_hack = false;
    }
    q->query_done = true;

    /* The query will only reach the socket on a further run of the event
     * loop, whereas the no-activity timer keeps counting from the last event
     * seen on the socket: restart it so that a query queued just before the
     * deadline is not aborted without a single byte having been sent.
     *
     * This is only legitimate while the connection is idle: as soon as
     * another query awaits its answer, its deadline must keep running,
     * otherwise a peer that stops reading would never be detected.
     */
    if (w->ev && w->queries == 1) {
        el_fd_watch_activity(w->ev, POLLINOUT, w->cfg->noact_delay);
    }
    httpc_set_mask(w);
}

static void _httpc_query_hdrs_add_auth(
    httpc_query_t *q, lstr_t login, lstr_t passwd, const char *header_name
)
{
    outbuf_t *ob = &q->owner->ob;
    sb_t *sb;
    sb_b64_ctx_t ctx;
    int oldlen;

    assert(q->hdrs_started && !q->hdrs_done);

    sb = outbuf_sb_start(ob, &oldlen);

    sb_addf(sb, "%s: Basic ", header_name);
    sb_add_b64_start(sb, 0, -1, &ctx);
    sb_add_b64_update(sb, login.s, login.len, &ctx);
    sb_add_b64_update(sb, ":", 1, &ctx);
    sb_add_b64_update(sb, passwd.s, passwd.len, &ctx);
    sb_add_b64_finish(sb, &ctx);
    sb_adds(sb, "\r\n");

    outbuf_sb_end(ob, oldlen);
}

void httpc_query_hdrs_add_auth(httpc_query_t *q, lstr_t login, lstr_t passwd)
{
    _httpc_query_hdrs_add_auth(q, login, passwd, "Authorization");
}

void httpc_query_hdrs_add_proxy_auth(
    httpc_query_t *q, lstr_t login, lstr_t passwd
)
{
    _httpc_query_hdrs_add_auth(q, login, passwd, "Proxy-Authorization");
}

/* }}} */
/* {{{ HTTP2 Framing & Multiplexing Layer */
/* {{{ Primary Types */

/** Settings of HTTP2 framing layer as per RFC7540/RFC9113 */
typedef struct http2_settings_t {
    uint32_t header_table_size;
    uint32_t enable_push;
    opt_u32_t max_concurrent_streams;
    uint32_t initial_window_size;
    uint32_t max_frame_size;
    opt_u32_t max_header_list_size;
} http2_settings_t;

/* default setting values acc. to RFC7540/RFC9113 */
static http2_settings_t http2_default_settings_g = {
    .header_table_size = HTTP2_LEN_HDR_TABLE_SIZE_INIT,
    .enable_push = 1,
    .max_concurrent_streams = OPT_NONE,
    .initial_window_size = HTTP2_LEN_WINDOW_SIZE_INIT,
    .max_frame_size = HTTP2_LEN_MAX_FRAME_SIZE_INIT,
    .max_header_list_size = OPT_NONE,
};

/* HTTP/2 server policy limits we advertise and enforce. Unlike the
 * HTTP2_LEN_* protocol constants in http2.h, these are our own choices, not
 * values defined or defaulted by the standard. */
enum {
    /* Maximum cumulative size of a (possibly multi-frame) header block, i.e.
     * a HEADERS/PUSH_PROMISE frame plus its CONTINUATION frames. Bounds the
     * amount buffered before END_HEADERS, mitigating CONTINUATION floods. */
    HTTP2_LEN_MAX_HDR_BLOCK_SIZE = 64 << 10,
    /* Maximum cumulative size of the decoded header list of a single message.
     * Bounds HPACK output so a small (indexed) header block cannot decompress
     * into an arbitrarily large header list (decompression bomb). */
    HTTP2_LEN_MAX_HDR_LIST_SIZE = 64 << 10,
    /* Advertised SETTINGS_MAX_CONCURRENT_STREAMS: bounds the number of
     * streams a peer may have open at once, so a peer cannot pin unbounded
     * per-stream state (and limits rapid-reset, CVE-2023-44487). */
    HTTP2_LEN_MAX_CONCURRENT_STREAMS = 100,
    /* Maximum number of peer control frames (PING, SETTINGS) we answer (with
     * a PING ACK / SETTINGS ACK) while the output buffer is not draining,
     * before treating it as a flood and aborting with ENHANCE_YOUR_CALM
     * (CVE-2019-9512 PING flood, CVE-2019-9515 SETTINGS flood). */
    HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES = 10000,
    /* Burst of peer stream resets (RST_STREAM) we tolerate before requiring
     * each further reset to be offset by a completed stream, beyond which we
     * abort with ENHANCE_YOUR_CALM. Bounds the HTTP/2 "rapid reset" attack
     * (CVE-2023-44487), where a peer opens then immediately resets streams to
     * make us dispatch requests whose work is wasted, without ever exceeding
     * SETTINGS_MAX_CONCURRENT_STREAMS. */
    HTTP2_LEN_MAX_RESET_STREAMS_BURST = 1000,
};

typedef struct http2_conn_t http2_conn_t;

typedef struct http2_stream_t {
    http2_conn_t *conn;
    uint32_t id;
    dlist_t link;
    /* class link: inactive/closed<tracked> streams */
    dlist_t class_link;
    int32_t recv_window;
    int32_t send_window;

    /* attached http1 upstream context (non-owning ptrs!) */
    union {
        httpd_http2_ctx_t *http2d_ctx; /* accessible in server */
        http2c_ctx_t *http2c_ctx;      /* accessible in client */
        void *http2_ctx;               /* common alias for both ptrs */
    };
    short events;
} http2_stream_t;

static bool http2_stream_has_http1_ctx(http2_stream_t *stream)
{
    return stream->http2_ctx != NULL;
}

static http2_stream_t *http2_stream_init(http2_stream_t *stream);

GENERIC_NEW(http2_stream_t, http2_stream);

static void http2_stream_wipe(http2_stream_t *stream);

GENERIC_DELETE(http2_stream_t, http2_stream);

qm_k32_t(qstream, http2_stream_t *);

typedef struct http2_client_t http2_client_t;
typedef struct http2_server_t http2_server_t;

/** HTTP2 connection object that can be configure as server or client. */
typedef struct http2_conn_t {
    el_t nonnull ev;
    http2_settings_t settings;
    http2_settings_t peer_settings;
    unsigned refcnt;
    unsigned id;
    outbuf_t ob;
    sb_t ibuf;
    SSL *nullable ssl;
    /* hpack compression contexts */
    hpack_enc_dtbl_t enc;
    hpack_dec_dtbl_t dec;
    /* smallest peer HEADER_TABLE_SIZE below our encoder table size since the
     * last header block: must be signaled at the start of the next one */
    opt_u32_t enc_dts_update;
    /* tracked streams */
    qm_t(qstream) streams;
    dlist_t stream_list;
    /* inactive streams: either in idle or closed<untracked> state */
    dlist_t inactive_stream_list;
    /* closed<tracked> streams */
    dlist_t closed_stream_list;
    /* number of streams currently on closed_stream_list; kept bounded by our
     * advertised SETTINGS_MAX_CONCURRENT_STREAMS (FIFO eviction on insert) */
    uint32_t closed_streams;

    uint32_t client_streams;
    uint32_t server_streams;
    /* number of peer-initiated streams currently counting against our
     * advertised SETTINGS_MAX_CONCURRENT_STREAMS (open + half-closed) */
    uint32_t peer_streams_open;
    int queries_can_send;
    int queries_can_recv;
    /* backstream contexts */
    union {
        http2_client_t *nullable client_ctx;
        http2_server_t *nullable server_ctx;
    };
    /* flow control */
    int32_t recv_window;
    int32_t send_window;
    /* socket idle timeout */
    unsigned idle_timeout;
    /* frame parser */
    http2_frame_info_t frame;
    unsigned cont_chunk;
    unsigned promised_id;
    /* number of peer control frames (PING, SETTINGS) answered (PING/SETTINGS
     * ACKs queued) and not yet credited by the peer draining our backlog;
     * bounds PING/SETTINGS floods, see http2_conn_account_control_frame() */
    unsigned queued_control_frames;
    /* while > 0, number of output bytes that must still be flushed before
     * queued_control_frames is credited. Armed to the whole output backlog
     * once queued_control_frames crosses MAX/2, then decremented as bytes
     * drain, so a peer that trickle-reads a single byte cannot keep clearing
     * the flood counter without actually draining our backlog; see
     * http2_conn_account_control_frame_drain(). */
    int control_frames_drain;
    /* number of peer streams the peer reset (RST_STREAM) and number of
     * streams completed normally; their balance bounds the "rapid reset"
     * attack (CVE-2023-44487), see http2_conn_account_reset_stream() */
    uint32_t reset_streams;
    uint32_t completed_streams;
    uint8_t state;

    /** Connection Flags */

    /* True iff is configured as client. */
    bool is_client : 1;
    /* True once the socket is connected. */
    bool connected : 1;
    /* True once the peer's preface is received. */
    bool preface_recv : 1;
    /* True iff the initial SETTINGS been acknowledged. */
    bool preface_acked : 1;
    /* Closing State Flags */
    /* True iff an abortive GOAWAY was received. */
    bool abort_recv : 1;
    /* True iff the final graceful GOAWAY was received. */
    bool goaway_recv : 1;
    /* True iff a 'will-close-soon' GOAWAY was received. */
    bool will_close_recv : 1;
    /* True iff the peer closed its end of the connection. */
    bool eof_read : 1;
    /* True iff eof condition was processed. */
    bool eof_processed : 1;
    /* True iff our abortive GOAWAY was sent to the peer. */
    bool abort_in_flight : 1;
    /* True iff our final graceful GOAWAY was sent to the peer. */
    bool goaway_in_flight : 1;
    /* True iff an I/O error was encountered. */
    bool sock_err : 1;
    /* True iff the connection is in the closing fin_time_wait state. */
    bool fin_time_wait : 1;
    /* True once the closing is done and the socket should be closed. */
    bool done : 1;
    /* True once we enter the closing state. */
    bool closing : 1;

    /** Async Inputs & Flags */

    /* True once asked to close the connection gracefully. */
    bool send_goaway : 1;
    /* True iff there is a current async write from the http1.1 layer. */
    bool async_write : 1;
} http2_conn_t;

/** Get effective HTTP2 settings */
static http2_settings_t http2_get_settings(http2_conn_t *w)
{
    return likely(w->preface_acked) ? w->settings : http2_default_settings_g;
}

/* }}}*/
/* {{{ Logging */

/* TODO: add additional conn-related info to the log message */
#define http2_conn_log(                                                      \
    /* const http_conn_t* */ w, /* int */ level, /* const char* */ fmt, ...  \
)                                                                            \
    logger_log(                                                              \
        &_G.logger, level, "[h2 %s %u] " fmt,                                \
        (w)->is_client ? "client" : "server", (w)->id, ##__VA_ARGS__         \
    )

#define http2_conn_trace(w, level, fmt, ...)                                 \
    http2_conn_log((w), LOG_TRACE + (level), "" fmt, ##__VA_ARGS__)

/* TODO: add additional stream-related info to the log message */
#define http2_stream_log(                                                    \
    /* const http_conn_t* */ w, /* const stream_t* */ stream,                \
    /* int */ level, /* const char* */ fmt, ...                              \
)                                                                            \
    http2_conn_log((w), (level), "[sid %d] " fmt, (stream)->id, ##__VA_ARGS__)

#define http2_stream_trace(w, stream, level, fmt, ...)                       \
    http2_stream_log(                                                        \
        (w), (stream), LOG_TRACE + (level), "" fmt, ##__VA_ARGS__            \
    )

/* }}} */
/* {{{ Connection Management */

static http2_conn_t *http2_conn_init(http2_conn_t *w)
{
    p_clear(w, 1);
    w->id = ++_G.http2_conn_count;
    sb_init(&w->ibuf);
    ob_init(&w->ob);
    qm_init(qstream, &w->streams);
    dlist_init(&w->stream_list);
    dlist_init(&w->inactive_stream_list);
    dlist_init(&w->closed_stream_list);
    w->peer_settings = http2_default_settings_g;
    w->recv_window = HTTP2_LEN_CONN_WINDOW_SIZE_INIT;
    w->send_window = HTTP2_LEN_CONN_WINDOW_SIZE_INIT;
    hpack_enc_dtbl_init(&w->enc);
    hpack_dec_dtbl_init(&w->dec);
    hpack_enc_dtbl_init_settings(&w->enc, w->peer_settings.header_table_size);
    hpack_dec_dtbl_init_settings(
        &w->dec, http2_get_settings(w).header_table_size
    );
    return w;
}

static void http2_conn_wipe(http2_conn_t *w)
{
    hpack_dec_dtbl_wipe(&w->dec);
    hpack_enc_dtbl_wipe(&w->enc);
    ob_wipe(&w->ob);
    sb_wipe(&w->ibuf);
    assert(dlist_is_empty(&w->stream_list));
    qm_wipe(qstream, &w->streams);
    assert(dlist_is_empty(&w->inactive_stream_list));
    assert(dlist_is_empty(&w->closed_stream_list));
    SSL_free(w->ssl);
    w->ssl = NULL;
    el_unregister(&w->ev);
}

DO_REFCNT(http2_conn_t, http2_conn)

static bool http2_conn_has_pending_streams(http2_conn_t *w)
{
    return w->queries_can_send > 0 || w->queries_can_recv > 0;
}

/* {{{ Low I/O Wrappers */

static void http2_conn_read(http2_conn_t *w, int fd)
{
    int rc;

    rc = w->ssl ? ssl_sb_read(&w->ibuf, w->ssl, 0) : sb_read(&w->ibuf, fd, 0);

    if (unlikely(rc <= 0)) {
        if (unlikely(rc < 0)) {
            if (!ERR_RW_RETRIABLE(errno)) {
                http2_conn_trace(w, 4, "read error: %s", strerror(errno));
                if (!w->sock_err) {
                    w->sock_err = true;
                    w->closing = true;
                    w->done = true;
                }
            } else {
                /* This may help us see how properly we use el_fd_set_mask. */
                http2_conn_trace(w, 4, "read temporary error: try again");
            }
        } else {
            http2_conn_trace(w, 4, "read eof");
            w->eof_read = true;
        }
        return;
    }

    http2_conn_trace(w, 4, "read %d bytes", rc);
}

static void http2_conn_write(http2_conn_t *w, int fd)
{
    int rc;
    int oldlen = w->ob.length;

    rc = w->ssl ? ob_write_with(&w->ob, fd, ssl_writev, w->ssl)
                : ob_write(&w->ob, fd);

    if (unlikely(rc < 0)) {
        if (!ERR_RW_RETRIABLE(errno)) {
            http2_conn_trace(w, 4, "write error: %s", strerror(errno));
            if (!w->sock_err) {
                w->sock_err = true;
                w->closing = true;
                w->done = true;
            }
        } else {
            http2_conn_trace(w, 4, "wrote 0 try again");
        }
        return;
    }
    http2_conn_trace(w, 4, "wrote %d bytes", oldlen - w->ob.length);
}

/* }}} */
/* {{{ Close Conditions */

static void
http2_stream_on_reset(http2_conn_t *w, http2_stream_t *stream, bool remote);

static void http2_stream_close_httpd(http2_conn_t *w, http2_stream_t *stream);

/** Internally closes streams with ids greater than the respective limits.
 *
 * Note: Affects only query ids greater than \p query_max and push ids greater
 * \p push_max. Passing -1 means no effect so keep all the streams of the
 * class (query or push) while passing 0 means close the whole class. */
static void http2_conn_close_streams_internal(
    http2_conn_t *w, int query_max, int push_max
)
{
    dlist_for_each_entry(http2_stream_t, stream, &w->stream_list, link) {
        bool is_query = stream->id % 2; /* query or push */

        if (is_query && (query_max < 0 || (int)stream->id <= query_max)) {
            continue;
        }
        if (!is_query && (push_max < 0 || (int)stream->id <= push_max)) {
            continue;
        }

        http2_stream_on_reset(w, stream, false);
        http2_stream_delete(&stream);
    }
}

static void http2_conn_on_close(http2_conn_t *w);

static void http2_conn_close(http2_conn_t **w)
{
    http2_conn_close_streams_internal(*w, 0, 0);
    http2_conn_on_close(*w);
    http2_conn_release(w);
}

static void http2_conn_on_connect_error(http2_conn_t *w, int errnum);

static int http2_conn_close_connect_timeout(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "socket connect: timeout");
    http2_conn_on_connect_error(*w, ETIMEDOUT);
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_connect_error(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "socket connect: error");
    http2_conn_on_connect_error(*w, errno);
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_tls_handshake_error(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "tls handshake: error");
    http2_conn_on_connect_error(*w, errno);
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_tls_no_peer_certificate_error(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "tls: no peer certificate error");
    http2_conn_on_connect_error(*w, ECONNREFUSED);
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_error_pack_preface(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "packing connection preface: error");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_preface_wait_timeout(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "wait for connection preface: timeout");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_preface_wait_socket_error(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "wait for connection preface: socket error");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_invalid_preface(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "wait for connection preface: invalid preface");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_abort_recv(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "connection error: abortive GOAWAY received");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_abort_sent(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "connection error: abortive GOAWAY sent");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_terminated(http2_conn_t **w)
{
    const char *sent = (**w).goaway_in_flight ? "sent" : "not sent";
    const char *recv = (**w).goaway_recv ? "received" : "not received";

    http2_conn_trace(
        *w, 2, "connection terminated: GOAWAY %s GOAWAY %s", sent, recv
    );
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_sock_error(http2_conn_t **w)
{
    http2_conn_trace(*w, 2, "connection error: socket error: ");
    http2_conn_close(w);
    return 0;
}

static int http2_conn_close_done(http2_conn_t **wp)
{
    http2_conn_t *w = *wp;

    if (w->sock_err) {
        return http2_conn_close_sock_error(wp);
    }
    if (w->abort_recv) {
        return http2_conn_close_abort_recv(wp);
    }
    if (w->abort_in_flight) {
        return http2_conn_close_abort_sent(wp);
    }

    return http2_conn_close_terminated(wp);
}

/* }}} */
/* {{{ Connection States */

/*
 * ┌──────────────────────────┬──────────────────────────────────────────┐
 * │ HTTP/2 CONNECTION STATES |                                          │
 * ├──────────────────────────┘                                          │
 * │                                                                     │
 * │                  │                                                  │
 * │        ┌─────────▼──────────┐   E0: PREFACE_RECV                    │
 * │        │    PREFACE_WAIT    │                                       │
 * │        └─────────┬──────────┘                                       │
 * │                  │ E0                                               │
 * │                  │              E1: GOAWAY_RECV                     │
 * │        ┌─────────▼──────────┐       GOAWAY_IN_FLIGHT                │
 * │        │       ACTIVE       │       ABORT_IN_FLIGHT                 │
 * │        └─────────┬──────────┘                                       │
 * │                  │ E1                                               │
 * │                  │                                                  │
 * │     ┌─────────┬──┼─────────────┐                                    │
 * │     │ CLOSING │  │             │                                    │
 * │     ├─────────┘  ▼             │ E2: NO_PENDING_STREAMS             │
 * │     │            O             │                                    │
 * │     │            │             │                                    │
 * │     │            │ E2          │                                    │
 * │     │            │             │                                    │
 * │     │     ┌──────▼────────┐    │                                    │
 * │     │     │ FIN_TIME_WAIT │    │ E3: TIMEOUT                        │
 * │     │     └──────┬────────┘    │     EOF_READ                       │
 * │     │            │ E3          │                                    │
 * │     │            │             │                                    │
 * │     │  E*    ┌───▼────┐        │                                    │
 * │  ───┼───────►│  DONE  │        │ E*: ABORT_RECV                     │
 * │     │        └────────┘        │     EOF_READ(unclean)              │
 * │     └──────────────────────────┘     SOCK_ERR                       │
 * │                                                                     │
 * └─────────────────────────────────────────────────────────────────────┘
 *
 */

static void
http2_conn_process_state_change_socket_connected(http2_conn_t *w, int fd)
{
    assert(!w->connected);
    w->connected = true;

    if (w->ssl) {
        SSL_set_fd(w->ssl, fd);
        if (w->is_client) {
            SSL_set_connect_state(w->ssl);
        } else {
            SSL_set_accept_state(w->ssl);
        }
    }

    el_fd_watch_activity(w->ev, POLLINOUT, w->idle_timeout);
    http2_conn_trace(w, 3, "socket connected");
}

static void http2_conn_process_state_change_preface_received(http2_conn_t *w)
{
    assert(!w->preface_recv);
    w->preface_recv = true;

    http2_conn_trace(w, 3, "peer connection preface received");
}

static void http2_conn_process_state_change_preface_sent(http2_conn_t *w)
{
    http2_conn_trace(w, 3, "connection preface sent");
}

static void http2_conn_process_state_change_settings_sent(http2_conn_t *w)
{
    http2_conn_trace(w, 3, "connection setting sent");
    /* FIXME: add timer to receive the acknowledgement. */
}

static void http2_conn_process_state_change_goaway_recv(
    http2_conn_t *w, uint32_t last_stream_id
)
{
    assert(!w->goaway_recv);
    w->goaway_recv = true;
    w->closing = true;

    if (w->is_client) {
        http2_conn_close_streams_internal(w, last_stream_id, -1);
    } else {
        http2_conn_close_streams_internal(w, -1, last_stream_id);
    }
    http2_conn_trace(w, 3, "closing: goaway recv");
}

static void http2_conn_process_state_change_will_close_recv(http2_conn_t *w)
{
    w->will_close_recv = true;
    http2_conn_trace(w, 3, "'will-close' goaway recv");
}

static void http2_conn_process_state_change_abort_recv(http2_conn_t *w)
{
    assert(!w->abort_recv);
    w->abort_recv = true;
    w->closing = true;
    w->done = true;
    http2_conn_close_streams_internal(w, 0, 0);
    http2_conn_trace(w, 3, "closing: abort recv");
}

static void http2_conn_process_state_change_goaway_in_flight(http2_conn_t *w)
{
    assert(!w->goaway_in_flight);
    w->goaway_in_flight = true;
    w->closing = true;
    http2_conn_trace(w, 3, "closing: goaway sent");
}

static void http2_conn_process_state_change_abort_in_flight(http2_conn_t *w)
{
    assert(!w->abort_in_flight);
    w->abort_in_flight = true;
    w->closing = true;
    http2_conn_trace(w, 3, "closing: abort sent");
    /* XXX: we delay the closing of streams until the end of the parse loop
     * since we may be in the process of handling a stream input that led to
     * this abort. */
}

static void http2_conn_process_state_change_fin_time_wait(http2_conn_t *w)
{
    assert(w->closing);
    assert(!w->fin_time_wait);
    w->fin_time_wait = true;
    http2_conn_trace(w, 3, "fin_time_wait: enter");
}

static void
http2_conn_process_state_change_fin_time_wait_idle_timeout(http2_conn_t *w)
{
    assert(w->fin_time_wait && w->closing);
    assert(!w->done);
    w->done = true;
    http2_conn_trace(w, 3, "fin_time_wait: timeout (done)");
}

static void
http2_conn_process_state_change_fin_time_wait_eof_read(http2_conn_t *w)
{
    assert(w->fin_time_wait && w->closing);
    assert(!w->done);
    w->done = true;
    http2_conn_trace(w, 3, "fin_time_wait: eof read (done)");
}

static void http2_conn_process_state_change_unexpected_eof(http2_conn_t *w)
{
    assert(!w->done);
    w->closing = true;
    w->done = true;
    http2_conn_close_streams_internal(w, 0, 0);

    http2_conn_trace(w, 3, "fin_time_wait: eof read (done)");

    if (unlikely(w->ibuf.len || w->cont_chunk)) {
        /* parsing leftover or expecting CONTINUATION(s). */
        http2_conn_trace(w, 4, "read eof: input-buffer/parsing leftover");
    }
}

/* }}} */

/** Return the maximum id of the (non-idle) server stream or 0 if none. */
static uint32_t http2_conn_max_server_stream_id(const http2_conn_t *w)
{
    /* Server streams have even ids: 2, 4, 6, and so on. Server streams with
     * ids superior than this http2_conn_max_server_stream_id are idle,
     * otherwise, they are non idle (either active or closed). So, the next
     * available idle server stream is (http2_conn_max_server_stream_id + 2).
     * Note, that initiating a stream above this value, i.e., skipping some
     * ids is possible and implies closing the streams with the skipped ids.
     * So, this threshold is tracked using the number of streams (non-idle)
     * so far. So, 0 server stream => 0 max server stream id (the next idle
     * stream is 2), 1 server stream => 2 max server stream id (the next idle
     * stream is 4), and so on.
     */
    return 2 * w->server_streams;
}

/** Return the maximum id of the (non-idle) client stream or 0 if none. */
static uint32_t http2_conn_max_client_stream_id(const http2_conn_t *w)
{
    /* Client streams have odd ids: 1, 3, 5, and so on. Client streams with
     * ids superior than this http2_conn_max_client_stream_id are idle,
     * otherwise, they are non idle (either active or closed). So, the next
     * available idle client stream is (http2_conn_max_client_stream_id + 2)
     * except for client_streams = 0 where the next idle stream is 1. Note,
     * that initiating a stream above this value, i.e., skipping some ids is
     * possible and implies closing the streams with the skipped ids. So, this
     * threshold is tracked using the number of streams (non-idle) so far.
     * So, 0 client stream => max client stream id = 0 (the next idle stream
     * is 1), 1 client stream => max client stream id = 1 (the next idle
     * stream is 3), 2 client streams => max client stream id = 3 (the next
     * idle stream is 5) and so on.
     */
    return 2 * w->client_streams - !!w->client_streams;
}

/** Return the maximum id of the (non-idle) peer stream or 0 if none. */
static uint32_t http2_conn_max_peer_stream_id(const http2_conn_t *w)
{
    return w->is_client ? http2_conn_max_server_stream_id(w)
                        : http2_conn_max_client_stream_id(w);
}

/* }}}*/
/* {{{ Send Buffer Framing */

typedef struct http2_frame_hdr_t {
    be32_t len : 24;
    uint8_t type;
    uint8_t flags;
    be32_t stream_id;
} __attribute__((packed)) http2_frame_hdr_t;

static void http2_conn_send_common_hdr(
    http2_conn_t *w, unsigned len, uint8_t type, uint8_t flags,
    uint32_t stream_id
)
{
    http2_frame_hdr_t hdr;

    STATIC_ASSERT(sizeof(hdr) == HTTP2_LEN_FRAME_HDR);
    STATIC_ASSERT(HTTP2_LEN_MAX_FRAME_SIZE < (1 << 24));
    assert(len <= HTTP2_LEN_MAX_FRAME_SIZE);
    put_unaligned_be24(&hdr, len); /* XXX: hdr.len is a bit field */
    hdr.type = type;
    hdr.flags = flags;
    hdr.stream_id = cpu_to_be32(stream_id);
    ob_add(&w->ob, &hdr, sizeof(hdr));
}

static void http2_conn_send_preface(http2_conn_t *w)
{
    if (w->is_client) {
        OB_WRAP(sb_add_lstr, &w->ob, http2_client_preamble_g);
    }
    http2_conn_process_state_change_preface_sent(w);
}

typedef struct {
    uint16_t id;
    uint32_t val;
} setting_item_t;

qvector_t(qsettings, setting_item_t);

static void http2_conn_send_init_settings(http2_conn_t *w)
{
    t_scope;
    http2_settings_t defaults;
    http2_settings_t init_settings;
    qv_t(qsettings) items;

#define STNG_ITEM(id_, val_)                                                 \
    (setting_item_t){.id = HTTP2_ID_##id_, .val = init_settings.val_}

#define STNG_ITEM_OPT(id_, val_)                                             \
    (setting_item_t){.id = HTTP2_ID_##id_, .val = OPT_VAL(init_settings.val_)}

    t_qv_init(&items, HTTP2_LEN_MAX_SETTINGS_ITEMS);
    defaults = http2_default_settings_g;
    init_settings = w->settings;
    if (init_settings.header_table_size != defaults.header_table_size) {
        qv_append(&items, STNG_ITEM(HEADER_TABLE_SIZE, header_table_size));
    }
    if (w->is_client && init_settings.enable_push != defaults.enable_push) {
        qv_append(&items, STNG_ITEM(ENABLE_PUSH, enable_push));
    }
    if (OPT_ISSET(init_settings.max_concurrent_streams) &&
        !OPT_EQUAL(
            init_settings.max_concurrent_streams,
            defaults.max_concurrent_streams
        ))
    {
        qv_append(
            &items,
            STNG_ITEM_OPT(MAX_CONCURRENT_STREAMS, max_concurrent_streams)
        );
    }
    if (init_settings.initial_window_size != defaults.initial_window_size) {
        qv_append(
            &items, STNG_ITEM(INITIAL_WINDOW_SIZE, initial_window_size)
        );
    }
    if (init_settings.max_frame_size != defaults.max_frame_size) {
        qv_append(&items, STNG_ITEM(MAX_FRAME_SIZE, max_frame_size));
    }
    if (OPT_ISSET(init_settings.max_header_list_size) &&
        !OPT_EQUAL(
            init_settings.max_header_list_size, defaults.max_header_list_size
        ))
    {
        qv_append(
            &items, STNG_ITEM_OPT(MAX_HEADER_LIST_SIZE, max_header_list_size)
        );
    }
    assert(items.len <= HTTP2_LEN_MAX_SETTINGS_ITEMS);
    http2_conn_send_common_hdr(
        w, HTTP2_LEN_SETTINGS_ITEM * items.len, HTTP2_TYPE_SETTINGS,
        HTTP2_FLAG_NONE, HTTP2_ID_NO_STREAM
    );
    tab_for_each_ptr(item, &items) {
        OB_WRAP(sb_add_be16, &w->ob, item->id);
        OB_WRAP(sb_add_be32, &w->ob, item->val);
    }

    http2_conn_process_state_change_settings_sent(w);

#undef STNG_ITEM_OPT
#undef STNG_ITEM
}

typedef struct http2_min_goaway_payload_t {
    be32_t last_stream_id;
    be32_t error_code;
} http2_min_goaway_payload_t;

static void http2_conn_send_goaway(
    http2_conn_t *w, uint32_t last_stream_id, uint32_t error_code,
    lstr_t debug
)
{
    http2_min_goaway_payload_t payload;
    int len = sizeof(payload) + debug.len;

    STATIC_ASSERT(sizeof(payload) == HTTP2_LEN_GOAWAY_PAYLOAD_MIN);
    assert(last_stream_id <= HTTP2_ID_MAX_STREAM);
    payload.last_stream_id = cpu_to_be32(last_stream_id);
    payload.error_code = cpu_to_be32(error_code);
    http2_conn_send_common_hdr(
        w, len, HTTP2_TYPE_GOAWAY, HTTP2_FLAG_NONE, HTTP2_ID_NO_STREAM
    );
    ob_add(&w->ob, &payload, sizeof(payload));
    ob_add(&w->ob, debug.data, debug.len);
}

/** Send data block as 0 or more data frames. */
static void http2_conn_send_data_block(
    http2_conn_t *w, uint32_t stream_id, pstream_t blk, bool end_stream
)
{
    pstream_t chunk;
    uint8_t flags;
    unsigned len;

    if (ps_done(&blk) && !end_stream) {
        /* Empty DATA frames have no effect except those which end streams */
        return;
    }
    /* HTTP2_LEN_MAX_FRAME_SIZE_INIT is also the minimum possible value so
     * peer must always accept frames of this size. */
    do {
        len = MIN(ps_len(&blk), HTTP2_LEN_MAX_FRAME_SIZE_INIT);
        chunk = __ps_get_ps(&blk, len);
        flags = ps_done(&blk) && end_stream ? HTTP2_FLAG_END_STREAM : 0;
        http2_conn_send_common_hdr(w, len, HTTP2_TYPE_DATA, flags, stream_id);
        OB_WRAP(sb_add_ps, &w->ob, chunk);
    } while (!ps_done(&blk));
}

/** Send header block as 1 header frame plus 0 or more continuation frames. */
static void http2_conn_send_headers_block(
    http2_conn_t *w, uint32_t stream_id, pstream_t blk, bool end_stream
)
{
    pstream_t chunk;
    uint8_t type;
    uint8_t flags;
    unsigned len;

    assert(!ps_done(&blk));
    /* HTTP2_LEN_MAX_FRAME_SIZE_INIT is also the minimum possible value so
     * peer must always accept frames of this size. */
    type = HTTP2_TYPE_HEADERS;
    flags = end_stream ? HTTP2_FLAG_END_STREAM : HTTP2_FLAG_NONE;
    do {
        len = MIN(ps_len(&blk), HTTP2_LEN_MAX_FRAME_SIZE_INIT);
        chunk = __ps_get_ps(&blk, len);
        flags |= ps_done(&blk) ? HTTP2_FLAG_END_HEADERS : 0;
        http2_conn_send_common_hdr(w, len, type, flags, stream_id);
        OB_WRAP(sb_add_ps, &w->ob, chunk);
        type = HTTP2_TYPE_CONTINUATION;
        flags = HTTP2_FLAG_NONE;
    } while (!ps_done(&blk));
}

static void http2_conn_send_rst_stream(
    http2_conn_t *w, uint32_t stream_id, uint32_t error_code
)
{
    assert(stream_id);
    http2_conn_send_common_hdr(
        w, HTTP2_LEN_RST_STREAM_PAYLOAD, HTTP2_TYPE_RST_STREAM,
        HTTP2_FLAG_NONE, stream_id
    );
    OB_WRAP(sb_add_be32, &w->ob, error_code);
}

static void http2_conn_send_window_update(
    http2_conn_t *w, uint32_t stream_id, uint32_t incr
)
{
    assert(incr > 0 && incr <= 0x7fffffff);
    http2_conn_send_common_hdr(
        w, HTTP2_LEN_WINDOW_UPDATE_PAYLOAD, HTTP2_TYPE_WINDOW_UPDATE,
        HTTP2_FLAG_NONE, stream_id
    );
    OB_WRAP(sb_add_be32, &w->ob, incr);
}

static void http2_conn_send_shutdown(http2_conn_t *w, lstr_t debug)
{
    uint32_t stream_id = http2_conn_max_peer_stream_id(w);

    http2_conn_send_goaway(w, stream_id, HTTP2_CODE_NO_ERROR, debug);
    http2_conn_process_state_change_goaway_in_flight(w);
}

static int
http2_conn_send_error(http2_conn_t *w, uint32_t error_code, lstr_t debug)
{
    uint32_t stream_id = http2_conn_max_peer_stream_id(w);

    assert(error_code != HTTP2_CODE_NO_ERROR);
    http2_conn_send_goaway(w, stream_id, error_code, debug);
    http2_conn_process_state_change_abort_in_flight(w);

    return -1;
}

/* }}} */
/* {{{ Stream Management */

static http2_stream_t *http2_stream_init(http2_stream_t *stream)
{
    p_clear(stream, 1);
    dlist_init(&stream->link);
    dlist_init(&stream->class_link);
    return stream;
}

/** True once a stream is fully closed per RFC 9113 §5.1: reset on either
 * side, or end-of-stream seen both ways. */
static bool http2_stream_is_closed(const http2_stream_t *stream)
{
    unsigned ev = stream->events;
    bool reset = ev & (HTTP2_STREAM_EV_RST_SENT | HTTP2_STREAM_EV_RST_RECV);
    bool eos =
        (ev & HTTP2_STREAM_EV_EOS_SENT) && (ev & HTTP2_STREAM_EV_EOS_RECV);

    return reset || eos;
}

static void http2_stream_wipe(http2_stream_t *stream)
{
    if (stream->conn) {
        qm_del_key(qstream, &stream->conn->streams, stream->id);
        /* Mirror the counter maintained by http2_stream_set_closed(): a
         * fully-closed (tracked) stream leaving the connection frees one
         * closed_stream_list slot. An untracked EV_CLOSED stub was never
         * counted and is excluded by this test. */
        if (http2_stream_is_closed(stream)) {
            stream->conn->closed_streams--;
        }
    }
    dlist_remove(&stream->link);
    dlist_remove(&stream->class_link);
}

static bool http2_stream_id_is_server(uint32_t stream_id)
{
    assert(stream_id);
    assert(stream_id <= (uint32_t)HTTP2_ID_MAX_STREAM);
    return stream_id % 2 == 0;
}

static bool http2_stream_id_is_client(uint32_t stream_id)
{
    return !http2_stream_id_is_server(stream_id);
}

static int
http2_conn_is_peer_stream_id(const http2_conn_t *w, uint32_t stream_id)
{
    if (w->is_client) {
        return http2_stream_id_is_server(stream_id);
    } else {
        return http2_stream_id_is_client(stream_id);
    }
    return 0;
}

/** Check if \p stream_id is a stream that can be initiated by the peer. */
static int
http2_conn_check_peer_stream_id(const http2_conn_t *w, uint32_t stream_id)
{
    THROW_ERR_UNLESS(http2_conn_is_peer_stream_id(w, stream_id));
    return 0;
}

/** Return true if the \p stream_id is a peer stream that is still in its idle
 * state. */
static bool
http2_conn_peer_stream_id_is_idle(const http2_conn_t *w, uint32_t stream_id)
{
    return stream_id > http2_conn_max_peer_stream_id(w);
}

/** Return the number of streams (of the same class) up to \p stream_id. */
static uint32_t http2_get_nb_streams_upto(uint32_t stream_id)
{
    assert(stream_id);
    assert(stream_id <= (uint32_t)HTTP2_ID_MAX_STREAM);

    return DIV_ROUND_UP(stream_id, 2);
}

/** Return the stream (info) with id = \p stream_id */
static http2_stream_t *http2_stream_get(http2_conn_t *w, uint32_t stream_id)
{
    http2_stream_t *stream;
    uint32_t nb_streams;

    assert(stream_id);
    stream = qm_get_def(qstream, &w->streams, stream_id, NULL);
    if (stream) {
        return stream;
    }
    stream = http2_stream_new();
    stream->conn = w;
    stream->id = stream_id;
    dlist_add_tail(&w->stream_list, &stream->link);
    dlist_add_tail(&w->inactive_stream_list, &stream->class_link);
    qm_add(qstream, &w->streams, stream->id, stream);
    nb_streams = http2_stream_id_is_client(stream_id) ? w->client_streams
                                                      : w->server_streams;
    if (http2_get_nb_streams_upto(stream_id) > nb_streams) {
        /* stream is idle */
    } else {
        /* stream is closed<UNTRACKED> */
        stream->events = HTTP2_STREAM_EV_CLOSED;
    }
    return stream;
}

/** Get the next idle (available) stream id. */
static uint32_t http2_stream_get_idle(http2_conn_t *w)
{
    uint32_t stream_id;

    /* XXX: only relevant on the client side since we don't support creating
     * server (pushed) streams (yet!). */
    assert(w->is_client);
    stream_id = 2 * (uint32_t)w->client_streams + 1;
    assert(stream_id <= (uint32_t)HTTP2_ID_MAX_STREAM);
    return stream_id;
}

/** Move a just-closed stream onto the reapable closed list and release its
 * slot against our advertised max_concurrent_streams.
 *
 * Only called on the first closing event: http2_stream_handle_events() skips
 * the later ones (e.g. a peer RST_STREAM after ours). */
static void http2_stream_set_closed(http2_conn_t *w, http2_stream_t *stream)
{
    dlist_move_tail(&w->closed_stream_list, &stream->class_link);
    w->peer_streams_open -= http2_conn_is_peer_stream_id(w, stream->id);
    w->closed_streams++;
    /* Keep the closed-stream memory bounded by the advertised
     * SETTINGS_MAX_CONCURRENT_STREAMS: the list keeps recently-closed streams
     * so late, still-in-flight peer frames are recognized rather than
     * mistaken for a long-forgotten id, but without a bound it would grow for
     * the whole lifetime of a keep-alive connection. Evict the oldest (FIFO)
     * beyond the cap. A listed stream is always detached from its upstream
     * context (every close path detaches), so freeing the oldest is never a
     * use-after-free. */
    {
        uint32_t cap = OPT_ISSET(w->settings.max_concurrent_streams)
                           ? OPT_VAL(w->settings.max_concurrent_streams)
                           : HTTP2_LEN_MAX_CONCURRENT_STREAMS;

        while (w->closed_streams > cap) {
            http2_stream_t *oldest = dlist_first_entry(
                &w->closed_stream_list, http2_stream_t, class_link
            );

            http2_stream_delete(&oldest);
        }
    }
}

/** Handle Stream States according RFC9113 §5.1.
 *
 * Note :\p events are the new events received or transmitted in *one* HTTP/2
 * frame.
 */
static void http2_stream_handle_events(
    http2_conn_t *w, http2_stream_t *stream, unsigned events
)
{
    unsigned flags = stream->events;

    assert(events);
    assert(!(flags & HTTP2_STREAM_EV_CLOSED));
    assert(!(flags & events));
    if (!flags) {
        /* Idle stream */
        uint32_t nb_streams;
        uint32_t new_nb_streams;

        w->queries_can_send++;
        w->queries_can_recv++;

        nb_streams = http2_stream_id_is_client(stream->id)
                         ? w->client_streams
                         : w->server_streams;
        new_nb_streams = http2_get_nb_streams_upto(stream->id);
        assert(new_nb_streams > nb_streams);
        if (events == HTTP2_STREAM_EV_1ST_HDRS) {
            http2_stream_trace(w, stream, 2, "opened");
        } else if (events == (HTTP2_STREAM_EV_1ST_HDRS_EOS_RECV)) {
            w->queries_can_recv--;
            http2_stream_trace(w, stream, 2, "half closed (remote)");
        } else if (events == (HTTP2_STREAM_EV_1ST_HDRS_EOS_SENT)) {
            w->queries_can_send--;
            http2_stream_trace(w, stream, 2, "half closed (local)");
        } else if (events == HTTP2_STREAM_EV_PSH_RECV) {
            assert(w->is_client && !stream->id);
            http2_stream_trace(w, stream, 2, "reserved (remote)");
        } else {
            assert(0 && "invalid events on idle stream");
        }
        /* RFC7541(RFC9113) § 5.1.1. Stream Identifiers */
        if (http2_stream_id_is_client(stream->id)) {
            w->client_streams = new_nb_streams;
        } else {
            w->server_streams = new_nb_streams;
        }
        w->peer_streams_open += http2_conn_is_peer_stream_id(w, stream->id);
        dlist_remove(&stream->class_link) /* from w->inactive_stream_list */;
        stream->events = events;
        stream->recv_window = http2_get_settings(w).initial_window_size;
        stream->send_window = w->peer_settings.initial_window_size;
        return;
    }
    if (events == HTTP2_STREAM_EV_1ST_HDRS) {
        assert(flags == HTTP2_STREAM_EV_PSH_RECV);
        stream->events |= (events | HTTP2_STREAM_EV_EOS_SENT);
        http2_stream_trace(w, stream, 2, "half closed (local) [pushed]");
        return;
    }
    if (http2_stream_is_closed(stream)) {
        /* Peer frame sent before it got our closing frame (RFC 9113 §5.1):
         * the counters were already settled when the stream closed. */
        http2_stream_trace(
            w, stream, 2, "late event %#x on closed stream", events
        );
        stream->events = flags | events;
        return;
    }
    if (events == HTTP2_STREAM_EV_EOS_RECV) {
        w->queries_can_recv--;
        if (flags & HTTP2_STREAM_EV_EOS_SENT) {
            http2_stream_trace(w, stream, 2, "stream closed [eos recv]");
            w->completed_streams++;
            http2_stream_set_closed(w, stream);
        } else {
            http2_stream_trace(w, stream, 2, "stream half closed (remote)");
        }
    } else if (events == HTTP2_STREAM_EV_EOS_SENT) {
        w->queries_can_send--;
        if (flags & HTTP2_STREAM_EV_EOS_RECV) {
            http2_stream_trace(w, stream, 2, "stream closed [eos sent]");
            w->completed_streams++;
            http2_stream_set_closed(w, stream);
        } else {
            http2_stream_trace(w, stream, 2, "stream half closed (local)");
        }
    } else if (events == HTTP2_STREAM_EV_RST_RECV) {
        w->queries_can_recv -= !(flags & HTTP2_STREAM_EV_EOS_RECV);
        w->queries_can_send -= !(flags & HTTP2_STREAM_EV_EOS_SENT);
        http2_stream_trace(w, stream, 2, "stream closed [reset recv]");
        http2_stream_set_closed(w, stream);
    } else if (events == HTTP2_STREAM_EV_RST_SENT) {
        w->queries_can_recv -= !(flags & HTTP2_STREAM_EV_EOS_RECV);
        w->queries_can_send -= !(flags & HTTP2_STREAM_EV_EOS_SENT);
        http2_stream_trace(w, stream, 2, "stream closed [reset sent]");
        http2_stream_set_closed(w, stream);
    } else {
        assert(0 && "unexpected stream state transition");
    }
    stream->events = flags | events;
}

/* }}}*/
/* {{{ Headers Packing/Unpacking (HPACK) */

#define PS_NODATA ps_init(NULL, 0)

static struct {
    lstr_t key;
    unsigned flag_seen;
    int offset;
} http2_pseudo_hdr_descs_g[] = {

#define PSEUDO_HDR(key_tok, key_)                                            \
    {                                                                        \
        .key = LSTR_IMMED(":" #key_),                                        \
        .flag_seen = HTTP2_HDR_FLAG_HAS_##key_tok,                           \
        .offset = offsetof(http2_header_info_t, key_),                       \
    }

    PSEUDO_HDR(METHOD, method), PSEUDO_HDR(SCHEME, scheme),
    PSEUDO_HDR(PATH, path),     PSEUDO_HDR(AUTHORITY, authority),
    PSEUDO_HDR(STATUS, status),

#undef PSEUDO_HDR
};

/** Decode a header block.
 *
 * \param res: decoded headers info.
 * \return 0 if decoding succeed, -1 otherwise.
 *
 */
static int t_http2_conn_decode_header_block(
    http2_conn_t *w, pstream_t in, http2_header_info_t *res, sb_t *buf
)
{
    hpack_dec_dtbl_t *dec = &w->dec;
    http2_header_info_t info = {0};

    while (RETHROW(hpack_decoder_read_dts_update(dec, &in))) {
        /* read dynamic table size updates. */
    }
    while (!ps_done(&in)) {
        hpack_xhdr_t xhdr;
        int len;
        int keylen;
        byte *out;
        lstr_t key;
        lstr_t val;

        RETHROW(hpack_decoder_extract_hdr(dec, &in, &xhdr, &len));
        out = (byte *)sb_grow(buf, len);
        /* XXX: Decoded header is unpacked into the following format:
         * <DECODED_KEY> + ": " + <DECODED_VALUE> + "\r\n".
         */
        len = RETHROW(hpack_decoder_write_hdr(dec, &xhdr, out, &keylen));
        key = LSTR_DATA_V(out, keylen);
        val = LSTR_DATA_V(out + keylen + 2, len - keylen - 4);
        http2_conn_trace(
            w, 2, "%*pM: %*pM", LSTR_FMT_ARG(key), LSTR_FMT_ARG(val)
        );
        THROW_ERR_IF(keylen < 1);
        if (unlikely(key.s[0] == ':')) {
            lstr_t *matched_phdr = NULL;

            if (info.flags & HTTP2_HDR_FLAG_HAS_REGULAR_HEADERS) {
                info.flags |= HTTP2_HDR_FLAG_HAS_EXTRA_PSEUDO_HDR;
            }
            carray_for_each_entry(phdr, http2_pseudo_hdr_descs_g) {
                if (lstr_equal(key, phdr.key)) {
                    if (!(phdr.flag_seen & info.flags)) {
                        matched_phdr =
                            (lstr_t *)((byte *)(&info) + phdr.offset);

                        info.flags |= phdr.flag_seen;
                        *matched_phdr = t_lstr_dup(val);
                        break;
                    } else {
                        info.flags |= HTTP2_HDR_FLAG_HAS_EXTRA_PSEUDO_HDR;
                    }
                }
            }
            if (!matched_phdr) {
                /* unknown pseudo-hdr */
                info.flags |= HTTP2_HDR_FLAG_HAS_EXTRA_PSEUDO_HDR;
            }
        } else {
            info.flags |= HTTP2_HDR_FLAG_HAS_REGULAR_HEADERS;
            if (lstr_ascii_iequal(key, LSTR_IMMED_V("content-length"))) {
                info.flags |= HTTP2_HDR_FLAG_HAS_CONTENT_LENGTH;
                info.content_length = val;
            } else if (lstr_ascii_iequal(key, LSTR_IMMED_V("host"))) {
                info.flags |= HTTP2_HDR_FLAG_HAS_HOST;
                info.host = val;
            }
            buf->len += len;
            if (unlikely(buf->len > HTTP2_LEN_MAX_HDR_LIST_SIZE)) {
                /* Decoded header list too large (decompression bomb): abort
                 * the decode. The caller maps a decode failure to a
                 * connection error. */
                return -1;
            }
        }
    }
    sb_set_trailing0(buf);
    /* Basic validation according to RFC9113 §8.3. */
    *res = info;
    return 0;
}

static void http2_headerlines_get_next_hdr(
    pstream_t *headerlines, lstr_t *key, lstr_t *val
)
{
    pstream_t line = PS_NODATA;
    pstream_t ps = PS_NODATA;
    int rc;

    assert(!ps_done(headerlines));
    rc = ps_get_ps_upto_str_and_skip(headerlines, "\r\n", &line);
    assert(rc >= 0 && !ps_done(&line));
    rc = ps_get_ps_chr_and_skip(&line, ':', &ps);
    assert(rc >= 0);
    ps_trim(&ps);
    assert(!ps_done(&ps));
    *key = LSTR_PS_V(&ps);
    ps_trim(&line);
    assert(!ps_done(&line));
    *val = LSTR_PS_V(&line);
}

static void
http2_conn_pack_dts_update(hpack_enc_dtbl_t *enc, uint32_t size, sb_t *out_)
{
    byte *out = (byte *)sb_grow(out_, HPACK_BUFLEN_INT);
    int len = hpack_encoder_write_dts_update(enc, size, out);

    __sb_fixlen(out_, out_->len + len);
}

static void http2_conn_pack_single_hdr(
    http2_conn_t *w, lstr_t key, lstr_t val, sb_t *out_
)
{
    hpack_enc_dtbl_t *enc = &w->enc;
    int len;
    int buflen;
    byte *out;

    /* RFC 7541 4.2: a block is packed in one go, so the first header packed
     * after a table size reduction starts the block; signal the smallest
     * size, then the final one (never above our previous size). */
    if (OPT_ISSET(w->enc_dts_update)) {
        uint32_t min_size = OPT_VAL(w->enc_dts_update);
        uint32_t final_size = MIN(enc->tbl_size_max, enc->tbl_size_limit);

        http2_conn_pack_dts_update(enc, min_size, out_);
        if (final_size != min_size) {
            http2_conn_pack_dts_update(enc, final_size, out_);
        }
        OPT_CLR(w->enc_dts_update);
    }

    buflen = hpack_buflen_to_write_hdr(key, val, 0);
    out = (byte *)sb_grow(out_, buflen);
    len =
        hpack_encoder_write_hdr(enc, key, val, 0, 0, HPACK_FLG_LWR_KEY, out);
    assert(len > 0);
    assert(len <= buflen);
    __sb_fixlen(out_, out_->len + len);
}

/* }}} */
/* {{{ Streaming API */

/* Send an RST_STREAM for the stream, move it to the closed state, and abort
 * the upstream (http1.x) query (if any), detaching its context. A stream we
 * reset must not keep an orphaned query running, and a stream put on the
 * closed list must already be detached so it can be reaped; the detach is
 * idempotent (a no-op once the stream is already detached).
 *
 * On a stream already closed, e.g. by the END_STREAM being dispatched,
 * RFC 9113 §5.1 forbids the RST_STREAM: only detach. */
#define http2_stream_error(w, stream, error_code, fmt, ...)                  \
    do {                                                                     \
        http2_conn_t *__w = (w);                                             \
        http2_stream_t *__s = (stream);                                      \
                                                                             \
        if (http2_stream_is_closed(__s)) {                                   \
            http2_stream_trace(                                              \
                __w, __s, 2, "ignored (stream closed): " fmt, ##__VA_ARGS__  \
            );                                                               \
        } else {                                                             \
            http2_stream_trace(                                              \
                __w, __s, 2, "stream error: " fmt, ##__VA_ARGS__             \
            );                                                               \
            http2_conn_send_rst_stream(                                      \
                __w, __s->id, HTTP2_CODE_##error_code                        \
            );                                                               \
            http2_stream_handle_events(__w, __s, HTTP2_STREAM_EV_RST_SENT);  \
        }                                                                    \
        http2_stream_on_reset(__w, __s, /* remote */ false);                 \
    } while (0)

#define http2_stream_send_reset(w, stream, fmt, ...)                         \
    http2_stream_error((w), (stream), PROTOCOL_ERROR, "" fmt, ##__VA_ARGS__)

#define http2_stream_send_reset_cancel(w, stream, fmt, ...)                  \
    http2_stream_error((w), (stream), CANCEL, "" fmt, ##__VA_ARGS__)

static void http2_stream_on_accept(http2_conn_t *w, http2_stream_t *stream);

static void http2_stream_on_headers_client(
    http2_conn_t *w, http2_stream_t *stream, http2_header_info_t *info,
    pstream_t headerlines, bool eos
);
static void http2_stream_on_headers_server(
    http2_conn_t *w, http2_stream_t *stream, http2_header_info_t *info,
    pstream_t headerlines, bool eos
);

static void http2_stream_on_headers(
    http2_conn_t *w, http2_stream_t *stream, http2_header_info_t *info,
    pstream_t headerlines, bool eos
)
{
    if (!http2_stream_has_http1_ctx(stream)) {
        http2_stream_send_reset_cancel(w, stream, "stream cancelled");
        return;
    }
    if (w->is_client) {
        http2_stream_on_headers_client(w, stream, info, headerlines, eos);
    } else {
        http2_stream_on_headers_server(w, stream, info, headerlines, eos);
    }
}

static void http2_stream_on_data_client(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
);
static void http2_stream_on_data_server(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
);

static void http2_stream_on_data(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
)
{
    if (!http2_stream_has_http1_ctx(stream)) {
        http2_stream_send_reset_cancel(w, stream, "stream cancelled");
        return;
    }
    if (w->is_client) {
        http2_stream_on_data_client(w, stream, data, eos);
    } else {
        http2_stream_on_data_server(w, stream, data, eos);
    }
}

static void http2_stream_on_reset_client(
    http2_conn_t *w, http2_stream_t *stream, bool remote
);

static void http2_stream_on_reset_server(
    http2_conn_t *w, http2_stream_t *stream, bool remote
);

static void
http2_stream_on_reset(http2_conn_t *w, http2_stream_t *stream, bool remote)
{
    if (!http2_stream_has_http1_ctx(stream)) {
        return;
    }
    if (w->is_client) {
        http2_stream_on_reset_client(w, stream, remote);
    } else {
        http2_stream_on_reset_server(w, stream, remote);
    }
}

static void http2_conn_on_streams_can_write_client(http2_conn_t *w);
static void http2_conn_on_streams_can_write_server(http2_conn_t *w);

static void http2_conn_on_streams_can_write(http2_conn_t *w)
{
    if (w->is_client) {
        http2_conn_on_streams_can_write_client(w);
    } else {
        http2_conn_on_streams_can_write_server(w);
    }
}

static void http2_conn_on_close_client(http2_conn_t *w);
static void http2_conn_on_close_server(http2_conn_t *w);

static void http2_conn_on_close(http2_conn_t *w)
{
    if (w->is_client) {
        http2_conn_on_close_client(w);
    } else {
        http2_conn_on_close_server(w);
    }
}

static bool
http2_is_valid_response_hdr_to_send(lstr_t key_, lstr_t val, int *clen)
{
    pstream_t key = ps_initlstr(&key_);
    int rc;

    switch (http_wkhdr_from_ps(key)) {
    case HTTP_WKHDR_PRAGMA:
    case HTTP_WKHDR_CONNECTION:

        return false;
    case HTTP_WKHDR_CONTENT_LENGTH:
        rc = lstr_to_int(val, clen);
        assert(!rc);
        break;
    default:
        break;
    }
    return true;
}

static void http2_stream_send_response_headers(
    http2_conn_t *w, http2_stream_t *stream, lstr_t status,
    pstream_t headerlines, httpd_http2_ctx_t *httpd_ctx, int *clen
)
{
    t_scope;
    t_SB_1k(out);
    bool eos;
    int code = 0;

    *clen = -1;
    http2_conn_pack_single_hdr(w, LSTR_IMMED_V(":status"), status, &out);
    while (!ps_done(&headerlines)) {
        lstr_t key;
        lstr_t val;

        http2_headerlines_get_next_hdr(&headerlines, &key, &val);
        if (!http2_is_valid_response_hdr_to_send(key, val, clen)) {
            continue;
        }
        http2_conn_pack_single_hdr(w, key, val, &out);
    }
    lstr_to_int(status, &code);
    if (code == HTTP_CODE_NO_CONTENT || (code >= 100 && code < 199)) {
        /* rfc 7230: §3.3.2
         * A server MUST NOT send a Content-Length header field in any
         * response with a status code of 1xx (Informational) or 204 (No
         * Content).
         */
        *clen = 0;
    }
    eos = (*clen == 0);
    http2_conn_send_headers_block(w, stream->id, ps_initsb(&out), eos);
    if (eos) {
        http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_EOS_SENT);
    }
}

static bool
http2_is_valid_request_hdr_to_send(lstr_t key_, lstr_t val, int *clen)
{
    pstream_t key = ps_initlstr(&key_);
    int rc;

    switch (http_wkhdr_from_ps(key)) {
    case HTTP_WKHDR_CONNECTION:
    case HTTP_WKHDR_TRANSFER_ENCODING:

        return false;
    case HTTP_WKHDR_CONTENT_LENGTH:
        rc = lstr_to_int(val, clen);
        assert(!rc);
        break;
    default:
        break;
    }
    return true;
}

static void http2_stream_send_request_headers(
    http2_conn_t *w, http2_stream_t *stream, lstr_t method, lstr_t scheme,
    lstr_t path, lstr_t authority, pstream_t headerlines, int *clen
)
{
    SB_1k(out);
    unsigned events;
    bool eos;

    *clen = -1;
    http2_conn_pack_single_hdr(w, LSTR_IMMED_V(":method"), method, &out);
    http2_conn_pack_single_hdr(w, LSTR_IMMED_V(":scheme"), scheme, &out);
    http2_conn_pack_single_hdr(w, LSTR_IMMED_V(":path"), path, &out);
    if (authority.len) {
        http2_conn_pack_single_hdr(
            w, LSTR_IMMED_V(":authority"), authority, &out
        );
    }
    while (!ps_done(&headerlines)) {
        lstr_t key;
        lstr_t val;

        http2_headerlines_get_next_hdr(&headerlines, &key, &val);
        if (!http2_is_valid_request_hdr_to_send(key, val, clen)) {
            continue;
        }
        http2_conn_pack_single_hdr(w, key, val, &out);
    }
    eos = (*clen == 0);
    http2_conn_send_headers_block(w, stream->id, ps_initsb(&out), eos);
    events = HTTP2_STREAM_EV_1ST_HDRS | (eos ? HTTP2_STREAM_EV_EOS_SENT : 0);
    http2_stream_handle_events(w, stream, events);
}

static void http2_stream_send_data(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
)
{
    int len = ps_len(&data);

    assert(stream->send_window >= len);
    stream->send_window -= len;
    assert(w->send_window >= (int)len);
    w->send_window -= len;
    http2_conn_send_data_block(w, stream->id, data, eos);
    if (eos) {
        http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_EOS_SENT);
    }
}

/* }}} */
/* {{{ Stream-Related Frame Handling */

#define http2_stream_conn_error(w, stream, error_code, fmt, ...)             \
    ({                                                                       \
        http2_conn_t *__w = (w);                                             \
        http2_stream_t *__s = (stream);                                      \
                                                                             \
        http2_stream_trace(                                                  \
            __w, __s, 2, "connection error: " fmt, ##__VA_ARGS__             \
        );                                                                   \
        http2_stream_conn_error_(                                            \
            __w, __s, HTTP2_CODE_##error_code, fmt, ##__VA_ARGS__            \
        );                                                                   \
    })

__attribute__((format(printf, 4, 5))) static int http2_stream_conn_error_(
    http2_conn_t *w, const http2_stream_t *stream, uint32_t error_code,
    const char *fmt, ...
)
{
    t_scope;
    lstr_t debug;
    va_list ap;

    va_start(ap, fmt);
    debug = t_lstr_vfmt(fmt, ap);
    va_end(ap);
    return http2_conn_send_error(w, error_code, debug);
}

static void
http2_stream_maintain_recv_window(http2_conn_t *w, http2_stream_t *stream)
{
    int initial = http2_get_settings(w).initial_window_size;
    int incr = initial - stream->recv_window;

    if (stream->events &
        (HTTP2_STREAM_EV_MASK_PEER_CANT_WRITE | HTTP2_STREAM_EV_RST_SENT))
    {
        /* No more DATA to come, and RFC 9113 §5.1 forbids a WINDOW_UPDATE
         * on a closed stream. */
        return;
    }
    /* Replenish lazily, like the connection-level window: emit a
     * WINDOW_UPDATE only once the peer has consumed at least half of the
     * stream window, rather than topping it back up after every DATA
     * frame (which left no back-pressure). */
    if (incr < initial / 2) {
        return;
    }
    http2_conn_send_window_update(w, stream->id, incr);
    stream->recv_window += incr;
}

static int http2_stream_consume_recv_window(
    http2_conn_t *w, http2_stream_t *stream, unsigned delta
)
{
    assert(delta <= http2_get_settings(w).max_frame_size);

    /* rfc 9113 6.9.1: a peer that sends more than the advertised stream
     * flow-control window is a FLOW_CONTROL_ERROR. */
    if ((int)delta > stream->recv_window) {
        return http2_stream_conn_error(
            w, stream, FLOW_CONTROL_ERROR,
            "flow control: DATA (%u octets) "
            "exceeds the stream receive window "
            "(%d)",
            delta, stream->recv_window
        );
    }
    stream->recv_window -= delta;
    http2_stream_maintain_recv_window(w, stream);
    return 0;
}

static int http2_stream_check_can_recv(
    http2_conn_t *w, http2_stream_t *stream, bool is_headers
)
{
    unsigned flags = stream->events;
    const char *type = is_headers ? "HEADERS" : "DATA";

    if (flags & HTTP2_STREAM_EV_CLOSED) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "%s on closed stream", type
        );
    }
    if (flags & HTTP2_STREAM_EV_MASK_PEER_CANT_WRITE) {
        return http2_stream_conn_error(
            w, stream, STREAM_CLOSED, "%s on closed stream", type
        );
    }
    if (!flags) {
        if (!is_headers) {
            return http2_stream_conn_error(
                w, stream, PROTOCOL_ERROR, "DATA on idle stream"
            );
        } else if (w->is_client) {
            return http2_stream_conn_error(
                w, stream, PROTOCOL_ERROR,
                "HEADERS on idle stream (at client)"
            );
        }
    }
    return 0;
}

/* Server early-response: we answered before the request finished, so the
 * upstream httpd ctx was not detached at response time. Detach it once the
 * request completes -- a listed (closed) stream must already be detached. */
static void http2_stream_close_httpd_on_eos(
    http2_conn_t *w, http2_stream_t *stream, bool eos
)
{
    if (eos && !w->is_client && (stream->events & HTTP2_STREAM_EV_EOS_SENT) &&
        http2_stream_has_http1_ctx(stream))
    {
        http2_stream_close_httpd(w, stream);
    }
}

static int http2_stream_do_recv_data(
    http2_conn_t *w, uint32_t stream_id, pstream_t data,
    int initial_payload_len, bool eos
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);
    unsigned flags = stream->events;

    RETHROW(http2_stream_check_can_recv(w, stream, false));
    if (eos) {
        http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_EOS_RECV);
    }
    RETHROW(http2_stream_consume_recv_window(w, stream, initial_payload_len));
    if (!(flags & HTTP2_STREAM_EV_RST_SENT)) {
        http2_stream_on_data(w, stream, data, eos);
    }
    http2_stream_close_httpd_on_eos(w, stream, eos);
    return 0;
}

static unsigned http2_valid_pseudo_hdr_combination_g[] = {
    0,
    HTTP2_HDR_FLAG_HAS_STATUS,
    HTTP2_HDR_FLAG_HAS_SCHEME | HTTP2_HDR_FLAG_HAS_PATH |
        HTTP2_HDR_FLAG_HAS_METHOD,
    HTTP2_HDR_FLAG_HAS_SCHEME | HTTP2_HDR_FLAG_HAS_PATH |
        HTTP2_HDR_FLAG_HAS_METHOD | HTTP2_HDR_FLAG_HAS_AUTHORITY,
};

static bool http2_stream_validate_recv_headrs(http2_header_info_t *info)
{
    unsigned flags = info->flags;

    if (flags & HTTP2_HDR_FLAG_HAS_EXTRA_PSEUDO_HDR) {
        return false;
    }
    flags &=
        ~(HTTP2_HDR_FLAG_HAS_CONTENT_LENGTH |
          HTTP2_HDR_FLAG_HAS_REGULAR_HEADERS);

    carray_for_each_entry(e, http2_valid_pseudo_hdr_combination_g) {
        if (e == flags) {
            return true;
        }
    }
    return false;
}

static int http2_stream_do_recv_headers(
    http2_conn_t *w, uint32_t stream_id, http2_header_info_t *info,
    pstream_t headerlines, bool eos
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);
    unsigned flags = stream->events;
    unsigned events = 0;
    bool refused = false;

    if (http2_stream_id_is_server(stream_id)) {
        if (!(flags & HTTP2_STREAM_EV_PSH_RECV)) {
            return http2_stream_conn_error(
                w, stream, PROTOCOL_ERROR,
                "HEADERS on server stream (invalid state)"
            );
        }
        assert(w->is_client);
        /* Discard (responses) headers on server streams. This may happen for
         * a short period in the beginning of communication since we don't
         * support them and the server must not send them once it acknowledges
         * our initial settings. However, it may start push such streams
         * before acknowledging our settings that disables them. */
        return 0;
    }
    RETHROW(http2_stream_check_can_recv(w, stream, true));
    if (flags & HTTP2_STREAM_EV_RST_SENT) {
        /* The peer sent it before getting our RST_STREAM: discard it, the
         * caller already updated the HPACK state (RFC 9113 §5.1). Neither
         * dispatch nor validate it, as both may reset the stream again. */
        if (eos) {
            http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_EOS_RECV);
        }
        return 0;
    }
    if (!http2_stream_validate_recv_headrs(info)) {
        if (!flags) {
            http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_1ST_HDRS);
        }
        http2_stream_error(
            w, stream, PROTOCOL_ERROR, "HEADERS with invalid HTTP headers"
        );
        return 0;
    }
    if (!flags && http2_conn_is_peer_stream_id(w, stream_id) &&
        OPT_ISSET(w->settings.max_concurrent_streams) &&
        w->peer_streams_open >= OPT_VAL(w->settings.max_concurrent_streams))
    {
        /* RFC 9113 5.1.2: refuse a new stream that would exceed the limit we
         * advertised, as a stream error, without dispatching it. */
        http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_1ST_HDRS);
        http2_stream_error(
            w, stream, REFUSED_STREAM, "max concurrent streams (%u) exceeded",
            OPT_VAL(w->settings.max_concurrent_streams)
        );
        return 0;
    }
    if (!flags) {
        events |= HTTP2_STREAM_EV_1ST_HDRS;
    }
    if (eos) {
        events |= HTTP2_STREAM_EV_EOS_RECV;
    }
    if (events) {
        http2_stream_handle_events(w, stream, events);
    } else {
        assert(flags);
    }
    if (!flags && w->goaway_recv) {
        http2_stream_error(
            w, stream, REFUSED_STREAM,
            "server is finalizing, no more stream is accepted"
        );
        refused = true;
    }
    /* A stream we just refused (REFUSED_STREAM above) must not be dispatched:
     * on_accept would spawn an upstream backend for a stream that is already
     * reset. */
    if (!refused) {
        if (!flags) {
            /* new stream */
            http2_stream_on_accept(w, stream);
        }
        http2_stream_on_headers(w, stream, info, headerlines, eos);
    }
    http2_stream_close_httpd_on_eos(w, stream, eos);
    return 0;
}

static int http2_stream_do_recv_priority(
    http2_conn_t *w, uint32_t stream_id, uint32_t stream_dependency
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);

    /* Priority frames can be received in any stream state */
    /* XXX: we don't support stream prioritization. However, a minimal
     * processing is to check against self-dependency error. */
    if (stream_dependency == stream_id) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR,
            "frame error: PRIORITY with self-dependency [%d]",
            stream_dependency
        );
    }
    http2_stream_trace(
        w, stream, 2, "PRIORITY [dependency on %d]", stream_dependency
    );
    return 0;
}

static int http2_conn_account_reset_stream(http2_conn_t *w);

static int http2_stream_do_recv_rst_stream(
    http2_conn_t *w, uint32_t stream_id, uint32_t error_code
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);
    unsigned flags = stream->events;

    if (flags & HTTP2_STREAM_EV_CLOSED) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR,
            "RST_STREAM on closed stream [code %u]", error_code
        );
    }
    if (!flags) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "RST_STREAM on idle stream [code %u]",
            error_code
        );
    }
    if (flags & HTTP2_STREAM_EV_RST_RECV) {
        /* The peer already reset this stream; the stream is closed from its
         * side, so another RST_STREAM is a stream-closed protocol error.
         * Reprocessing it would also re-run the closing transition (a
         * state-machine inconsistency). */
        return http2_stream_conn_error(
            w, stream, STREAM_CLOSED,
            "RST_STREAM on a peer-reset stream [code %u]", error_code
        );
    }
    if (flags & HTTP2_STREAM_EV_RST_SENT) {
        http2_stream_trace(
            w, stream, 2, "RST_STREAM after our own reset [code %u]",
            error_code
        );
    }
    http2_stream_handle_events(w, stream, HTTP2_STREAM_EV_RST_RECV);
    /* Abort the upstream (http1.x) query, if any, and detach its context. */
    http2_stream_on_reset(w, stream, true);
    /* After a peer RST_STREAM the peer must not send any further frame for
     * this stream (RFC 9113 §5.1, bar PRIORITY): there is no in-flight window
     * to preserve, so delete it now rather than leaving it on the (capped)
     * closed list. This bounds memory tightly under rapid reset
     * (CVE-2023-44487); a later stray frame on this id is recreated as an
     * "untracked closed" stub and rejected like any long-forgotten id. */
    {
        /* The peer reset a stream it opened, and we had not already reset it
         * ourselves: we may have dispatched its request for nothing, so
         * charge it to the rapid-reset budget. A peer RST that merely echoes
         * a reset we sent first is not the attack pattern and must not be
         * charged. */
        bool charge = http2_conn_is_peer_stream_id(w, stream_id) &&
                      !(flags & HTTP2_STREAM_EV_RST_SENT);

        http2_stream_delete(&stream);
        if (charge) {
            return http2_conn_account_reset_stream(w);
        }
    }
    return 0;
}

static int http2_stream_do_recv_push_promise(
    http2_conn_t *w, uint32_t stream_id, http2_header_info_t *info,
    pstream_t headerlines, uint32_t promised_id
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);
    http2_stream_t *promised = http2_stream_get(w, promised_id);
    unsigned flags = stream->events;

    assert(w->is_client);
    assert(!promised->events);
    if (http2_stream_id_is_server(stream_id)) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR,
            "cannot accept promised stream %d on a server stream", promised_id
        );
    }
    if (flags & HTTP2_STREAM_EV_CLOSED) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "PUSH_STREAM on closed stream"
        );
    }
    if (!flags) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "PUSH_STREAM on idle stream"
        );
    }
    /* RFC 9113 §6.6. PUSH_PROMISE:
     * `PUSH_PROMISE frames MUST only be sent on a peer-initiated stream that
     * is in either the "open" or "half-closed (remote)" state. is in either
     * the "open" or "half-closed (remote)" state.`*/
    /* So, w.r.t the client, this means that push promise can be received only
     * on a stream that is either open or half-closed (local) [or closing by
     * RST_SENT]. */
    if (flags & HTTP2_STREAM_EV_EOS_RECV) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR,
            "PUSH_STREAM on half-closed (remote) stream"
        );
    }
    /* Refuse the pushed stream: not supported (yet). */
    http2_stream_handle_events(w, promised, HTTP2_STREAM_EV_PSH_RECV);
    http2_stream_error(
        w, promised, REFUSED_STREAM, "refuse push promise (not supported)"
    );
    return 0;
}

static int http2_stream_do_recv_window_update(
    http2_conn_t *w, uint32_t stream_id, int32_t incr
)
{
    http2_stream_t *stream = http2_stream_get(w, stream_id);
    unsigned flags = stream->events;
    int64_t new_size = (int64_t)stream->send_window + incr;

    assert(incr >= 0);
    if (flags & HTTP2_STREAM_EV_CLOSED) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "WINDOW_UPDATE on closed stream"
        );
    }
    if (!flags) {
        return http2_stream_conn_error(
            w, stream, PROTOCOL_ERROR, "WINDOW_UPDATE on idle stream"
        );
    }
    if (!incr) {
        http2_stream_error(
            w, stream, PROTOCOL_ERROR,
            "frame error: WINDOW_UPDATE with 0 increment"
        );
        return 0;
    }
    if (new_size > HTTP2_LEN_WINDOW_SIZE_LIMIT) {
        http2_stream_error(
            w, stream, FLOW_CONTROL_ERROR,
            "flow control: WINDOW_UPDATE cannot increment send-window beyond "
            "limit [cur %d, incr %d, new %jd]",
            stream->send_window, incr, new_size
        );
        return 0;
    }
    http2_stream_trace(
        w, stream, 2, "send-window incremented [new size %lld, incr %d]",
        (long long)new_size, incr
    );
    stream->send_window += incr;
    return 0;
}

/* }}} */
/* {{{ Stream-Related Frame Parsing */

#define HTTP2_THROW_ERR(w, error_code, fmt, ...)                             \
    do {                                                                     \
        return http2_conn_error((w), error_code, "" fmt, ##__VA_ARGS__);     \
    } while (0)

#define http2_conn_error(w, error_code, fmt, ...)                            \
    ({                                                                       \
        http2_conn_trace(w, 2, "connection error: " fmt, ##__VA_ARGS__);     \
        http2_conn_error_(                                                   \
            w, HTTP2_CODE_##error_code, "" fmt, ##__VA_ARGS__                \
        );                                                                   \
    })

__attribute__((format(printf, 3, 4))) static int
http2_conn_error_(http2_conn_t *w, uint32_t error_code, const char *fmt, ...)
{
    t_scope;
    lstr_t debug;
    va_list ap;

    va_start(ap, fmt);
    debug = t_lstr_vfmt(fmt, ap);
    va_end(ap);
    return http2_conn_send_error(w, error_code, debug);
}

int http2_parse_frame_hdr(pstream_t *ps, http2_frame_info_t *frame)
{
    const http2_frame_hdr_t *hdr;

    hdr = RETHROW_PN(ps_get_data(ps, sizeof(http2_frame_hdr_t)));

    /* XXX: hdr->len is a bitfield. */
    frame->len = get_unaligned_be24(hdr);
    frame->type = hdr->type;
    frame->flags = hdr->flags;
    frame->stream_id = HTTP2_STREAM_ID_MASK & cpu_to_be32(hdr->stream_id);

    return 0;
}

static void http2_conn_maintain_recv_window(http2_conn_t *w)
{
    int incr = HTTP2_LEN_CONN_WINDOW_SIZE_INIT - w->recv_window;

    /* Replenish the connection receive window lazily: emit a WINDOW_UPDATE
     * only once the peer has consumed at least half of it. This keeps the
     * advertised window bounded (real back-pressure) instead of topping it
     * back up to the 2 GiB protocol maximum after every DATA frame, which
     * used to disable flow control entirely. */
    if (incr < HTTP2_LEN_CONN_WINDOW_SIZE_INIT / 2) {
        return;
    }
    http2_conn_send_window_update(w, 0, incr);
    w->recv_window += incr;
}

static int http2_conn_consume_recv_window(http2_conn_t *w, int len)
{
    /* rfc 9113 6.9.1: receiving more data than the advertised connection
     * flow-control window allows is a connection-level FLOW_CONTROL_ERROR. */
    if (len > w->recv_window) {
        HTTP2_THROW_ERR(
            w, FLOW_CONTROL_ERROR,
            "flow control: DATA (%d octets) exceeds the "
            "connection receive window (%d)",
            len, w->recv_window
        );
    }
    w->recv_window -= len;
    http2_conn_maintain_recv_window(w);
    return 0;
}

int http2_payload_get_trimmed_chunk(
    pstream_t payload, int frame_flags, pstream_t *chunk
)
{
    if (frame_flags & HTTP2_FLAG_PADDED) {
        int padding_sz;

        padding_sz = RETHROW(ps_getc(&payload));
        RETHROW(ps_shrink(&payload, padding_sz));
    }
    *chunk = payload;
    return 0;
}

static int http2_conn_parse_data(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    bool end_stream;
    int initial_payload_len;
    pstream_t chunk;

    initial_payload_len = ps_len(&payload);
    if (http2_payload_get_trimmed_chunk(payload, flags, &chunk) < 0) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "frame error: invalid padding on stream %d",
            stream_id
        );
    }

    RETHROW(http2_conn_consume_recv_window(w, initial_payload_len));
    end_stream = flags & HTTP2_FLAG_END_STREAM;
    return http2_stream_do_recv_data(
        w, stream_id, chunk, initial_payload_len, end_stream
    );
}

/** Consolidate a header block from an already-validated multiframe.
 *
 * Note: \p multiframe is composed of either a HEADERS or PUSH_PROMISE frame
 * (followed by 0 or more CONTINUATION frame(s)). The multiframe components
 * are already parsed (and verified) but is kept in the connection buffer
 * until the coming of the END_OF_HEADERS flag where the embedded header block
 * is reconstructed before decoded by the HPACK decoder. The type of initial
 * frame is conveyed by \p promised_id.
 */
/* TODO: Bench performance against a version of the function that uses the
 * safe counterparts of __ps_* .*/
static void http2_conn_construct_hdr_blk(
    http2_conn_t *w, pstream_t multiframe, size_t initial_len, uint8_t flags,
    uint32_t promised_id, sb_t *blk
)
{
    pstream_t chunk;
    int chunk_len;

    chunk_len = initial_len;
    chunk = __ps_get_ps(&multiframe, chunk_len);
    if (flags & HTTP2_FLAG_PADDED) {
        uint8_t padding = __ps_getc(&chunk);

        __ps_shrink(&chunk, padding);
    }
    if (!promised_id) {
        /* block in HEADERS + 0 or more CONTINUATION(s). */
        if (flags & HTTP2_FLAG_PRIORITY) {
            __ps_skip(&chunk, 4 + 1); /* stream dependency (4) + weight (1) */
        }
    } else {
        /* block in PUSH_PROMISE + 0 or more CONTINUATION(s). */
        __ps_skip(&chunk, 4); /* promised_id (4) */
    }
    sb_add_ps(blk, chunk);
    while (!ps_done(&multiframe)) {
        chunk_len = __ps_get_be24(&multiframe);
        __ps_skip(&multiframe, HTTP2_LEN_FRAME_HDR - 3);
        chunk = __ps_get_ps(&multiframe, chunk_len);
        sb_add_ps(blk, chunk);
    }
}

static int http2_conn_do_on_end_headers(
    http2_conn_t *w, uint32_t stream_id, pstream_t ps, size_t initial_len,
    uint32_t flags, uint32_t promised_id
)
{
    t_scope;
    http2_header_info_t info;
    bool end_stream;
    SB_8k(blk);
    SB_8k(headerlines);
    int rc;

    http2_conn_construct_hdr_blk(
        w, ps, initial_len, flags, promised_id, &blk
    );
    rc = t_http2_conn_decode_header_block(
        w, ps_initsb(&blk), &info, &headerlines
    );
    if (rc < 0) {
        HTTP2_THROW_ERR(
            w, COMPRESSION_ERROR,
            "compression error: invalid header block on stream %d", stream_id
        );
    }
    if (promised_id) {
        /* We have block as PUSH + 0 or more CONTINUATION(s). */
        return http2_stream_do_recv_push_promise(
            w, stream_id, &info, ps_initsb(&headerlines), promised_id
        );
    }
    /* We have block as HEADERS + 0 or more CONTINUATION(s). */
    end_stream = flags & HTTP2_FLAG_END_STREAM;
    return http2_stream_do_recv_headers(
        w, stream_id, &info, ps_initsb(&headerlines), end_stream
    );
}

static bool http2_conn_is_server_push_enabled(http2_conn_t *w)
{
    return http2_get_settings(w).enable_push && w->peer_settings.enable_push;
}

static int http2_conn_parse_headers(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    pstream_t chunk;

    if (http2_payload_get_trimmed_chunk(payload, flags, &chunk) < 0) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "frame error: HEADERS with invalid padding"
        );
    }

    if (flags & HTTP2_FLAG_PRIORITY) {
        uint32_t stream_dependency;

        /* The priority section is 5 octets: a 4-octet stream dependency
         * followed by a 1-octet weight. Both must be present, otherwise the
         * header-block reassembly in http2_conn_construct_hdr_blk() would
         * skip one byte past the end of the payload. */
        if (ps_get_be32(&chunk, &stream_dependency) < 0 ||
            ps_skip(&chunk, 1) < 0)
        {
            HTTP2_THROW_ERR(
                w, FRAME_SIZE_ERROR,
                "frame error: "
                "HEADERS is too short for the priority section"
            );
        }
        stream_dependency &= HTTP2_STREAM_ID_MASK;

        /* XXX: we ignore stream (re)-prioritization scheme. However, a
         * minimal processing is to check against self-dependency error */
        if (stream_dependency == stream_id) {
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR,
                "frame error: self-dependency in HEADERS on stream %d",
                stream_id
            );
        }
    }
    if (flags & HTTP2_FLAG_END_HEADERS) {
        return http2_conn_do_on_end_headers(
            w, stream_id, payload, ps_len(&payload), flags, 0
        );
    }
    return PARSE_OK;
}

static int http2_conn_parse_push_promise(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    pstream_t chunk;
    uint32_t promised_id;

    assert(w->is_client);
    if (http2_payload_get_trimmed_chunk(payload, flags, &chunk) < 0) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: PUSH_PROMISE with invalid padding"
        );
    }

    if (ps_get_be32(&chunk, &promised_id) < 0) {
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR,
            "frame error: PUSH_PROMISE too short to read promised id"
        );
    }
    promised_id &= HTTP2_STREAM_ID_MASK;

    if (!promised_id) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: PUSH_PROMISE with zero promised id"
        );
    }

    if (http2_conn_check_peer_stream_id(w, promised_id)) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: promised_id is PUSH_PROMISE is "
            "not server stream %d",
            promised_id
        );
    }

    if (!http2_conn_peer_stream_id_is_idle(w, promised_id)) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: invalid promised stream %d "
            "in PUSH_PROMISE on stream %d",
            promised_id, stream_id
        );
    }
    if (!http2_conn_is_server_push_enabled(w)) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "settings error: unexpected PUSH_PROMISE on "
            "stream %d (server push disabled)",
            stream_id
        );
    }
    w->promised_id = promised_id;
    if (flags & HTTP2_FLAG_END_HEADERS) {
        return http2_conn_do_on_end_headers(
            w, stream_id, payload, ps_len(&payload), flags, promised_id
        );
    }
    return PARSE_OK;
}

static int http2_conn_parse_priority(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    int len = ps_len(&payload);
    uint32_t stream_dependency;
    int weight;

    if (ps_get_be32(&payload, &stream_dependency) < 0) {
        goto size_error;
    }
    stream_dependency &= HTTP2_STREAM_ID_MASK;

    weight = ps_getc(&payload);
    if (weight < 0) {
        goto size_error;
    }

    if (!ps_done(&payload)) {
        goto size_error;
    }

    RETHROW(http2_stream_do_recv_priority(w, stream_id, stream_dependency));
    return PARSE_OK;

size_error:
    HTTP2_THROW_ERR(
        w, FRAME_SIZE_ERROR, "frame error: PRIORITY with invalid size %d", len
    );
}

static int http2_conn_parse_rst_stream(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    uint32_t error_code;

    if (ps_get_be32(&payload, &error_code) < 0 || !ps_done(&payload)) {
        /* rfc 9113 6.4: a RST_STREAM frame with a length other than 4 octets
         * must be treated as a connection error of type FRAME_SIZE_ERROR. */
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR,
            "frame error: RST_STREAM with invalid size %u", w->frame.len
        );
    }
    RETHROW(http2_stream_do_recv_rst_stream(w, stream_id, error_code));
    return PARSE_OK;
}

/* }}} */
/* {{{ Connection-Related Frame Handling */

static int
http2_conn_on_peer_initial_window_size_changed(http2_conn_t *w, int32_t delta)
{
    int64_t new_size;

    if (!delta) {
        return PARSE_OK;
    }
    qm_for_each_value(qstream, stream, &w->streams) {
        unsigned flags = stream->events;

        if (!flags || flags & HTTP2_STREAM_EV_CLOSED) {
            continue;
        }
        new_size = (int64_t)stream->send_window + delta;
        if (new_size > HTTP2_LEN_WINDOW_SIZE_LIMIT) {
            HTTP2_THROW_ERR(
                w, FLOW_CONTROL_ERROR,
                "settings error: INITIAL_WINDOW_SIZE causes stream %d "
                "send-window to overflow (%jd out of range)",
                stream->id, new_size
            );
        }
        stream->send_window += delta;
        http2_stream_trace(
            w, stream, 2,
            "send-window updated by SETTINGS [new size %d, delta %d]",
            stream->send_window, delta
        );
    }
    return PARSE_OK;
}

static int
http2_conn_process_peer_settings(http2_conn_t *w, uint16_t id, uint32_t val)
{
    int32_t delta;

    switch (id) {
    case HTTP2_ID_HEADER_TABLE_SIZE:
        w->enc.tbl_size_max = val;
        if (val < OPT_DEFVAL(w->enc_dts_update, w->enc.tbl_size_limit)) {
            OPT_SET(w->enc_dts_update, val);
        }
        w->peer_settings.header_table_size = val;
        break;

    case HTTP2_ID_ENABLE_PUSH:
        if (val > 1) {
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR, "settings error: invalid ENABLE_PUSH (%u)",
                val
            );
        }
        if (w->is_client && val != 0) {
            /* RFC 9113 6.5.2: a server cannot be pushed to, so it must not
             * set ENABLE_PUSH to a non-zero value; a client that receives
             * such a value from a server treats it as a connection error. */
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR,
                "settings error: server set ENABLE_PUSH (%u)", val
            );
        }
        w->peer_settings.enable_push = val;
        break;

    case HTTP2_ID_MAX_CONCURRENT_STREAMS:
        OPT_SET(w->peer_settings.max_concurrent_streams, val);
        break;

    case HTTP2_ID_MAX_FRAME_SIZE:
        if (val < HTTP2_LEN_MAX_FRAME_SIZE_INIT ||
            val > HTTP2_LEN_MAX_FRAME_SIZE)
        {
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR,
                "settings error: invalid FRAME_SIZE (%u out of range)", val
            );
        }
        w->peer_settings.max_frame_size = val;
        break;

    case HTTP2_ID_MAX_HEADER_LIST_SIZE:
        OPT_SET(w->peer_settings.max_header_list_size, val);
        break;

    case HTTP2_ID_INITIAL_WINDOW_SIZE:
        if (val > HTTP2_LEN_WINDOW_SIZE_LIMIT) {
            HTTP2_THROW_ERR(
                w, FLOW_CONTROL_ERROR,
                "settings error: invalid "
                "INITIAL_WINDOW_SIZE (%u out of range)",
                val
            );
        }

        /* XXX Make sure that the cast '(int32_t)val' is legitimate. */
        STATIC_ASSERT(HTTP2_LEN_WINDOW_SIZE_LIMIT == INT32_MAX);

        delta = (int32_t)val - w->peer_settings.initial_window_size;
        w->peer_settings.initial_window_size = val;
        RETHROW(http2_conn_on_peer_initial_window_size_changed(w, delta));
        break;

    default:
        http2_conn_trace(
            w, 2, "ignored unknown setting from peer [id %d, val %u]", id, val
        );
    }
    return PARSE_OK;
}

static int http2_conn_account_control_frame(http2_conn_t *w)
{
    /* Each peer PING / SETTINGS makes us queue a PING ACK / SETTINGS ACK. A
     * peer that floods them faster than we drain the output buffer (or never
     * reads our answers) would otherwise pin unbounded memory. Bound the
     * answers queued between two full flushes (CVE-2019-9512 PING flood,
     * CVE-2019-9515 SETTINGS flood). */
    if (unlikely(
            ++w->queued_control_frames > HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES
        ))
    {
        HTTP2_THROW_ERR(
            w, ENHANCE_YOUR_CALM,
            "too many unacked control frames (%u): "
            "possible PING/SETTINGS flood",
            w->queued_control_frames
        );
    }
    return PARSE_OK;
}

static int http2_conn_account_reset_stream(http2_conn_t *w)
{
    /* The HTTP/2 "rapid reset" attack (CVE-2023-44487) opens a stream then
     * immediately resets it, over and over: each round makes us dispatch a
     * request whose work is wasted, yet the stream never counts against
     * SETTINGS_MAX_CONCURRENT_STREAMS (it is closed at once). Tolerate a
     * burst of resets, then require each further reset to be offset by a
     * completed stream. A rapid-reset flood completes no stream, so it trips
     * once the burst is spent; a legitimate client earns budget for every
     * request it carries to completion and stays far below it. */
    w->reset_streams++;
    if (unlikely(
            w->reset_streams >
            HTTP2_LEN_MAX_RESET_STREAMS_BURST + w->completed_streams
        ))
    {
        HTTP2_THROW_ERR(
            w, ENHANCE_YOUR_CALM,
            "too many stream resets (%u resets, %u completed): "
            "possible rapid reset attack",
            w->reset_streams, w->completed_streams
        );
    }
    return PARSE_OK;
}

static int
http2_conn_parse_settings(http2_conn_t *w, pstream_t payload, uint8_t flags)
{
    size_t len = ps_len(&payload);
    int nb_items;

    if ((flags & HTTP2_FLAG_ACK) && len) {
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR,
            "frame error: invalid SETTINGS (ACK_FLAG with non-zero payload)"
        );
    }
    if (flags & HTTP2_FLAG_ACK) {
        if (w->preface_acked) {
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR,
                "frame error: invalid SETTINGS (ACK with "
                "no previously sent SETTINGS)"
            );
        }
        w->preface_acked = true;
        return PARSE_OK;
    }
    if (len % HTTP2_LEN_SETTINGS_ITEM != 0) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: invalid SETTINGS (payload size "
            "not a multiple of 6)"
        );
    }
    /* new peer settings */
    nb_items = len / HTTP2_LEN_SETTINGS_ITEM;
    for (int i = 0; i != nb_items; i++) {
        uint16_t id = __ps_get_be16(&payload);
        uint32_t val = __ps_get_be32(&payload);

        RETHROW(http2_conn_process_peer_settings(w, id, val));
    }
    http2_conn_send_common_hdr(
        w, HTTP2_LEN_NO_PAYLOAD, HTTP2_TYPE_SETTINGS, HTTP2_FLAG_ACK,
        HTTP2_ID_NO_STREAM
    );
    return http2_conn_account_control_frame(w);
}

static int
http2_conn_parse_ping(http2_conn_t *w, pstream_t payload, uint8_t flags)
{
    size_t len = ps_len(&payload);

    STATIC_ASSERT(HTTP2_LEN_PING_PAYLOAD == 8);
    if (len != HTTP2_LEN_PING_PAYLOAD) {
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR, "frame error: invalid PING size"
        );
    }
    if (w->frame.flags & HTTP2_FLAG_ACK) {
        /* TODO: correlate the acked frame with a sent one and estimate the
         * ping rtt. */
    } else {
        http2_conn_send_common_hdr(
            w, HTTP2_LEN_PING_PAYLOAD, HTTP2_TYPE_PING, HTTP2_FLAG_ACK,
            HTTP2_ID_NO_STREAM
        );
        ob_add(&w->ob, payload.p, HTTP2_LEN_PING_PAYLOAD);
        return http2_conn_account_control_frame(w);
    }
    return PARSE_OK;
}

static int
http2_conn_parse_goaway(http2_conn_t *w, pstream_t payload, uint8_t flags)
{
    size_t len = w->frame.len;
    uint32_t last_stream_id;
    uint32_t error_code;
    pstream_t debug;

    STATIC_ASSERT(
        HTTP2_LEN_GOAWAY_PAYLOAD_MIN ==
        sizeof last_stream_id + sizeof error_code
    );
    if (len < HTTP2_LEN_GOAWAY_PAYLOAD_MIN ||
        ps_get_be32(&payload, &last_stream_id) < 0)
    {
        goto size_error;
    }
    last_stream_id &= HTTP2_STREAM_ID_MASK;

    if (ps_get_be32(&payload, &error_code)) {
        goto size_error;
    }
    debug = payload;
    http2_conn_trace(
        w, 2, "received GOAWAY [last stream %d, error code %d, debug <%*pM>]",
        last_stream_id, error_code, PS_FMT_ARG(&debug)
    );

    if (error_code == HTTP2_CODE_NO_ERROR) {
        if (last_stream_id != HTTP2_ID_MAX_STREAM) {
            if (w->goaway_recv) {
                HTTP2_THROW_ERR(
                    w, PROTOCOL_ERROR, "frame error: second shutdown GOAWAY"
                );
            }

            http2_conn_process_state_change_goaway_recv(w, last_stream_id);
        } else {
            http2_conn_process_state_change_will_close_recv(w);
        }
    } else {
        http2_conn_process_state_change_abort_recv(w);
    }
    return PARSE_OK;

size_error:
    HTTP2_THROW_ERR(w, FRAME_SIZE_ERROR, "frame error: invalid GOAWAY size");
}

static int http2_conn_parse_window_update(
    http2_conn_t *w, uint32_t stream_id, pstream_t payload, uint8_t flags
)
{
    uint32_t incr;
    int64_t new_size;

    if (ps_get_be32(&payload, &incr) < 0 || !ps_done(&payload)) {
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR, "frame error: invalid WINDOW_UPDATE size"
        );
    }
    incr &= HTTP2_LEN_MAX_WINDOW_UPDATE_INCR;

    if (stream_id) {
        /* incr conn send-window */
        return http2_stream_do_recv_window_update(w, stream_id, incr);
    }
    if (!incr) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "frame error: 0 increment in WINDOW_UPDATE"
        );
    }
    new_size = (int64_t)w->send_window + incr;
    if (new_size > HTTP2_LEN_WINDOW_SIZE_LIMIT) {
        HTTP2_THROW_ERR(
            w, FLOW_CONTROL_ERROR,
            "flow control: "
            "tried to increment send-window beyond limit "
            "[cur %d, incr %d, new %jd]",
            w->send_window, incr, new_size
        );
    }
    http2_conn_trace(
        w, 2, "send-window increment [new size %jd, incr %d]", new_size, incr
    );
    w->send_window = new_size;
    return PARSE_OK;
}

/* }}} */
/* {{{ Receive Buffer Framing */

static bool http2_is_known_frame_type(uint8_t type)
{
    return type <= HTTP2_TYPE_CONTINUATION;
}

static int http2_conn_check_frame_type_role(http2_conn_t *w)
{
    if (!w->is_client && w->frame.type == HTTP2_TYPE_PUSH_PROMISE) {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "PUSH_PROMISE received from client"
        );
    }
    return PARSE_OK;
}

/** Check if current frame type is compatible with the level `stream_id`.
 * Note: 0 => Connection-level frame, > 0 => Stream-level frame */
static int http2_conn_check_frame_type_level(http2_conn_t *w)
{
    uint8_t type = w->frame.type;
    uint32_t stream_id = w->frame.stream_id;

    switch (type) {
    case HTTP2_TYPE_DATA:
    case HTTP2_TYPE_HEADERS:
    case HTTP2_TYPE_PRIORITY:
    case HTTP2_TYPE_RST_STREAM:
    case HTTP2_TYPE_PUSH_PROMISE:
    case HTTP2_TYPE_CONTINUATION:
        if (likely(stream_id)) {
            return PARSE_OK;
        }
        break;

    case HTTP2_TYPE_SETTINGS:
    case HTTP2_TYPE_PING:
    case HTTP2_TYPE_GOAWAY:
        if (likely(!stream_id)) {
            return PARSE_OK;
        }
        break;

    case HTTP2_TYPE_WINDOW_UPDATE:
        return PARSE_OK;

    default:
        assert(false && "unexpected frame type");
    }
    HTTP2_THROW_ERR(
        w, PROTOCOL_ERROR,
        "frame error: type %x incompatible with stream id %u", type, stream_id
    );
}

static int http2_conn_check_frame_size(http2_conn_t *w, uint32_t len)
{
    uint32_t lim = http2_get_settings(w).max_frame_size;

    if (len > lim) {
        HTTP2_THROW_ERR(
            w, FRAME_SIZE_ERROR, "frame error: size %u > setting limit %u",
            len, lim
        );
    }
    return PARSE_OK;
}

static int http2_conn_parse_preface(http2_conn_t *w, pstream_t *ps)
{
    /* XXX: the client preamble consists of the magic preface + the initial
     * settings frame. For the server, the preamble consists of the initial
     * settings frame, IoW, the server preface is empty. So, both client and
     * server send the connection PREAMBLE in reaction to parsing the other's
     * PREFACE!
     */
    if (!w->is_client) {
        size_t len = http2_client_preamble_g.len;
        pstream_t preface_recv;

        if (ps_get_ps(ps, len, &preface_recv) < 0) {
            return PARSE_MISSING_DATA;
        }
        if (!lstr_equal(LSTR_PS_V(&preface_recv), http2_client_preamble_g)) {
            HTTP2_THROW_ERR(
                w, PROTOCOL_ERROR, "parse error: invalid preface"
            );
        }
    }
    http2_conn_send_preface(w);
    http2_conn_send_init_settings(w);
    return PARSE_OK;
}

static int http2_conn_parse_init_settings_hdr(http2_conn_t *w, pstream_t *ps)
{
    if (http2_parse_frame_hdr(ps, &w->frame) < 0) {
        return PARSE_MISSING_DATA;
    }
    if (w->frame.len > http2_get_settings(w).max_frame_size ||
        w->frame.type != HTTP2_TYPE_SETTINGS ||
        w->frame.flags & HTTP2_FLAG_ACK ||
        w->frame.len % HTTP2_LEN_SETTINGS_ITEM != 0)
    {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "invalid preamble (not a setting frame)"
        );
    }

    return PARSE_OK;
}

static int http2_conn_parse_common_hdr(http2_conn_t *w, pstream_t *ps)
{
    if (http2_parse_frame_hdr(ps, &w->frame) < 0) {
        return PARSE_MISSING_DATA;
    }

    RETHROW(http2_conn_check_frame_size(w, w->frame.len));
    if (http2_is_known_frame_type(w->frame.type)) {
        RETHROW(http2_conn_check_frame_type_level(w));
        RETHROW(http2_conn_check_frame_type_role(w));
    }

    return PARSE_OK;
}

static int http2_conn_parse_payload(http2_conn_t *w, pstream_t *ps)
{
    pstream_t payload;
    size_t len = w->frame.len;
    uint32_t stream_id = w->frame.stream_id;
    uint8_t flags = w->frame.flags;

    if (ps_get_ps(ps, len, &payload) < 0) {
        return PARSE_MISSING_DATA;
    }

    switch (w->frame.type) {
    case HTTP2_TYPE_DATA:
        return http2_conn_parse_data(w, stream_id, payload, flags);

    case HTTP2_TYPE_HEADERS:
        return http2_conn_parse_headers(w, stream_id, payload, flags);

    case HTTP2_TYPE_PRIORITY:
        return http2_conn_parse_priority(w, stream_id, payload, flags);

    case HTTP2_TYPE_RST_STREAM:
        return http2_conn_parse_rst_stream(w, stream_id, payload, flags);

    case HTTP2_TYPE_SETTINGS:
        return http2_conn_parse_settings(w, payload, flags);

    case HTTP2_TYPE_PUSH_PROMISE:
        return http2_conn_parse_push_promise(w, stream_id, payload, flags);

    case HTTP2_TYPE_PING:
        return http2_conn_parse_ping(w, payload, flags);

    case HTTP2_TYPE_GOAWAY:
        return http2_conn_parse_goaway(w, payload, flags);

    case HTTP2_TYPE_WINDOW_UPDATE:
        return http2_conn_parse_window_update(w, stream_id, payload, flags);

    case HTTP2_TYPE_CONTINUATION:
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR,
            "frame error: CONTINUATION with no previous "
            "HEADERS or PUSH_PROMISE"
        );

    default:
        break;
    }
    http2_conn_trace(
        w, 2, "discarded received frame with unknown type %d", w->frame.type
    );
    return PARSE_OK;
}

/* TODO use some box drawing to explain the mechanics */
static int http2_conn_parse_cont_hdr(http2_conn_t *w, pstream_t ps)
{
    http2_frame_info_t frame;

    if (ps_skip(&ps, w->frame.len + w->cont_chunk) < 0 ||
        http2_parse_frame_hdr(&ps, &frame) < 0)
    {
        return PARSE_MISSING_DATA;
    }

    RETHROW(http2_conn_check_frame_size(w, frame.len));
    assert(w->frame.stream_id);
    if (frame.type != HTTP2_TYPE_CONTINUATION ||
        frame.stream_id != w->frame.stream_id)
    {
        HTTP2_THROW_ERR(
            w, PROTOCOL_ERROR, "frame error: missing CONTINUATION"
        );
    }
    w->frame.flags |= (frame.flags & HTTP2_FLAG_END_HEADERS);
    w->cont_chunk += HTTP2_LEN_FRAME_HDR + frame.len;
    if (w->frame.len + w->cont_chunk > HTTP2_LEN_MAX_HDR_BLOCK_SIZE) {
        /* The whole header block (HEADERS/PUSH_PROMISE + CONTINUATIONs) is
         * buffered until END_HEADERS, so cap its size to avoid a peer pinning
         * unbounded memory with a flood of CONTINUATION frames. */
        HTTP2_THROW_ERR(
            w, ENHANCE_YOUR_CALM,
            "header block exceeds %d octets "
            "(possible CONTINUATION flood)",
            HTTP2_LEN_MAX_HDR_BLOCK_SIZE
        );
    }
    return PARSE_OK;
}

static int http2_conn_parse_cont_fragment(http2_conn_t *w, pstream_t *ps)
{
    size_t initial_len = w->frame.len;
    size_t len = w->frame.len + w->cont_chunk;
    uint32_t stream_id = w->frame.stream_id;
    uint8_t flags = w->frame.flags;
    uint32_t promised_id = w->promised_id;

    assert(w->cont_chunk);
    if (ps_len(ps) < len) {
        return PARSE_MISSING_DATA;
    }
    if (flags & HTTP2_FLAG_END_HEADERS) {
        pstream_t payload;

        payload = __ps_get_ps(ps, len);
        assert((!!promised_id) ^ (w->frame.type == HTTP2_TYPE_HEADERS));
        return http2_conn_do_on_end_headers(
            w, stream_id, payload, initial_len, flags, promised_id
        );
    }
    /* XXX: No END_HEADERS yet: continue to keep the chunks in place to be
     * reassembled later in http2_conn_do_on_end_headers() when END_HEADERS
     * arrives. */
    return PARSE_OK;
}

static int http2_conn_parse_shutdown_sent(http2_conn_t *w, pstream_t *ps)
{
    __ps_skip(ps, ps_len(ps));
    return PARSE_MISSING_DATA;
}

/* }}} */
/* {{{ Connection IO Event Handlers */

/* parser state(s) */
typedef enum {
    HTTP2_PARSE_PREAMBLE = 0,
    HTTP2_PARSE_INIT_SETTINGS_HDR = 1,
    HTTP2_PARSE_COMMON_HDR = 2,
    HTTP2_PARSE_PAYLOAD = 3,
    HTTP2_PARSE_CONT_HDR = 4,
    HTTP2_PARSE_CONT_FRAGMENT = 5,
    HTTP2_PARSE_GOAWAY_SENT = 6,
} parse_state_t;

static void http2_conn_process_eof_read(http2_conn_t *w, pstream_t *ps)
{
    bool pending = http2_conn_has_pending_streams(w);

    assert(w->eof_read && !w->eof_processed);
    w->eof_processed = true;

    if (w->closing && !pending) {
        /* we are already in, or about to transition to fin_time_wait. */
        return;
    }
    http2_conn_process_state_change_unexpected_eof(w);
}

static void http2_conn_process_input_buffer(http2_conn_t *w)
{
    int rc;
    pstream_t ps;
    pstream_t ps_tmp;

    assert(!w->abort_recv);
    ps = ps_initsb(&w->ibuf);
    do {
        parse_state_t state = w->state;

        switch (state) {
        case HTTP2_PARSE_PREAMBLE:
            rc = http2_conn_parse_preface(w, &ps);
            if (rc == PARSE_OK) {
                state = HTTP2_PARSE_INIT_SETTINGS_HDR;
            }
            break;
        case HTTP2_PARSE_INIT_SETTINGS_HDR:
            rc = http2_conn_parse_init_settings_hdr(w, &ps);
            if (rc == PARSE_OK) {
                state = HTTP2_PARSE_PAYLOAD;
            }
            break;
        case HTTP2_PARSE_COMMON_HDR:
            rc = http2_conn_parse_common_hdr(w, &ps);
            if (rc == PARSE_OK) {
                state = HTTP2_PARSE_PAYLOAD;
            }
            break;
        case HTTP2_PARSE_PAYLOAD:
            ps_tmp = ps;
            rc = http2_conn_parse_payload(w, &ps);
            if (rc == PARSE_OK) {
                uint8_t t = w->frame.type;

                if (t == HTTP2_TYPE_HEADERS || t == HTTP2_TYPE_PUSH_PROMISE) {
                    if (w->frame.flags & HTTP2_FLAG_END_HEADERS) {
                        state = HTTP2_PARSE_COMMON_HDR;
                    } else {
                        /* reset to a new *multi-frame* in ibuf: composed of
                         * the initial payload (of the current HEADERS or
                         * PUSH_PROMISE) and a chunk that spans one ore
                         * CONTINUATION frame(s) */
                        w->cont_chunk = 0;
                        w->promised_id = 0;
                        ps = ps_tmp;
                        state = HTTP2_PARSE_CONT_HDR;
                    }
                } else {
                    state = HTTP2_PARSE_COMMON_HDR;
                }
            }
            break;
        case HTTP2_PARSE_CONT_HDR:
            rc = http2_conn_parse_cont_hdr(w, ps);
            if (rc == PARSE_OK) {
                state = HTTP2_PARSE_CONT_FRAGMENT;
            }
            break;
        case HTTP2_PARSE_CONT_FRAGMENT:
            rc = http2_conn_parse_cont_fragment(w, &ps);
            if (rc == PARSE_OK) {
                assert(
                    w->frame.type == HTTP2_TYPE_HEADERS ||
                    w->frame.type == HTTP2_TYPE_PUSH_PROMISE
                );
                if (w->frame.flags & HTTP2_FLAG_END_HEADERS) {
                    state = HTTP2_PARSE_COMMON_HDR;
                } else {
                    /* continue the *multi-frame* */
                    state = HTTP2_PARSE_CONT_HDR;
                }
            }
            break;
        case HTTP2_PARSE_GOAWAY_SENT:
            rc = http2_conn_parse_shutdown_sent(w, &ps);
            break;
        }
        if (rc == PARSE_ERROR) {
            assert(w->abort_in_flight);
            state = HTTP2_PARSE_GOAWAY_SENT;
            rc = PARSE_OK;
        }
        w->state = state;
    } while (rc == PARSE_OK);
    sb_skip_upto(&w->ibuf, ps.s);

    /* prune useless stream objects created during parsing */
    dlist_for_each_entry(
        http2_stream_t, stream, &w->inactive_stream_list, class_link
    )
    {
        http2_stream_delete(&stream);
    }

    /* Closed streams are bounded and reaped at close time (FIFO eviction in
     * http2_stream_set_closed), so no per-read sweep of closed_stream_list is
     * needed here. */

    if (w->abort_in_flight) {
        http2_conn_close_streams_internal(w, 0, 0);
    }

    if (w->eof_read && !w->eof_processed) {
        http2_conn_process_eof_read(w, &ps);
    }
}

static void http2_conn_set_mask(http2_conn_t *w)
{
    int mask = POLLIN;

    if (w->eof_read) {
        mask = 0;
    }

    if (!ob_is_empty(&w->ob) || w->async_write) {
        mask |= POLLOUT;
        w->async_write = false;
    }

    if (w->ssl) {
        if (SSL_want_read(w->ssl)) {
            mask |= POLLIN;
        }
        if (SSL_want_write(w->ssl)) {
            mask |= POLLOUT;
        }
    }

    http2_conn_trace(w, 4, "set mask %d", mask);
    el_fd_set_mask(w->ev, mask);
}

static void http2_conn_process_idle_socket(http2_conn_t *w)
{
    if (w->fin_time_wait) {
        http2_conn_process_state_change_fin_time_wait_idle_timeout(w);
        return;
    }

    /* FIXME: handle the "unlikely" case of being blocked because of the
     * peer's flow-control algorithm and react accordingly. */
    http2_conn_trace(w, 4, "idle socket timeout");
    if (w->goaway_in_flight) {
        w->done = true;
    } else {
        http2_conn_send_shutdown(w, LSTR("IDLE_TIMEOUT"));
    }
}

static int http2_conn_process_streams_output(http2_conn_t *w)
{
    if (w->state > HTTP2_PARSE_INIT_SETTINGS_HDR) {
        http2_conn_on_streams_can_write(w);
    }
    return 0;
}

static void http2_conn_process_async_inputs(http2_conn_t *w)
{
    if (unlikely(w->send_goaway && !w->closing)) {
        /* TODO: Possible Enhancements: (1) In client, stop sending requests
         * and delay the GOAWAY until no pending streams. (2) In server, send
         * a "will-close" GOAWAY first and then send the final GOAWAY after a
         * timeout as recommended by the standard. */
        http2_conn_send_shutdown(w, LSTR("UPPER_LAYER_REQUEST"));
    }
}

static void http2_conn_process_no_pending_streams(http2_conn_t *w)
{
    bool pending = http2_conn_has_pending_streams(w);

    if (unlikely(w->done)) {
        return;
    }
    if (unlikely(w->closing && !pending && !w->fin_time_wait)) {
        http2_conn_process_state_change_fin_time_wait(w);
    }
}

static void http2_conn_process_send_last_goaway_if_needed(http2_conn_t *w)
{
    if (likely(!w->fin_time_wait || w->done)) {
        return;
    }

    if (likely(w->goaway_in_flight || w->abort_in_flight)) {
        /* final goaway is no longer possible or needed. */
        return;
    }

    http2_conn_send_shutdown(w, LSTR_EMPTY_V);
}

static int http2_conn_process_before_return_ev_loop(http2_conn_t **wp, int fd)
{
    http2_conn_t *w = *wp;

    if (ob_is_empty(&w->ob)) {
        if (!w->done) {
            int timeout = w->idle_timeout;

            if (unlikely(w->fin_time_wait)) {
                timeout = 1000; /* TODO: configurable goaway timeout */
                shutdown(fd, SHUT_WR);
            }
            http2_conn_trace(w, 4, "watch activity timeout %d", timeout);
            el_fd_watch_activity(w->ev, POLLINOUT, timeout);
        }
    } else {
        http2_conn_trace(w, 4, "unregister watch activity timer");
        el_fd_watch_activity(w->ev, POLLINOUT, 0);
    }

    if (unlikely(w->fin_time_wait && w->eof_read && !w->done)) {
        http2_conn_process_state_change_fin_time_wait_eof_read(w);
    }

    if (unlikely(w->done)) {
        return http2_conn_close_done(wp);
    }

    http2_conn_set_mask(w);
    return 0;
}

/* Update the control-frame flood drain gate after writing the output buffer.
 *
 * \p ob_len_before is the output buffer length captured before the write, \p
 * ob_len_after its length after. The gate is armed only once
 * queued_control_frames crosses HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES / 2: it is
 * then set to the *whole* current backlog, so the peer must drain every ACK
 * accumulated up to that point before earning any credit. Arming at the
 * threshold rather than at the first queued ACK is what stops a
 * trickle-reader from arming the gate on a tiny backlog and then clearing it
 * with a single byte.
 *
 * Once the armed backlog has fully drained we forgive half the budget instead
 * of resetting the counter to zero: a peer that keeps re-flooding after each
 * drain therefore climbs back toward the hard limit and trips
 * ENHANCE_YOUR_CALM, which bounds the memory pinned by un-acked control
 * frames, while a peer that genuinely reads our answers is credited and never
 * penalised. Gating on the backlog (not on a fully empty buffer) still avoids
 * a false positive on a connection that streams responses continuously.
 */
static void http2_conn_account_control_frame_drain(
    http2_conn_t *w, int ob_len_before, int ob_len_after
)
{
    unsigned half_budget = HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES / 2;
    int flushed = ob_len_before - ob_len_after;

    if (w->queued_control_frames >= half_budget && !w->control_frames_drain) {
        w->control_frames_drain = ob_len_before;
    }
    if (!w->control_frames_drain) {
        return;
    }
    if (w->control_frames_drain <= flushed) {
        /* The whole armed backlog drained: forgive half the budget rather
         * than the entire counter, so a peer that re-floods after each drain
         * keeps climbing toward the hard limit instead of resetting to zero.
         * The gate is only armed once queued_control_frames >= half_budget
         * and the counter only grows while it is armed, so the subtraction
         * cannot underflow the unsigned counter. */
        w->control_frames_drain = 0;
        w->queued_control_frames -= half_budget;
    } else {
        w->control_frames_drain -= flushed;
    }
}

static int http2_conn_on_event(el_t evh, int fd, short events, data_t priv)
{
    http2_conn_t *w = priv.ptr;
    int ob_len_before;

    http2_conn_trace(w, 4, "events 0x%x", events);

    if (unlikely(events == EL_EVENTS_NOACT)) {
        http2_conn_process_idle_socket(w);
    } else if (unlikely(events & POLLERR)) {
        w->sock_err = true;
        w->closing = true;
        w->done = true;
    } else if (events & POLLIN) {
        http2_conn_read(w, fd);
        http2_conn_process_input_buffer(w);
    }

    http2_conn_process_streams_output(w);
    http2_conn_process_async_inputs(w);
    http2_conn_process_no_pending_streams(w);
    http2_conn_process_send_last_goaway_if_needed(w);
    ob_len_before = w->ob.length;
    http2_conn_write(w, fd);
    http2_conn_account_control_frame_drain(w, ob_len_before, w->ob.length);
    http2_conn_process_before_return_ev_loop(&w, fd);
    return 0;
}

/* {{{ Initial Phase I/O Handlers */

/** Check the received connection preface.
 *
 * \return: -1 if preface is not valid, 0 if preface is not fully read, or 1
 * to indicate that validation is done. */
static int http2_conn_check_preface(http2_conn_t *w)
{
    pstream_t ps = ps_initsb(&w->ibuf);
    const unsigned hdrlen = 9;

    /* Early check of a partially received client preamble. Strictly speaking,
     * this is not needed save for conformance testing. */
    if (!w->is_client && ps_len(&ps) < http2_client_preamble_g.len + hdrlen) {
        int n = MIN((unsigned)http2_client_preamble_g.len, ps_len(&ps));
        pstream_t tmp = ps_init(ps.p, n);

        THROW_ERR_IF(!ps_memequal(&tmp, http2_client_preamble_g.data, n));
    }

    if (!ps_has(
            &ps, w->is_client ? hdrlen : http2_client_preamble_g.len + hdrlen
        ))
    {
        return w->eof_read || w->sock_err ? -1 : 0;
    }

    /* TODO: rework the main parser to exclude the initial phase parsing. */
    if (w->state == HTTP2_PARSE_PREAMBLE) {
        THROW_ERR_IF(http2_conn_parse_preface(w, &ps) != 0);
        w->state = HTTP2_PARSE_INIT_SETTINGS_HDR;
    }
    THROW_ERR_IF(http2_conn_parse_init_settings_hdr(w, &ps) != 0);
    w->state = HTTP2_PARSE_PAYLOAD;
    sb_skip_upto(&w->ibuf, ps.p);
    return 1;
}

static int
http2_conn_on_preface_wait(el_t evh, int fd, short events, data_t priv)
{
    http2_conn_t *w = priv.ptr;
    int rc;

    if (events == EL_EVENTS_NOACT) {
        return http2_conn_close_preface_wait_timeout(&w);
    }

    if (events & POLLIN) {
        http2_conn_read(w, fd);
    }

    /* Write our preface to the socket (if still in buffer). */
    /* XXX: Not all servers send their preface right after they accept the
     * connection. Some wait to receive from the client to send their preface.
     */
    http2_conn_write(w, fd);

    if (w->sock_err) {
        return http2_conn_close_preface_wait_socket_error(&w);
    }

    rc = http2_conn_check_preface(w);

    if (rc < 0) {
        return http2_conn_close_invalid_preface(&w);
    }

    if (rc == 0) { /* In progress (wait for the connection preface). */
        int mask = POLLIN;

        if (!ob_is_empty(&w->ob) || (w->ssl && SSL_want_write(w->ssl))) {
            mask |= POLLOUT;
        }
        el_fd_set_mask(evh, mask);
        return 0;
    }

    http2_conn_process_state_change_preface_received(w);
    http2_conn_process_input_buffer(w);

    el_fd_set_hook(evh, &http2_conn_on_event);
    return http2_conn_on_event(evh, fd, events & ~POLLIN, priv);
}

static lstr_t t_http2_get_sock_address(http2_conn_t *w)
{
    return t_get_sock_address(el_fd_get_fd(w->ev));
}

static lstr_t t_http2_get_peer_address(http2_conn_t *w)
{
    return t_get_peer_address(el_fd_get_fd(w->ev));
}

static int http2_conn_tls_handshake(http2_conn_t *w, el_t evh, int fd)
{
    switch (ssl_do_handshake(w->ssl, evh, fd, NULL)) {
    case SSL_HANDSHAKE_SUCCESS:
        return 1;
    case SSL_HANDSHAKE_PENDING:
        return 0;
    case SSL_HANDSHAKE_CLOSED:
        break;
    case SSL_HANDSHAKE_ERROR: {
        t_scope;

        if (w->is_client) {
            logger_error(
                &_G.logger,
                "HTTP2 client `%*pM`: ssl handshake error with server `%*pM`",
                LSTR_FMT_ARG(t_http2_get_sock_address(w)),
                LSTR_FMT_ARG(t_http2_get_peer_address(w))
            );
        } else {
            logger_error(
                &_G.logger,
                "HTTP2 server `%*pM`: ssl handshake error from client `%*pM`",
                LSTR_FMT_ARG(t_http2_get_sock_address(w)),
                LSTR_FMT_ARG(t_http2_get_peer_address(w))
            );
        }
        break;
    }
    }
    return -1;
}

/* RFC9113 §3.4. HTTP/2 Connection Preface */
static int http2_conn_pack_preface(http2_conn_t *w)
{
    /* TODO: To rework. */
    /* As client: this writes the connection preface to w->ob. */
    http2_conn_process_input_buffer(w);
    RETHROW(w->state != HTTP2_PARSE_PREAMBLE);
    return 0;
}

static int http2_conn_on_connect(el_t evh, int fd, short events, data_t priv)
{
    http2_conn_t *w = priv.ptr;

    if (events == EL_EVENTS_NOACT) {
        return http2_conn_close_connect_timeout(&w);
    }

    if (w->is_client && !w->connected) {
        int rc = socket_connect_status(fd);

        if (rc < 0) {
            return http2_conn_close_connect_error(&w);
        }
        if (rc == 0) { /* In progress (wait for the socket to be connected) */
            return 0;
        }
    }

    if (!w->connected) {
        http2_conn_process_state_change_socket_connected(w, fd);
    }

    if (w->ssl) {
        int rc = http2_conn_tls_handshake(w, evh, fd);

        if (rc < 0) {
            return http2_conn_close_tls_handshake_error(&w);
        }
        if (rc == 0) { /* In progress (wait for the tls handshake) */
            return 0;
        }

        if (w->is_client) {
            /* ???: Couldn't this verification be replaced by adding the ssl
             * flag SSL_VERIFY_FAIL_IF_NO_PEER_CERT in httpc_cfg_tls_init to
             * the verify_mode option.
             */
            X509 *cert = SSL_get_peer_certificate(w->ssl);

            if (unlikely(!cert)) {
                return http2_conn_close_tls_no_peer_certificate_error(&w);
            }
            X509_free(cert);
        }
    }

    if (http2_conn_pack_preface(w) < 0) {
        return http2_conn_close_error_pack_preface(&w);
    }

    el_fd_set_hook(evh, &http2_conn_on_preface_wait);
    return http2_conn_on_preface_wait(evh, fd, events, priv);
}

/* }}} */
/* }}} */
/* {{{ HTTP2 Server Adaptation */

typedef struct http2_server_t {
    http2_conn_t *conn;
    httpd_cfg_t *httpd_cfg;
    dlist_t active_httpds;
    dlist_t idle_httpds;
    dlist_t http2_link;
} http2_server_t;

static http2_server_t *http2_server_init(http2_server_t *w)
{
    p_clear(w, 1);
    dlist_init(&w->active_httpds);
    dlist_init(&w->idle_httpds);
    dlist_init(&w->http2_link);
    return w;
}

static void http2_server_wipe(http2_server_t *w)
{
    dlist_remove(&w->http2_link);
    assert(w->httpd_cfg->nb_conns > 0);
    w->httpd_cfg->nb_conns--;
    httpd_cfg_delete(&w->httpd_cfg);
}

GENERIC_NEW(http2_server_t, http2_server);
GENERIC_DELETE(http2_server_t, http2_server);

typedef struct httpd_http2_ctx_t {
    httpd_t *httpd;
    http2_server_t *server;
    dlist_t http2_link;

    /* offset into httpd's ob */
    int http2_sync_mark;
    uint32_t http2_stream_id : 31;
    /* the peer declared a Content-Length; the synthesized message is no
     * witness, one is fabricated for a bodyless POST */
    bool peer_sent_content_length : 1;
} httpd_http2_ctx_t;

static httpd_http2_ctx_t *httpd_http2_ctx_init(httpd_http2_ctx_t *ctx)
{
    p_clear(ctx, 1);
    dlist_init(&ctx->http2_link);
    return ctx;
}

static void httpd_http2_ctx_wipe(httpd_http2_ctx_t *ctx)
{
    dlist_remove(&ctx->http2_link);
}

GENERIC_NEW(httpd_http2_ctx_t, httpd_http2_ctx);
GENERIC_DELETE(httpd_http2_ctx_t, httpd_http2_ctx);

static int
httpd_spawn_as_http2(int fd, sockunion_t *peer_su, httpd_cfg_t *cfg)
{
    http2_server_t *w;
    http2_conn_t *conn;

    conn = http2_conn_new();
    if (cfg->ssl_ctx) {
        conn->ssl = SSL_new(cfg->ssl_ctx);
    }
    conn->settings = http2_default_settings_g;
    /* Advertise (and enforce) a finite concurrency limit on peer streams. */
    OPT_SET(
        conn->settings.max_concurrent_streams,
        HTTP2_LEN_MAX_CONCURRENT_STREAMS
    );
    cfg->nb_conns++;
    fd_set_features(fd, FD_FEAT_TCP_NODELAY);
    conn->ev = el_fd_register(fd, true, POLLIN, http2_conn_on_connect, conn);
    conn->idle_timeout = cfg->noact_delay;
    el_fd_watch_activity(conn->ev, POLLIN, conn->idle_timeout);
    w = http2_server_new();
    w->conn = conn;
    w->httpd_cfg = httpd_cfg_retain(cfg);
    dlist_add_tail(&cfg->http2_httpd_list, &w->http2_link);
    conn->server_ctx = w;
    return 0;
}

static httpd_t *
httpd_spawn_as_http2_stream(http2_server_t *server, uint32_t stream_id)
{
    httpd_t *w;
    httpd_cfg_t *cfg = server->httpd_cfg;
    httpd_http2_ctx_t *http2_ctx;

    w = obj_new_of_class(httpd, cfg->httpd_cls);
    w->use_http2 = true;
    w->cfg = httpd_cfg_retain(cfg);
    w->max_queries = 1;
    dlist_init(&w->httpd_link);
    w->http2_ctx = http2_ctx = httpd_http2_ctx_new();
    http2_ctx->httpd = w;
    http2_ctx->server = server;
    http2_ctx->http2_stream_id = stream_id;
    dlist_add_tail(&server->idle_httpds, &http2_ctx->http2_link);
    return w;
}

/** Streaming Layer Handlers */

static void http2_stream_close_httpd(http2_conn_t *w, http2_stream_t *stream)
{
    httpd_t *httpd;

    if (!stream->http2d_ctx) {
        return;
    }

    httpd = stream->http2d_ctx->httpd;
    stream->http2d_ctx = NULL;
    httpd_http2_ctx_delete(&httpd->http2_ctx);
    obj_release(&httpd);
    httpd_do_close(&httpd);
}

/** Refuse a malformed request with an RST_STREAM(PROTOCOL_ERROR).
 *
 * Sent even after the peer's end of stream, else it waits out its own
 * timeout. The reset closes the stream and drops the httpd.
 */
static void http2_stream_reject_malformed(
    http2_conn_t *w, http2_stream_t *stream, const char *reason
)
{
    if (http2_stream_is_closed(stream)) {
        http2_stream_trace(w, stream, 2, "%s", reason);
        http2_stream_close_httpd(w, stream);
    } else {
        http2_stream_send_reset(w, stream, "%s", reason);
    }
}

/** Parse the octets synthesized in \p httpd->ibuf and drop the consumed ones.
 *
 * Callers appending to ibuf must commit here: undrained octets are re-parsed.
 *
 * \param eos whether the frame ended the stream.
 * \return 0 on success, -1 if the message is malformed or left unfinished.
 */
static int httpd_http2_commit_pending_input(httpd_t *httpd, bool eos)
{
    pstream_t ps = ps_initsb(&httpd->ibuf);
    int res;

    do {
        res = (*httpd_parsers[httpd->state])(httpd, &ps);
    } while (res == PARSE_OK);
    sb_skip_upto(&httpd->ibuf, ps.p);
    THROW_ERR_IF(res < 0);
    /* A stream carries a single query: a complete message ends on CLOSE. */
    THROW_ERR_IF(eos && httpd->state != HTTP_PARSER_CLOSE);
    return 0;
}

static int httpd_unpack_http2_headers(
    httpd_t *w, http2_header_info_t *info, pstream_t headerlines, bool eos
)
{
    sb_t *ibuf = &w->ibuf;
    enum http_parser_state state = w->state;

    switch (state) {
    case HTTP_PARSER_IDLE:
        if (!info->method.s) {
            return -1;
        }
        w->http2_ctx->peer_sent_content_length = !!info->content_length.s;
        sb_addf(
            ibuf, "%*pM %*pM HTTP/1.1\r\n", LSTR_FMT_ARG(info->method),
            LSTR_FMT_ARG(info->path)
        );
        if (!(info->flags & HTTP2_HDR_FLAG_HAS_HOST)) {
            /* Host: is missing, copy it from :authority. */
            sb_addf(ibuf, "Host: %pL\r\n", &info->authority);
        } else {
            /* Host: is in headers: RFC9113 must equal to :authority. */
            /* TODO: check for equality with normalization */
        }
        sb_add_ps(ibuf, headerlines);
        switch (http_get_token_ps(ps_initlstr(&info->method))) {
        case HTTP_TK_POST:
        case HTTP_TK_PUT:
        case HTTP_TK_PATCH:
            if (!info->content_length.s) {
                lstr_t zero_clen_hdr = LSTR("Content-Length: 0\r\n");
                lstr_t chunked_te_hdr =
                    LSTR("Transfer-Encoding: chunked\r\n");

                sb_add_lstr(ibuf, eos ? zero_clen_hdr : chunked_te_hdr);
            }
            break;
        default:
            break;
        }
        sb_adds(ibuf, "\r\n");
        break;
    case HTTP_PARSER_CHUNK_HDR:
    case HTTP_PARSER_BODY:
    case HTTP_PARSER_CLOSE:
        /* Trailer section: ends the message, no pseudo-header (rfc 9113 8.1).
         * Its fields are dropped, as httpd_parse_chunk_trailer() stores none
         * either. */
        THROW_ERR_UNLESS(eos);
        THROW_ERR_IF(
            info->flags &
            ~(HTTP2_HDR_FLAG_HAS_REGULAR_HEADERS |
              HTTP2_HDR_FLAG_HAS_CONTENT_LENGTH | HTTP2_HDR_FLAG_HAS_HOST)
        );
        if (state == HTTP_PARSER_CHUNK_HDR) {
            /* Only a chunked body has framing left to close. */
            sb_adds(ibuf, "0\r\n\r\n");
        }
        break;
    default:
        return -1;
    }
    return 0;
}

static void http2_stream_on_accept(http2_conn_t *conn, http2_stream_t *stream)
{
    httpd_t *httpd;

    http2_server_t *server = conn->server_ctx;

    assert(!stream->http2d_ctx);
    httpd = httpd_spawn_as_http2_stream(server, stream->id);
    stream->http2d_ctx = httpd->http2_ctx;

    obj_retain(httpd);
}

static void http2_stream_on_headers_server(
    http2_conn_t *conn, http2_stream_t *stream, http2_header_info_t *info,
    pstream_t headerlines, bool eos
)
{
    httpd_t *httpd = stream->http2d_ctx->httpd;

    if (httpd_unpack_http2_headers(httpd, info, headerlines, eos) < 0) {
        http2_stream_reject_malformed(
            conn, stream, "malformed request [invalid headers]"
        );
        return;
    }
    if (httpd_http2_commit_pending_input(httpd, eos) < 0) {
        http2_stream_reject_malformed(
            conn, stream, "malformed request [incomplete message]"
        );
    }
}

static void http2_stream_on_data_server(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
)
{
    httpd_t *httpd = stream->http2d_ctx->httpd;

    if (ps_done(&data) && !eos) {
        /* Neither body nor end of body. */
        return;
    }
    switch (httpd->state) {
    case HTTP_PARSER_BODY: {
        pstream_t ps;
        int len;

        sb_add_ps(&httpd->ibuf, data);
        ps = ps_initsb(&httpd->ibuf);
        len = ps_len(&ps);
        if (httpd->chunk_length == len) {
            /* XXX: ensure that the last call to httpd_parse_body happens only
             * when eos arrives, possibly later in a 0-payload DATA frame. */
            if (!eos) {
                if (len <= 1) {
                    return;
                }
                __ps_clip(&ps, --len);
            }
        } else if (httpd->chunk_length < len) {
            /* mismatch: DATA frames > content-length */
            http2_stream_reject_malformed(
                w, stream, "malformed request [DATA > Content-Length]"
            );
            return;
        }
        switch (httpd_parse_body(httpd, &ps)) {
        case PARSE_MISSING_DATA:
            assert(httpd->state == HTTP_PARSER_BODY);
            sb_skip_upto(&httpd->ibuf, ps.p);
            if (eos) {
                /* mismatch: content-length > DATA frames.*/
                http2_stream_reject_malformed(
                    w, stream, "malformed request [Content-Length > DATA]"
                );
            }
            return;
        case PARSE_OK:
            assert(httpd->state == HTTP_PARSER_CLOSE);
            assert(ps_done(&ps));
            assert(eos);
            sb_skip_upto(&httpd->ibuf, ps.p);
            return;
        case PARSE_ERROR:
            http2_stream_reject_malformed(
                w, stream,
                "malformed request [invalid payload format or compression]"
            );
            return;
        default:
            assert(0 && "unexpected result from httpd_parse_body");
            return;
        }
    }
    case HTTP_PARSER_CHUNK_HDR:
        if (!ps_done(&data)) {
            char hdr[12];

            http_chunk_patch(NULL, hdr, ps_len(&data));
            sb_add(&httpd->ibuf, hdr + 2, 10);
            sb_add_ps(&httpd->ibuf, data);
            sb_adds(&httpd->ibuf, "\r\n");
        }
        if (eos) {
            /* eos is the only delimiter here: close the chunked body. */
            sb_adds(&httpd->ibuf, "0\r\n\r\n");
        }
        if (httpd_http2_commit_pending_input(httpd, eos) < 0) {
            http2_stream_reject_malformed(
                w, stream, "malformed request [invalid chunked body]"
            );
        }
        return;
    case HTTP_PARSER_CLOSE:
        /* An empty DATA frame only adds its eos. A payload beyond a declared
         * Content-Length is malformed (rfc 9113 8.1.1); with none declared,
         * refusing it would drop the response. */
        if (!ps_done(&data) && httpd->http2_ctx->peer_sent_content_length) {
            http2_stream_reject_malformed(
                w, stream, "malformed request [DATA > Content-Length]"
            );
        }
        return;
    default:
        /* ibuf is committed in full, so the parser is never mid-message. */
        http2_stream_reject_malformed(
            w, stream, "malformed request [DATA in an unexpected state]"
        );
        return;
    }
}

static void http2_stream_on_reset_server(
    http2_conn_t *w, http2_stream_t *stream, bool remote
)
{
    http2_stream_close_httpd(w, stream);
}

/** Extract code/headerline from an upstream server (httpd) response in \p
 * chunk.
 *
 * Note: non-defensive parsing due to hypotheses about the way our HTTP/1.x
 * code works (see above). These hypotheses are guarded by assertions for now.
 *
 * FIXME: add unit tests to verify our hypotheses OR use defensive parsing.
 */
static void http_get_http2_response_hdrs(
    pstream_t *chunk, lstr_t *code, pstream_t *headerlines
)
{
    byte *p;
    pstream_t line;
    pstream_t control;

    p = memmem(chunk->p, ps_len(chunk), "\r\n\r\n", 4);
    assert(p);
    control = __ps_get_ps_upto(chunk, p + 2);
    __ps_skip(chunk, 2);
    p = memmem(control.p, ps_len(&control), "\r\n", 2);
    assert(p);
    line = __ps_get_ps_upto(&control, p);
    __ps_skip(&control, 2);
    __ps_skip(&line, sizeof("HTTP/1.x ") - 1);
    *code = LSTR_INIT_V(line.s, 3);
    __ps_skip(&line, 3);
    *headerlines = control;
}

static void http2_conn_assert_idle_httpd_invariants(httpd_t *nonnull httpd)
{
#ifndef NDEBUG
    assert(httpd->http2_ctx->http2_stream_id);
    /* don't support chunked httpd ob (yet) */
    assert(htlist_is_empty(&httpd->ob.chunks_list));
    /* one unique (non-answered) query or none if already answered. */
    assert(dlist_is_empty_or_singular(&httpd->query_list));
    if (ob_is_empty(&httpd->ob)) {
        /* no response was written yet */
        httpd_query_t *q;

        assert(dlist_is_singular(&httpd->query_list));
        q = dlist_first_entry(&httpd->query_list, httpd_query_t, query_link);
        assert(!q->hdrs_done);
    }
#endif
}

/* Stream the response of idle httpd (headers are not sent yet) */
static void http2_conn_stream_idle_httpd(http2_conn_t *w, httpd_t *httpd)
{
    http2_server_t *ctx = w->server_ctx;
    http2_stream_t *stream;
    pstream_t chunk;
    lstr_t code;
    pstream_t headerlines;
    int clen;
    httpd_http2_ctx_t *http2_ctx = httpd->http2_ctx;

    http2_conn_assert_idle_httpd_invariants(httpd);

    if (ob_is_empty(&httpd->ob)) {
        /* httpd ob is empty: the current query is not answered yet. */
        return;
    }

    stream = http2_stream_get(w, http2_ctx->http2_stream_id);
    chunk = ps_initsb(&httpd->ob.sb);
    http_get_http2_response_hdrs(&chunk, &code, &headerlines);
    http2_stream_send_response_headers(
        w, stream, code, headerlines, http2_ctx, &clen
    );
    /* TODO: support 1xx informational responses (100-continue) */
    assert(clen >= 0 && "TODO: support chunked responses");
    http2_ctx->http2_sync_mark = clen;
    OB_WRAP(sb_skip_upto, &httpd->ob, chunk.p);
    if (!clen) {
        /* headers-only response (no-payload). */
        assert(ob_is_empty(&httpd->ob));
        assert(stream->events & HTTP2_STREAM_EV_EOS_SENT);
        /* XXX: dropped even when the peer has not ended its stream, so its
         * remaining frames get a "stream cancelled". Keeping it needs a third
         * state in the idle/active lists: an answered httpd breaks the idle
         * invariant that an empty ob implies an unanswered query. */
        http2_stream_close_httpd(w, stream);
        return;
    }
    /* httpd becomes active: payload streaming phase (DATA). */
    dlist_move_tail(&ctx->active_httpds, &http2_ctx->http2_link);
}

static void http2_conn_assert_active_httpd_invariants(httpd_t *nonnull httpd)
{
#ifndef NDEBUG
    assert(httpd->http2_ctx->http2_stream_id);
    /* We don't support chunked httpd ob (yet) */
    assert(htlist_is_empty(&httpd->ob.chunks_list));
    /* We don't support chunked upstream responses yet */
    assert(httpd->http2_ctx->http2_sync_mark == httpd->ob.length);
#endif
}

/** Stream the response of active httpd (payload sending).
 * \param max_sz: max size of data to send in this sending opportunity.
 */
static void
http2_conn_stream_active_httpd(http2_conn_t *w, httpd_t *httpd, int max_sz)
{
    httpd_http2_ctx_t *http2_ctx = httpd->http2_ctx;
    uint32_t stream_id = http2_ctx->http2_stream_id;
    http2_stream_t *stream;
    pstream_t chunk;
    int len;
    bool eos;

    /* Calling code: max_sz must not exceed connection send window. */
    assert(max_sz <= w->send_window);
    http2_conn_assert_active_httpd_invariants(httpd);

    stream = http2_stream_get(w, stream_id);
    len = MIN3(http2_ctx->http2_sync_mark, stream->send_window, max_sz);
    if (len <= 0) {
        return;
    }
    chunk = ps_initsb(&httpd->ob.sb);
    __ps_clip(&chunk, len);
    http2_ctx->http2_sync_mark -= len;
    eos = http2_ctx->http2_sync_mark == 0;
    http2_stream_send_data(w, stream, chunk, eos);
    OB_WRAP(sb_skip, &httpd->ob, len);
    if (eos) {
        /* No more data to send and stream was ended from our side. */
        assert(ob_is_empty(&httpd->ob));
        assert(stream->events & HTTP2_STREAM_EV_EOS_SENT);
        if (stream->events & HTTP2_STREAM_EV_EOS_RECV) {
            http2_stream_close_httpd(w, stream);
        } else {
            /* Early response case: (usually an error response) */
        }
    }
}

static void http2_conn_on_streams_can_write_server(http2_conn_t *w)
{
    http2_server_t *ctx = w->server_ctx;
    dlist_t *httpds;
    bool can_progress;

    httpds = &ctx->idle_httpds;
    dlist_for_each_entry(httpd_http2_ctx_t, httpd, httpds, http2_link) {
        http2_conn_stream_idle_httpd(w, httpd->httpd);
    }
    httpds = &ctx->active_httpds;
    do {
#define OB_SEND_ALLOC (8 << 10)
#define OB_HIGH_MARK (1 << 20)
        /* A simple DATA send "scheduling" algorithm for active streams as we
         * don't have a sophisticated frame-aware scheduler:
         *  - To be fair, we allow each stream to send (i.e., output) up to
         *    OB_SEND_ALLOC per each opportunity.
         *  - We iterate over streams and continue this as long as one of
         *    them can progress.
         *  - However, we stop this once we have exceeded the OB_HIGH_MARK in
         *    the conn buffer.
         *  - This done because we don't want to delay too much the writing of
         *    generated responses to the underlying socket (e.g., acks to
         *    PING or SETTINGS in subsequent event callbacks to
         *    http2_conn_on_event().
         */
        can_progress = false;

        dlist_for_each_entry(httpd_http2_ctx_t, httpd, httpds, http2_link) {
            int ob_len = w->ob.length;
            int len;

            if (ob_len >= OB_HIGH_MARK || w->send_window <= 0) {
                can_progress = false;
                break;
            }
            len = MIN(w->send_window, OB_SEND_ALLOC);
            http2_conn_stream_active_httpd(w, httpd->httpd, len);
            if (w->ob.length - ob_len >= len) {
                can_progress = true;
            }
        }
#undef OB_HIGH_MARK
#undef OB_SEND_ALLOC
    } while (can_progress);
}

static void http2_conn_on_close_server(http2_conn_t *w)
{
    http2_server_delete(&w->server_ctx);
}

static void http2_close_servers(httpd_cfg_t *cfg)
{
    dlist_t *servers = &cfg->http2_httpd_list;

    dlist_for_each_entry(http2_server_t, server, servers, http2_link) {
        http2_conn_t *w = server->conn;

        if (!w || !w->ev) {
            continue;
        }
        w->send_goaway = true;
        el_fd_set_mask(w->ev, POLLINOUT);
    }
}

static lstr_t t_httpd_http2_ctx_get_sock_address(httpd_http2_ctx_t *ctx)
{
    return t_http2_get_sock_address(ctx->server->conn);
}

static lstr_t t_httpd_http2_ctx_get_peer_address(httpd_http2_ctx_t *ctx)
{
    return t_http2_get_peer_address(ctx->server->conn);
}

/* }}} */
/* {{{ HTTP2 Client Adaptation */

static uint32_t peer_hash(const qhash_t *qh, const sockunion_t *su)
{
    return sockunion_hash(su);
}

static bool
peer_equals(const qhash_t *qh, const sockunion_t *su1, const sockunion_t *su2)
{
    return sockunion_equal(su1, su2);
}

qm_kvec_t(
    qhttp2_clients, sockunion_t, http2_client_t *, peer_hash, peer_equals
);

typedef struct http2_pool_t {
    qm_t(qhttp2_clients) qclients;
} http2_pool_t;

typedef struct http2_client_t {
    int refcnt;
    http2_conn_t *conn;
    http2_pool_t *pool;
    sockunion_t peer_su;
    dlist_t active_http2c_ctxs;
    dlist_t idle_http2c_ctxs;
} http2_client_t;

/* {{{ http2_pool_t new/init/wipe/delete */

static http2_pool_t *http2_pool_init(http2_pool_t *pool)
{
    p_clear(pool, 1);
    qm_init(qhttp2_clients, &pool->qclients);
    return pool;
}

static void http2_pool_remove_client(http2_client_t *client)
{
    http2_pool_t *pool = client->pool;

    if (pool) {
        qm_del_key(qhttp2_clients, &pool->qclients, &client->peer_su);
        client->pool = NULL;
    }
}

static void http2_pool_wipe(http2_pool_t *pool)
{
    qm_for_each_value(qhttp2_clients, client, &pool->qclients) {
        if (client->pool) {
            http2_pool_remove_client(client);
        }
    }
    qm_wipe(qhttp2_clients, &pool->qclients);
}

GENERIC_NEW(http2_pool_t, http2_pool);
GENERIC_DELETE(http2_pool_t, http2_pool);

/* }}} */
/* {{{ http2_client_t new/init/wipe/delete */

static http2_client_t *http2_client_init(http2_client_t *ctx)
{
    p_clear(ctx, 1);
    dlist_init(&ctx->active_http2c_ctxs);
    dlist_init(&ctx->idle_http2c_ctxs);
    return ctx;
}

static void http2_client_wipe(http2_client_t *ctx)
{
    assert(dlist_is_empty(&ctx->active_http2c_ctxs));
    assert(dlist_is_empty(&ctx->idle_http2c_ctxs));

    if (ctx->pool) {
        http2_pool_remove_client(ctx);
    }
}

DO_REFCNT(http2_client_t, http2_client);

/* }}} */

static http2_pool_t *http2_pool_get(httpc_cfg_t *cfg)
{
    if (!cfg->http2_pool) {
        cfg->http2_pool = http2_pool_new();
    }
    return cfg->http2_pool;
}

static http2_conn_t *
http2_conn_connect_client_as(const sockunion_t *su, httpc_cfg_t *cfg)
{
    http2_conn_t *w;
    int flags = O_NONBLOCK | FD_FEAT_TCP_NODELAY;
    int fd;

    fd = RETHROW_NP(
        connectx_as(-1, su, 1, NULL, SOCK_STREAM, IPPROTO_TCP, flags, 0)
    );
    w = http2_conn_new();
    if (cfg->ssl_ctx) {
        w->ssl = SSL_new(cfg->ssl_ctx);
        httpc_set_sni(w->ssl, cfg->tls_server_name);
    }
    w->is_client = true;
    w->settings = http2_default_settings_g;
    w->idle_timeout = cfg->noact_delay;
    w->ev = el_fd_register(fd, true, POLLOUT, &http2_conn_on_connect, w);
    el_fd_watch_activity(w->ev, POLLINOUT, w->idle_timeout);
    return w;
}

static http2_client_t *
http2_pool_get_client(httpc_cfg_t *cfg, const sockunion_t *peer_su)
{
    http2_client_t *client;
    http2_pool_t *pool = http2_pool_get(cfg);
    http2_conn_t *w;
    unsigned pos;

    pos = qm_reserve(qhttp2_clients, &pool->qclients, peer_su, 0);
    if (pos & QHASH_COLLISION) {
        /* We already have a client for this address. */
        pos &= ~QHASH_COLLISION;
        return pool->qclients.values[pos];
    }

    w = http2_conn_connect_client_as(peer_su, cfg);
    if (unlikely(!w)) {
        qm_del_at(qhttp2_clients, &pool->qclients, pos);
        return NULL;
    }

    client = http2_client_new();
    client->pool = pool;
    client->peer_su = *peer_su;
    client->conn = w;
    w->client_ctx = client;

    pool->qclients.values[pos] = client;

    return client;
}

static http2c_ctx_t *
http2c_ctx_register(http2_client_t *client, httpc_t *httpc);

static httpc_t *httpc_connect_as_http2(
    const sockunion_t *su, const sockunion_t *nullable su_src,
    httpc_cfg_t *cfg, httpc_pool_t *pool
)
{
    http2_client_t *client = RETHROW_P(http2_pool_get_client(cfg, su));
    httpc_t *w;

    w = obj_new_of_class(httpc, cfg->httpc_cls);
    w->http2_ctx = http2c_ctx_register(client, w);
    w->connected_as_http2 = true;
    w->cfg = httpc_cfg_retain(cfg);
    w->max_queries = cfg->max_queries;
    w->busy = true;
    if (pool) {
        httpc_pool_attach(w, pool);
    }
    return w;
}

/** Streaming Layer Handlers */

/** Extract headerlines and special values from a downstream client (httpc)
 * request in \p chunk.
 *
 * Note: non-defensive parsing due to hypotheses about the way our HTTP/1.x
 * code works (see above). These hypotheses are guarded by assertions for now.
 *
 * FIXME: add unit tests to verify our hypotheses OR use defensive parsing.
 */
static void http_get_http2_request_hdrs(
    pstream_t *chunk, lstr_t *method, lstr_t *scheme, lstr_t *path,
    lstr_t *authority, pstream_t *headerlines
)
{
    const byte *p;
    pstream_t line;
    pstream_t control;
    pstream_t ps;

    p = memmem(chunk->p, ps_len(chunk), "\r\n\r\n", 4);
    assert(p);
    control = __ps_get_ps_upto(chunk, p + 2);
    __ps_skip(chunk, 2);
    p = memmem(control.p, ps_len(&control), "\r\n", 2);
    assert(p);
    line = __ps_get_ps_upto(&control, p);
    __ps_skip(&control, 2);
    __ps_shrink(&line, sizeof(" HTTP/1.1") - 1);
    p = memchr(line.p, ' ', ps_len(&line));
    assert(p);
    ps = __ps_get_ps_upto(&line, p);
    __ps_skip(&line, 1);
    *method = LSTR_PS_V(&ps);
    if (line.b[0] == '/' || line.b[0] == '*') {
        *scheme = LSTR_NULL_V;
        *authority = LSTR_NULL_V;
    } else {
        assert(line.b[0] == 'h');
        if (line.b[4] == ':') {
            *scheme = LSTR_INIT_V(line.s, 4); /* http */
            __ps_skip(&line, sizeof("http://") - 1);
        } else {
            assert(line.b[5] == ':');
            *scheme = LSTR_INIT_V(line.s, 5); /* https */
            __ps_skip(&line, sizeof("https://") - 1);
        }
        p = memchr(line.p, '/', ps_len(&line));
        assert(p);
        ps = __ps_get_ps_upto(&line, p);
        *authority = LSTR_PS_V(&ps);
    }
    *path = LSTR_PS_V(&line);
    if (!authority->len) {
        /* Get the host line "Host: the-host-value\r\n" */
        p = memmem(control.p, ps_len(&control), "\r\n", 2);
        line = __ps_get_ps_upto(&control, p + 2);
        __ps_skip(&line, strlen("Host: "));
        __ps_shrink(&line, 2);
        *authority = LSTR_PS_V(&line);
    }
    *headerlines = control;
}

/* {{{ HTTP2C CTX */

/*
 *
 * ┌────────┐ non-owning  ┌─────────────────┐         ┌────────────────┐
 * │      p1├─────────────►            owner├─────────►  http2_client  │
 * │ httpc  │             │                 │         │  (http2_conn)  │
 * │        ◄─────────────┤p2               │         └───────┬────────┘
 * └────────┘    owning   │                 │   owning-if-in  │list
 *              (unless   │    http2c_ctx   ◄─────────────────┘
 *           unregistered)│                 │
 *                        │                 │    by_id   ┌─────────────┐
 *                        │                 ├────────────►   stream    │
 *                        │                 │            └──────┬──────┘
 *                        │                 │       non-owning  │
 *                        │                 ◄───────────────────┘
 *                        └─────────────────┘
 */

/** Represent an httpc being transported by the http2 layer. Typically,
 * \p http2c_ctx_t dispatches queries (from httpc) one at a time. Each time,
 * it enters the active state from the idle state by sending headers on an
 * idle stream. When it finishes the current query/stream, it re-enters the
 * idle state. See the state diagram below. */
typedef struct http2c_ctx_t {
    http2_client_t *owner;
    httpc_t *httpc;
    dlist_t link;
    /* The current attached stream if active, 0 otherwise */
    uint32_t stream_id;
    /* The current query_id being dispatch (implies active) */
    unsigned query_id;
    /* Remaining bytes to finish the request payload (offset into httpc.ob) */
    int to_write;
    /* Status of the current query */
    int httpc_status;
    /* True iff calling http1 code that may fire callbacks (implies active) */
    bool http1_firing;
    /* True iff unregistered by httpc_disconnect (disowns httpc) */
    bool unregistered;
    /* True iff the 1st httpc.set_ready after connecting is called */
    bool first_set_ready_called;
} http2c_ctx_t;

static http2c_ctx_t *http2c_ctx_init(http2c_ctx_t *ctx)
{
    p_clear(ctx, 1);
    dlist_init(&ctx->link);
    return ctx;
}

static void http2c_ctx_wipe(http2c_ctx_t *ctx)
{
    dlist_remove(&ctx->link);

    if (ctx->stream_id) {
        http2_conn_t *w = ctx->owner->conn;
        http2_stream_t *stream = http2_stream_get(w, ctx->stream_id);

        /* Detach the ctx (being wiped) from the stream *before* the reset:
         * http2_stream_send_reset_cancel() now also runs
         * http2_stream_on_reset(), which would otherwise re-enter this ctx.
         */
        stream->http2c_ctx = NULL;
        http2_stream_send_reset_cancel(w, stream, "client disconnect");
    }

    if (ctx->unregistered) {
        assert(!ctx->httpc->http2_ctx);
        /* We came here from http2c_ctx_unregister(), so, httpc_disconnect()
         * is being called. As in the case with http1, this means that the
         * httpc is no longer destructible by the lower layer. */
        ctx->httpc->http2_ctx = NULL;
        return;
    }

    assert(ctx == ctx->httpc->http2_ctx);
    /* XXX: We avoid double free corruption by preventing httpc_disconnect()
     * which calls http2c_ctx_unregister() from calling http2c_ctx_delete().
     */
    ctx->httpc->http2_ctx = NULL;
    httpc_pool_detach_closing(ctx->httpc);
    obj_vcall(ctx->httpc, disconnect);
    obj_delete(&ctx->httpc);
}

GENERIC_NEW(http2c_ctx_t, http2c_ctx);
GENERIC_DELETE(http2c_ctx_t, http2c_ctx);

static http2c_ctx_t *
http2c_ctx_register(http2_client_t *client, httpc_t *httpc)
{
    http2c_ctx_t *ctx = http2c_ctx_new();

    ctx->httpc = httpc;
    ctx->owner = client;
    dlist_add_tail(&client->idle_http2c_ctxs, &ctx->link);
    el_fd_set_mask(client->conn->ev, POLLINOUT);

    return ctx;
}

static void http2c_ctx_unregister(http2c_ctx_t * nullable * nonnull ctxp)
{
    http2c_ctx_t *ctx = *ctxp;

    if (!ctx) {
        return;
    }

    *ctxp = NULL;
    ctx->unregistered = true;

    if (ctx->http1_firing) {
        assert(ctx->stream_id);
        assert(ctx->httpc);
        /* We came here from an http1 callback (e.g., httpc_query_on_done()
         * that results in calling httpc_disconnect() via httpc_pool_wipe()).
         * Even, in the http1 mode, this is either an api misuse or
         * unsupported.
         */
        assert(false && "bad use of http api");
        /* TODO: handle unregister upon exiting the http1_firing state */
        return;
    }

    http2c_ctx_delete(&ctx);
}

/* {{{ HTTP2C_CTX STATES */

/*
 * ┌─────────────────────────────────────────────────────────────────────┐
 * │                                                                     │
 * │    │E0                                                              │
 * │    │                                                                │
 * │    │  IDLE                 ACTIVE (OPEN REQUEST)                    │
 * │ ┌──┼───────────┐E1       ┌───────────────────────┐                  │
 * │ │  │           ├─────────►                       │        │X4       │
 * │ │  ▼           │         │      E2               ├──────┐ │E4       │
 * │ │  o           │         │      ─────────┐       │X3    │ │E5       │
 * │ │              │         │               │       │      │ │         │
 * │ │              │         │          ┌────▼────┐  │  ┌───▼─▼─────┐   │
 * │ │              │         │          │ READING │  │  │  CLOSING  │   │
 * │ │         o◄───┼─────────┤          │ STREAM  │  │  └─────┬─────┘   │
 * │ │              │       E3│          └────┬────┘  │        │         │
 * │ │              │       X1│               │       │        │         │
 * │ │              │       X2│     o◄────────┘       │        ▼         │
 * │ │              │         │                       │       DIE        │
 * │ └──────────────┘         └───────────────────────┘                  │
 * │                                                                     │
 * │ EVENTS:                                                             │
 * │                                                                     │
 * │ E0: CONNECT_AS_HTTP2                E3: RESPONSE_CLOSED (EOS)       │
 * │ E1: STREAM_AVAIL (OPEN_REQUEST)     E4: HTTP1_CONN_CLOSE            │
 * │ E2: ON_STREAM_INPUT                 E5: HTTP2_CONN_CLOSE            │
 * │                                                                     │
 * │ X1: READING_ERROR                   X3: WRITING ERROR (BAD HTTP1)   │
 * │ X2: STREAM_RST (BY HTTP2 SUBLAYER)  X4: HTTP1_DISCONNECT            │
 * └─────────────────────────────────────────────────────────────────────┘
 */

/* {{{ Active State */
/* In the active state: the http2c_ctx waits for write opportunities to send
 * request payload while reading response from the attached stream. */

/** Check if current query has gone and return the first one in the list. */
static bool
http2c_ctx_query_has_gone(http2c_ctx_t *ctx, httpc_query_t **first)
{
    httpc_t *w = ctx->httpc;
    httpc_query_t *q = NULL;

    if (!dlist_is_empty(&w->query_list)) {
        q = dlist_first_entry(&w->query_list, httpc_query_t, query_link);
    }

    if (first) {
        *first = q;
    }

    return !q || q->id != ctx->query_id;
}

/* {{{ Active State Transitions */

static bool httpc_ctx_err_bad_parser_state(
    http2c_ctx_t *ctx, int state, bool query_gone, sb_t *err
)
{
    ctx->httpc_status = query_gone ? HTTPC_STATUS_OK : HTTPC_STATUS_INVALID;

    sb_addf(
        err, "bad response: bad parser state %d%s", state,
        query_gone ? " while query gone" : ""
    );
    return true;
}

static bool httpc_ctx_err_bad_data_type(
    http2c_ctx_t *ctx, int state, bool headers, sb_t *err
)
{
    const char *types[2] = {"HEADERS", "DATA"};

    ctx->httpc_status = HTTPC_STATUS_INVALID;
    sb_addf(err, "bad response: %s in state %d", types[headers], state);
    return true;
}

static bool
httpc_ctx_err_parse_error(http2c_ctx_t *ctx, int parse_err, sb_t *err)
{
    ctx->httpc_status = parse_err;
    sb_adds(err, "bad response: parse error");
    return true;
}

static bool httpc_ctx_err_clen_data_mismatch(
    http2c_ctx_t *ctx, bool query_done, sb_t *err
)
{
    ctx->httpc_status = query_done ? HTTPC_STATUS_OK : HTTPC_STATUS_INVALID;
    sb_adds(err, "bad response: mismatch content-length vs DATA frames");
    return true;
}

static bool httpc_ctx_response_done(http2c_ctx_t *ctx, sb_t *err)
{
    ctx->httpc_status = HTTPC_STATUS_OK;
    if (ctx->to_write > 0) {
        /* XXX: early response (normally negative one) received while we
         * have not finished the payload yet. We will reset the stream since
         * there is no point in keep it to send the payload. */
        sb_adds(err, "early response");
    }
    return true;
}

/* }}} */

/** Return true iff done with the stream so the caller must call
 * http2c_ctx_enter_idle() afterwards. */
static bool
http2c_ctx_read(http2c_ctx_t *ctx, bool headers, bool eos, sb_t *err)
{
    httpc_t *w = ctx->httpc;
    pstream_t ps = ps_initsb(&w->ibuf);
    int rc;

    if (http2c_ctx_query_has_gone(ctx, NULL)) {
        return httpc_ctx_err_bad_parser_state(ctx, w->state, true, err);
    }

    if (w->state != HTTP_PARSER_IDLE && w->state != HTTP_PARSER_BODY) {
        return httpc_ctx_err_bad_parser_state(ctx, w->state, false, err);
    }

    if (headers != (w->state == HTTP_PARSER_IDLE)) {
        return httpc_ctx_err_bad_data_type(ctx, w->state, headers, err);
    }

    if (w->state == HTTP_PARSER_BODY) {
        ssize_t plen = ps_len(&ps);

        if (w->chunk_length >= 0) { /* response with definite payload len */
            if (plen > w->chunk_length || (plen < w->chunk_length && eos)) {
                return httpc_ctx_err_clen_data_mismatch(ctx, false, err);
            }
            if (plen == w->chunk_length && !eos && ps_shrink(&ps, 1) < 0) {
                /* XXX: don't parse the last byte of payload (if any) until
                 * eos arrives since empty DATA frames (with or without eos)
                 * are possible. This ensures that parsing query finishes
                 * with the reception of the end of stream. */
                return false;
            }
        } else if (eos) { /* response with indefinite payload len */
            w->chunk_length = plen;
        }
    }

    ctx->http1_firing = true;
    do {
        rc = (*httpc_parsers[w->state])(w, &ps);
    } while (rc == PARSE_OK && eos);
    ctx->http1_firing = false;

    sb_skip_upto(&w->ibuf, ps.s);

    if (rc < 0) {
        return httpc_ctx_err_parse_error(ctx, rc, err);
    }

    if (http2c_ctx_query_has_gone(ctx, NULL)) {
        if (!rc || !eos || w->state != HTTP_PARSER_IDLE || w->ibuf.len) {
            return httpc_ctx_err_bad_parser_state(ctx, w->state, true, err);
        }

        return httpc_ctx_response_done(ctx, err);
    } else if (eos) {
        return httpc_ctx_err_bad_parser_state(ctx, w->state, false, err);
    }

    return false;
}

static void http2c_ctx_write_data(http2c_ctx_t *ctx, int max_sz)
{
    http2_conn_t *w = ctx->owner->conn;
    httpc_t *httpc = ctx->httpc;
    http2_stream_t *stream = http2_stream_get(w, ctx->stream_id);
    pstream_t chunk;
    int len;
    bool eos;

    assert(max_sz <= w->send_window);
    assert(ctx->to_write <= httpc->ob.length);
    assert(htlist_is_empty(&httpc->ob.chunks_list) && "TODO: chunked outbuf");

    if ((len = MIN3(ctx->to_write, stream->send_window, max_sz)) <= 0) {
        return;
    }

    chunk = ps_initsb(&httpc->ob.sb);
    __ps_clip(&chunk, len);
    ctx->to_write -= len;
    assert(ctx->to_write >= 0);
    eos = ctx->to_write <= 0;
    http2_stream_send_data(w, stream, chunk, eos);
    OB_WRAP(sb_skip, &httpc->ob, len);
}

/* }}} */
/* {{{ Idle state */

/* In the idle state: the http2c_ctx wait for an available idle stream to open
 * a request by sending the request headers */

/* Activate ctx by opening a stream to send request headers */
static void http2c_ctx_open_stream(http2c_ctx_t *ctx, httpc_query_t *q)
{
    http2_client_t *client = ctx->owner;
    http2_conn_t *w = client->conn;
    httpc_t *httpc = ctx->httpc;
    http2_stream_t *stream;
    pstream_t chunk;
    lstr_t method;
    lstr_t scheme;
    lstr_t authority;
    lstr_t path;
    pstream_t headerlines;
    int clen;

    ctx->query_id = q->id;
    ctx->stream_id = http2_stream_get_idle(w);

    /** reset parsing/reading state: cf. \p httpc_query_ok() */
    ctx->httpc_status = HTTPC_STATUS_INVALID;
    httpc->state = HTTP_PARSER_IDLE;
    httpc->chunk_length = 0;
    sb_reset(&httpc->ibuf);

    chunk = ps_initsb(&httpc->ob.sb);
    http_get_http2_request_hdrs(
        &chunk, &method, &scheme, &path, &authority, &headerlines
    );
    if (!scheme.len) {
        scheme = w->ssl ? LSTR_IMMED_V("https") : LSTR_IMMED_V("http");
    }

    stream = http2_stream_get(w, ctx->stream_id);
    http2_stream_send_request_headers(
        w, stream, method, scheme, path, authority, headerlines, &clen
    );
    stream->http2c_ctx = ctx;
    assert(clen >= 0 && "TODO: support chunked requests");
    ctx->to_write = clen;
    OB_WRAP(sb_skip_upto, &httpc->ob, chunk.p);

    /* ctx becomes active: open-request state (sending payload) */
    dlist_move_tail(&client->active_http2c_ctxs, &ctx->link);
}

static void http2c_ctx_try_open_stream(http2c_ctx_t *ctx)
{
    httpc_t *httpc = ctx->httpc;
    httpc_query_t *q;

    assert(!ctx->stream_id);

    if (unlikely(!ctx->first_set_ready_called)) {
        obj_vcall(httpc, set_ready, true);
        ctx->first_set_ready_called = true;
    }

    if (dlist_is_empty(&httpc->query_list)) {
        if (!ob_is_empty(&httpc->ob)) {
            logger_warning(&_G.logger, "garbage data in obuf in idle state");
            ob_wipe(&httpc->ob);
            ob_init(&httpc->ob);
        }
        return;
    }

    q = dlist_first_entry(&httpc->query_list, httpc_query_t, query_link);
    if (likely(q->hdrs_done)) {
        http2c_ctx_open_stream(ctx, q);
    }
}

static void http2c_ctx_try_reset_query(http2c_ctx_t *ctx)
{
    int status = ctx->httpc_status;
    httpc_query_t *q = NULL;

    if (http2c_ctx_query_has_gone(ctx, &q)) {
        if (status < 0) {
            logger_warning(
                &_G.logger, "bad http2c state: %s query to reset",
                q ? "bad" : "no"
            );
        }
        return; /* normal case: query was done successfully. */
    }

    assert(q->id == ctx->query_id); /* query is not gone (still the 1st) */

    if (status >= 0) {
        logger_warning(&_G.logger, "bad http2c state: bad httpc status");
        status = HTTPC_STATUS_INVALID;
    }

    ctx->http1_firing = true;
    httpc_query_on_done(q, status);
    ctx->http1_firing = false;
}

/** Release the attached stream and cause \p *ctxp to go idle.
 * XXX. Always nullifies the caller pointer. */
static void http2c_ctx_enter_idle(http2c_ctx_t * nonnull * nonnull ctxp)
{
    http2c_ctx_t *ctx = *ctxp;

    /* XXX. caller should no longer have access to the object */
    *ctxp = NULL;
    assert(ctx->stream_id);

    http2c_ctx_try_reset_query(ctx);

    /* XXX. we may have unfinished request if stream was reset */
    if (ctx->to_write > 0) { /* unfinished payload? */
        int len = MIN(ctx->to_write, ctx->httpc->ob.length);

        OB_WRAP(sb_skip, &ctx->httpc->ob, len); /* skip the leftover */
    }

    dlist_move_tail(&ctx->owner->idle_http2c_ctxs, &ctx->link);
    ctx->stream_id = 0;

    if (unlikely(ctx->httpc->connection_close)) {
        if (dlist_is_empty(&ctx->httpc->query_list)) {
            http2c_ctx_delete(&ctx);
        }
    }
}

/* }}} */
/* }}} */
/* }}} */

static void http2_stream_on_headers_client(
    http2_conn_t *w, http2_stream_t *stream, http2_header_info_t *info,
    pstream_t headerlines, bool eos
)
{
    httpc_t *httpc = stream->http2c_ctx->httpc;
    SB_1k(err);

    if (httpc->state == HTTP_PARSER_IDLE) {
        sb_addf(
            &httpc->ibuf, "HTTP/1.1 %pL Nothing But Code\r\n", &info->status
        );
        sb_add_ps(&httpc->ibuf, headerlines);
        sb_add(&httpc->ibuf, "\r\n", 2);
    }

    if (http2c_ctx_read(stream->http2c_ctx, true, eos, &err)) {
        /* we are done with stream. */
        http2c_ctx_enter_idle(&stream->http2c_ctx);
        http2_stream_send_reset_cancel(w, stream, "%pL", &err);
    }
}

static void http2_stream_on_data_client(
    http2_conn_t *w, http2_stream_t *stream, pstream_t data, bool eos
)
{
    httpc_t *httpc = stream->http2c_ctx->httpc;
    SB_1k(err);

    sb_add_ps(&httpc->ibuf, data);

    if (http2c_ctx_read(stream->http2c_ctx, false, eos, &err)) {
        /* we are done with stream. */
        http2c_ctx_enter_idle(&stream->http2c_ctx);
        http2_stream_send_reset_cancel(w, stream, "%pL", &err);
    }
}

static void http2_stream_on_reset_client(
    http2_conn_t *w, http2_stream_t *stream, bool remote
)
{
    stream->http2c_ctx->httpc_status = HTTPC_STATUS_INVALID;
    http2c_ctx_enter_idle(&stream->http2c_ctx);
}

static void http2_conn_on_streams_can_write_client(http2_conn_t *w)
{
    http2_client_t *client = w->client_ctx;
    dlist_t *httpcs;
    bool can_progress;

    httpcs = &client->idle_http2c_ctxs;
    dlist_for_each_entry(http2c_ctx_t, ctx, httpcs, link) {
        http2c_ctx_try_open_stream(ctx);
    }
    httpcs = &client->active_http2c_ctxs;
    do {
#define OB_SEND_ALLOC (8 << 10)
#define OB_HIGH_MARK (1 << 20)
        /* XXX: see http2_conn_on_streams_can_write_server() */
        can_progress = false;

        dlist_for_each_entry(http2c_ctx_t, ctx, httpcs, link) {
            int ob_len = w->ob.length;
            int len;

            if (ob_len >= OB_HIGH_MARK || w->send_window <= 0) {
                can_progress = false;
                break;
            }
            len = MIN(w->send_window, OB_SEND_ALLOC);
            http2c_ctx_write_data(ctx, len);
            if (w->ob.length - ob_len >= len) {
                can_progress = true;
            }
        }
#undef OB_HIGH_MARK
#undef OB_SEND_ALLOC
    } while (can_progress);
}

static void http2_conn_close_http2c_ctxs(http2_client_t *client)
{
    dlist_t *ctxs;

    assert(dlist_is_empty(&client->active_http2c_ctxs));
    ctxs = &client->idle_http2c_ctxs;
    dlist_for_each_entry(http2c_ctx_t, ctx, ctxs, link) {
        http2c_ctx_delete(&ctx);
    }
}

static void http2_conn_on_close_client(http2_conn_t *w)
{
    if (w->client_ctx) {
        http2_pool_remove_client(w->client_ctx);
        http2_conn_close_http2c_ctxs(w->client_ctx);
        http2_client_delete(&w->client_ctx);
    }
}

static void http2_conn_on_connect_error(http2_conn_t *w, int errnum)
{
    if (w->is_client) {
        http2_client_t *client = w->client_ctx;

        if (client) {
            dlist_t *ctxs = &client->idle_http2c_ctxs;

            assert(dlist_is_empty(&client->active_http2c_ctxs));
            dlist_for_each_entry(http2c_ctx_t, ctx, ctxs, link) {
                httpc_on_connect_error(ctx->httpc, errnum);
            }
        }
    }
}

void httpc_close_http2_pool(httpc_cfg_t *cfg)
{
    if (!cfg->http2_pool) {
        return;
    }
    qm_for_each_value(qhttp2_clients, client, &cfg->http2_pool->qclients) {
        http2_conn_t *conn = client->conn;

        http2_pool_remove_client(client);
        /* Force-close connections still in TCP CONNECTING state: they have
         * no streams and will never progress to the GOAWAY exchange, so they
         * would otherwise linger in the event loop until the noact timer
         * fires.  Connected connections close gracefully via send_goaway.
         * Use a local copy: http2_conn_close() frees client through
         * http2_conn_on_close_client(). */
        if (!conn->connected) {
            http2_conn_close(&conn);
            continue;
        }
        conn->send_goaway = true;
        conn->async_write = true;
        http2_conn_trace(conn, 4, "send goaway");
        el_fd_set_mask(conn->ev, POLLINOUT);
    }
    http2_pool_delete(&cfg->http2_pool);
}

static void httpc_http2_set_mask(httpc_t *w)
{
    http2_conn_t *conn;

    if (!w->http2_ctx || !w->http2_ctx->owner) {
        return;
    }

    conn = w->http2_ctx->owner->conn;
    if (!ob_is_empty(&w->ob)) {
        conn->async_write = true;
    }
    el_fd_set_mask(conn->ev, POLLINOUT);
}

static void httpd_http2_set_mask(httpd_t *w)
{
    http2_conn_t *conn;

    if (!w->http2_ctx || !w->http2_ctx->server) {
        return;
    }
    conn = w->http2_ctx->server->conn;

    if (!ob_is_empty(&w->ob)) {
        conn->async_write = true;
    }
    el_fd_set_mask(conn->ev, POLLINOUT);
}

/* }}} */
/* }}} */
/* {{{ HTTP Module */

static int http_initialize(void *arg)
{
    const char *ssl_keylog_file_path = getenv("SSLKEYLOGFILE");

    if (ssl_keylog_file_path && strlen(ssl_keylog_file_path)) {
        _G.ssl_keylog_file_path = strdup(ssl_keylog_file_path);
    }

    return 0;
}

static int http_shutdown(void)
{
    p_delete(&_G.ssl_keylog_file_path);

    return 0;
}

MODULE_DEFINE(http) {
    MODULE_DEPENDS_ON(ssl);
}

/* }}} */
/* Tests {{{ */

#include <lib-common/z.h>
#include <locale.h>

static bool has_reply_g;
static http_code_t code_g;
static sb_t body_g;
static httpc_query_t zquery_g;
static el_t zel_server_g;
static el_t zel_client_g;
static httpc_cfg_t zcfg_g;
static httpc_status_t zstatus_g;
static httpc_t *zhttpc_g;
static sb_t zquery_sb_g;

static int z_reply_100(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        char reply[] = "HTTP/1.1 100 Continue\r\n\r\n"
                       "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\n"
                       "Coucou";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_keep(el_t el, int fd, short mask, data_t data)
{
    sb_reset(&zquery_sb_g);
    if (sb_read(&zquery_sb_g, fd, BUFSIZ) > 0) {
        char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\n"
                       "Coucou";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_gzip_empty(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        char reply[] = "HTTP/1.1 202 Accepted\r\n"
                       "Content-Encoding: gzip\r\n"
                       "Content-Length: 0\r\n"
                       "\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int
z_reply_close_without_content_length(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        char reply[] = "HTTP/1.1 200 OK\r\n\r\n"
                       "Plop";
        char s[8192];

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
        fd_set_features(fd, O_NONBLOCK);
        for (int i = 0; i < 4096; i++) {
            ssize_t len = ssizeof(s);
            char *ptr = s;

            memset(s, 'a' + (i % 26), sizeof(s));
            while (len > 0) {
                ssize_t res;

                if ((res = write(fd, ptr, len)) <= 0) {
                    if (res < 0 && !ERR_RW_RETRIABLE(errno)) {
                        logger_panic(&_G.logger, "write error: %m");
                    }
                    el_fd_loop(zhttpc_g->ev, 10, EV_FDLOOP_HANDLE_TIMERS);
                    continue;
                }
                ptr += res;
                len -= res;
            }
        }
        el_unregister(&zel_client_g);
    }
    return 0;
}

static int z_reply_no_content(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        char reply[] = "HTTP/1.1 204 No Content\r\n\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_chunked_bad_size(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        /* The chunk-size 0x80000000 does not fit in a signed 32-bit int: if
         * accepted it wraps to a negative chunk length and the body parser
         * performs an out-of-bounds read. It must be rejected instead. */
        char reply[] = "HTTP/1.1 200 OK\r\n"
                       "Transfer-Encoding: chunked\r\n"
                       "\r\n"
                       "80000000\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_reason_ctl(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        /* A control character (0x01) in the status reason phrase. */
        char reply[] = "HTTP/1.1 200 O\001K\r\n"
                       "Content-Length: 0\r\n"
                       "\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_header_ctl(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        /* A control character (0x01) in a response header value. */
        char reply[] = "HTTP/1.1 200 OK\r\n"
                       "X-Bad: a\001b\r\n"
                       "Content-Length: 0\r\n"
                       "\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_negative_clen(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        /* A negative Content-Length is not 1*DIGIT and must be rejected: read
         * verbatim it yields a negative body length (chunk_length). */
        char reply[] = "HTTP/1.1 200 OK\r\n"
                       "Content-Length: -5\r\n"
                       "\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_reply_dup_clen(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        /* Duplicate Content-Length makes the body length ambiguous (response
         * splitting); it must be rejected. */
        char reply[] = "HTTP/1.1 200 OK\r\n"
                       "Content-Length: 0\r\n"
                       "Content-Length: 0\r\n"
                       "\r\n";

        IGNORE(xwrite(fd, reply, sizeof(reply) - 1));
    }
    return 0;
}

static int z_read_nothing(el_t el, int fd, short mask, data_t data)
{
    /* Never consume a single byte: the connection stays alive at the TCP
     * level, but the peer's receive window closes for good. */
    el_fd_set_mask(el, 0);
    return 0;
}

/* Big enough to be flushed to the user before its end: it is the default
 * on_data_threshold. */
#define Z_SPLIT_CHUNK_LEN (16 << 10)

static void z_write_chunk_end(el_t ev, data_t data)
{
    /* The last byte of the chunk, and the first byte of its CRLF only. */
    IGNORE(xwrite(data.u32, "a\r", 2));
}

static void z_write_chunk_last(el_t ev, data_t data)
{
    char last[] = "\n0\r\n\r\n";

    IGNORE(xwrite(data.u32, last, sizeof(last) - 1));
}

/* Write all the data of the chunk but its last byte, then the rest in two
 * steps: the reader sees the end of the chunk with a lone CR. */
static void z_write_split_chunk(int fd)
{
    char chunk[Z_SPLIT_CHUNK_LEN - 1];

    memset(chunk, 'a', sizeof(chunk));
    IGNORE(xwrite(fd, chunk, sizeof(chunk)));
    el_timer_register_d(20, 0, 0, &z_write_chunk_end, DATA_U32(fd));
    el_timer_register_d(40, 0, 0, &z_write_chunk_last, DATA_U32(fd));
}

static int z_reply_chunk_split_crlf(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        char head[] = "HTTP/1.1 200 OK\r\n"
                      "Transfer-Encoding: chunked\r\n"
                      "\r\n"
                      "4000\r\n";

        IGNORE(xwrite(fd, head, sizeof(head) - 1));
        z_write_split_chunk(fd);
    }
    return 0;
}

/* The reply_no_space test sets the reply. */
static const char *z_no_space_reply_g;

static int z_reply_no_space(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 1000) > 0) {
        IGNORE(xwrite(fd, z_no_space_reply_g, strlen(z_no_space_reply_g)));
    }
    return 0;
}

static int z_accept(el_t el, int fd, short mask, data_t data)
{
    int (*query_cb)(el_t, int, short, data_t) = data.ptr;
    int client = acceptx(fd, 0);

    if (client >= 0) {
        zel_client_g = el_fd_register(client, true, POLLIN, query_cb, NULL);
    }
    return 0;
}

static int z_query_on_hdrs(httpc_query_t *q)
{
    code_g = q->qinfo->code;
    return 0;
}

static int z_query_on_data(httpc_query_t *q, pstream_t ps)
{
    sb_add(&body_g, ps.s, ps_len(&ps));
    return 0;
}

static void z_query_on_done(httpc_query_t *q, httpc_status_t status)
{
    if (!has_reply_g) {
        /* Keep the first completion: when a connection dies, the head query
         * carries the actual cause and the queries pipelined behind it are
         * merely aborted. */
        zstatus_g = status;
    }
    has_reply_g = true;
}

enum z_query_flags {
    Z_QUERY_USE_PROXY = (1 << 0),
    Z_QUERY_USE_HTTP2 = (1 << 1),
    Z_QUERY_FAST_NOACT = (1 << 2),
};

/* Short enough to keep the test fast, long enough for the sleeps around the
 * deadline to stay meaningful in spite of the scheduling jitter. */
#define Z_HTTPC_NOACT_DELAY_MS 200
#define Z_HTTPC_NOACT_MARGIN_MS 50

/* Small enough to make the peer's receive window close after a few
 * kilobytes, big enough for the kernel to accept it as is. */
#define Z_HTTPC_SMALL_BUF (4 << 10)
#define Z_HTTPC_BIG_BODY (256 << 10)

static void
z_query_send_body(httpc_query_t *q, lstr_t host, lstr_t uri, int body_len)
{
    t_scope;

    zstatus_g = HTTPC_STATUS_ABORT;
    has_reply_g = false;
    sb_reset(&body_g);

    httpc_query_init(q);
    httpc_bufferize(q, 40 << 20);
    q->on_hdrs = &z_query_on_hdrs;
    q->on_data = &z_query_on_data;
    q->on_done = &z_query_on_done;

    httpc_query_attach(q, zhttpc_g);
    httpc_query_start(
        q, body_len ? HTTP_METHOD_POST : HTTP_METHOD_GET, host, uri
    );
    httpc_query_hdrs_done(q, body_len, false);
    if (body_len) {
        char *body = t_new_raw(char, body_len);

        memset(body, 'a', body_len);
        ob_add(httpc_get_ob(q), body, body_len);
    }
    httpc_query_done(q);
}

static void z_query_send(httpc_query_t *q, lstr_t host, lstr_t uri)
{
    z_query_send_body(q, host, uri, 0);
}

/* Run the event loop for at most \p msecs, or until a query completes. */
static void z_loop_for(int msecs)
{
    uint64_t end = lp_getmsec() + msecs;

    while (!has_reply_g && lp_getmsec() < end) {
        el_loop_timeout(10);
    }
}

static int z_query_setup_no_check(
    int (*query_cb)(el_t, int, short, el_data_t), enum z_query_flags flags,
    lstr_t host, lstr_t uri
)
{
    sockunion_t su;
    int server;

    code_g = HTTP_CODE_INTERNAL_SERVER_ERROR;
    sb_init(&body_g);
    sb_init(&zquery_sb_g);

    Z_ASSERT_N(addr_resolve("test", LSTR("127.0.0.1:1"), &su));
    sockunion_setport(&su, 0);

    server = listenx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, 0);
    Z_ASSERT_N(server);
    zel_server_g = el_fd_register(server, true, POLLIN, &z_accept, query_cb);

    sockunion_setport(&su, getsockport(server, AF_INET));

    httpc_cfg_init(&zcfg_g);
    zcfg_g.refcnt++;
    zcfg_g.use_proxy = (flags & Z_QUERY_USE_PROXY);
    if (flags & Z_QUERY_USE_HTTP2) {
        zcfg_g.http_mode = HTTP_MODE_USE_HTTP2_ONLY;
    }
    if (flags & Z_QUERY_FAST_NOACT) {
        zcfg_g.noact_delay = Z_HTTPC_NOACT_DELAY_MS;
    }
    zhttpc_g = httpc_connect(&su, &zcfg_g, NULL);
    Z_ASSERT_P(zhttpc_g);

    z_query_send(&zquery_g, host, uri);

    while (!has_reply_g) {
        el_loop_timeout(10);
    }
    Z_HELPER_END;
}

static int z_query_setup(
    int (*query_cb)(el_t, int, short, el_data_t), enum z_query_flags flags,
    lstr_t host, lstr_t uri
)
{
    Z_HELPER_RUN(z_query_setup_no_check(query_cb, flags, host, uri));
    Z_ASSERT_EQ(zstatus_g, HTTPC_STATUS_OK);
    Z_HELPER_END;
}

static void z_query_cleanup(void)
{
    httpc_query_wipe(&zquery_g);
    el_unregister(&zel_server_g);
    el_unregister(&zel_client_g);
    httpc_cfg_wipe(&zcfg_g);
    el_loop_timeout(10);
    sb_wipe(&body_g);
    sb_wipe(&zquery_sb_g);
}

Z_GROUP_EXPORT(httpc) {
    Z_TEST(reply_no_space, "reject a status line without a space") {
        static const char *const replies[] = {
            "HTTP/1.1\r\nContent-Length: 0\r\n\r\n",
            "HTTP/1.1_200 OK\r\nContent-Length: 0\r\n\r\n",
        };

        carray_for_each_ptr(reply, replies) {
            z_no_space_reply_g = *reply;
            Z_HELPER_RUN(z_query_setup_no_check(
                &z_reply_no_space, 0, LSTR("localhost"), LSTR("/")
            ));
            Z_ASSERT_EQ(zstatus_g, HTTPC_STATUS_ABORT, "%s", *reply);
            z_query_cleanup();
        }
    } Z_TEST_END;

    Z_TEST(chunk_split_crlf, "read a chunk whose CRLF comes in two parts") {
        Z_HELPER_RUN(z_query_setup(
            &z_reply_chunk_split_crlf, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT_EQ(body_g.len, Z_SPLIT_CHUNK_LEN);
        for (int i = 0; i < body_g.len; i++) {
            Z_ASSERT_EQ(body_g.data[i], 'a');
        }
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(unexpected_100_continue, "test behavior when receiving 100") {
        Z_HELPER_RUN(
            z_query_setup(&z_reply_100, 0, LSTR("localhost"), LSTR("/"))
        );

        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));

        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        gzip_with_zero_length,
        "test Content-Encoding: gzip with Content-Length: 0"
    ) {
        Z_HELPER_RUN(z_query_setup(
            &z_reply_gzip_empty, 0, LSTR("localhost"), LSTR("/")
        ));

        Z_ASSERT_EQ((http_code_t)HTTP_CODE_ACCEPTED, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR(""));

        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        close_with_no_content_length, "test close without Content-Length"
    ) {
        Z_HELPER_RUN(z_query_setup(
            &z_reply_close_without_content_length, 0, LSTR("localhost"),
            LSTR("/")
        ));

        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_EQ(body_g.len, 8192 * 4096 + 4);
        Z_ASSERT_LSTREQUAL(LSTR_INIT_V(body_g.data, 4), LSTR("Plop"));
        sb_skip(&body_g, 4);
        for (int i = 0; i < body_g.len; i++) {
            Z_ASSERT_EQ(body_g.data[i], 'a' + ((i / 8192) % 26));
        }

        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(url_host_and_uri, "test hosts and URIs") {
        /* Normal usage, target separate host and URI */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, 0, LSTR("localhost"), LSTR("/coucou")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zquery_sb_g), LSTR(
                                         "GET /coucou HTTP/1.1\r\n"
                                         "Host: localhost\r\n"
                                     )
        ));
        z_query_cleanup();

        /* Proxy that target separate host and URI, URI must be transform to
         * absolute */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, Z_QUERY_USE_PROXY, LSTR("localhost"),
            LSTR("/coucou")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zquery_sb_g),
            LSTR(
                "GET http://localhost/coucou HTTP/1.1\r\n"
                "Host: localhost\r\n"
            )
        ));
        z_query_cleanup();

        /* same thing without leading / */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, Z_QUERY_USE_PROXY, LSTR("localhost"),
            LSTR("coucou")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zquery_sb_g),
            LSTR(
                "GET http://localhost/coucou HTTP/1.1\r\n"
                "Host: localhost\r\n"
            )
        ));
        z_query_cleanup();

        /* Proxy with absolute HTTP URL */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, Z_QUERY_USE_PROXY, LSTR("localhost"),
            LSTR("http://localhost:80/coucou")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zquery_sb_g),
            LSTR(
                "GET http://localhost:80/coucou HTTP/1.1\r\n"
                "Host: localhost\r\n"
            )
        ));
        z_query_cleanup();

        /* Same thing with HTTPS */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, Z_QUERY_USE_PROXY, LSTR("localhost"),
            LSTR("https://localhost:443/coucou")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zquery_sb_g),
            LSTR(
                "GET https://localhost:443/coucou HTTP/1.1\r\n"
                "Host: localhost\r\n"
            )
        ));
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(no_content, "test a reply with NO_CONTENT code") {
        Z_HELPER_RUN(z_query_setup(
            &z_reply_no_content, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_NO_CONTENT, code_g);
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        chunked_oversized_size,
        "a chunked reply with a chunk-size that "
        "overflows a signed 32-bit int must be rejected, not over-read"
    ) {
        Z_HELPER_RUN(z_query_setup_no_check(
            &z_reply_chunked_bad_size, 0, LSTR("localhost"), LSTR("/")
        ));
        /* The malformed chunk size must be rejected gracefully (the query is
         * aborted) instead of crashing the body parser. */
        Z_ASSERT(has_reply_g);
        Z_ASSERT_NEG((int)zstatus_g, "the query must end in error, not OK");
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        resp_reason_ctl, "a control character in the response status "
                         "reason phrase must be rejected (RFC 7230 3.1.2)"
    ) {
        Z_HELPER_RUN(z_query_setup_no_check(
            &z_reply_reason_ctl, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT(has_reply_g);
        Z_ASSERT_NEG((int)zstatus_g, "the query must end in error, not OK");
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        resp_header_ctl, "a control character in a response header value "
                         "must be rejected (RFC 7230 3.2)"
    ) {
        Z_HELPER_RUN(z_query_setup_no_check(
            &z_reply_header_ctl, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT(has_reply_g);
        Z_ASSERT_NEG((int)zstatus_g, "the query must end in error, not OK");
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        resp_content_length_invalid,
        "a negative or duplicate response Content-Length must be rejected "
        "(RFC 7230 3.3.2/3.3.3), like the server side"
    ) {
        Z_HELPER_RUN(z_query_setup_no_check(
            &z_reply_negative_clen, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT(has_reply_g);
        Z_ASSERT_NEG((int)zstatus_g, "a negative Content-Length must error");
        z_query_cleanup();

        Z_HELPER_RUN(z_query_setup_no_check(
            &z_reply_dup_clen, 0, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT(has_reply_g);
        Z_ASSERT_NEG((int)zstatus_g, "a duplicate Content-Length must error");
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        noact_delay_pending_query,
        "noactDelay must not abort a query that was never written"
    ) {
        httpc_query_t query;

        /* Reading the answer to the first query is the last activity on the
         * connection: the no-activity deadline is one noactDelay away. */
        Z_HELPER_RUN(z_query_setup(
            &z_reply_keep, Z_QUERY_FAST_NOACT, LSTR("localhost"), LSTR("/")
        ));

        /* Queue a second query shortly before that deadline and let it
         * expire before the event loop is given the opportunity to write
         * the query, the way a peer polled at the very period of its
         * noactDelay does. */
        usleep(1000 * (Z_HTTPC_NOACT_DELAY_MS - Z_HTTPC_NOACT_MARGIN_MS));
        z_query_send(&query, LSTR("localhost"), LSTR("/"));
        usleep(1000 * 2 * Z_HTTPC_NOACT_MARGIN_MS);

        while (!has_reply_g) {
            el_loop_timeout(10);
        }
        Z_ASSERT_EQ(zstatus_g, HTTPC_STATUS_OK);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));

        httpc_query_wipe(&query);
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        noact_delay_blocked_peer,
        "noactDelay must abort when the peer stops reading, however many "
        "queries are queued"
    ) {
        httpc_query_t queries[8];
        sockunion_t su;
        int bufsz = Z_HTTPC_SMALL_BUF;
        int server, client;
        int nb_sent = 0;

        code_g = HTTP_CODE_INTERNAL_SERVER_ERROR;
        sb_init(&body_g);
        sb_init(&zquery_sb_g);

        /* Both socket buffers are shrunk and the peer never reads a byte:
         * the output of the client blocks for good after a few kilobytes,
         * and no POLLOUT can refresh the deadline any more. */
        Z_ASSERT_N(addr_resolve("test", LSTR("127.0.0.1:1"), &su));
        sockunion_setport(&su, 0);

        server = listenx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, 0);
        Z_ASSERT_N(server);
        Z_ASSERT_N(
            setsockopt(server, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz))
        );
        zel_server_g =
            el_fd_register(server, true, POLLIN, &z_accept, &z_read_nothing);

        sockunion_setport(&su, getsockport(server, AF_INET));
        client = connectx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, 0);
        Z_ASSERT_N(client);
        Z_ASSERT_N(
            setsockopt(client, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz))
        );
        Z_ASSERT_N(fd_set_features(client, O_NONBLOCK));

        httpc_cfg_init(&zcfg_g);
        zcfg_g.refcnt++;
        zcfg_g.noact_delay = Z_HTTPC_NOACT_DELAY_MS;
        zhttpc_g = httpc_spawn(client, &zcfg_g, NULL);
        Z_ASSERT_P(zhttpc_g);

        z_query_send_body(
            &zquery_g, LSTR("localhost"), LSTR("/"), Z_HTTPC_BIG_BODY
        );

        /* Keep queuing queries twice per noactDelay, the way a peer polled
         * at the very period of its noactDelay does: queuing them must not
         * defer the deadline of a connection that carries nothing. */
        while (!has_reply_g && nb_sent < countof(queries)) {
            z_loop_for(Z_HTTPC_NOACT_DELAY_MS / 2);
            if (has_reply_g) {
                break;
            }
            z_query_send(&queries[nb_sent++], LSTR("localhost"), LSTR("/"));
        }

        Z_ASSERT(has_reply_g, "the peer that stopped reading went unnoticed");
        Z_ASSERT_EQ(zstatus_g, HTTPC_STATUS_TIMEOUT);

        for (int i = 0; i < nb_sent; i++) {
            httpc_query_wipe(&queries[i]);
        }
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        pool_len_query_timeout,
        "a connection that times out with a query leaves the pool count once"
    ) {
        httpc_pool_t pool;
        sockunion_t su;
        int server;

        sb_init(&body_g);
        sb_init(&zquery_sb_g);
        httpc_pool_init(&pool);

        Z_ASSERT_N(addr_resolve("test", LSTR("127.0.0.1:1"), &su));
        sockunion_setport(&su, 0);
        server = listenx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, 0);
        Z_ASSERT_N(server);
        zel_server_g =
            el_fd_register(server, true, POLLIN, &z_accept, &z_read_nothing);
        sockunion_setport(&su, getsockport(server, AF_INET));

        httpc_cfg_init(&zcfg_g);
        zcfg_g.refcnt++;
        zcfg_g.noact_delay = Z_HTTPC_NOACT_DELAY_MS;
        /* One query per connection: the query makes the connection busy. */
        zcfg_g.pipeline_depth = 1;
        pool.cfg = httpc_cfg_retain(&zcfg_g);
        pool.max_len = 1;

        zhttpc_g = httpc_connect(&su, &zcfg_g, &pool);
        Z_ASSERT_P(zhttpc_g);
        Z_ASSERT_EQ(pool.len, 1);
        while (dlist_is_empty(&pool.ready_list)) {
            el_loop_timeout(10);
        }

        /* The server never answers: the no-activity timer closes the
         * connection and ends the query with HTTPC_STATUS_TIMEOUT. */
        z_query_send(&zquery_g, LSTR("localhost"), LSTR("/"));
        while (!has_reply_g) {
            el_loop_timeout(10);
        }
        Z_ASSERT_EQ(zstatus_g, HTTPC_STATUS_TIMEOUT);

        Z_ASSERT_EQ(pool.len, 0);
        Z_ASSERT(dlist_is_empty(&pool.ready_list));
        Z_ASSERT(dlist_is_empty(&pool.busy_list));

        httpc_pool_wipe(&pool, true);
        z_query_cleanup();
    } Z_TEST_END;
} Z_GROUP_END;

static int z_http2_write_reply(
    http2_conn_t *w, uint32_t stream_id, int code, lstr_t headerlines_,
    lstr_t payload, int payload_repeat
)
{
    t_scope;
    pstream_t headerlines = ps_initlstr(&headerlines_);
    lstr_t status = t_lstr_fmt("%d", code);
    bool eos;
    SB_1k(hdrs);

    http2_conn_pack_single_hdr(w, LSTR_IMMED_V(":status"), status, &hdrs);
    while (!ps_done(&headerlines)) {
        lstr_t key;
        lstr_t val;

        http2_headerlines_get_next_hdr(&headerlines, &key, &val);
        http2_conn_pack_single_hdr(w, key, val, &hdrs);
    }
    eos = (payload.len == 0);
    http2_conn_send_headers_block(w, stream_id, ps_initsb(&hdrs), eos);
    if (!eos) {
        for (int i = payload_repeat + 1; i-- > 0;) {
            http2_conn_send_data_block(
                w, stream_id, ps_initlstr(&payload), i == 0
            );
        }
    }
    return 0;
}

static struct {
    int code;
    lstr_t headerlines;
    lstr_t payload;
    int payload_repeat;
} z_http2_reply_params_g;

static int z_http2_reply_null(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);
    sb_read(&buf, fd, 32 << 10);
    return 0;
}

static int z_http2_reply(el_t el, int fd, short mask, data_t data)
{
    SB_1k(buf);

    if (sb_read(&buf, fd, 32 << 10) > 0) {
        http2_conn_t w;
        bool query_reply_written = false;

        http2_conn_init(&w);
        /* XXX: so flow control does not get in our way. */
        w.send_window = HTTP2_LEN_MAX_WINDOW_UPDATE_INCR;
        /* Write Server's initial settings */
        http2_conn_send_common_hdr(
            &w, HTTP2_LEN_NO_PAYLOAD, HTTP2_TYPE_SETTINGS, HTTP2_FLAG_NONE,
            HTTP2_ID_NO_STREAM
        );
        fd_set_features(fd, O_NONBLOCK);
        while (!ob_is_empty(&w.ob) || !query_reply_written) {
            http2c_ctx_t *ctx = zhttpc_g->http2_ctx;
            int res;

            if (!query_reply_written && ctx && ctx->stream_id) {
                uint32_t stream_id = ctx->stream_id;
                int code = z_http2_reply_params_g.code;
                lstr_t headerlines = z_http2_reply_params_g.headerlines;
                lstr_t payload = z_http2_reply_params_g.payload;
                int payload_repeat = z_http2_reply_params_g.payload_repeat;

                z_http2_write_reply(
                    &w, stream_id, code, headerlines, payload, payload_repeat
                );
                http2_conn_send_goaway(
                    &w, stream_id, HTTP2_CODE_NO_ERROR, LSTR_EMPTY_V
                );
                query_reply_written = true;
            }
            if (!ob_is_empty(&w.ob) && ((res = ob_write(&w.ob, fd)) <= 0)) {
                if (res < 0 && !ERR_RW_RETRIABLE(errno)) {
                    logger_panic(&_G.logger, "write error: %m");
                }
            }
            if (ctx && ctx->owner) {
                el_fd_loop(ctx->owner->conn->ev, 10, EV_FDLOOP_HANDLE_TIMERS);
            }
            sb_reset(&buf);
            res = sb_read(&buf, fd, 32 << 10);
            if (res < 0 && !ERR_RW_RETRIABLE(errno)) {
                logger_panic(&_G.logger, "read error: %m");
            }
            if (res == 0) {
                break;
            }
        }
        http2_conn_wipe(&w);
        lstr_wipe(&z_http2_reply_params_g.headerlines);
        lstr_wipe(&z_http2_reply_params_g.payload);
        shutdown(fd, SHUT_WR);
        el_fd_set_hook(el, &z_http2_reply_null);
    }
    return 0;
}

static int z_http2_reply_no_content(el_t el, int fd, short mask, data_t data)
{
    z_http2_reply_params_g.code = HTTP_CODE_NO_CONTENT;
    z_http2_reply_params_g.headerlines = LSTR_EMPTY_V;
    z_http2_reply_params_g.payload = LSTR_EMPTY_V;
    z_http2_reply_params_g.payload_repeat = 0;

    return z_http2_reply(el, fd, mask, data);
}

static int z_http2_reply_ok(el_t el, int fd, short mask, data_t data)
{
    z_http2_reply_params_g.code = HTTP_CODE_OK;
    z_http2_reply_params_g.headerlines = LSTR(
        "x-custom-header-1: value-1\r\n"
        "x-custom-header-2: value-2\r\n"
    );
    z_http2_reply_params_g.payload = LSTR("Coucou");
    z_http2_reply_params_g.payload_repeat = 0;

    return z_http2_reply(el, fd, mask, data);
}

static int z_http2_reply_ok_big(el_t el, int fd, short mask, data_t data)
{
    sb_t payload;

    z_http2_reply_params_g.code = HTTP_CODE_OK;
    z_http2_reply_params_g.headerlines = LSTR(
        "x-custom-header-1: value-1\r\n"
        "x-custom-header-2: value-2\r\n"
    );
    sb_init(&payload);
    while (payload.len < 8192) {
        const char *s = "abcdefghijklmnopqrstuvwxyz";

        sb_add(&payload, s, MIN(8192 - payload.len, (int)strlen(s)));
    }
    lstr_transfer_sb(&z_http2_reply_params_g.payload, &payload, true);
    z_http2_reply_params_g.payload_repeat = 4096 - 1;

    return z_http2_reply(el, fd, mask, data);
}

Z_GROUP_EXPORT(httpc_http2) {
    Z_TEST(no_content, "test a reply with NO_CONTENT code") {
        Z_HELPER_RUN(z_query_setup(
            &z_http2_reply_no_content, Z_QUERY_USE_HTTP2, LSTR("localhost"),
            LSTR("/")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_NO_CONTENT, code_g);
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(ok, "test a reply with 200 OK code and a small payload") {
        Z_HELPER_RUN(z_query_setup(
            &z_http2_reply_ok, Z_QUERY_USE_HTTP2, LSTR("localhost"), LSTR("/")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&body_g), LSTR("Coucou"));
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(ok_big, "test a reply with 200 OK code and a big payload") {
        Z_HELPER_RUN(z_query_setup(
            &z_http2_reply_ok_big, Z_QUERY_USE_HTTP2, LSTR("localhost"),
            LSTR("/")
        ));
        Z_ASSERT_EQ((http_code_t)HTTP_CODE_OK, code_g);
        Z_ASSERT_EQ(body_g.len, 8192 * 4096);
        for (int i = 0; i < body_g.len; i++) {
            Z_ASSERT_EQ(body_g.data[i], 'a' + (i % 8192) % 26);
        }
        z_query_cleanup();
    } Z_TEST_END;

    Z_TEST(
        pool_wipe_connecting, "force-close connecting connections on "
                              "http2 pool wipe"
    ) {
        sockunion_t su;
        int server;
        int conn_fd;
        httpc_t *httpc;
        http2_conn_t *conn;

        /* A listening socket so the client's connect reaches the TCP
         * CONNECTING state instead of being refused. */
        Z_ASSERT_N(addr_resolve("test", LSTR("127.0.0.1:1"), &su));
        sockunion_setport(&su, 0);
        server = listenx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, 0);
        Z_ASSERT_N(server);
        sockunion_setport(&su, getsockport(server, AF_INET));

        httpc_cfg_init(&zcfg_g);
        zcfg_g.refcnt++;
        zcfg_g.http_mode = HTTP_MODE_USE_HTTP2_ONLY;

        /* Initiate the connection but never pump the event loop: the socket
         * stays in TCP CONNECTING state (conn->connected == false), which is
         * the precondition of the bug. */
        httpc = httpc_connect(&su, &zcfg_g, NULL);
        Z_ASSERT_P(httpc);
        Z_ASSERT_P(zcfg_g.http2_pool);

        conn = httpc->http2_ctx->owner->conn;
        Z_ASSERT(!conn->connected);
        conn_fd = el_fd_get_fd(conn->ev);
        Z_ASSERT_N(conn_fd);

        /* Wiping the pool must force-close the connecting connection and
         * release its fd, instead of leaving it registered in the event loop
         * until the noact timeout fires. */
        httpc_close_http2_pool(&zcfg_g);
        Z_ASSERT_NULL(zcfg_g.http2_pool);
        Z_ASSERT_NEG(fcntl(conn_fd, F_GETFD));
        Z_ASSERT_EQ(errno, EBADF);

        /* The force-close already freed httpc/ctx/client/conn, so httpc must
         * not be freed again here. */
        close(server);
        httpc_cfg_wipe(&zcfg_g);
    } Z_TEST_END;
} Z_GROUP_END;

enum zhttpd_flags {
    ZHTTPD_QUERY_DONT_QUIT = (1 << 0),
    ZHTTPD_NO_ANSWER = (1 << 1),
    ZHTTPD_BASIC_AUTH = (1 << 2),
    ZHTTPD_BEARER_AUTH = (1 << 3),
    ZHTTPD_REDUCE_NODELAY = (1 << 4),
    ZHTTPD_AUTH_REFUSE = (1 << 5),
    ZHTTPD_AUTH_REPLY = (1 << 6),
    ZHTTPD_STATIC_DIR = (1 << 7),
    ZHTTPD_SPLIT_CHUNK = (1 << 8),
};

static struct {
    el_t httpd_el;
    el_t client_el;
    el_t timeout_timer;
    sb_t read_buf;
    httpd_query_t *pending_query;
    httpd_cfg_t *cfg;
    int flags;
    bool got_io_error;
    bool cleanup_needed;
    sb_t auth_read;
    sb_t payload;
} zhttpd_g;

static void zhttpd_query_quit(void)
{
    el_unregister(&zhttpd_g.client_el);
}

static void zhttpd_pending_query_abort(void)
{
    if (zhttpd_g.pending_query) {
        httpd_reject(zhttpd_g.pending_query, INTERNAL_SERVER_ERROR, "abort");
        obj_release(&zhttpd_g.pending_query);
    }
}

static void zhttpd_query_timeout(el_t timer, data_t priv)
{
    e_trace(0, "zhttpd timeout, aborting test");
    el_unregister(&zhttpd_g.timeout_timer);
    zhttpd_query_quit();
    zhttpd_pending_query_abort();
    httpd_unlisten(&zhttpd_g.httpd_el);
}

static void zhttpd_query_on_done(httpd_query_t *q)
{
    outbuf_t *ob;

    sb_setsb(&zhttpd_g.payload, &q->payload);
    if (zhttpd_g.flags & ZHTTPD_NO_ANSWER) {
        zhttpd_g.pending_query = obj_retain(q);
        return;
    }

    ob = httpd_reply_hdrs_start(q, HTTP_CODE_OK, false);
    ob_adds(ob, "Content-Type: text/plain\r\n");
    httpd_reply_hdrs_done(q, -1, false);
    ob_adds(ob, "ZHTTPD OK");

    httpd_reply_done(q);
}

static void zhttpd_query_hook(
    httpd_trigger_t *tcb, struct httpd_query_t *q, const httpd_qinfo_t *qi
)
{
    q->on_done = &zhttpd_query_on_done;
    q->qinfo = httpd_qinfo_dup(qi);
    httpd_bufferize(q, 1 << 20);
}

static int zhttpd_auth_hook_result(httpd_query_t *nonnull q)
{
    if (zhttpd_g.flags & ZHTTPD_AUTH_REPLY) {
        httpd_reject(q, FORBIDDEN, "refused by the zchk hook");
    }
    return zhttpd_g.flags & ZHTTPD_AUTH_REFUSE ? -1 : 0;
}

static int zhttpd_basic_auth_hook(
    httpd_trigger_t *nonnull cb, struct httpd_query_t *nonnull q,
    pstream_t user, pstream_t pw
)
{
    if (ps_len(&user) && ps_len(&pw)) {
        sb_setf(
            &zhttpd_g.auth_read, "%*pM:%*pM", PS_FMT_ARG(&user),
            PS_FMT_ARG(&pw)
        );
    } else {
        sb_setf(&zhttpd_g.auth_read, "empty from %s", __FUNCTION__);
    }
    return zhttpd_auth_hook_result(q);
}

static int zhttpd_bearer_auth_hook(
    httpd_trigger_t *nonnull cb, struct httpd_query_t *nonnull q,
    pstream_t token
)
{
    if (ps_len(&token)) {
        sb_setf(&zhttpd_g.auth_read, "%*pM", PS_FMT_ARG(&token));
    } else {
        sb_setf(&zhttpd_g.auth_read, "empty from %s", __FUNCTION__);
    }
    return zhttpd_auth_hook_result(q);
}

static int zhttpd_query_handle(el_t el, int fd, short mask, data_t data)
{
    const lstr_t *query = data.ptr;

    if (mask & POLLOUT) {
        if (xwrite(fd, query->s, query->len) < 0) {
            e_error("cannot write query: %m");
            zhttpd_g.got_io_error = true;
            zhttpd_query_quit();
            return -1;
        }
        if (zhttpd_g.flags & ZHTTPD_SPLIT_CHUNK) {
            z_write_split_chunk(fd);
        }
        el_fd_set_mask(el, POLLIN);
    }
    if (mask & POLLIN) {
        int res = sb_read(&zhttpd_g.read_buf, fd, -1);

        if (res < 0 && !ERR_RW_RETRIABLE(errno)) {
            e_error("cannot read query answer: %m");
            zhttpd_g.got_io_error = true;
            zhttpd_query_quit();
            return -1;
        } else if (res == 0) {
            zhttpd_query_quit();
            return 0;
        }

        if (lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK")) &&
            (!(zhttpd_g.flags & ZHTTPD_QUERY_DONT_QUIT)))
        {
            /* Answer received, nothing more to do. */
            zhttpd_query_quit();
        }
    }

    return 0;
}

static void zhttpd_cleanup(void)
{
    if (!zhttpd_g.cleanup_needed) {
        return;
    }
    zhttpd_g.cleanup_needed = false;
    zhttpd_pending_query_abort();
    httpd_unlisten(&zhttpd_g.httpd_el);
    if (zhttpd_g.cfg) {
        httpd_trigger_unregister(zhttpd_g.cfg, GET, "zchk");
        httpd_cfg_delete(&zhttpd_g.cfg);
    }
    sb_wipe(&zhttpd_g.read_buf);
    sb_wipe(&zhttpd_g.auth_read);
    sb_wipe(&zhttpd_g.payload);
}

#define ZHTTPD_NOACT_DELAY_MS 3000
#define ZHTTPD_TIMEOUT_MS ZHTTPD_NOACT_DELAY_MS * 2
#define ZHTTPD_FAST_NOACT_DELAY_MS 200

static int zhttpd_setup(const lstr_t *query, int flags)
{
    sockunion_t su;
    int client_fd;
    httpd_trigger_t *trigger;
    bool got_timeout = false;

    zhttpd_cleanup();
    zhttpd_g.cleanup_needed = true;
    zhttpd_g.flags = flags;

    Z_ASSERT_N(addr_resolve("test", LSTR("127.0.0.1:1"), &su));
    sockunion_setport(&su, 0);

    zhttpd_g.cfg = httpd_cfg_new();
    zhttpd_g.cfg->max_conns = 1;
    zhttpd_g.cfg->pipeline_depth = 1;
    zhttpd_g.cfg->noact_delay = zhttpd_g.flags & ZHTTPD_REDUCE_NODELAY
                                    ? ZHTTPD_FAST_NOACT_DELAY_MS
                                    : ZHTTPD_NOACT_DELAY_MS;

    trigger = httpd_trigger_new();
    trigger->cb = &zhttpd_query_hook;

    if (zhttpd_g.flags & (ZHTTPD_BASIC_AUTH | ZHTTPD_BEARER_AUTH)) {
        httpd_trigger_set_auth(
            trigger,
            zhttpd_g.flags & ZHTTPD_BASIC_AUTH ? &zhttpd_basic_auth_hook
                                               : NULL,
            zhttpd_g.flags & ZHTTPD_BEARER_AUTH ? &zhttpd_bearer_auth_hook
                                                : NULL,
            NULL
        );
    } else {
        httpd_trigger_set_anonymous(trigger);
    }

    httpd_trigger_register(zhttpd_g.cfg, GET, "zchk", trigger);

    if (zhttpd_g.flags & ZHTTPD_STATIC_DIR) {
        trigger = httpd_trigger__static_dir_new(z_tmpdir_g.s);
        httpd_trigger_set_anonymous(trigger);
        httpd_trigger_register(zhttpd_g.cfg, GET, "static", trigger);
        httpd_trigger_register(zhttpd_g.cfg, HEAD, "static", trigger);
    }

    zhttpd_g.httpd_el = httpd_listen(&su, zhttpd_g.cfg);
    Z_ASSERT_P(zhttpd_g.httpd_el);
    el_unref(zhttpd_g.httpd_el);
    sockunion_setport(
        &su, getsockport(el_fd_get_fd(zhttpd_g.httpd_el), AF_INET)
    );

    client_fd = connectx(-1, &su, 1, SOCK_STREAM, IPPROTO_TCP, O_NONBLOCK);
    Z_ASSERT_N(client_fd);

    zhttpd_g.client_el = el_fd_register(
        client_fd, true, POLLOUT, &zhttpd_query_handle, (void *)query
    );

    sb_init(&zhttpd_g.read_buf);
    sb_init(&zhttpd_g.auth_read);
    sb_init(&zhttpd_g.payload);
    zhttpd_g.got_io_error = false;
    zhttpd_g.timeout_timer = el_timer_register(
        ZHTTPD_TIMEOUT_MS, 0, 0, &zhttpd_query_timeout, NULL
    );
    el_unref(zhttpd_g.timeout_timer);
    el_loop();

    got_timeout = !zhttpd_g.timeout_timer;
    el_unregister(&zhttpd_g.client_el);
    el_unregister(&zhttpd_g.timeout_timer);

    /* Check that the fail-safe timeout wasn't triggered */
    if (!(zhttpd_g.flags & ZHTTPD_NO_ANSWER)) {
        Z_ASSERT(!got_timeout);
    }

    /* Check that no I/O error happened */
    Z_ASSERT(!zhttpd_g.got_io_error);

    Z_HELPER_END;
}

/* Send a query to the static directory of the server. */
static int zhttpd_static_query(const char *method, const char *path)
{
    t_scope;
    lstr_t query = t_lstr_fmt(
        "%s /static%s HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Connection: close\r\n"
        "\r\n",
        method, path
    );

    Z_HELPER_RUN(zhttpd_setup(&query, ZHTTPD_STATIC_DIR));
    Z_HELPER_END;
}

/* Write a file of \p content in the static directory of the server. */
static int zhttpd_static_add_file(const char *name, lstr_t content)
{
    t_scope;
    const char *path = t_fmt("%*pM/%s", LSTR_FMT_ARG(z_tmpdir_g), name);

    Z_ASSERT_N(xwrite_file(path, content.s, content.len));
    Z_HELPER_END;
}

/* Send \p query and check the status code of the answer. */
static int zhttpd_query_status(lstr_t query, int code)
{
    pstream_t ps;

    Z_HELPER_RUN(zhttpd_setup(&query, 0));
    ps = ps_initsb(&zhttpd_g.read_buf);
    Z_ASSERT_N(ps_skipstr(&ps, "HTTP/1."), "%*pM", LSTR_FMT_ARG(query));
    Z_ASSERT_N(ps_skip(&ps, 2));
    Z_ASSERT_EQ(
        ps_geti(&ps), code, "%*pM\n=> %*pM", LSTR_FMT_ARG(query),
        SB_FMT_ARG(&zhttpd_g.read_buf)
    );
    Z_HELPER_END;
}

/* Count the file descriptors open in the process. */
static int z_count_open_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    int nb_fds = 0;

    if (!dir) {
        return -1;
    }
    while (readdir(dir)) {
        nb_fds++;
    }
    closedir(dir);
    return nb_fds;
}

Z_GROUP_EXPORT(httpd) {
    Z_TEST(simple_query, "test a simple query") {
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(
            lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        smuggling_te_and_cl,
        "a request with both Transfer-Encoding and "
        "Content-Length must be rejected (request smuggling)"
    ) {
        /* rfc 7230 3.3.3: both Transfer-Encoding and Content-Length is an
         * ambiguous (smuggling) framing. Before the fix the server silently
         * ignored Content-Length and processed the request. */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Content-Length: 5\r\n"
            "\r\n"
            "0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        Z_ASSERT(
            !lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        smuggling_te_identity_cl,
        "chunked then identity Transfer-Encoding plus Content-Length must "
        "be rejected: the second TE must not cancel the first and bypass "
        "the exclusivity check (request smuggling)"
    ) {
        /* Before the fix the "identity" Transfer-Encoding reset the chunked
         * flag to false, so the Transfer-Encoding/Content-Length exclusivity
         * check was skipped and the body was framed by Content-Length, while
         * a front-end honoring the first "chunked" would frame it as chunked
         * (request smuggling). */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Transfer-Encoding: identity\r\n"
            "Content-Length: 5\r\n"
            "\r\n"
            "0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        Z_ASSERT(
            !lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        smuggling_unsupported_te,
        "an unsupported Transfer-Encoding must "
        "close the connection, not leave it open for a smuggled request"
    ) {
        /* The second (well-formed) request is pipelined right after the
         * first one. Before the fix the server replied 501 to the first
         * request but kept the connection open and then served the smuggled
         * second request ("ZHTTPD OK"). */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: cow\r\n"
            "\r\n"
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 501")
        ));
        Z_ASSERT(
            !lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        content_length_invalid, "a duplicate or non-numeric "
                                "Content-Length must be rejected"
    ) {
        /* Duplicate Content-Length (rfc 7230 3.3.3): a smuggling vector. */
        lstr_t dup = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );
        /* A signed Content-Length is not 1*DIGIT and must be rejected. */
        lstr_t signed_cl = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: +0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&dup, 0));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        zhttpd_cleanup();

        Z_HELPER_RUN(zhttpd_setup(&signed_cl, 0));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(noact_delay, "test the behavior of the noactDelay timeout") {
        uint64_t tstart, tend;
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        tstart = lp_getmsec();
        Z_HELPER_RUN(zhttpd_setup(&query, ZHTTPD_QUERY_DONT_QUIT));
        tend = lp_getmsec();

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(
            lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );
        /* Check that the connection was actually closed by the noactDelay */
        Z_ASSERT_GE((int)(tend - tstart), ZHTTPD_NOACT_DELAY_MS);
        Z_ASSERT_LE((int)(tend - tstart), (int)(ZHTTPD_NOACT_DELAY_MS * 1.5));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        noact_delay_pending_answer,
        "noactDelay shouldn't close with a pending answer"
    ) {
        uint64_t tstart, tend;
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        tstart = lp_getmsec();
        Z_HELPER_RUN(
            zhttpd_setup(&query, ZHTTPD_QUERY_DONT_QUIT | ZHTTPD_NO_ANSWER)
        );
        tend = lp_getmsec();

        /* Check that the connection was actually closed by the tests timeout
         * and not the noactDelay. */
        Z_ASSERT_ZERO(zhttpd_g.read_buf.len);
        Z_ASSERT_GE((int)(tend - tstart), ZHTTPD_TIMEOUT_MS);

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        noact_delay_pending_answer_conn_close,
        "noactDelay shouldn't close with a pending answer even with a"
        " Connection: close"
    ) {
        uint64_t tstart, tend;
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: close\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_TEST_FLAGS("redmine_99255");
        tstart = lp_getmsec();
        Z_HELPER_RUN(
            zhttpd_setup(&query, ZHTTPD_QUERY_DONT_QUIT | ZHTTPD_NO_ANSWER)
        );
        tend = lp_getmsec();

        /* Check that the connection was actually closed by the tests timeout
         * and not the noactDelay. */
        Z_ASSERT_ZERO(zhttpd_g.read_buf.len);
        Z_ASSERT_GE((int)(tend - tstart), ZHTTPD_TIMEOUT_MS);

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(authentication, "test basic and bearer authentications") {
        /* Basic authentication */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: Basic dXNlcjpwdw== \r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, ZHTTPD_BASIC_AUTH));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(
            lstr_equal(LSTR("user:pw"), LSTR_SB_V((&zhttpd_g.auth_read)))
        );
        zhttpd_cleanup();

        /* Bearer authentication */
        query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: Bearer blabla \r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(
            zhttpd_setup(&query, ZHTTPD_BASIC_AUTH | ZHTTPD_BEARER_AUTH)
        );
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(
            lstr_equal(LSTR("blabla"), LSTR_SB_V((&zhttpd_g.auth_read)))
        );
        zhttpd_cleanup();

        /* Basic authentication with no credentials provided but basic auth
         * and bearer authentication both available */
        query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(
            zhttpd_setup(&query, ZHTTPD_BASIC_AUTH | ZHTTPD_BEARER_AUTH)
        );
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(lstr_equal(
            LSTR("empty from zhttpd_basic_auth_hook"),
            LSTR_SB_V((&zhttpd_g.auth_read))
        ));
        zhttpd_cleanup();

        /* Bearer authentication available but no credential provided */
        Z_HELPER_RUN(zhttpd_setup(&query, ZHTTPD_BEARER_AUTH));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK")
        ));
        Z_ASSERT(lstr_equal(
            LSTR("empty from zhttpd_bearer_auth_hook"),
            LSTR_SB_V((&zhttpd_g.auth_read))
        ));
        zhttpd_cleanup();

        /* Bearer authentication failure (no token provided) */
        query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: Bearer \r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(
            zhttpd_setup(&query, ZHTTPD_BEARER_AUTH | ZHTTPD_REDUCE_NODELAY)
        );
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400 Bad Request")
        ));
        zhttpd_cleanup();

        /* A callback that refuses the query without replying to it: the
         * server must reject it, and must not run the trigger. */
        query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: Basic dXNlcjpwdw== \r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(
            &query,
            ZHTTPD_BASIC_AUTH | ZHTTPD_AUTH_REFUSE | ZHTTPD_REDUCE_NODELAY
        ));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 401 Unauthorized")
        ));
        Z_ASSERT(
            lstr_equal(LSTR("user:pw"), LSTR_SB_V((&zhttpd_g.auth_read)))
        );
        zhttpd_cleanup();

        query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: Bearer blabla \r\n"
            "Content-Length: 0\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(
            &query,
            ZHTTPD_BEARER_AUTH | ZHTTPD_AUTH_REFUSE | ZHTTPD_REDUCE_NODELAY
        ));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 401 Unauthorized")
        ));
        Z_ASSERT(
            lstr_equal(LSTR("blabla"), LSTR_SB_V((&zhttpd_g.auth_read)))
        );
        zhttpd_cleanup();

        /* A callback that replies by itself, then refuses the query: the
         * server keeps its reply and adds no 401. */
        Z_HELPER_RUN(zhttpd_setup(
            &query, ZHTTPD_BEARER_AUTH | ZHTTPD_AUTH_REPLY |
                        ZHTTPD_AUTH_REFUSE | ZHTTPD_REDUCE_NODELAY
        ));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 403 Forbidden")
        ));
        Z_ASSERT(
            !lstr_contains(LSTR_SB_V(&zhttpd_g.read_buf), LSTR(" 401 "))
        );
        zhttpd_cleanup();

        /* A callback that replies by itself and accepts the query: the
         * trigger must not run on an answered query. */
        Z_HELPER_RUN(zhttpd_setup(
            &query,
            ZHTTPD_BEARER_AUTH | ZHTTPD_AUTH_REPLY | ZHTTPD_REDUCE_NODELAY
        ));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 403 Forbidden")
        ));
        Z_ASSERT(
            !lstr_contains(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );
        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(anonymous, "test the queries of an anonymous trigger") {
        /* The trigger serves a query without credentials, or with valid
         * Basic or Bearer ones. Any other Authorization header is invalid.
         */
        static const struct {
            const char *auth_hdr;
            bool served;
        } cases[] = {
            {"", true},
            {"Authorization: \r\n", true},
            {"Authorization: Basic dXNlcjpwdw==\r\n", true},
            {"Authorization: Bearer blabla\r\n", true},
            {"Authorization: Basic !!!\r\n", false},
            /* "user", without a colon */
            {"Authorization: Basic dXNlcg==\r\n", false},
            {"Authorization: Bearer \r\n", false},
            {"Authorization: Digest username=\"user\"\r\n", false},
        };

        carray_for_each_ptr(c, cases) {
            t_scope;
            lstr_t query = t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "%s"
                "Content-Length: 0\r\n"
                "\r\n",
                c->auth_hdr
            );
            lstr_t status = c->served ? LSTR("HTTP/1.1 200 OK")
                                      : LSTR("HTTP/1.1 400 Bad Request");
            lstr_t reply;

            Z_HELPER_RUN(
                zhttpd_setup(&query, c->served ? 0 : ZHTTPD_REDUCE_NODELAY),
                "header `%s`", c->auth_hdr
            );
            reply = LSTR_SB_V(&zhttpd_g.read_buf);
            Z_ASSERT(
                lstr_startswith(reply, status), "header `%s`: %pL",
                c->auth_hdr, &reply
            );
            Z_ASSERT_EQ(
                lstr_contains(reply, LSTR("ZHTTPD OK")), c->served,
                "header `%s`", c->auth_hdr
            );
            zhttpd_cleanup();
        }
    } Z_TEST_END;

    Z_TEST(
        chunked_oversized_size,
        "a chunk-size that overflows a signed "
        "32-bit int must be rejected, not crash the server"
    ) {
        /* Server-side of the chunk-size truncation: 0x80000000 wraps to a
         * negative chunk length and, before the fix, drove the body parser
         * into an out-of-bounds read on a single unauthenticated request. */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "80000000\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        Z_ASSERT(
            !lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        bufferize_content_length_base10,
        "httpd_bufferize must parse Content-Length in base 10 like the "
        "request body parser, not base 0, and reject an over-large "
        "payload up front"
    ) {
        /* The default bufferize limit is 1 MiB. Content-Length 04000000 is
         * four million in base 10 (> 1 MiB, so it must be rejected), but
         * parsed in base 0 it is the octal value 1048576 (== 1 MiB), which
         * slipped through. No body is sent, so only the up-front size check
         * in httpd_bufferize() can produce the rejection here. */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Length: 04000000\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 413")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        path_decoded_nul,
        "a percent-encoded NUL (%00) in the path must be rejected, not "
        "decoded verbatim: a NUL truncates the path when used as a C "
        "string and bypasses suffix checks"
    ) {
        /* /zchk%00.txt decodes to \"/zchk\\0.txt\"; read as a C string it is
         * truncated to \"/zchk\" (which matches the trigger). The request
         * must be rejected (400) rather than silently served as /zchk. */
        lstr_t query = LSTR(
            "GET /zchk%00.txt HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));
        Z_ASSERT(
            !lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        header_obs_fold,
        "an obs-fold (line-folded header value) must be rejected "
        "(RFC 7230 3.2.4), not silently unfolded"
    ) {
        /* The X-Folded value continues on a second line starting with a
         * space. Such obsolete line folding must be rejected (it is a
         * request-smuggling vector), not stitched back into one value. */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "X-Folded: line1\r\n"
            " line2\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        header_value_ctl,
        "a control character in a request header value must be rejected "
        "(RFC 7230 3.2)"
    ) {
        /* The X-Bad value contains a raw 0x01 control character. */
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "X-Bad: a\001b\r\n"
            "\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));

        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 400")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(
        hdr_equals_locale_independent,
        "http_hdr_equals must compare HTTP tokens with ASCII case rules, "
        "independent of the C locale: in a Turkish locale 'I' lowercases "
        "to a dotless i, so a locale-dependent tolower() fails to match"
    ) {
        bool match;

        if (!setlocale(LC_CTYPE, "tr_TR.utf8") &&
            !setlocale(LC_CTYPE, "tr_TR"))
        {
            Z_SKIP("Turkish locale not available");
        }
        match = http_hdr_equals(ps_initstr("100-CONTINUE"), "100-continue");
        /* Restore the locale before asserting: a failing Z_ASSERT jumps to
         * the test epilogue, so a restore placed after it would leak the
         * Turkish locale into the rest of the test binary. */
        setlocale(LC_CTYPE, "C");
        Z_ASSERT(
            match, "ASCII case-insensitive token match must hold under a "
                   "Turkish locale"
        );
    } Z_TEST_END;

    Z_TEST(chunk_split_crlf, "read a chunk whose CRLF comes in two parts") {
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "4000\r\n"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, ZHTTPD_SPLIT_CHUNK));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK\r\n")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(expect_100_continue, "honor the Expect: 100-continue header") {
        lstr_t query = LSTR(
            "GET /zchk HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Expect: 100-continue\r\n"
            "Content-Length: 5\r\n"
            "\r\n"
            "hello"
        );
        lstr_t query_1_0 = LSTR(
            "GET /zchk HTTP/1.0\r\n"
            "Expect: 100-continue\r\n"
            "Content-Length: 5\r\n"
            "\r\n"
            "hello"
        );

        Z_HELPER_RUN(zhttpd_setup(&query, 0));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf),
            LSTR("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n")
        ));
        Z_ASSERT(
            lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        /* No interim response for an HTTP/1.0 client. */
        Z_HELPER_RUN(zhttpd_setup(&query_1_0, 0));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.0 200 OK\r\n")
        ));
        Z_ASSERT(
            lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(static_dir_index_fds, "list a directory without leaking fds") {
        int nb_fds;

        /* Let a first query open what stays open for good. */
        Z_HELPER_RUN(zhttpd_static_query("GET", "/missing"));
        zhttpd_cleanup();
        nb_fds = z_count_open_fds();
        Z_ASSERT_N(nb_fds);

        Z_HELPER_RUN(zhttpd_static_query("GET", "/"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK\r\n")
        ));
        Z_HELPER_RUN(zhttpd_static_query("HEAD", "/"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 200 OK\r\n")
        ));
        zhttpd_cleanup();
        Z_ASSERT_EQ(z_count_open_fds(), nb_fds);
    } Z_TEST_END;

    Z_TEST(request_line_errors, "reject an invalid request line") {
        static const struct {
            const char *line;
            int code;
        } tests[] = {
            {"FOO /zchk HTTP/1.1", HTTP_CODE_BAD_REQUEST},
            {"GET zchk HTTP/1.1", HTTP_CODE_BAD_REQUEST},
            {"GET http://127.0.0.1 HTTP/1.1", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk%zz HTTP/1.1", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTX/1.1", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTP/a.1", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTP/1.a", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTP/1.1 more", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTP/200.1", HTTP_CODE_BAD_REQUEST},
            {"GET /zchk HTTP/2.0", HTTP_CODE_NOT_IMPLEMENTED},
        };

        carray_for_each_ptr(t, tests) {
            t_scope;

            Z_HELPER_RUN(zhttpd_query_status(
                t_lstr_fmt("%s\r\nHost: 127.0.0.1\r\n\r\n", t->line), t->code
            ));
        }
        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(request_dispatch, "dispatch a request to a trigger or answer it") {
        static const struct {
            const char *line;
            int code;
        } tests[] = {
            /* An absolute URI, and variables. */
            {"GET http://127.0.0.1/zchk?a=b+c HTTP/1.1", HTTP_CODE_OK},
            {"OPTIONS * HTTP/1.1", HTTP_CODE_NOT_FOUND},
            {"GET /unknown HTTP/1.1", HTTP_CODE_NOT_FOUND},
            {"OPTIONS /zchk HTTP/1.1", HTTP_CODE_NO_CONTENT},
            {"PUT /zchk HTTP/1.1", HTTP_CODE_NOT_IMPLEMENTED},
            {"TRACE /zchk HTTP/1.1", HTTP_CODE_METHOD_NOT_ALLOWED},
        };

        carray_for_each_ptr(t, tests) {
            t_scope;

            Z_HELPER_RUN(zhttpd_query_status(
                t_lstr_fmt(
                    "%s\r\n"
                    "Host: 127.0.0.1\r\n"
                    "Connection: close\r\n"
                    "Content-Length: 0\r\n"
                    "\r\n",
                    t->line
                ),
                t->code
            ));
        }
        Z_ASSERT(lstr_contains(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("TRACE method is not allowed")
        ));

        /* A body needs a length. */
        Z_HELPER_RUN(zhttpd_query_status(
            LSTR("POST /zchk HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"),
            HTTP_CODE_LENGTH_REQUIRED
        ));

        /* An HTTP/1.0 connection closes after the answer. */
        Z_HELPER_RUN(zhttpd_query_status(
            LSTR("GET /zchk HTTP/1.0\r\n\r\n"), HTTP_CODE_OK
        ));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.0 200 OK\r\n")
        ));
        Z_ASSERT(lstr_contains(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("Connection: close\r\n")
        ));
        Z_ASSERT(
            lstr_endswith(LSTR_SB_V(&zhttpd_g.read_buf), LSTR("ZHTTPD OK"))
        );

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(header_errors, "reject invalid headers") {
        t_scope;
        lstr_t prefix = LSTR("GET /zchk HTTP/1.1\r\nX-Big: ");
        const int big_len = 66 << 10;
        char *big = t_new_raw(char, big_len);

        Z_HELPER_RUN(zhttpd_query_status(
            LSTR(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "No colon\r\n"
                "\r\n"
            ),
            HTTP_CODE_BAD_REQUEST
        ));
        Z_HELPER_RUN(zhttpd_query_status(
            LSTR(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "X-Bad: a\rb\r\n"
                "\r\n"
            ),
            HTTP_CODE_BAD_REQUEST
        ));

        /* The headers never end. */
        memset(big, 'x', big_len);
        memcpy(big, prefix.s, prefix.len);
        Z_HELPER_RUN(zhttpd_query_status(
            LSTR_INIT_V(big, big_len), HTTP_CODE_FORBIDDEN
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(chunked_body, "read a chunked request body") {
        t_scope;
        static const char *const bad_chunks[] = {
            "zz\r\n",
            "5 x\r\nhello\r\n",
            "00000000000000005\r\nhello\r\n",
            "5\r\nhelloXX\r\n",
        };
        char *long_line = t_new_raw(char, 2048);

        Z_HELPER_RUN(zhttpd_query_status(
            LSTR(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n"
                "5;name=value\r\n"
                "hello\r\n"
                " 6 \r\n"
                " world\r\n"
                "0\r\n"
                "X-Trailer: value\r\n"
                "\r\n"
            ),
            HTTP_CODE_OK
        ));
        Z_ASSERT_STREQUAL(zhttpd_g.payload.data, "hello world");

        carray_for_each_ptr(chunk, bad_chunks) {
            Z_HELPER_RUN(zhttpd_query_status(
                t_lstr_fmt(
                    "GET /zchk HTTP/1.1\r\n"
                    "Host: 127.0.0.1\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "\r\n"
                    "%s",
                    *chunk
                ),
                HTTP_CODE_BAD_REQUEST
            ));
        }

        /* A line of the chunks or of the trailer is too long. */
        memset(long_line, 'a', 2047);
        long_line[2047] = '\0';
        Z_HELPER_RUN(zhttpd_query_status(
            t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n"
                "%s",
                long_line
            ),
            HTTP_CODE_BAD_REQUEST
        ));
        Z_HELPER_RUN(zhttpd_query_status(
            t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n"
                "0\r\n"
                "X-Trailer: %s",
                long_line
            ),
            HTTP_CODE_BAD_REQUEST
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(compressed_body, "inflate a compressed request body") {
        t_scope;
        const lstr_t text = LSTR("a compressed request body");
        uLongf len = compressBound(text.len);
        byte *zbuf = t_new_raw(byte, len);
        lstr_t compressed;

        Z_ASSERT_EQ(compress2(zbuf, &len, text.data, text.len, 9), Z_OK);
        compressed = LSTR_INIT_V((char *)zbuf, len);

        Z_HELPER_RUN(zhttpd_query_status(
            t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Content-Encoding: deflate\r\n"
                "Content-Length: %d\r\n"
                "\r\n"
                "%*pM",
                compressed.len, LSTR_FMT_ARG(compressed)
            ),
            HTTP_CODE_OK
        ));
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&zhttpd_g.payload), text);

        /* The identity encoding changes nothing. */
        Z_HELPER_RUN(zhttpd_query_status(
            t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Content-Encoding: identity\r\n"
                "Transfer-Encoding: identity\r\n"
                "Content-Length: %d\r\n"
                "\r\n"
                "%*pM",
                text.len, LSTR_FMT_ARG(text)
            ),
            HTTP_CODE_OK
        ));
        Z_ASSERT_LSTREQUAL(LSTR_SB_V(&zhttpd_g.payload), text);

        Z_HELPER_RUN(zhttpd_query_status(
            t_lstr_fmt(
                "GET /zchk HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Content-Encoding: gzip\r\n"
                "Content-Length: %d\r\n"
                "\r\n"
                "%*pM",
                text.len, LSTR_FMT_ARG(text)
            ),
            HTTP_CODE_BAD_REQUEST
        ));
        Z_ASSERT(lstr_contains(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("Invalid compressed data")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(static_file, "serve a regular file of a static directory") {
        t_scope;
        /* Sun, 09 Sep 2001 01:46:40 GMT */
        const struct timespec old[2] = {
            {.tv_sec = 1000000000}, {.tv_sec = 1000000000}
        };
        lstr_t answer;
        char *big;

        Z_HELPER_RUN(zhttpd_static_add_file("hello.txt", LSTR("Hello")));

        Z_HELPER_RUN(zhttpd_static_query("GET", "/hello.txt"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_startswith(answer, LSTR("HTTP/1.1 200 OK\r\n")));
        Z_ASSERT(
            lstr_contains(answer, LSTR("\r\nContent-Type: text/plain\r\n"))
        );
        Z_ASSERT(lstr_contains(answer, LSTR("\r\nContent-Length: 5\r\n")));
        /* A file modified less than 10 seconds ago may change again within
         * the same second: its ETag is weak. */
        Z_ASSERT(lstr_contains(answer, LSTR("\r\nETag: W/\"")));
        Z_ASSERT(lstr_endswith(answer, LSTR("\r\n\r\nHello")));

        Z_HELPER_RUN(zhttpd_static_query("HEAD", "/hello.txt"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_startswith(answer, LSTR("HTTP/1.1 200 OK\r\n")));
        Z_ASSERT(lstr_contains(answer, LSTR("\r\nContent-Length: 5\r\n")));
        Z_ASSERT(lstr_endswith(answer, LSTR("\r\n\r\n")));

        Z_ASSERT_N(utimensat(
            AT_FDCWD, t_fmt("%*pM/hello.txt", LSTR_FMT_ARG(z_tmpdir_g)), old,
            0
        ));
        Z_HELPER_RUN(zhttpd_static_query("GET", "/hello.txt"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_contains(
            answer,
            LSTR("\r\nLast-Modified: Sun, 09 Sep 2001 01:46:40 GMT\r\n")
        ));
        Z_ASSERT(lstr_contains(answer, LSTR("\r\nETag: \"")));

        /* A big file is mapped instead of read. */
        big = t_new_raw(char, 32 << 10);
        memset(big, 'b', 32 << 10);
        Z_HELPER_RUN(
            zhttpd_static_add_file("big.bin", LSTR_INIT_V(big, 32 << 10))
        );
        Z_HELPER_RUN(zhttpd_static_query("GET", "/big.bin"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_startswith(answer, LSTR("HTTP/1.1 200 OK\r\n")));
        Z_ASSERT(
            lstr_contains(answer, LSTR("\r\nContent-Length: 32768\r\n"))
        );
        Z_ASSERT(lstr_endswith(answer, LSTR_INIT_V(big, 32 << 10)));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(static_file_not_found, "reject what is not a regular file") {
        t_scope;
        const char *sub = t_fmt("%*pM/sub", LSTR_FMT_ARG(z_tmpdir_g));

        Z_ASSERT_N(mkdir(sub, 0755));
        Z_ASSERT_N(symlink("/dev/null", t_fmt("%s/null", sub)));

        Z_HELPER_RUN(zhttpd_static_query("GET", "/missing.txt"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 404 Not Found\r\n")
        ));

        /* A directory is only listed when its path ends with a slash. */
        Z_HELPER_RUN(zhttpd_static_query("GET", "/sub"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 404 Not Found\r\n")
        ));

        /* A device is not served. */
        Z_HELPER_RUN(zhttpd_static_query("GET", "/sub/null"));
        Z_ASSERT(lstr_startswith(
            LSTR_SB_V(&zhttpd_g.read_buf), LSTR("HTTP/1.1 404 Not Found\r\n")
        ));

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(static_mime_types, "map the file extensions to a content type") {
        static const struct {
            const char *file;
            const char *hdrs;
        } tests[] = {
            {"a.HTML", "Content-Type: text/html\r\n"},
            {"a.txt.gz",
             "Content-Encoding: gzip\r\nContent-Type: text/plain\r\n"},
            {"a.tar.Z", "Content-Encoding: compress\r\n"
                        "Content-Type: application/x-tar\r\n"},
            {"a.xml.bz2",
             "Content-Encoding: bzip2\r\nContent-Type: text/xml\r\n"},
            {"a.tgz",
             "Content-Type: application/x-tar\r\nContent-Encoding: gzip\r\n"},
            /* Only the outer encoding is sent: the bzip2 of the extension is
             * dropped. */
            {"a.tbz2.gz",
             "Content-Encoding: gzip\r\n"
             "Content-Type: application/x-tar\r\nContent-Length"},
            {"a.bin", "Content-Type: application/octet-stream\r\n"},
            {"README", "Content-Type: application/octet-stream\r\n"},
        };

        carray_for_each_ptr(t, tests) {
            t_scope;

            Z_HELPER_RUN(zhttpd_static_add_file(t->file, LSTR("data")));
            Z_HELPER_RUN(zhttpd_static_query("GET", t_fmt("/%s", t->file)));
            Z_ASSERT(
                lstr_contains(LSTR_SB_V(&zhttpd_g.read_buf), LSTR(t->hdrs)),
                "%s: %*pM", t->file, SB_FMT_ARG(&zhttpd_g.read_buf)
            );
        }

        zhttpd_cleanup();
    } Z_TEST_END;

    Z_TEST(static_dir_index, "list the content of a static directory") {
        t_scope;
        const char *sub = t_fmt("%*pM/sub", LSTR_FMT_ARG(z_tmpdir_g));
        lstr_t answer;

        Z_ASSERT_N(mkdir(sub, 0755));
        Z_ASSERT_N(mkdir(t_fmt("%s/inner", sub), 0755));
        Z_HELPER_RUN(zhttpd_static_add_file("sub/a.txt", LSTR("a")));
        Z_HELPER_RUN(zhttpd_static_add_file("sub/.hidden", LSTR("h")));
        Z_ASSERT_N(symlink("a.txt", t_fmt("%s/link", sub)));

        Z_HELPER_RUN(zhttpd_static_query("GET", "/sub/"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_startswith(answer, LSTR("HTTP/1.1 200 OK\r\n")));
        Z_ASSERT(
            lstr_contains(answer, LSTR("\r\nContent-Type: text/html\r\n"))
        );
        Z_ASSERT(
            lstr_contains(answer, LSTR("<a href=\"a.txt\">a.txt</a><br>"))
        );
        Z_ASSERT(
            lstr_contains(answer, LSTR("<a href=\"inner/\">inner/</a><br>"))
        );
        Z_ASSERT(!lstr_contains(answer, LSTR("hidden")));
        Z_ASSERT(!lstr_contains(answer, LSTR("link")));
        Z_ASSERT(lstr_endswith(answer, LSTR("</body></html>\r\n")));

        Z_HELPER_RUN(zhttpd_static_query("HEAD", "/sub/"));
        answer = LSTR_SB_V(&zhttpd_g.read_buf);
        Z_ASSERT(lstr_startswith(answer, LSTR("HTTP/1.1 200 OK\r\n")));
        Z_ASSERT(lstr_endswith(answer, LSTR("\r\n\r\n")));

        zhttpd_cleanup();
    } Z_TEST_END;

    zhttpd_cleanup();
} Z_GROUP_END;

static void z_http2_add_frame(
    sb_t *out, uint32_t len, uint8_t type, uint8_t flags, uint32_t stream_id
)
{
    byte *hdr = (byte *)sb_growlen(out, HTTP2_LEN_FRAME_HDR);

    put_unaligned_be24(hdr, len);
    hdr[3] = type;
    hdr[4] = flags;
    put_unaligned_be32(hdr + 5, stream_id);
    sb_add0s(out, len);
}

/* A server connection whose httpds can answer, without a real socket. */
static int z_http2_server_conn_init(http2_conn_t *w)
{
    http2_server_t *server = http2_server_new();
    int fds[2];

    http2_conn_init(w);
    /* Never polled: the httpd only sets its mask. */
    Z_ASSERT_N(pipe(fds));
    close(fds[1]);
    w->ev = el_fd_register(fds[0], true, POLLIN, http2_conn_on_connect, w);
    server->conn = w;
    server->httpd_cfg = httpd_cfg_new();
    server->httpd_cfg->nb_conns++;
    w->server_ctx = server;
    Z_HELPER_END;
}

Z_GROUP_EXPORT(http2_framing) {
    Z_TEST(
        continuation_flood,
        "a HEADERS frame followed by CONTINUATION frames whose cumulative "
        "size exceeds the header-block limit (and that never set "
        "END_HEADERS) must trigger a connection error, not unbounded "
        "buffering"
    ) {
        http2_conn_t w;
        uint32_t payload = HTTP2_LEN_MAX_FRAME_SIZE_INIT;
        int total;
        SB_1k(frames);

        /* Initial HEADERS without END_HEADERS, on a client stream. */
        z_http2_add_frame(
            &frames, payload, HTTP2_TYPE_HEADERS, HTTP2_FLAG_NONE, 1
        );
        total = payload;
        /* CONTINUATION frames, none with END_HEADERS, until the cumulative
         * header-block size exceeds the limit. */
        while (total <= HTTP2_LEN_MAX_HDR_BLOCK_SIZE) {
            z_http2_add_frame(
                &frames, payload, HTTP2_TYPE_CONTINUATION, HTTP2_FLAG_NONE, 1
            );
            total += HTTP2_LEN_FRAME_HDR + payload;
        }

        http2_conn_init(&w);
        /* Skip the preface/settings handshake and feed frames directly. */
        w.state = HTTP2_PARSE_COMMON_HDR;
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);
        Z_ASSERT(
            w.abort_in_flight,
            "the CONTINUATION flood must trigger a connection error"
        );
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        rst_stream_bad_length,
        "a RST_STREAM frame whose length is not 4 octets must be a frame "
        "error (rfc 9113 6.4)"
    ) {
        http2_conn_t w;
        /* A 4-octet error code followed by one extra octet (length 5). */
        static const byte payload[5] = {0, 0, 0, 0, 0};
        int res;

        http2_conn_init(&w);
        /* Open client stream 1 so the RST targets a resettable stream: an
         * idle-stream RST would already be a protocol error and would mask
         * the length check. */
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 1), HTTP2_STREAM_EV_1ST_HDRS
        );
        res = http2_conn_parse_rst_stream(
            &w, 1, ps_init(payload, sizeof(payload)), HTTP2_FLAG_NONE
        );
        Z_ASSERT_NEG(res, "RST_STREAM with length != 4 must be rejected");
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        max_header_list_size,
        "a header block that decodes to more than the header-list limit "
        "must be rejected (HPACK decompression bomb)"
    ) {
        t_scope;
        http2_conn_t enc;
        http2_conn_t dec;
        http2_header_info_t info;
        char bigbuf[1024];
        lstr_t big = LSTR_INIT_V(bigbuf, sizeof(bigbuf));
        SB_1k(blk);
        SB_1k(headerlines);
        int rc;

        memset(bigbuf, 'x', sizeof(bigbuf));
        http2_conn_init(&enc);
        http2_conn_init(&dec);
        /* ~81 KiB of decoded headers from a small compressed block: the
         * repeated header is held in the HPACK dynamic table, so each
         * occurrence after the first is a tiny indexed reference. */
        for (int i = 0; i < 81; i++) {
            http2_conn_pack_single_hdr(&enc, LSTR("x-pad"), big, &blk);
        }
        rc = t_http2_conn_decode_header_block(
            &dec, ps_initsb(&blk), &info, &headerlines
        );
        Z_ASSERT_NEG(rc, "an over-large decoded header list must be refused");
        http2_conn_wipe(&enc);
        http2_conn_wipe(&dec);
    } Z_TEST_END;

    Z_TEST(
        headers_priority_missing_weight,
        "a HEADERS frame with the PRIORITY flag but a priority section "
        "truncated to 4 bytes (missing the weight byte) must be rejected "
        "as a frame error rather than triggering an out-of-bounds read"
    ) {
        http2_conn_t w;
        /* The priority section is 5 octets: a 4-octet stream dependency
         * followed by a 1-octet weight. Provide only the 4-octet dependency
         * so that, before the fix, the missing weight byte made the header
         * block reassembly read one byte past the end of the payload. */
        static const byte payload[4] = {0, 0, 0, 0};
        int res;

        http2_conn_init(&w);
        res = http2_conn_parse_headers(
            &w, 1, ps_init(payload, sizeof(payload)),
            HTTP2_FLAG_PRIORITY | HTTP2_FLAG_END_HEADERS
        );
        Z_ASSERT_NEG(res, "truncated priority section must be a frame error");
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        rst_stream_reaped,
        "a stream that the peer resets must be reaped (removed from the "
        "connection's stream table), not retained for the whole lifetime "
        "of the connection (rapid-reset memory growth, cve-2023-44487)"
    ) {
        http2_conn_t w;
        SB_1k(frames);

        http2_conn_init(&w);
        /* Open peer (client) stream 1 directly: feeding a real HEADERS frame
         * would reach http2_stream_on_accept(), which needs a server backend
         * that this framing-level unit test does not set up. */
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 1), HTTP2_STREAM_EV_1ST_HDRS
        );
        Z_ASSERT_EQ(qm_len(qstream, &w.streams), 1);

        /* The peer resets stream 1 (payload is a 4-octet NO_ERROR code). */
        z_http2_add_frame(
            &frames, HTTP2_LEN_RST_STREAM_PAYLOAD, HTTP2_TYPE_RST_STREAM,
            HTTP2_FLAG_NONE, 1
        );
        w.state = HTTP2_PARSE_COMMON_HDR;
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);

        Z_ASSERT(!w.abort_in_flight, "a valid RST_STREAM is not an error");
        Z_ASSERT_ZERO(
            qm_len(qstream, &w.streams),
            "a peer-reset stream must be reaped, not retained"
        );
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        rst_stream_twice,
        "two RST_STREAM frames on the same stream (rapid reset) must be a "
        "clean protocol error, not a state-machine inconsistency"
    ) {
        http2_conn_t w;
        SB_1k(frames);

        http2_conn_init(&w);
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 1), HTTP2_STREAM_EV_1ST_HDRS
        );
        /* The peer resets stream 1 twice in the same input buffer. The first
         * RST deletes the stream (the peer must send no further frame after
         * its RST); the second is then a frame on an untracked closed id, a
         * clean connection PROTOCOL_ERROR (not a state-machine
         * inconsistency). */
        z_http2_add_frame(
            &frames, HTTP2_LEN_RST_STREAM_PAYLOAD, HTTP2_TYPE_RST_STREAM,
            HTTP2_FLAG_NONE, 1
        );
        z_http2_add_frame(
            &frames, HTTP2_LEN_RST_STREAM_PAYLOAD, HTTP2_TYPE_RST_STREAM,
            HTTP2_FLAG_NONE, 1
        );
        w.state = HTTP2_PARSE_COMMON_HDR;
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);
        Z_ASSERT(
            w.abort_in_flight,
            "a second RST_STREAM must trigger a connection error"
        );
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        closed_streams_bounded,
        "fully-closed streams must not accumulate for the whole lifetime "
        "of the connection: the closed-stream table is bounded by "
        "max-concurrent-streams, evicting the oldest (FIFO)"
    ) {
        http2_conn_t w;

        http2_conn_init(&w);
        /* Cap the closed-stream memory at a small value for the test. */
        OPT_SET(w.settings.max_concurrent_streams, 4);
        /* Simulate 1000 completed GET-like requests: opened with END_STREAM
         * from the peer and answered with END_STREAM from us. */
        for (uint32_t id = 1; id <= 1999; id += 2) {
            http2_stream_t *stream = http2_stream_get(&w, id);

            http2_stream_handle_events(
                &w, stream, HTTP2_STREAM_EV_1ST_HDRS_EOS_RECV
            );
            http2_stream_handle_events(&w, stream, HTTP2_STREAM_EV_EOS_SENT);
        }
        Z_ASSERT_EQ(
            qm_len(qstream, &w.streams), 4,
            "the closed-stream table must stay bounded by the cap"
        );
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        late_frames_after_local_reset,
        "frames in flight when we reset a stream must be discarded: not "
        "dispatched, not reset again, not accounted twice"
    ) {
        enum { LATE_HEADERS, LATE_DATA, LATE_WINDOW_UPDATE };
        struct {
            int type;
            unsigned hdr_flags;
            bool eos;
        } cases[] = {
            {LATE_HEADERS, HTTP2_HDR_FLAG_HAS_STATUS, false},
            {LATE_HEADERS, HTTP2_HDR_FLAG_HAS_STATUS, true},
            /* Malformed: must be discarded too, not reset again. */
            {LATE_HEADERS, HTTP2_HDR_FLAG_HAS_EXTRA_PSEUDO_HDR, false},
            {LATE_DATA, 0, true},
            {LATE_DATA, 0, false},
            /* A 0 increment calls for a reset. */
            {LATE_WINDOW_UPDATE, 0, false},
        };
        int frame_len = HTTP2_LEN_MAX_FRAME_SIZE_INIT;
        http2_conn_t w;

        http2_conn_init(&w);
        w.is_client = true;

        for (int i = 0; i < countof(cases); i++) {
            uint32_t stream_id = 1 + 2 * i;
            http2_stream_t *stream = http2_stream_get(&w, stream_id);
            http2_header_info_t info = {
                .flags = cases[i].hdr_flags,
            };
            bool eos = cases[i].eos;
            int ob_len;

            /* Our request is fully sent, then cancelled (e.g. the query is
             * destroyed at shutdown), which resets the stream. */
            http2_stream_handle_events(
                &w, stream, HTTP2_STREAM_EV_1ST_HDRS_EOS_SENT
            );
            http2_stream_send_reset_cancel(&w, stream, "local reset");
            ob_len = w.ob.sb.len;

            /* What the server had already sent arrives. */
            if (cases[i].type == LATE_HEADERS) {
                Z_ASSERT_N(http2_stream_do_recv_headers(
                    &w, stream_id, &info, ps_init(NULL, 0), eos
                ));
            } else if (cases[i].type == LATE_WINDOW_UPDATE) {
                Z_ASSERT_N(
                    http2_stream_do_recv_window_update(&w, stream_id, 0)
                );
            } else {
                /* Enough to replenish the window of a live stream. */
                for (int f = 0; f < 2; f++) {
                    Z_ASSERT_N(http2_stream_do_recv_data(
                        &w, stream_id, ps_init(NULL, 0), frame_len,
                        eos && f == 1
                    ));
                }
            }
            Z_ASSERT_EQ(
                w.ob.sb.len, ob_len,
                "nothing must be sent on a stream we reset"
            );
            Z_ASSERT(
                !http2_conn_has_pending_streams(&w),
                "a reset stream must not be left pending"
            );
            Z_ASSERT_EQ(w.queries_can_recv, 0);
            Z_ASSERT_EQ(w.queries_can_send, 0);
        }
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        end_after_early_response,
        "the DATA or trailers ending a request we answered early must "
        "not be answered by a RST_STREAM (RFC 9113 5.1)"
    ) {
        struct {
            lstr_t method;
            bool trailers;
        } cases[] = {
            /* 501: the httpd ctx stays attached until the request ends, and
             * trailers are refused on a Content-Length body. */
            {LSTR_IMMED("POST"), true},
            /* 204: headers-only, the httpd ctx is detached at once. */
            {LSTR_IMMED("OPTIONS"), false},
            {LSTR_IMMED("OPTIONS"), true},
        };
        http2_header_info_t trailers = {0};
        http2_conn_t w;

        Z_HELPER_RUN(z_http2_server_conn_init(&w));
        for (int i = 0; i < countof(cases); i++) {
            uint32_t stream_id = 1 + 2 * i;
            http2_header_info_t req = {
                .flags = HTTP2_HDR_FLAG_HAS_METHOD |
                         HTTP2_HDR_FLAG_HAS_SCHEME | HTTP2_HDR_FLAG_HAS_PATH,
                .method = cases[i].method,
                .scheme = LSTR_IMMED("http"),
                .path = LSTR_IMMED("/zchk"),
                .authority = LSTR_IMMED("127.0.0.1"),
                .content_length = LSTR_IMMED("4"),
            };
            http2_stream_t *stream;
            int ob_len;

            /* No handler: the httpd answers before the body arrives. */
            Z_ASSERT_N(http2_stream_do_recv_headers(
                &w, stream_id, &req, ps_initstr("content-length: 4\r\n"),
                false
            ));
            http2_conn_on_streams_can_write_server(&w);
            stream = http2_stream_get(&w, stream_id);
            Z_ASSERT(
                stream->events & HTTP2_STREAM_EV_EOS_SENT,
                "the early response must be fully sent"
            );
            ob_len = w.ob.sb.len;

            if (cases[i].trailers) {
                Z_ASSERT_N(http2_stream_do_recv_headers(
                    &w, stream_id, &trailers, ps_init(NULL, 0), true
                ));
            } else {
                Z_ASSERT_N(http2_stream_do_recv_data(
                    &w, stream_id, ps_initstr("body"), 4, true
                ));
            }
            Z_ASSERT(http2_stream_is_closed(stream));
            Z_ASSERT_EQ(
                w.ob.sb.len, ob_len, "nothing must be sent on a closed stream"
            );
            Z_ASSERT_NULL(stream->http2d_ctx);
        }

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_server_delete(&w.server_ctx);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        max_concurrent_streams,
        "at the advertised max-concurrent-streams limit a new peer "
        "stream must be refused (REFUSED_STREAM), not accepted "
        "(RFC 9113 5.1.2; bounds concurrency / rapid reset)"
    ) {
        http2_conn_t w;
        http2_header_info_t info = {
            .flags = HTTP2_HDR_FLAG_HAS_SCHEME | HTTP2_HDR_FLAG_HAS_PATH |
                     HTTP2_HDR_FLAG_HAS_METHOD,
        };
        http2_stream_t *stream;
        pstream_t rst;
        http2_frame_info_t frame;
        uint32_t error_code = 0;
        int res;

        http2_conn_init(&w);
        /* Advertise a small limit of 2 concurrent streams. */
        OPT_SET(w.settings.max_concurrent_streams, 2);
        /* Two peer (client) streams already open -> at the limit. */
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 1), HTTP2_STREAM_EV_1ST_HDRS
        );
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 3), HTTP2_STREAM_EV_1ST_HDRS
        );
        Z_ASSERT_EQ(w.peer_streams_open, 2U);

        /* A third HEADERS must be refused without being dispatched (no
         * on_accept), so the connection stays healthy. */
        res = http2_stream_do_recv_headers(
            &w, 5, &info, ps_init(NULL, 0), true
        );
        Z_ASSERT_N(res, "a refused stream is not a connection error");
        stream = http2_stream_get(&w, 5);
        Z_ASSERT(
            stream->events & HTTP2_STREAM_EV_RST_SENT,
            "the over-limit stream must be reset"
        );
        Z_ASSERT_NULL(
            stream->http2_ctx, "the over-limit stream must not be accepted"
        );
        Z_ASSERT_EQ(
            w.peer_streams_open, 2U,
            "a refused stream must not consume a slot"
        );

        /* The wire carries a RST_STREAM(REFUSED_STREAM) for stream 5. */
        rst = ps_initsb(&w.ob.sb);
        Z_ASSERT_N(http2_parse_frame_hdr(&rst, &frame));
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_RST_STREAM);
        Z_ASSERT_EQ(frame.stream_id, 5U);
        Z_ASSERT_N(ps_get_be32(&rst, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_REFUSED_STREAM);

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        goaway_refuses_new_stream,
        "after a GOAWAY a new peer stream must be refused "
        "(REFUSED_STREAM), not dispatched: the refuse path must skip "
        "on_accept (which would spawn an upstream backend)"
    ) {
        http2_conn_t w;
        http2_header_info_t info = {
            .flags = HTTP2_HDR_FLAG_HAS_SCHEME | HTTP2_HDR_FLAG_HAS_PATH |
                     HTTP2_HDR_FLAG_HAS_METHOD,
        };
        http2_stream_t *stream;
        pstream_t rst;
        http2_frame_info_t frame;
        uint32_t error_code;
        int res;

        http2_conn_init(&w);
        /* The connection is finalizing (a GOAWAY was received). */
        w.goaway_recv = true;

        /* A new peer HEADERS must be refused without being dispatched. Before
         * the fix the refuse path tested a stale local snapshot of the stream
         * flags instead of the live state, so it still ran on_accept on the
         * just-reset stream. */
        res = http2_stream_do_recv_headers(
            &w, 1, &info, ps_init(NULL, 0), true
        );
        Z_ASSERT_N(res, "a refused stream is not a connection error");
        stream = http2_stream_get(&w, 1);
        Z_ASSERT(
            stream->events & HTTP2_STREAM_EV_RST_SENT,
            "the refused stream must be reset"
        );
        Z_ASSERT_NULL(
            stream->http2_ctx, "the refused stream must not be accepted"
        );

        /* The wire carries a RST_STREAM(REFUSED_STREAM) for stream 1. */
        rst = ps_initsb(&w.ob.sb);
        Z_ASSERT_N(http2_parse_frame_hdr(&rst, &frame));
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_RST_STREAM);
        Z_ASSERT_EQ(frame.stream_id, 1U);
        Z_ASSERT_N(ps_get_be32(&rst, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_REFUSED_STREAM);

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        rst_after_local_reset,
        "a peer RST_STREAM after we already reset the stream must release "
        "its concurrency slot exactly once (no counter underflow)"
    ) {
        http2_conn_t w;
        http2_stream_t *stream;

        http2_conn_init(&w);
        OPT_SET(w.settings.max_concurrent_streams, 2);
        stream = http2_stream_get(&w, 1);
        http2_stream_handle_events(&w, stream, HTTP2_STREAM_EV_1ST_HDRS);
        Z_ASSERT_EQ(w.peer_streams_open, 1U);
        /* We reset the stream ourselves (e.g. an error response). */
        http2_stream_error(&w, stream, CANCEL, "local reset");
        Z_ASSERT_EQ(w.peer_streams_open, 0U);
        /* The peer also resets it (race): the slot must not be released a
         * second time, otherwise the unsigned counter would underflow and
         * wedge the connection (every later stream refused). */
        Z_ASSERT_N(
            http2_stream_do_recv_rst_stream(&w, 1, HTTP2_CODE_NO_ERROR)
        );
        Z_ASSERT_EQ(
            w.peer_streams_open, 0U, "the slot must be released exactly once"
        );
        Z_ASSERT_EQ(w.queries_can_recv, 0);
        Z_ASSERT_EQ(w.queries_can_send, 0);
        Z_ASSERT_ZERO(
            w.reset_streams,
            "a peer RST that merely echoes our own reset must not "
            "be charged to the rapid-reset budget"
        );
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        rapid_reset_flood,
        "a peer that keeps opening streams then immediately resetting them "
        "(rapid reset, cve-2023-44487) must be aborted "
        "(enhance_your_calm) once its resets outpace the streams it "
        "completes, even though it never exceeds max-concurrent-streams"
    ) {
        http2_conn_t w;
        pstream_t goaway;
        http2_frame_info_t frame = {.type = 0};
        uint32_t last_stream_id;
        uint32_t error_code;
        sb_t frames;

        sb_init(&frames);
        http2_conn_init(&w);
        w.state = HTTP2_PARSE_COMMON_HDR;
        /* One reset more than the burst we tolerate without any completed
         * stream to offset it. Each peer stream is opened directly (feeding a
         * real HEADERS frame would reach http2_stream_on_accept(), which
         * needs a server backend) then reset by the peer on the wire. */
        for (uint32_t i = 0; i <= HTTP2_LEN_MAX_RESET_STREAMS_BURST; i++) {
            uint32_t id = 2 * i + 1;

            http2_stream_handle_events(
                &w, http2_stream_get(&w, id), HTTP2_STREAM_EV_1ST_HDRS
            );
            z_http2_add_frame(
                &frames, HTTP2_LEN_RST_STREAM_PAYLOAD, HTTP2_TYPE_RST_STREAM,
                HTTP2_FLAG_NONE, id
            );
        }
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);

        Z_ASSERT(
            w.abort_in_flight, "a rapid-reset flood must abort the connection"
        );
        /* Walk past any queued frames to the final GOAWAY. */
        goaway = ps_initsb(&w.ob.sb);
        while (!ps_done(&goaway)) {
            Z_ASSERT_N(http2_parse_frame_hdr(&goaway, &frame));
            if (frame.type == HTTP2_TYPE_GOAWAY) {
                break;
            }
            Z_ASSERT_N(ps_skip(&goaway, frame.len));
        }
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_GOAWAY);
        Z_ASSERT_N(ps_get_be32(&goaway, &last_stream_id));
        Z_ASSERT_N(ps_get_be32(&goaway, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_ENHANCE_YOUR_CALM);

        sb_wipe(&frames);
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        data_exceeds_recv_window,
        "DATA that overruns the advertised connection receive window "
        "must be a connection error (FLOW_CONTROL_ERROR, RFC 9113 6.9.1), "
        "not silently accepted with the window topped back up"
    ) {
        http2_conn_t w;
        pstream_t goaway;
        http2_frame_info_t frame;
        uint32_t last_stream_id;
        uint32_t error_code;
        SB_1k(frames);

        http2_conn_init(&w);
        /* Open peer (client) stream 1 so the DATA targets a live stream. */
        http2_stream_handle_events(
            &w, http2_stream_get(&w, 1), HTTP2_STREAM_EV_1ST_HDRS
        );
        /* Shrink the connection receive window so the next DATA frame
         * overruns it: a peer ignoring the window we advertised. */
        w.recv_window = 4;
        /* A DATA frame of 8 octets exceeds the 4-octet window. */
        z_http2_add_frame(&frames, 8, HTTP2_TYPE_DATA, HTTP2_FLAG_NONE, 1);
        w.state = HTTP2_PARSE_COMMON_HDR;
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);

        Z_ASSERT(
            w.abort_in_flight,
            "DATA beyond the connection window must abort the "
            "connection"
        );
        /* The wire carries a GOAWAY(FLOW_CONTROL_ERROR). */
        goaway = ps_initsb(&w.ob.sb);
        Z_ASSERT_N(http2_parse_frame_hdr(&goaway, &frame));
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_GOAWAY);
        Z_ASSERT_N(ps_get_be32(&goaway, &last_stream_id));
        Z_ASSERT_N(ps_get_be32(&goaway, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_FLOW_CONTROL_ERROR);

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        data_exceeds_stream_recv_window,
        "DATA that overruns the advertised stream receive window must be "
        "a FLOW_CONTROL_ERROR (RFC 9113 6.9.1) too, even when the "
        "connection window still has room"
    ) {
        http2_conn_t w;
        http2_stream_t *stream;
        pstream_t goaway;
        http2_frame_info_t frame;
        uint32_t last_stream_id;
        uint32_t error_code;
        SB_1k(frames);

        http2_conn_init(&w);
        stream = http2_stream_get(&w, 1);
        http2_stream_handle_events(&w, stream, HTTP2_STREAM_EV_1ST_HDRS);
        /* Leave the connection window large (checked first) but shrink the
         * stream window so the DATA frame overruns the stream window. */
        stream->recv_window = 4;
        /* A DATA frame of 8 octets exceeds the 4-octet stream window. */
        z_http2_add_frame(&frames, 8, HTTP2_TYPE_DATA, HTTP2_FLAG_NONE, 1);
        w.state = HTTP2_PARSE_COMMON_HDR;
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);

        Z_ASSERT(
            w.abort_in_flight,
            "DATA beyond the stream window must abort the connection"
        );
        goaway = ps_initsb(&w.ob.sb);
        Z_ASSERT_N(http2_parse_frame_hdr(&goaway, &frame));
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_GOAWAY);
        Z_ASSERT_N(ps_get_be32(&goaway, &last_stream_id));
        Z_ASSERT_N(ps_get_be32(&goaway, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_FLOW_CONTROL_ERROR);

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        ping_flood,
        "a flood of PING frames, each echoed as a PING ACK, must be "
        "treated as a flood and aborted (ENHANCE_YOUR_CALM, "
        "CVE-2019-9512), not answered without bound"
    ) {
        http2_conn_t w;
        pstream_t goaway;
        http2_frame_info_t frame = {.type = 0};
        uint32_t last_stream_id;
        uint32_t error_code;
        sb_t frames;

        sb_init(&frames);
        http2_conn_init(&w);
        w.state = HTTP2_PARSE_COMMON_HDR;
        /* One PING more than we are willing to answer before a flush. */
        for (int i = 0; i <= HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES; i++) {
            z_http2_add_frame(
                &frames, HTTP2_LEN_PING_PAYLOAD, HTTP2_TYPE_PING,
                HTTP2_FLAG_NONE, 0
            );
        }
        sb_add(&w.ibuf, frames.data, frames.len);
        http2_conn_process_input_buffer(&w);

        Z_ASSERT(w.abort_in_flight, "a PING flood must abort the connection");
        /* Walk past the queued PING ACKs to the final GOAWAY. */
        goaway = ps_initsb(&w.ob.sb);
        while (!ps_done(&goaway)) {
            Z_ASSERT_N(http2_parse_frame_hdr(&goaway, &frame));
            if (frame.type == HTTP2_TYPE_GOAWAY) {
                break;
            }
            Z_ASSERT_N(ps_skip(&goaway, frame.len));
        }
        Z_ASSERT_EQ(frame.type, (uint8_t)HTTP2_TYPE_GOAWAY);
        Z_ASSERT_N(ps_get_be32(&goaway, &last_stream_id));
        Z_ASSERT_N(ps_get_be32(&goaway, &error_code));
        Z_ASSERT_EQ(error_code, (uint32_t)HTTP2_CODE_ENHANCE_YOUR_CALM);

        sb_wipe(&frames);
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        ping_flood_trickle_read,
        "a peer that trickle-reads a single byte must not be able to clear "
        "the PING/SETTINGS flood counter: the drain gate arms only once the "
        "queue crosses MAX/2 and then credits half the budget per fully "
        "drained backlog, so reading one byte between bursts cannot defeat "
        "the flood guard"
    ) {
        const unsigned half = HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES / 2;
        const unsigned near_limit = HTTP2_LEN_MAX_QUEUED_CTRL_FRAMES - 1;
        http2_conn_t w;

        http2_conn_init(&w);
        w.state = HTTP2_PARSE_COMMON_HDR;

        /* Below the threshold the gate stays disarmed and the counter is left
         * untouched -- even a flush that empties the buffer must not credit a
         * peer that is nowhere near flooding. */
        w.queued_control_frames = half - 1;
        http2_conn_account_control_frame_drain(&w, 1000, 0);
        Z_ASSERT_EQ(
            w.control_frames_drain, 0,
            "below MAX/2 the drain gate must not arm"
        );
        Z_ASSERT_EQ(
            w.queued_control_frames, half - 1,
            "below MAX/2 the counter must be left untouched"
        );

        /* Model a near-flood: the counter sits just under the hard limit with
         * a 1000-byte backlog of un-acked ACKs. A single-byte flush (a peer
         * trickle-reading our answers) arms the gate to the *whole* backlog
         * and nibbles one byte off; it must not credit the counter. */
        w.queued_control_frames = near_limit;
        http2_conn_account_control_frame_drain(&w, 1000, 999);
        Z_ASSERT_EQ(
            w.control_frames_drain, 999,
            "the gate is armed to the backlog, minus the byte flushed"
        );
        Z_ASSERT_EQ(
            w.queued_control_frames, near_limit,
            "a single-byte read must not credit the flood counter"
        );

        /* Further partial flushes only decrement the gate. */
        http2_conn_account_control_frame_drain(&w, 999, 1);
        Z_ASSERT_EQ(w.control_frames_drain, 1);
        Z_ASSERT_EQ(w.queued_control_frames, near_limit);

        /* Only once the whole armed backlog has drained is the peer credited,
         * and then by half the budget -- not a full reset -- so a peer that
         * re-floods after each drain still climbs toward the hard limit. */
        http2_conn_account_control_frame_drain(&w, 1, 0);
        Z_ASSERT_EQ(
            w.control_frames_drain, 0, "the armed backlog has fully drained"
        );
        Z_ASSERT_EQ(
            w.queued_control_frames, near_limit - half,
            "draining the backlog credits only half the budget"
        );

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(
        enable_push_directional,
        "SETTINGS_ENABLE_PUSH is directional (RFC 9113 6.5.2): a server "
        "may receive 0 or 1 from a client, but a client must reject a "
        "non-zero value from a server (a server cannot enable push)"
    ) {
        http2_conn_t w;

        /* As a server, ENABLE_PUSH=1 from the peer (a client) is valid. */
        http2_conn_init(&w);
        Z_ASSERT_N(
            http2_conn_process_peer_settings(&w, HTTP2_ID_ENABLE_PUSH, 1)
        );
        Z_ASSERT(!w.abort_in_flight, "a client may set ENABLE_PUSH=1");
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);

        /* As a client, ENABLE_PUSH!=0 from the peer (a server) is an error.
         */
        http2_conn_init(&w);
        w.is_client = true;
        Z_ASSERT_NEG(
            http2_conn_process_peer_settings(&w, HTTP2_ID_ENABLE_PUSH, 1)
        );
        Z_ASSERT(
            w.abort_in_flight, "a server must not enable push on the client"
        );
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
    } Z_TEST_END;

    Z_TEST(header_table_size_update,
           "a peer HEADER_TABLE_SIZE below our encoder table size is "
           "signaled at the start of the next header block (RFC 7541 4.2)") {
        /* ":status: 200" is the static table entry 8 */
        static const byte status_200 = 0x88;
        http2_conn_t w;
        SB_1k(blk);

#define Z_PACK_BLOCK()                                                       \
    do {                                                                     \
        sb_reset(&blk);                                                      \
        http2_conn_pack_single_hdr(&w, LSTR(":status"), LSTR("200"), &blk);  \
    } while (0)

        http2_conn_init(&w);

        /* A reduction is signaled once, before the first header. */
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 0
        ));
        Z_PACK_BLOCK();
        Z_ASSERT_DATAEQUAL(
            LSTR_SB_V(&blk), LSTR_DATA_V(((byte[]){0x20, status_200}), 2)
        );
        Z_ASSERT_EQ(w.enc.tbl_size_limit, 0U);
        Z_PACK_BLOCK();
        Z_ASSERT_DATAEQUAL(LSTR_SB_V(&blk), LSTR_DATA_V(&status_200, 1));

        /* An increase needs no update. */
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 8192
        ));
        Z_PACK_BLOCK();
        Z_ASSERT_DATAEQUAL(LSTR_SB_V(&blk), LSTR_DATA_V(&status_200, 1));
        Z_ASSERT_EQ(w.enc.tbl_size_limit, 0U);

        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);

        /* Several changes between two blocks: the smallest size, then the
         * final one (4096 is 0x3f 0xe1 0x1f with a 5-bit prefix). */
        http2_conn_init(&w);
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 0
        ));
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 1024
        ));
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 8192
        ));
        Z_PACK_BLOCK();
        Z_ASSERT_DATAEQUAL(
            LSTR_SB_V(&blk),
            LSTR_DATA_V(((byte[]){0x20, 0x3f, 0xe1, 0x1f, status_200}), 5)
        );
        Z_ASSERT_EQ(w.enc.tbl_size_limit, 4096U);
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);

        /* Successive reductions: only the smallest one is signaled. */
        http2_conn_init(&w);
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 2048
        ));
        Z_ASSERT_N(http2_conn_process_peer_settings(
            &w, HTTP2_ID_HEADER_TABLE_SIZE, 1024
        ));
        Z_PACK_BLOCK();
        /* 1024 is 0x3f 0xe1 0x07 with a 5-bit prefix */
        Z_ASSERT_DATAEQUAL(
            LSTR_SB_V(&blk),
            LSTR_DATA_V(((byte[]){0x3f, 0xe1, 0x07, status_200}), 4)
        );
        Z_ASSERT_EQ(w.enc.tbl_size_limit, 1024U);
        http2_conn_close_streams_internal(&w, 0, 0);
        http2_conn_wipe(&w);
#undef Z_PACK_BLOCK
    } Z_TEST_END;
} Z_GROUP_END;

/* }}} */
