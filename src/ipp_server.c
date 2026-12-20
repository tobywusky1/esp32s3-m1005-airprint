#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ipp_server.h"

#include "app_config.h"
#include "ipp_codec.h"
#include "m1005_xqx.h"
#include "print_pipeline.h"
#include "status_led.h"
#include "usb_m1005.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_pthread.h"
#include "mdns.h"

static const char *TAG = "ipp_server";

#define MAX_IPP_CONNS       10
#define IPP_CONN_STACK      (12 * 1024)
#define IPP_IDLE_TIMEOUT_S  15
#define MAX_JOB_HISTORY     10

/* Compact valid 48x48 PNG printer icon for iOS / macOS / Android print dialogs */
static const uint8_t k_printer_icon_png[] = {
    0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
    0x00,0x00,0x00,0x30,0x00,0x00,0x00,0x30,0x08,0x06,0x00,0x00,0x00,0x57,0x02,0xF9,
    0x87,0x00,0x00,0x00,0x64,0x49,0x44,0x41,0x54,0x68,0x81,0xED,0xD5,0x41,0x0A,0x80,
    0x20,0x10,0x04,0xD1,0xBD,0xA4,0xEE,0x2F,0xBA,0x89,0x5E,0x62,0x91,0xA2,0xC9,0x23,
    0x66,0xF8,0x43,0xE1,0x10,0x5C,0xB0,0x33,0x4D,0x53,0x55,0xDC,0x99,0x73,0x00,0x18,
    0x33,0xA0,0xFB,0x9B,0x5D,0x40,0x07,0x50,0x79,0x42,0x7A,0x90,0x24,0x81,0x5E,0x20,
    0x92,0x40,0x2F,0x10,0x49,0xA0,0x97,0x87,0xAD,0xA8,0x52,0x0A,0x98,0x01,0x37,0x40,
    0xED,0x01,0xBC,0x80,0x24,0x50,0xCB,0xC3,0x76,0x9C,0x2E,0xD0,0xFE,0x03,0x7C,0x00,
    0x4F,0xC8,0x0B,0x93,0x23,0x3F,0x0F,0x0C,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,0x44,
    0xAE,0x42,0x60,0x82
};

enum {
    IPP_JOB_PENDING    = 3,
    IPP_JOB_HELD       = 4,
    IPP_JOB_PROCESSING = 5,
    IPP_JOB_CANCELED   = 7,
    IPP_JOB_ABORTED    = 8,
    IPP_JOB_COMPLETED  = 9,
};

typedef struct {
    int id;
    int state;
    char name[64];
    char user[32];
    char format[48];
    char media_pwg[48];
    const char *reason;
    time_t created_at;
    time_t started_at;
    time_t ended_at;
    int impressions;
    int64_t bytes_received;
    volatile bool cancel;
    int pinned;
} ipp_job_entry_t;

static pthread_mutex_t s_ipp_mtx = PTHREAD_MUTEX_INITIALIZER;
static ipp_job_entry_t s_jobs[MAX_JOB_HISTORY];
static ipp_job_entry_t *s_active_job = NULL;
static int s_next_job_id = 1;
static int s_conn_count = 0;
static time_t s_boot_time = 0;
static char s_uuid[37] = "";
static bool s_mdns_started = false;

static void init_uuid_from_mac(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* Deterministic v4-shaped UUID tied to this ESP32-S3's factory Wi-Fi MAC */
    snprintf(s_uuid, sizeof(s_uuid),
             "4d313030-354d-4650-9d2a-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void ipp_server_get_uuid(char out_uuid[37])
{
    if (!s_uuid[0]) init_uuid_from_mac();
    memcpy(out_uuid, s_uuid, 37);
}

/* Truncate UTF-8 label safely to <= 63 bytes for DNS-SD instance name */
static void fit_dns_label(char *s)
{
    size_t n = strlen(s);
    if (n <= 63) return;
    n = 63;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) {
        n--;
    }
    s[n] = '\0';
}

esp_err_t ipp_server_refresh_mdns(void)
{
    if (!s_uuid[0]) init_uuid_from_mac();

    app_config_t cfg;
    app_config_get(&cfg);

    if (!s_mdns_started) {
        esp_err_t err = mdns_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
            return err;
        }
        s_mdns_started = true;
    } else {
        mdns_service_remove_all();
    }

    char instance[68];
    snprintf(instance, sizeof(instance), "%s", cfg.printer_name);
    fit_dns_label(instance);

    mdns_hostname_set(cfg.hostname);
    mdns_instance_name_set(instance);

    char admin_url[96];
    snprintf(admin_url, sizeof(admin_url), "http://%s.local/", cfg.hostname);

    /* Advertise HTTP Web UI (_http._tcp :80) */
    mdns_service_add(instance, "_http", "_tcp", 80, NULL, 0);

    /*
     * Advertise Bonjour Printing / Apple AirPrint / Android Mopria (_ipp._tcp :631)
     * URF: V1.4, 1 copy (client collates), 8-bit grayscale, 300 & 600 DPI, plain media, 3 qualities
     */
    mdns_txt_item_t ipp_txt[] = {
        {"txtvers",     "1"},
        {"qtotal",      "1"},
        {"rp",          "ipp/print"},
        {"ty",          "HP LaserJet M1005 MFP"},
        {"product",     "(HP LaserJet M1005)"},
        {"note",        "ESP32-S3 Wireless Print Server"},
        {"adminurl",    admin_url},
        {"priority",    "50"},
        {"pdl",         "application/octet-stream,image/urf,image/pwg-raster"},
        {"URF",         "V1.4,CP1,W8,RS300-600,MT1,PQ3-4-5"},
        {"UUID",        s_uuid},
        {"Color",       "F"},
        {"Duplex",      "F"},
        {"Copies",      "F"},
        {"kind",        "document"},
        {"PaperMax",    "<legal-A4"},
        {"usb_MFG",     "Hewlett-Packard"},
        {"usb_MDL",     "HP LaserJet M1005"},
        {"air",         "none"},
        {"Transparent", "T"},
        {"Binary",      "T"},
        {"TBCP",        "F"},
        {"Scan",        "F"},
        {"Fax",         "F"},
    };

    esp_err_t err = mdns_service_add(instance, "_ipp", "_tcp", IPP_LISTEN_PORT,
                                     ipp_txt, sizeof(ipp_txt) / sizeof(ipp_txt[0]));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_service_add(_ipp) failed: %s", esp_err_to_name(err));
        return err;
    }

    /* CRITICAL for iPhone/iPad AirPrint discovery: _universal._sub._ipp._tcp */
    mdns_service_subtype_add_for_host(instance, "_ipp", "_tcp", NULL, "_universal");
    /* IPP Everywhere / Android Mopria subtype: _print._sub._ipp._tcp */
    mdns_service_subtype_add_for_host(instance, "_ipp", "_tcp", NULL, "_print");

    ESP_LOGI(TAG, "mDNS AirPrint & Mopria announced: '%s' at %s.local:%d/ipp/print (UUID=%s)",
             instance, cfg.hostname, IPP_LISTEN_PORT, s_uuid);
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* HTTP/1.1 Streaming Socket Helpers (Port 631)                               */
/* -------------------------------------------------------------------------- */

