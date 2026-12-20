#include "ipp_codec.h"
#include "m1005_xqx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IPP_MAX_RAW_BYTES (32 * 1024)

int ipp_req_read(ipp_req_t *req, ipp_exact_read_fn read_exact, void *ctx)
{
    if (!req || !read_exact) {
        return IPP_STATUS_BAD_REQUEST;
    }
    memset(req, 0, sizeof(*req));

    uint8_t hdr[8];
    if (read_exact(ctx, hdr, 8) != 0) {
        return IPP_STATUS_BAD_REQUEST;
    }
    req->major = hdr[0];
    req->minor = hdr[1];
    req->op_id = (uint16_t)((hdr[2] << 8) | hdr[3]);
    req->request_id = ((uint32_t)hdr[4] << 24) |
                      ((uint32_t)hdr[5] << 16) |
                      ((uint32_t)hdr[6] << 8)  |
                      (uint32_t)hdr[7];

    size_t cap = 2048;
    req->raw_buf = (uint8_t *)malloc(cap);
    if (!req->raw_buf) {
        return IPP_STATUS_INTERNAL_ERROR;
    }

    for (;;) {
        uint8_t tag = 0;
        if (read_exact(ctx, &tag, 1) != 0) {
            return IPP_STATUS_BAD_REQUEST;
        }
        if (req->raw_len + 8 > cap) {
            if (cap >= IPP_MAX_RAW_BYTES) return IPP_STATUS_BAD_REQUEST;
            cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(req->raw_buf, cap);
            if (!nb) return IPP_STATUS_INTERNAL_ERROR;
            req->raw_buf = nb;
        }
        req->raw_buf[req->raw_len++] = tag;
        if (tag == IPP_TAG_END) {
            break;
        }
        if (tag <= 0x0F) {
            continue;
        }

        /* Read name-length + name, then value-length + value */
        for (int part = 0; part < 2; part++) {
            uint8_t lb[2];
            if (read_exact(ctx, lb, 2) != 0) {
                return IPP_STATUS_BAD_REQUEST;
            }
            size_t len = ((size_t)lb[0] << 8) | lb[1];
            if (req->raw_len + 2 + len + 1 > cap) {
                while (req->raw_len + 2 + len + 1 > cap) {
                    cap *= 2;
                }
                if (cap > IPP_MAX_RAW_BYTES) {
                    return IPP_STATUS_BAD_REQUEST;
                }
                uint8_t *nb = (uint8_t *)realloc(req->raw_buf, cap);
                if (!nb) return IPP_STATUS_INTERNAL_ERROR;
                req->raw_buf = nb;
            }
            req->raw_buf[req->raw_len++] = lb[0];
            req->raw_buf[req->raw_len++] = lb[1];
            if (len > 0 && read_exact(ctx, req->raw_buf + req->raw_len, len) != 0) {
                return IPP_STATUS_BAD_REQUEST;
            }
            req->raw_len += len;
        }
    }

    /* Index parsed attributes */
    uint8_t cur_group = 0;
    size_t pos = 0;
    while (pos < req->raw_len) {
        uint8_t tag = req->raw_buf[pos++];
        if (tag == IPP_TAG_END) break;
        if (tag <= 0x0F) {
            cur_group = tag;
            continue;
        }
        uint16_t nl = (uint16_t)((req->raw_buf[pos] << 8) | req->raw_buf[pos + 1]);
        const char *name = (const char *)(req->raw_buf + pos + 2);
        pos += 2 + nl;
        uint16_t vl = (uint16_t)((req->raw_buf[pos] << 8) | req->raw_buf[pos + 1]);
        const uint8_t *val = req->raw_buf + pos + 2;
        pos += 2 + vl;

        if (req->attr_count < IPP_MAX_PARSED_ATTRS) {
            ipp_attr_t *a = &req->attrs[req->attr_count++];
            a->group = cur_group;
            a->tag = tag;
            a->name = name;
            a->name_len = nl;
            a->value = val;
            a->value_len = vl;
        }
    }

    if (req->major < 1 || req->major > 2) {
        return IPP_STATUS_VERSION_NOT_SUPPORTED;
    }
    return 0;
}

void ipp_req_free(ipp_req_t *req)
{
    if (req) {
        free(req->raw_buf);
        req->raw_buf = NULL;
    }
}

int ipp_req_find_index(const ipp_req_t *req, uint8_t group, const char *name)
{
    if (!req || !name) return -1;
    size_t n = strlen(name);
    for (int i = 0; i < req->attr_count; i++) {
        if ((group == 0 || req->attrs[i].group == group) &&
            req->attrs[i].name_len == n &&
            memcmp(req->attrs[i].name, name, n) == 0) {
            return i;
        }
    }
    return -1;
}

