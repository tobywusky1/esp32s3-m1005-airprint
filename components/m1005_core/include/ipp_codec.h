#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RFC 8010 Delimiter Tags */
#define IPP_TAG_OPERATION           0x01
#define IPP_TAG_JOB                 0x02
#define IPP_TAG_END                 0x03
#define IPP_TAG_PRINTER             0x04
#define IPP_TAG_UNSUPPORTED_GROUP   0x05

/* RFC 8010 Value Tags */
#define IPP_TAG_UNSUPPORTED_VAL     0x10
#define IPP_TAG_UNKNOWN             0x12
#define IPP_TAG_NOVALUE             0x13
#define IPP_TAG_INTEGER             0x21
#define IPP_TAG_BOOLEAN             0x22
#define IPP_TAG_ENUM                0x23
#define IPP_TAG_STRING              0x30
#define IPP_TAG_DATE                0x31
#define IPP_TAG_RESOLUTION          0x32
#define IPP_TAG_RANGE               0x33
#define IPP_TAG_BEGIN_COLLECTION    0x34
#define IPP_TAG_TEXT                0x41
#define IPP_TAG_NAME                0x42
#define IPP_TAG_KEYWORD             0x44
#define IPP_TAG_URI                 0x45
#define IPP_TAG_URISCHEME           0x46
#define IPP_TAG_CHARSET             0x47
#define IPP_TAG_LANGUAGE            0x48
#define IPP_TAG_MIMETYPE            0x49
#define IPP_TAG_MEMBERNAME          0x4A
#define IPP_TAG_END_COLLECTION      0x37

/* RFC 8011 Operations */
#define IPP_OP_PRINT_JOB                0x0002
#define IPP_OP_VALIDATE_JOB             0x0004
#define IPP_OP_CREATE_JOB               0x0005
#define IPP_OP_SEND_DOCUMENT            0x0006
#define IPP_OP_CANCEL_JOB               0x0008
#define IPP_OP_GET_JOB_ATTRIBUTES       0x0009
#define IPP_OP_GET_JOBS                 0x000A
#define IPP_OP_GET_PRINTER_ATTRIBUTES   0x000B
#define IPP_OP_CLOSE_JOB                0x0033
#define IPP_OP_CANCEL_MY_JOBS           0x0038
#define IPP_OP_IDENTIFY_PRINTER         0x003C

/* RFC 8011 Status Codes */
#define IPP_STATUS_OK                       0x0000
#define IPP_STATUS_BAD_REQUEST              0x0400
#define IPP_STATUS_NOT_FOUND                0x0406
#define IPP_STATUS_NOT_POSSIBLE             0x0404
#define IPP_STATUS_ATTRIBUTES_NOT_SUPPORTED 0x040B
#define IPP_STATUS_FORMAT_NOT_SUPPORTED     0x040A
#define IPP_STATUS_COMPRESSION_NOT_SUPP     0x040F
#define IPP_STATUS_DOCUMENT_FORMAT_ERROR    0x0410
#define IPP_STATUS_INTERNAL_ERROR           0x0500
#define IPP_STATUS_OP_NOT_SUPPORTED         0x0501
#define IPP_STATUS_VERSION_NOT_SUPPORTED    0x0503
#define IPP_STATUS_DEVICE_ERROR             0x0504
#define IPP_STATUS_BUSY                     0x0507
#define IPP_STATUS_NOT_ACCEPTING_JOBS       0x0508

#define IPP_MAX_PARSED_ATTRS 160

typedef int (*ipp_exact_read_fn)(void *ctx, uint8_t *buf, size_t len);

typedef struct {
    uint8_t group;
    uint8_t tag;
    const char *name;
    uint16_t name_len;
    const uint8_t *value;
    uint16_t value_len;
} ipp_attr_t;

typedef struct {
    uint8_t major;
    uint8_t minor;
    uint16_t op_id;
    uint32_t request_id;
    uint8_t *raw_buf;
    size_t raw_len;
    ipp_attr_t attrs[IPP_MAX_PARSED_ATTRS];
    int attr_count;
} ipp_req_t;

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    bool oom;
} ipp_resp_t;

/** Read and parse an IPP request header + attribute groups up to IPP_TAG_END (0x03). */
int ipp_req_read(ipp_req_t *req, ipp_exact_read_fn read_exact, void *ctx);
void ipp_req_free(ipp_req_t *req);

int ipp_req_find_index(const ipp_req_t *req, uint8_t group, const char *name);
const ipp_attr_t *ipp_req_find(const ipp_req_t *req, uint8_t group, const char *name);
const char *ipp_attr_to_str(const ipp_attr_t *a, char *out, size_t out_size);
int32_t ipp_attr_to_int(const ipp_attr_t *a, int32_t def_val);
bool ipp_attr_equals(const ipp_attr_t *a, const char *str);

/** Extract requested paper PWG keyword from either `media` or `media-col` collection. */
bool ipp_req_extract_media(const ipp_req_t *req, char *out_pwg, size_t out_size);

/* Response builder */
void ipp_resp_init(ipp_resp_t *r);
void ipp_resp_free(ipp_resp_t *r);
void ipp_resp_header(ipp_resp_t *r, uint8_t major, uint8_t minor, uint16_t status, uint32_t request_id);
void ipp_resp_group(ipp_resp_t *r, uint8_t group_tag);
void ipp_resp_end(ipp_resp_t *r);
void ipp_resp_append(ipp_resp_t *dst, const ipp_resp_t *src);

void ipp_resp_raw(ipp_resp_t *r, uint8_t tag, const char *name, const void *val, size_t len);
void ipp_resp_str(ipp_resp_t *r, uint8_t tag, const char *name, const char *s);
void ipp_resp_strs(ipp_resp_t *r, uint8_t tag, const char *name, const char *const *list, int count);
void ipp_resp_int(ipp_resp_t *r, uint8_t tag, const char *name, int32_t v);
void ipp_resp_bool(ipp_resp_t *r, const char *name, bool v);
void ipp_resp_range(ipp_resp_t *r, const char *name, int32_t lo, int32_t hi);
void ipp_resp_resolution(ipp_resp_t *r, const char *name, int32_t xdpi, int32_t ydpi);
void ipp_resp_date(ipp_resp_t *r, const char *name, int64_t unix_ts);

void ipp_resp_coll_begin(ipp_resp_t *r, const char *name);
void ipp_resp_member(ipp_resp_t *r, const char *member_name);
void ipp_resp_coll_end(ipp_resp_t *r);

#ifdef __cplusplus
}
#endif