typedef struct {
    int fd;
    uint8_t buf[2048];
    size_t pos;
    size_t len;
    char method[8];
    char path[128];
    char host[96];
    bool http10;
    bool keep_alive;
    bool chunked;
    bool in_chunks;
    bool body_eof;
    int64_t remaining;
} http_conn_t;

static int sock_fill(http_conn_t *c)
{
    if (c->pos < c->len) return 0;
    ssize_t n = recv(c->fd, c->buf, sizeof(c->buf), 0);
    if (n <= 0) return -1;
    c->pos = 0;
    c->len = (size_t)n;
    return 0;
}

static int sock_read_line(http_conn_t *c, char *out, size_t max_len)
{
    size_t n = 0;
    for (;;) {
        if (sock_fill(c) != 0) return -1;
        char ch = (char)c->buf[c->pos++];
        if (ch == '\n') break;
        if (ch != '\r' && n < max_len - 1) {
            out[n++] = ch;
        }
    }
    out[n] = '\0';
    return (int)n;
}

static int sock_send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint8_t chunk[1460];
    while (len > 0) {
        size_t piece = len < sizeof(chunk) ? len : sizeof(chunk);
        memcpy(chunk, p, piece);
        size_t off = 0;
        while (off < piece) {
            ssize_t sent = send(fd, chunk + off, piece - off, 0);
            if (sent <= 0) return -1;
            off += (size_t)sent;
        }
        p += piece;
        len -= piece;
    }
    return 0;
}

static int http_body_read(http_conn_t *c, uint8_t *out, size_t max_len)
{
    if (c->body_eof) return 0;

    if (c->chunked && c->remaining == 0) {
        char line[64];
        if (c->in_chunks && sock_read_line(c, line, sizeof(line)) < 0) {
            return -1;
        }
        if (sock_read_line(c, line, sizeof(line)) < 0) {
            return -1;
        }
        long chunk_sz = strtol(line, NULL, 16);
        c->in_chunks = true;
        if (chunk_sz <= 0) {
            while (sock_read_line(c, line, sizeof(line)) > 0) {
                /* consume chunk trailers */
            }
            c->body_eof = true;
            return 0;
        }
        c->remaining = chunk_sz;
    }

    if (c->remaining <= 0) {
        c->body_eof = true;
        return 0;
    }
    if (sock_fill(c) != 0) {
        return -1;
    }

    size_t avail = c->len - c->pos;
    size_t take = avail < max_len ? avail : max_len;
    if ((int64_t)take > c->remaining) {
        take = (size_t)c->remaining;
    }
    memcpy(out, c->buf + c->pos, take);
    c->pos += take;
    c->remaining -= (int64_t)take;
    if (!c->chunked && c->remaining == 0) {
        c->body_eof = true;
    }
    return (int)take;
}

static int http_body_read_exact_cb(void *ctx, uint8_t *buf, size_t len)
{
    http_conn_t *c = (http_conn_t *)ctx;
    size_t got = 0;
    while (got < len) {
        int k = http_body_read(c, buf + got, len - got);
        if (k <= 0) return -1;
        got += (size_t)k;
    }
    return 0;
}

typedef struct {
    http_conn_t *conn;
    ipp_job_entry_t *job;
} job_stream_ctx_t;

static int job_net_read_cb(void *ctx, uint8_t *buf, size_t max_len)
{
    job_stream_ctx_t *jc = (job_stream_ctx_t *)ctx;
    if (jc->job->cancel) return -1;
    int k = http_body_read(jc->conn, buf, max_len);
    if (k > 0) {
        jc->job->bytes_received += k;
    }
    return k;
}

static void http_drain_body(http_conn_t *c)
{
    uint8_t discard[512];
    while (http_body_read(c, discard, sizeof(discard)) > 0) {
    }
    if (!c->body_eof) {
        c->keep_alive = false;
    }
}

static void http_send_response(http_conn_t *c, const char *status, const char *ctype,
                               const char *extra_hdr, const void *body, size_t body_len)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "%s"
                     "Connection: %s\r\n\r\n",
                     status, ctype, (unsigned)body_len,
                     extra_hdr ? extra_hdr : "",
                     c->keep_alive ? "keep-alive" : "close");
    if (n <= 0 || (size_t)n >= sizeof(hdr)) {
        c->keep_alive = false;
        return;
    }
    if (sock_send_all(c->fd, hdr, (size_t)n) == 0 && body_len > 0 && body) {
        sock_send_all(c->fd, body, body_len);
    }
}

/* -------------------------------------------------------------------------- */
/* IPP Attribute & Job State Logic                                            */
/* -------------------------------------------------------------------------- */

typedef struct {
    const ipp_req_t *req;
    int req_idx;
    bool all;
} attr_filter_t;

static void filter_init(attr_filter_t *f, const ipp_req_t *req)
{
    f->req = req;
    f->req_idx = ipp_req_find_index(req, IPP_TAG_OPERATION, "requested-attributes");
    f->all = (f->req_idx < 0);
    for (int i = f->req_idx; i >= 0 && i < req->attr_count &&
         (i == f->req_idx || req->attrs[i].name_len == 0); i++) {
        const ipp_attr_t *a = &req->attrs[i];
        if (ipp_attr_equals(a, "all") ||
            ipp_attr_equals(a, "printer-description") ||
            ipp_attr_equals(a, "job-template")) {
            f->all = true;
        }
    }
}

static bool filter_wants(const attr_filter_t *f, const char *attr_name)
{
    bool explicit_only = (strcmp(attr_name, "media-col-database") == 0);
    if (f->all && !explicit_only) return true;
    for (int i = f->req_idx; i >= 0 && i < f->req->attr_count &&
         (i == f->req_idx || f->req->attrs[i].name_len == 0); i++) {
        if (ipp_attr_equals(&f->req->attrs[i], attr_name)) {
            return true;
        }
    }
    return false;
}