const ipp_attr_t *ipp_req_find(const ipp_req_t *req, uint8_t group, const char *name)
{
    int idx = ipp_req_find_index(req, group, name);
    return idx >= 0 ? &req->attrs[idx] : NULL;
}

const char *ipp_attr_to_str(const ipp_attr_t *a, char *out, size_t out_size)
{
    if (!out || out_size == 0) return "";
    out[0] = '\0';
    if (!a) return out;
    size_t n = a->value_len < (out_size - 1) ? a->value_len : (out_size - 1);
    memcpy(out, a->value, n);
    out[n] = '\0';
    return out;
}

int32_t ipp_attr_to_int(const ipp_attr_t *a, int32_t def_val)
{
    if (!a || (a->tag != IPP_TAG_INTEGER && a->tag != IPP_TAG_ENUM) || a->value_len != 4) {
        return def_val;
    }
    uint32_t u = ((uint32_t)a->value[0] << 24) |
                 ((uint32_t)a->value[1] << 16) |
                 ((uint32_t)a->value[2] << 8)  |
                 (uint32_t)a->value[3];
    return (int32_t)u;
}

bool ipp_attr_equals(const ipp_attr_t *a, const char *str)
{
    if (!a || !str) return false;
    size_t n = strlen(str);
    return a->value_len == n && memcmp(a->value, str, n) == 0;
}