static void format_uri(const http_conn_t *c, const app_config_t *cfg,
                       const char *scheme, int port, const char *path,
                       char *out, size_t out_sz)
{
    char host_only[96];
    if (c->host[0]) {
        snprintf(host_only, sizeof(host_only), "%s", c->host);
        char *colon = strchr(host_only, ':');
        if (colon) *colon = '\0';
    } else {
        snprintf(host_only, sizeof(host_only), "%s.local", cfg->hostname);
    }
    if (port > 0 && port != 80) {
        snprintf(out, out_sz, "%s://%s:%d%s", scheme, host_only, port, path);
    } else {
        snprintf(out, out_sz, "%s://%s%s", scheme, host_only, path);
    }
}

static void emit_media_col_entry(ipp_resp_t *o, const char *attr_name, const m1005_paper_spec_t *sp)
{
    /* Convert 600 DPI pixel margins to 1/100 mm: px * 2540 / 600 */
    int ml = (int)((sp->margin_left_600 * 2540U) / 600U);
    int mr = (int)((sp->margin_right_600 * 2540U) / 600U);
    int mt = (int)((sp->margin_top_600 * 2540U) / 600U);
    int mb = (int)((sp->margin_bottom_600 * 2540U) / 600U);

    ipp_resp_coll_begin(o, attr_name);
    ipp_resp_member(o, "media-key");
    ipp_resp_str(o, IPP_TAG_KEYWORD, NULL, sp->pwg_keyword);

    ipp_resp_member(o, "media-size");
    ipp_resp_coll_begin(o, NULL);
    ipp_resp_member(o, "x-dimension");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, sp->width_100mm);
    ipp_resp_member(o, "y-dimension");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, sp->height_100mm);
    ipp_resp_coll_end(o);

    ipp_resp_member(o, "media-size-name");
    ipp_resp_str(o, IPP_TAG_KEYWORD, NULL, sp->pwg_keyword);
    ipp_resp_member(o, "media-left-margin");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, ml);
    ipp_resp_member(o, "media-right-margin");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, mr);
    ipp_resp_member(o, "media-top-margin");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, mt);
    ipp_resp_member(o, "media-bottom-margin");
    ipp_resp_int(o, IPP_TAG_INTEGER, NULL, mb);
    ipp_resp_member(o, "media-source");
    ipp_resp_str(o, IPP_TAG_KEYWORD, NULL, "auto");
    ipp_resp_member(o, "media-type");
    ipp_resp_str(o, IPP_TAG_KEYWORD, NULL, "stationery");
    ipp_resp_coll_end(o);
}

static void populate_printer_attributes(ipp_resp_t *o, const http_conn_t *c, const attr_filter_t *f)
{
    app_config_t cfg;
    app_config_get(&cfg);

    usb_m1005_status_t ust;
    usb_m1005_get_status(&ust, false);
    bool busy = print_pipeline_is_busy() || (s_active_job != NULL);
    time_t now = time(NULL);
    char uri[160];

    const m1005_paper_spec_t *def_paper = m1005_get_paper_spec((m1005_paper_id_t)cfg.default_paper);
    const char *paper_names[M1005_PAPER_COUNT];
    for (int i = 0; i < M1005_PAPER_COUNT; i++) {
        paper_names[i] = m1005_get_paper_spec((m1005_paper_id_t)i)->pwg_keyword;
    }

#define W(name) filter_wants(f, name)

    if (W("charset-configured"))
        ipp_resp_str(o, IPP_TAG_CHARSET, "charset-configured", "utf-8");
    if (W("charset-supported")) {
        const char *cs[] = {"us-ascii", "utf-8"};
        ipp_resp_strs(o, IPP_TAG_CHARSET, "charset-supported", cs, 2);
    }
    if (W("color-supported"))
        ipp_resp_bool(o, "color-supported", false);
    if (W("compression-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "compression-supported", "none");
    if (W("copies-default"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "copies-default", 1);
    if (W("copies-supported"))
        ipp_resp_range(o, "copies-supported", 1, 1);
    if (W("document-format-default"))
        ipp_resp_str(o, IPP_TAG_MIMETYPE, "document-format-default", "application/octet-stream");
    if (W("document-format-supported")) {
        const char *fmts[] = {"application/octet-stream", "image/urf", "image/pwg-raster"};
        ipp_resp_strs(o, IPP_TAG_MIMETYPE, "document-format-supported", fmts, 3);
    }
    if (W("finishings-default"))
        ipp_resp_int(o, IPP_TAG_ENUM, "finishings-default", 3);
    if (W("finishings-supported"))
        ipp_resp_int(o, IPP_TAG_ENUM, "finishings-supported", 3);
    if (W("generated-natural-language-supported"))
        ipp_resp_str(o, IPP_TAG_LANGUAGE, "generated-natural-language-supported", "en");
    if (W("identify-actions-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "identify-actions-default", "flash");
    if (W("identify-actions-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "identify-actions-supported", "flash");
    if (W("ipp-features-supported")) {
        const char *feat[] = {"airprint-1.4", "ipp-everywhere"};
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "ipp-features-supported", feat, 2);
    }
    if (W("ipp-versions-supported")) {
        const char *vers[] = {"1.1", "2.0"};
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "ipp-versions-supported", vers, 2);
    }
    if (W("job-creation-attributes-supported")) {
        const char *jca[] = {
            "copies", "finishings", "media", "media-col", "orientation-requested",
            "output-bin", "print-color-mode", "print-content-optimize",
            "print-quality", "printer-resolution", "sides"
        };
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "job-creation-attributes-supported", jca, 11);
    }
    if (W("job-ids-supported"))
        ipp_resp_bool(o, "job-ids-supported", true);

    /* Margins in 1/100 mm */
    if (W("media-left-margin-supported"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "media-left-margin-supported", 373);
    if (W("media-right-margin-supported"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "media-right-margin-supported", 373);
    if (W("media-top-margin-supported"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "media-top-margin-supported", 356);
    if (W("media-bottom-margin-supported"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "media-bottom-margin-supported", 356);

    if (W("media-col-database")) {
        for (int i = 0; i < M1005_PAPER_COUNT; i++) {
            emit_media_col_entry(o, i == 0 ? "media-col-database" : NULL,
                                 m1005_get_paper_spec((m1005_paper_id_t)i));
        }
    }
    if (W("media-col-default"))
        emit_media_col_entry(o, "media-col-default", def_paper);
    if (W("media-col-ready")) {
        for (int i = 0; i < M1005_PAPER_COUNT; i++) {
            emit_media_col_entry(o, i == 0 ? "media-col-ready" : NULL,
                                 m1005_get_paper_spec((m1005_paper_id_t)i));
        }
    }
    if (W("media-col-supported")) {
        const char *mcs[] = {
            "media-bottom-margin", "media-left-margin", "media-right-margin",
            "media-size", "media-size-name", "media-source", "media-top-margin", "media-type"
        };
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "media-col-supported", mcs, 8);
    }
    if (W("media-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "media-default", def_paper->pwg_keyword);
    if (W("media-ready"))
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "media-ready", paper_names, M1005_PAPER_COUNT);
    if (W("media-supported"))
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "media-supported", paper_names, M1005_PAPER_COUNT);
    if (W("media-size-supported")) {
        for (int i = 0; i < M1005_PAPER_COUNT; i++) {
            const m1005_paper_spec_t *sp = m1005_get_paper_spec((m1005_paper_id_t)i);
            ipp_resp_coll_begin(o, i == 0 ? "media-size-supported" : NULL);
            ipp_resp_member(o, "x-dimension");
            ipp_resp_int(o, IPP_TAG_INTEGER, NULL, sp->width_100mm);
            ipp_resp_member(o, "y-dimension");
            ipp_resp_int(o, IPP_TAG_INTEGER, NULL, sp->height_100mm);
            ipp_resp_coll_end(o);
        }
    }
    if (W("media-source-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "media-source-supported", "auto");
    if (W("media-type-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "media-type-supported", "stationery");
    if (W("multiple-document-handling-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "multiple-document-handling-supported",
                     "separate-documents-uncollated-copies");
    if (W("multiple-document-jobs-supported"))
        ipp_resp_bool(o, "multiple-document-jobs-supported", false);
    if (W("multiple-operation-time-out"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "multiple-operation-time-out", 60);
    if (W("multiple-operation-time-out-action"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "multiple-operation-time-out-action", "abort-job");
    if (W("natural-language-configured"))
        ipp_resp_str(o, IPP_TAG_LANGUAGE, "natural-language-configured", "en");

    if (W("operations-supported")) {
        static const int32_t ops[] = {
            IPP_OP_PRINT_JOB, IPP_OP_VALIDATE_JOB, IPP_OP_CREATE_JOB,
            IPP_OP_SEND_DOCUMENT, IPP_OP_CANCEL_JOB, IPP_OP_GET_JOB_ATTRIBUTES,
            IPP_OP_GET_JOBS, IPP_OP_GET_PRINTER_ATTRIBUTES,
            IPP_OP_CLOSE_JOB, IPP_OP_CANCEL_MY_JOBS, IPP_OP_IDENTIFY_PRINTER
        };
        for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
            ipp_resp_int(o, IPP_TAG_ENUM, i == 0 ? "operations-supported" : NULL, ops[i]);
        }
    }
    if (W("orientation-requested-default"))
        ipp_resp_int(o, IPP_TAG_ENUM, "orientation-requested-default", 3);
    if (W("orientation-requested-supported"))
        ipp_resp_int(o, IPP_TAG_ENUM, "orientation-requested-supported", 3);
    if (W("output-bin-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "output-bin-default", "face-down");
    if (W("output-bin-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "output-bin-supported", "face-down");
    if (W("page-ranges-supported"))
        ipp_resp_bool(o, "page-ranges-supported", false);
    if (W("pages-per-minute"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "pages-per-minute", 14);
    if (W("pdl-override-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "pdl-override-supported", "attempted");
    if (W("print-color-mode-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "print-color-mode-default", "monochrome");
    if (W("print-color-mode-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "print-color-mode-supported", "monochrome");
    if (W("print-content-optimize-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "print-content-optimize-default", "auto");
    if (W("print-content-optimize-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "print-content-optimize-supported", "auto");
    if (W("print-quality-default"))
        ipp_resp_int(o, IPP_TAG_ENUM, "print-quality-default", 4);
    if (W("print-quality-supported")) {
        ipp_resp_int(o, IPP_TAG_ENUM, "print-quality-supported", 3);
        ipp_resp_int(o, IPP_TAG_ENUM, NULL, 4);
        ipp_resp_int(o, IPP_TAG_ENUM, NULL, 5);
    }

    if (W("printer-config-change-date-time"))
        ipp_resp_date(o, "printer-config-change-date-time", s_boot_time);
    if (W("printer-config-change-time"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "printer-config-change-time", 1);
    if (W("printer-current-time"))
        ipp_resp_date(o, "printer-current-time", now);
    if (W("printer-device-id")) {
        const char *did = ust.ieee1284_id[0] ? ust.ieee1284_id
                          : "MFG:Hewlett-Packard;MDL:HP LaserJet M1005;CMD:XQX,URF,PWG;CLS:PRINTER;";
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-device-id", did);
    }
    if (W("printer-icons")) {
        format_uri(c, &cfg, "http", IPP_LISTEN_PORT, "/icon.png", uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "printer-icons", uri);
    }
    if (W("printer-info"))
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-info", cfg.printer_name);
    if (W("printer-is-accepting-jobs"))
        ipp_resp_bool(o, "printer-is-accepting-jobs", ust.connected);
    if (W("printer-kind"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "printer-kind", "document");
    if (W("printer-location"))
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-location", "Home LAN");
    if (W("printer-make-and-model"))
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-make-and-model", "HP LaserJet M1005 MFP");
    if (W("printer-more-info")) {
        format_uri(c, &cfg, "http", 80, "/", uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "printer-more-info", uri);
    }
    if (W("printer-name"))
        ipp_resp_str(o, IPP_TAG_NAME, "printer-name", cfg.printer_name);

    /* Advertise both 300 and 600 DPI (default 600 DPI); 300 DPI is upscaled 2x cleanly! */
    if (W("printer-resolution-default"))
        ipp_resp_resolution(o, "printer-resolution-default", 600, 600);
    if (W("printer-resolution-supported")) {
        ipp_resp_resolution(o, "printer-resolution-supported", 300, 300);
        ipp_resp_resolution(o, NULL, 600, 600);
    }

    int pstate = !ust.connected ? 5 /* stopped */ : (busy ? 4 /* processing */ : 3 /* idle */);
    if (W("printer-state"))
        ipp_resp_int(o, IPP_TAG_ENUM, "printer-state", pstate);
    if (W("printer-state-change-date-time"))
        ipp_resp_date(o, "printer-state-change-date-time", s_boot_time);
    if (W("printer-state-change-time"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "printer-state-change-time", 1);
    if (W("printer-state-message")) {
        const char *msg = !ust.connected ? "USB printer not connected"
                          : ust.paper_empty ? "Out of paper - load paper"
                          : busy ? "Printing" : "Ready";
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-state-message", msg);
    }
    if (W("printer-state-reasons")) {
        const char *rsn = !ust.connected ? "offline-report"
                          : ust.paper_empty ? "media-empty-warning"
                          : "none";
        ipp_resp_str(o, IPP_TAG_KEYWORD, "printer-state-reasons", rsn);
    }

    /* Toner supply status (M1005 Q2612A black toner cartridge has no chip level sensor: -3 = unknown/ok) */
    if (W("printer-supply")) {
        const char *sup = "index=1;class=supplyThatIsConsumed;type=toner;unit=percent;maxcapacity=100;level=-3;colorantname=black;";
        ipp_resp_raw(o, IPP_TAG_STRING, "printer-supply", sup, strlen(sup));
    }
    if (W("printer-supply-description"))
        ipp_resp_str(o, IPP_TAG_TEXT, "printer-supply-description", "HP 12A Black LaserJet Toner");
    if (W("printer-supply-info-uri")) {
        format_uri(c, &cfg, "http", 80, "/", uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "printer-supply-info-uri", uri);
    }
    if (W("printer-up-time"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "printer-up-time", (int32_t)(now - s_boot_time) + 1);
    if (W("printer-uri-supported")) {
        format_uri(c, &cfg, "ipp", IPP_LISTEN_PORT, "/ipp/print", uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "printer-uri-supported", uri);
    }
    if (W("printer-uuid")) {
        snprintf(uri, sizeof(uri), "urn:uuid:%s", s_uuid);
        ipp_resp_str(o, IPP_TAG_URI, "printer-uuid", uri);
    }

    if (W("pwg-raster-document-resolution-supported")) {
        ipp_resp_resolution(o, "pwg-raster-document-resolution-supported", 300, 300);
        ipp_resp_resolution(o, NULL, 600, 600);
    }
    if (W("pwg-raster-document-sheet-back"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "pwg-raster-document-sheet-back", "normal");
    if (W("pwg-raster-document-type-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "pwg-raster-document-type-supported", "sgray_8");

    if (W("queued-job-count"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "queued-job-count", busy ? 1 : 0);
    if (W("sides-default"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "sides-default", "one-sided");
    if (W("sides-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "sides-supported", "one-sided");
    if (W("uri-authentication-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "uri-authentication-supported", "none");
    if (W("uri-security-supported"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "uri-security-supported", "none");
    if (W("urf-supported")) {
        const char *urf_tokens[] = {"V1.4", "CP1", "W8", "RS300-600", "MT1", "PQ3-4-5"};
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "urf-supported", urf_tokens, 6);
    }
    if (W("which-jobs-supported")) {
        const char *wj[] = {"completed", "not-completed", "all"};
        ipp_resp_strs(o, IPP_TAG_KEYWORD, "which-jobs-supported", wj, 3);
    }
#undef W
}

static const char *job_reason_str(const ipp_job_entry_t *j)
{
    if (j->reason) return j->reason;
    switch (j->state) {
    case IPP_JOB_PENDING:    return "job-incoming";
    case IPP_JOB_PROCESSING: return "job-printing";
    case IPP_JOB_CANCELED:   return "job-canceled-by-user";
    case IPP_JOB_ABORTED:    return "aborted-by-system";
    case IPP_JOB_COMPLETED:  return "job-completed-successfully";
    default:                 return "none";
    }
}

static void populate_job_attributes(ipp_resp_t *o, const http_conn_t *c,
                                    const ipp_job_entry_t *j, const attr_filter_t *f)
{
    app_config_t cfg;
    app_config_get(&cfg);
    char uri[160], jpath[48];

#define W(name) (!f || filter_wants(f, name))
    if (W("job-id"))
        ipp_resp_int(o, IPP_TAG_INTEGER, "job-id", j->id);
    if (W("job-uri")) {
        snprintf(jpath, sizeof(jpath), "/ipp/print/%d", j->id);
        format_uri(c, &cfg, "ipp", IPP_LISTEN_PORT, jpath, uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "job-uri", uri);
    }
    if (W("job-printer-uri")) {
        format_uri(c, &cfg, "ipp", IPP_LISTEN_PORT, "/ipp/print", uri, sizeof(uri));
        ipp_resp_str(o, IPP_TAG_URI, "job-printer-uri", uri);
    }
    if (W("job-state"))
        ipp_resp_int(o, IPP_TAG_ENUM, "job-state", j->state);
    if (W("job-state-reasons"))
        ipp_resp_str(o, IPP_TAG_KEYWORD, "job-state-reasons", job_reason_str(j));

    if (f) {
        if (W("job-name"))
            ipp_resp_str(o, IPP_TAG_NAME, "job-name", j->name[0] ? j->name : "Untitled");
        if (W("job-originating-user-name"))
            ipp_resp_str(o, IPP_TAG_NAME, "job-originating-user-name", j->user[0] ? j->user : "mobile");
        if (W("job-impressions-completed"))
            ipp_resp_int(o, IPP_TAG_INTEGER, "job-impressions-completed", j->impressions);
        if (W("job-k-octets-processed"))
            ipp_resp_int(o, IPP_TAG_INTEGER, "job-k-octets-processed", (int32_t)(j->bytes_received / 1024));
        if (W("job-printer-up-time"))
            ipp_resp_int(o, IPP_TAG_INTEGER, "job-printer-up-time", (int32_t)(time(NULL) - s_boot_time) + 1);
        if (W("time-at-creation"))
            ipp_resp_int(o, IPP_TAG_INTEGER, "time-at-creation", (int32_t)(j->created_at - s_boot_time) + 1);
        if (W("time-at-processing")) {
            if (j->started_at)
                ipp_resp_int(o, IPP_TAG_INTEGER, "time-at-processing", (int32_t)(j->started_at - s_boot_time) + 1);
            else
                ipp_resp_raw(o, IPP_TAG_NOVALUE, "time-at-processing", NULL, 0);
        }
        if (W("time-at-completed")) {
            if (j->ended_at)
                ipp_resp_int(o, IPP_TAG_INTEGER, "time-at-completed", (int32_t)(j->ended_at - s_boot_time) + 1);
            else
                ipp_resp_raw(o, IPP_TAG_NOVALUE, "time-at-completed", NULL, 0);
        }
    }
#undef W
}

static ipp_job_entry_t *find_job_by_id(int id)
{
    if (id <= 0) return NULL;
    for (int i = 0; i < MAX_JOB_HISTORY; i++) {
        if (s_jobs[i].id == id) return &s_jobs[i];
    }
    return NULL;
}

static void expire_stale_pending_job_locked(void)
{
    if (s_active_job && s_active_job->state == IPP_JOB_PENDING &&
        (time(NULL) - s_active_job->created_at) > 60) {
        s_active_job->state = IPP_JOB_ABORTED;
        s_active_job->reason = "aborted-by-system";
        s_active_job->ended_at = time(NULL);
        s_active_job = NULL;
    }
}

static ipp_job_entry_t *alloc_job_locked(const ipp_req_t *req, const char *fmt)
{
    ipp_job_entry_t *slot = NULL;
    for (int i = 0; i < MAX_JOB_HISTORY; i++) {
        ipp_job_entry_t *cand = &s_jobs[i];
        bool busy = cand->id > 0 && (cand == s_active_job || cand->pinned > 0 ||
                                     cand->state == IPP_JOB_PENDING || cand->state == IPP_JOB_PROCESSING);
        if (!busy && (!slot || cand->id < slot->id)) {
            slot = cand;
        }
    }
    if (!slot) return NULL;

    memset(slot, 0, sizeof(*slot));
    slot->id = s_next_job_id++;
    slot->state = IPP_JOB_PENDING;
    slot->created_at = time(NULL);
    ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "job-name"), slot->name, sizeof(slot->name));
    ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "requesting-user-name"), slot->user, sizeof(slot->user));
    snprintf(slot->format, sizeof(slot->format), "%s", (fmt && fmt[0]) ? fmt : "application/octet-stream");
    ipp_req_extract_media(req, slot->media_pwg, sizeof(slot->media_pwg));
    s_active_job = slot;
    return slot;
}

static bool is_doc_format_supported(const char *fmt)
{
    return !fmt || !fmt[0] ||
           strcmp(fmt, "application/octet-stream") == 0 ||
           strcmp(fmt, "image/urf") == 0 ||
           strcmp(fmt, "image/pwg-raster") == 0;
}

static uint16_t validate_job_attrs(const ipp_req_t *req, ipp_resp_t *unsup)
{
    char fmt[64] = "";
    ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "document-format"), fmt, sizeof(fmt));
    if (!is_doc_format_supported(fmt)) {
        ipp_resp_str(unsup, IPP_TAG_MIMETYPE, "document-format", fmt);
        return IPP_STATUS_FORMAT_NOT_SUPPORTED;
    }
    char comp[24] = "";
    ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "compression"), comp, sizeof(comp));
    if (comp[0] && strcmp(comp, "none") != 0) {
        ipp_resp_str(unsup, IPP_TAG_KEYWORD, "compression", comp);
        return IPP_STATUS_COMPRESSION_NOT_SUPP;
    }
    return IPP_STATUS_OK;
}

static uint16_t run_job_stream(http_conn_t *c, ipp_job_entry_t *j)
{
    pthread_mutex_lock(&s_ipp_mtx);
    j->state = IPP_JOB_PROCESSING;
    j->started_at = time(NULL);
    pthread_mutex_unlock(&s_ipp_mtx);

    ESP_LOGI(TAG, "IPP Job #%d started: '%s' by '%s' (%s, media=%s)",
             j->id, j->name[0] ? j->name : "Untitled",
             j->user[0] ? j->user : "mobile", j->format,
             j->media_pwg[0] ? j->media_pwg : "auto");

    job_stream_ctx_t jctx = { .conn = c, .job = j };
    int pages = 0;
    int rc = print_pipeline_run_ipp_job(j->name, j->user,
                                        j->media_pwg[0] ? j->media_pwg : NULL,
                                        job_net_read_cb, &jctx, &pages);

    uint16_t status = IPP_STATUS_OK;
    pthread_mutex_lock(&s_ipp_mtx);
    j->impressions = pages;
    j->ended_at = time(NULL);
    if (s_active_job == j) {
        s_active_job = NULL;
    }

    if (j->cancel || rc == RASTER_ERR_ABORTED) {
        j->state = IPP_JOB_CANCELED;
        j->reason = "job-canceled-by-user";
    } else if (rc > 0) {
        j->state = IPP_JOB_COMPLETED;
        j->reason = "job-completed-successfully";
    } else if (rc == -100) {
        j->state = IPP_JOB_ABORTED;
        j->reason = "printer-busy";
        status = IPP_STATUS_BUSY;
    } else if (rc == -101) {
        j->state = IPP_JOB_ABORTED;
        j->reason = "printer-stopped";
        status = IPP_STATUS_DEVICE_ERROR;
    } else {
        j->state = IPP_JOB_ABORTED;
        j->reason = "document-format-error";
        status = (rc == RASTER_ERR_UNSUPPORTED) ? IPP_STATUS_FORMAT_NOT_SUPPORTED
                 : (rc == RASTER_ERR_IO) ? IPP_STATUS_OK
                 : IPP_STATUS_DOCUMENT_FORMAT_ERROR;
    }
    pthread_mutex_unlock(&s_ipp_mtx);
    return status;
}

static void handle_ipp_post(http_conn_t *c)
{
    ipp_req_t *req = (ipp_req_t *)calloc(1, sizeof(*req));
    if (!req) {
        c->keep_alive = false;
        http_send_response(c, "500 Internal Server Error", "text/plain", NULL, "", 0);
        return;
    }

    int parse_rc = ipp_req_read(req, http_body_read_exact_cb, c);
    if (parse_rc == IPP_STATUS_BAD_REQUEST || parse_rc == IPP_STATUS_INTERNAL_ERROR) {
        c->keep_alive = false;
        ipp_req_free(req);
        free(req);
        http_send_response(c, "400 Bad Request", "text/plain", NULL, "", 0);
        return;
    }

    /* Echo exact IPP version requested by client (enforces Android Mopria & RFC 8011 parity) */
    uint8_t resp_major = (req->major >= 1 && req->major <= 2) ? req->major : 2;
    uint8_t resp_minor = (req->major >= 1 && req->major <= 2) ? req->minor : 0;

    uint16_t status = (uint16_t)parse_rc;
    const char *status_msg = NULL;

    ipp_resp_t out, body, unsup;
    ipp_resp_init(&out);
    ipp_resp_init(&body);
    ipp_resp_init(&unsup);

    if (status == 0 && req->request_id == 0) {
        status = IPP_STATUS_BAD_REQUEST;
    }

    if (status == 0) {
        attr_filter_t filter;
        filter_init(&filter, req);

        char fmt[64] = "";
        ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "document-format"), fmt, sizeof(fmt));

        int job_id = ipp_attr_to_int(ipp_req_find(req, IPP_TAG_OPERATION, "job-id"), 0);
        if (job_id == 0) {
            char juri[160] = "";
            ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "job-uri"), juri, sizeof(juri));
            const char *slash = strrchr(juri, '/');
            if (slash) job_id = atoi(slash + 1);
        }

        ipp_job_entry_t *j = NULL;

        switch (req->op_id) {
        case IPP_OP_GET_PRINTER_ATTRIBUTES:
            pthread_mutex_lock(&s_ipp_mtx);
            ipp_resp_group(&body, IPP_TAG_PRINTER);
            populate_printer_attributes(&body, c, &filter);
            pthread_mutex_unlock(&s_ipp_mtx);
            break;

        case IPP_OP_VALIDATE_JOB:
            status = validate_job_attrs(req, &unsup);
            break;

        case IPP_OP_PRINT_JOB:
        case IPP_OP_CREATE_JOB:
            status = validate_job_attrs(req, &unsup);
            if (status != IPP_STATUS_OK) break;
            if (!usb_m1005_is_connected()) {
                status = IPP_STATUS_NOT_ACCEPTING_JOBS;
                status_msg = "USB printer is offline";
                break;
            }
            pthread_mutex_lock(&s_ipp_mtx);
            expire_stale_pending_job_locked();
            if (s_active_job || print_pipeline_is_busy()) {
                pthread_mutex_unlock(&s_ipp_mtx);
                status = IPP_STATUS_BUSY;
                status_msg = "Printer is busy";
                break;
            }
            j = alloc_job_locked(req, fmt);
            if (!j) {
                pthread_mutex_unlock(&s_ipp_mtx);
                status = IPP_STATUS_BUSY;
                break;
            }
            j->pinned++;
            pthread_mutex_unlock(&s_ipp_mtx);

            if (req->op_id == IPP_OP_PRINT_JOB) {
                status = run_job_stream(c, j);
            }

            pthread_mutex_lock(&s_ipp_mtx);
            ipp_resp_group(&body, IPP_TAG_JOB);
            populate_job_attributes(&body, c, j, NULL);
            j->pinned--;
            pthread_mutex_unlock(&s_ipp_mtx);
            break;

        case IPP_OP_SEND_DOCUMENT:
            pthread_mutex_lock(&s_ipp_mtx);
            j = find_job_by_id(job_id);
            if (!j) {
                status = IPP_STATUS_NOT_FOUND;
            } else if (j->state != IPP_JOB_PENDING) {
                status = IPP_STATUS_NOT_POSSIBLE;
            } else if (!is_doc_format_supported(fmt)) {
                status = IPP_STATUS_FORMAT_NOT_SUPPORTED;
            } else {
                if (fmt[0]) snprintf(j->format, sizeof(j->format), "%s", fmt);
                j->pinned++;
            }
            pthread_mutex_unlock(&s_ipp_mtx);

            if (status == IPP_STATUS_OK && j) {
                bool is_empty_last = false;
                const ipp_attr_t *ld = ipp_req_find(req, IPP_TAG_OPERATION, "last-document");
                if (ld && ld->value_len == 1 && ld->value[0] == 1 && c->body_eof) {
                    is_empty_last = true;
                }
                if (is_empty_last) {
                    pthread_mutex_lock(&s_ipp_mtx);
                    j->state = IPP_JOB_COMPLETED;
                    j->ended_at = time(NULL);
                    if (s_active_job == j) s_active_job = NULL;
                    pthread_mutex_unlock(&s_ipp_mtx);
                } else {
                    status = run_job_stream(c, j);
                }
            }
            if (j) {
                pthread_mutex_lock(&s_ipp_mtx);
                if (status == IPP_STATUS_OK || j->pinned > 0) {
                    ipp_resp_group(&body, IPP_TAG_JOB);
                    populate_job_attributes(&body, c, j, NULL);
                    if (j->pinned > 0) j->pinned--;
                }
                pthread_mutex_unlock(&s_ipp_mtx);
            }
            break;

        case IPP_OP_CLOSE_JOB:
            pthread_mutex_lock(&s_ipp_mtx);
            j = find_job_by_id(job_id);
            if (!j) {
                status = IPP_STATUS_NOT_FOUND;
            } else if (j->state == IPP_JOB_PENDING) {
                j->state = IPP_JOB_COMPLETED;
                j->ended_at = time(NULL);
                if (s_active_job == j) s_active_job = NULL;
            }
            pthread_mutex_unlock(&s_ipp_mtx);
            break;

        case IPP_OP_CANCEL_JOB:
        case IPP_OP_CANCEL_MY_JOBS:
            pthread_mutex_lock(&s_ipp_mtx);
            j = (req->op_id == IPP_OP_CANCEL_JOB) ? find_job_by_id(job_id) : s_active_job;
            if (req->op_id == IPP_OP_CANCEL_JOB && !j) {
                status = IPP_STATUS_NOT_FOUND;
            } else if (j && j->state >= IPP_JOB_CANCELED) {
                status = (req->op_id == IPP_OP_CANCEL_JOB) ? IPP_STATUS_NOT_POSSIBLE : IPP_STATUS_OK;
            } else if (j) {
                j->cancel = true;
                if (j->state == IPP_JOB_PENDING) {
                    j->state = IPP_JOB_CANCELED;
                    j->ended_at = time(NULL);
                    if (s_active_job == j) s_active_job = NULL;
                } else {
                    print_pipeline_request_cancel();
                }
            }
            pthread_mutex_unlock(&s_ipp_mtx);
            break;

        case IPP_OP_GET_JOB_ATTRIBUTES:
            pthread_mutex_lock(&s_ipp_mtx);
            j = find_job_by_id(job_id);
            if (!j) {
                status = IPP_STATUS_NOT_FOUND;
            } else {
                ipp_resp_group(&body, IPP_TAG_JOB);
                populate_job_attributes(&body, c, j, &filter);
            }
            pthread_mutex_unlock(&s_ipp_mtx);
            break;

        case IPP_OP_GET_JOBS: {
            char which[32] = "";
            ipp_attr_to_str(ipp_req_find(req, IPP_TAG_OPERATION, "which-jobs"), which, sizeof(which));
            bool want_completed = (strcmp(which, "completed") == 0);
            bool want_all = (strcmp(which, "all") == 0);
            pthread_mutex_lock(&s_ipp_mtx);
            for (int i = 0; i < MAX_JOB_HISTORY; i++) {
                const ipp_job_entry_t * cand = &s_jobs[i];
                if (cand->id <= 0) continue;
                bool is_done = (cand->state >= IPP_JOB_CANCELED);
                if (!want_all && (is_done != want_completed)) continue;
                ipp_resp_group(&body, IPP_TAG_JOB);
                populate_job_attributes(&body, c, cand, &filter);
            }
            pthread_mutex_unlock(&s_ipp_mtx);
            break;
        }

        case IPP_OP_IDENTIFY_PRINTER:
            status_led_identify();
            break;

        default:
            status = IPP_STATUS_OP_NOT_SUPPORTED;
            break;
        }
    }

    ipp_resp_header(&out, resp_major, resp_minor, status, req->request_id);
    ipp_resp_group(&out, IPP_TAG_OPERATION);
    ipp_resp_str(&out, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_resp_str(&out, IPP_TAG_LANGUAGE, "attributes-natural-language", "en");
    if (status_msg) {
        ipp_resp_str(&out, IPP_TAG_TEXT, "status-message", status_msg);
    }
    if (unsup.len > 0) {
        ipp_resp_group(&out, IPP_TAG_UNSUPPORTED_GROUP);
        ipp_resp_append(&out, &unsup);
    }
    ipp_resp_append(&out, &body);
    ipp_resp_end(&out);

    http_drain_body(c);
    if (out.oom || body.oom) {
        http_send_response(c, "500 Internal Server Error", "text/plain", NULL, "", 0);
    } else {
        http_send_response(c, "200 OK", "application/ipp", NULL, out.buf, out.len);
    }

    ipp_resp_free(&out);
    ipp_resp_free(&body);
    ipp_resp_free(&unsup);
    ipp_req_free(req);
    free(req);
}

static void *ipp_conn_thread(void *arg)
{
    http_conn_t *c = (http_conn_t *)arg;
    struct timeval tv = { .tv_sec = IPP_IDLE_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    for (;;) {
        char line[512];
        if (sock_read_line(c, line, sizeof(line)) <= 0) break;

        char version[16] = "";
        if (sscanf(line, "%7s %127s %15s", c->method, c->path, version) < 2) break;

        c->http10 = (strcmp(version, "HTTP/1.0") == 0);
        c->keep_alive = !c->http10;
        c->chunked = false;
        c->in_chunks = false;
        c->body_eof = false;
        c->remaining = 0;
        c->host[0] = '\0';

        bool expect_100 = false;
        bool has_clen = false;
        int hl;
        while ((hl = sock_read_line(c, line, sizeof(line))) > 0) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon++ = '\0';
            while (*colon == ' ') colon++;

            if (strcasecmp(line, "Content-Length") == 0) {
                c->remaining = strtoll(colon, NULL, 10);
                has_clen = true;
            } else if (strcasecmp(line, "Transfer-Encoding") == 0 && strcasestr(colon, "chunked")) {
                c->chunked = true;
            } else if (strcasecmp(line, "Expect") == 0 && strcasestr(colon, "100-continue")) {
                expect_100 = true;
            } else if (strcasecmp(line, "Connection") == 0) {
                if (strcasestr(colon, "close")) c->keep_alive = false;
                else if (strcasestr(colon, "keep-alive")) c->keep_alive = true;
            } else if (strcasecmp(line, "Host") == 0) {
                snprintf(c->host, sizeof(c->host), "%s", colon);
            }
        }
        if (hl < 0) break;

        if (!c->chunked && !has_clen) {
            c->body_eof = true;
        }
        if (expect_100 && !c->body_eof) {
            sock_send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        }

        if (strcmp(c->method, "POST") == 0) {
            handle_ipp_post(c);
        } else if (strcmp(c->method, "GET") == 0 || strcmp(c->method, "HEAD") == 0) {
            http_drain_body(c);
            if (strcmp(c->path, "/icon.png") == 0) {
                http_send_response(c, "200 OK", "image/png", "Cache-Control: max-age=86400\r\n",
                                   k_printer_icon_png, sizeof(k_printer_icon_png));
            } else {
                app_config_t cfg;
                app_config_get(&cfg);
                char loc[160];
                snprintf(loc, sizeof(loc), "Location: http://%s.local/\r\n", cfg.hostname);
                http_send_response(c, "302 Found", "text/plain", loc, "Redirecting to Web Admin", 24);
            }
        } else {
            http_drain_body(c);
            c->keep_alive = false;
            http_send_response(c, "501 Not Implemented", "text/plain", NULL, "", 0);
        }

        if (!c->keep_alive) break;
    }

    close(c->fd);
    free(c);
    pthread_mutex_lock(&s_ipp_mtx);
    s_conn_count--;
    pthread_mutex_unlock(&s_ipp_mtx);
    return NULL;
}

static void *ipp_listen_thread(void *arg)
{
    (void)arg;
    /* Place IPP connection thread stacks in 8MB PSRAM (IPP never writes to SPI Flash!) */
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= 256 * 1024) {
        esp_pthread_cfg_t pcfg = esp_pthread_get_default_config();
        pcfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        esp_pthread_set_cfg(&pcfg);
    }

    int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(IPP_LISTEN_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 6) != 0) {
        ESP_LOGE(TAG, "Failed to bind/listen on IPP port %d (errno=%d)", IPP_LISTEN_PORT, errno);
        if (lfd >= 0) close(lfd);
        return NULL;
    }

    ESP_LOGI(TAG, "AirPrint / Mopria IPP 2.0 server listening on TCP %d (/ipp/print)", IPP_LISTEN_PORT);

    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;

        pthread_mutex_lock(&s_ipp_mtx);
        bool full = (s_conn_count >= MAX_IPP_CONNS);
        if (!full) s_conn_count++;
        pthread_mutex_unlock(&s_ipp_mtx);

        if (full) {
            close(fd);
            continue;
        }

        http_conn_t *c = (http_conn_t *)heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!c) c = (http_conn_t *)calloc(1, sizeof(*c));
        if (!c) {
            close(fd);
            pthread_mutex_lock(&s_ipp_mtx);
            s_conn_count--;
            pthread_mutex_unlock(&s_ipp_mtx);
            continue;
        }
        c->fd = fd;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, IPP_CONN_STACK);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t th;
        if (pthread_create(&th, &attr, ipp_conn_thread, c) != 0) {
            close(fd);
            free(c);
            pthread_mutex_lock(&s_ipp_mtx);
            s_conn_count--;
            pthread_mutex_unlock(&s_ipp_mtx);
        }
        pthread_attr_destroy(&attr);
    }
    return NULL;
}

esp_err_t ipp_server_start(void)
{
    s_boot_time = time(NULL);
    if (!s_uuid[0]) init_uuid_from_mac();

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4096);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr, ipp_listen_thread, NULL);
    pthread_attr_destroy(&attr);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}