bool ipp_req_extract_media(const ipp_req_t *req, char *out_pwg, size_t out_size)
{
    if (!out_pwg || out_size == 0) return false;
    out_pwg[0] = '\0';

    /* 1. Direct `media` attribute */
    const ipp_attr_t *m = ipp_req_find(req, IPP_TAG_JOB, "media");
    if (!m) m = ipp_req_find(req, 0, "media");
    if (m && m->value_len > 0) {
        ipp_attr_to_str(m, out_pwg, out_size);
        return true;
    }

    /* 2. `media-col` collection: look for `media-size-name` or `x-dimension`/`y-dimension` */
    int idx = ipp_req_find_index(req, 0, "media-col");
    if (idx < 0) return false;

    int depth = 0;
    int x_dim = 0, y_dim = 0;
    const char *cur_member = NULL;
    size_t cur_member_len = 0;

    for (int i = idx; i < req->attr_count; i++) {
        const ipp_attr_t *a = &req->attrs[i];
        if (a->tag == IPP_TAG_BEGIN_COLLECTION) {
            depth++;
        } else if (a->tag == IPP_TAG_END_COLLECTION) {
            depth--;
            if (depth <= 0) break;
        } else if (a->tag == IPP_TAG_MEMBERNAME) {
            cur_member = (const char *)a->value;
            cur_member_len = a->value_len;
        } else if (cur_member) {
            if (cur_member_len == 15 && memcmp(cur_member, "media-size-name", 15) == 0 && a->value_len > 0) {
                ipp_attr_to_str(a, out_pwg, out_size);
                return true;
            }
            if (cur_member_len == 11 && memcmp(cur_member, "x-dimension", 11) == 0) {
                x_dim = ipp_attr_to_int(a, 0);
            } else if (cur_member_len == 11 && memcmp(cur_member, "y-dimension", 11) == 0) {
                y_dim = ipp_attr_to_int(a, 0);
            }
            cur_member = NULL;
        }
    }

    if (x_dim > 0 && y_dim > 0) {
        /* Match 1/100 mm dimensions against M1005 paper table */
        const m1005_paper_spec_t *sp = m1005_match_paper(x_dim, y_dim, 2540);
        if (sp) {
            snprintf(out_pwg, out_size, "%s", sp->pwg_keyword);
            return true;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------- */
/* IPP Response Builder                                                       */
/* -------------------------------------------------------------------------- */

void ipp_resp_init(ipp_resp_t *r)
{
    memset(r, 0, sizeof(*r));
}

void ipp_resp_free(ipp_resp_t *r)
{
    if (r) {
        free(r->buf);
        memset(r, 0, sizeof(*r));
    }
}

static void resp_put(ipp_resp_t *r, const void *data, size_t len)
{
    if (r->oom || len == 0) return;
    if (r->len + len > r->cap) {
        size_t cap = r->cap ? r->cap : 1024;
        while (cap < r->len + len) cap *= 2;
        uint8_t *nb = (uint8_t *)realloc(r->buf, cap);
        if (!nb) {
            r->oom = true;
            return;
        }
        r->buf = nb;
        r->cap = cap;
    }
    memcpy(r->buf + r->len, data, len);
    r->len += len;
}

static void resp_put8(ipp_resp_t *r, uint8_t v)
{
    resp_put(r, &v, 1);
}

static void resp_put16(ipp_resp_t *r, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    resp_put(r, b, 2);
}

static void resp_put32(ipp_resp_t *r, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    resp_put(r, b, 4);
}

void ipp_resp_header(ipp_resp_t *r, uint8_t major, uint8_t minor, uint16_t status, uint32_t request_id)
{
    resp_put8(r, major);
    resp_put8(r, minor);
    resp_put16(r, status);
    resp_put32(r, request_id);
}

void ipp_resp_group(ipp_resp_t *r, uint8_t group_tag)
{
    resp_put8(r, group_tag);
}

void ipp_resp_end(ipp_resp_t *r)
{
    resp_put8(r, IPP_TAG_END);
}

void ipp_resp_append(ipp_resp_t *dst, const ipp_resp_t *src)
{
    if (src->oom) dst->oom = true;
    else resp_put(dst, src->buf, src->len);
}

void ipp_resp_raw(ipp_resp_t *r, uint8_t tag, const char *name, const void *val, size_t len)
{
    resp_put8(r, tag);
    size_t nl = name ? strlen(name) : 0;
    resp_put16(r, (uint16_t)nl);
    if (nl) resp_put(r, name, nl);
    resp_put16(r, (uint16_t)len);
    if (len && val) resp_put(r, val, len);
}

void ipp_resp_str(ipp_resp_t *r, uint8_t tag, const char *name, const char *s)
{
    ipp_resp_raw(r, tag, name, s ? s : "", s ? strlen(s) : 0);
}

void ipp_resp_strs(ipp_resp_t *r, uint8_t tag, const char *name, const char *const *list, int count)
{
    for (int i = 0; i < count; i++) {
        ipp_resp_str(r, tag, i == 0 ? name : NULL, list[i]);
    }
}

void ipp_resp_int(ipp_resp_t *r, uint8_t tag, const char *name, int32_t v)
{
    uint32_t u = (uint32_t)v;
    uint8_t b[4] = { (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8), (uint8_t)u };
    ipp_resp_raw(r, tag, name, b, 4);
}

void ipp_resp_bool(ipp_resp_t *r, const char *name, bool v)
{
    uint8_t b = v ? 1 : 0;
    ipp_resp_raw(r, IPP_TAG_BOOLEAN, name, &b, 1);
}

void ipp_resp_range(ipp_resp_t *r, const char *name, int32_t lo, int32_t hi)
{
    uint32_t ulo = (uint32_t)lo, uhi = (uint32_t)hi;
    uint8_t b[8] = {
        (uint8_t)(ulo >> 24), (uint8_t)(ulo >> 16), (uint8_t)(ulo >> 8), (uint8_t)ulo,
        (uint8_t)(uhi >> 24), (uint8_t)(uhi >> 16), (uint8_t)(uhi >> 8), (uint8_t)uhi,
    };
    ipp_resp_raw(r, IPP_TAG_RANGE, name, b, 8);
}

void ipp_resp_resolution(ipp_resp_t *r, const char *name, int32_t xdpi, int32_t ydpi)
{
    uint32_t ux = (uint32_t)xdpi, uy = (uint32_t)ydpi;
    uint8_t b[9] = {
        (uint8_t)(ux >> 24), (uint8_t)(ux >> 16), (uint8_t)(ux >> 8), (uint8_t)ux,
        (uint8_t)(uy >> 24), (uint8_t)(uy >> 16), (uint8_t)(uy >> 8), (uint8_t)uy,
        3 /* dots-per-inch */
    };
    ipp_resp_raw(r, IPP_TAG_RESOLUTION, name, b, 9);
}

void ipp_resp_date(ipp_resp_t *r, const char *name, int64_t unix_ts)
{
    time_t t = (time_t)unix_ts;
    struct tm tm_utc;
    gmtime_r(&t, &tm_utc);
    uint16_t yr = (uint16_t)(tm_utc.tm_year + 1900);
    uint8_t b[11] = {
        (uint8_t)(yr >> 8), (uint8_t)yr,
        (uint8_t)(tm_utc.tm_mon + 1),
        (uint8_t)tm_utc.tm_mday,
        (uint8_t)tm_utc.tm_hour,
        (uint8_t)tm_utc.tm_min,
        (uint8_t)tm_utc.tm_sec,
        0, '+', 0, 0
    };
    ipp_resp_raw(r, IPP_TAG_DATE, name, b, 11);
}

void ipp_resp_coll_begin(ipp_resp_t *r, const char *name)
{
    ipp_resp_raw(r, IPP_TAG_BEGIN_COLLECTION, name, NULL, 0);
}

void ipp_resp_member(ipp_resp_t *r, const char *member_name)
{
    ipp_resp_raw(r, IPP_TAG_MEMBERNAME, NULL, member_name, strlen(member_name));
}

void ipp_resp_coll_end(ipp_resp_t *r)
{
    ipp_resp_raw(r, IPP_TAG_END_COLLECTION, NULL, NULL, 0);
}
