/*
 * HomeLink-616: esp_http_client subset (port/include/esp_http_client.h) on the hl_http_plat transport seam.
 * HTTP/1.1, one request per connection ("Connection: close"), Content-Length / chunked / read-to-close bodies.
 * Written for upstream vm_api.c; behaviour notes are in the header.
 */
#include "esp_http_client.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "hl_http_plat.h"

static const char *TAG = "hl.http";

#define MAX_HEADERS 8
#define MAX_REDIRECTS 3
#define HDR_LINE_MAX 1024

typedef struct {
    char *key;
    char *value;
} hdr_t;

struct hl_http_client {
    esp_http_client_config_t cfg;
    char *url;           /* current target */
    char *location;      /* Location of the last 3xx */
    bool redirect_set;   /* handler called set_redirection() */
    hdr_t hdr[MAX_HEADERS];
    char *body;
    int body_len;
    int status;
};

static char *dup_n(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char *dup_s(const char *s) { return s ? dup_n(s, strlen(s)) : NULL; }

static bool has_token_ci(const char *s, const char *tok) {
    size_t n = strlen(tok);
    for (; *s; s++) {
        if (!strncasecmp(s, tok, n)) return true;
    }
    return false;
}

typedef struct {
    bool tls;
    char host[128];
    uint16_t port;
    const char *path; /* points into the url; "/" when empty */
} url_t;

static bool parse_url(const char *url, url_t *u) {
    memset(u, 0, sizeof(*u));
    const char *p;
    if (!strncasecmp(url, "https://", 8)) { u->tls = true; p = url + 8; u->port = 443; }
    else if (!strncasecmp(url, "http://", 7)) { p = url + 7; u->port = 80; }
    else return false;
    const char *end = p + strcspn(p, "/?#");
    const char *colon = memchr(p, ':', (size_t)(end - p));
    const char *hend = colon ? colon : end;
    if (hend == p || (size_t)(hend - p) >= sizeof(u->host)) return false;
    memcpy(u->host, p, (size_t)(hend - p));
    if (colon) {
        char *e = NULL;
        long port = strtol(colon + 1, &e, 10);
        if (e != end || port <= 0 || port > 65535) return false;
        u->port = (uint16_t)port;
    }
    u->path = *end ? end : "/";
    return true;
}

esp_err_t esp_crt_bundle_attach(void *conf) {
    (void)conf;
    return hl_http_plat_tls_ready() ? ESP_OK : ESP_FAIL;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config) {
    if (!config || !config->url) return NULL;
    url_t u;
    if (!parse_url(config->url, &u)) return NULL;
    struct hl_http_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->cfg = *config;
    c->cfg.url = NULL;
    c->url = dup_s(config->url);
    if (!c->url) { free(c); return NULL; }
    if (c->cfg.timeout_ms <= 0) c->cfg.timeout_ms = 5000;
    return c;
}

static void clear_hdr(hdr_t *h) {
    free(h->key);
    free(h->value);
    h->key = h->value = NULL;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value) {
    if (!c || !key || !value || strpbrk(key, "\r\n:") || strpbrk(value, "\r\n")) return ESP_ERR_INVALID_ARG;
    hdr_t *slot = NULL;
    for (int i = 0; i < MAX_HEADERS; i++) {
        if (c->hdr[i].key && !strcasecmp(c->hdr[i].key, key)) { slot = &c->hdr[i]; break; }
        if (!c->hdr[i].key && !slot) slot = &c->hdr[i];
    }
    if (!slot) return ESP_ERR_NO_MEM;
    char *k = dup_s(key), *v = dup_s(value);
    if (!k || !v) { free(k); free(v); return ESP_ERR_NO_MEM; }
    clear_hdr(slot);
    slot->key = k;
    slot->value = v;
    return ESP_OK;
}

esp_err_t esp_http_client_delete_header(esp_http_client_handle_t c, const char *key) {
    if (!c || !key) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < MAX_HEADERS; i++) {
        if (c->hdr[i].key && !strcasecmp(c->hdr[i].key, key)) clear_hdr(&c->hdr[i]);
    }
    return ESP_OK;
}

esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *data, int len) {
    if (!c || len < 0 || (len && !data)) return ESP_ERR_INVALID_ARG;
    free(c->body);
    c->body = len ? dup_n(data, (size_t)len) : NULL;
    c->body_len = len;
    return (len && !c->body) ? ESP_ERR_NO_MEM : ESP_OK;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c) { return c ? c->status : 0; }

esp_err_t esp_http_client_get_url(esp_http_client_handle_t c, char *out, int len) {
    url_t u;
    if (!c || !out || len <= 0 || !parse_url(c->url, &u)) return ESP_FAIL;
    int n = snprintf(out, (size_t)len, "%s://%s:%u%s", u.tls ? "https" : "http", u.host, (unsigned)u.port, u.path);
    return (n > 0 && n < len) ? ESP_OK : ESP_FAIL;
}

/* Resolve Location (absolute, or absolute-path "/x") against the current URL. */
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c) {
    if (!c || !c->location || !*c->location) return ESP_FAIL;
    char *next = NULL;
    if (!strncasecmp(c->location, "http://", 7) || !strncasecmp(c->location, "https://", 8)) {
        next = dup_s(c->location);
    } else if (c->location[0] == '/') {
        url_t u;
        if (!parse_url(c->url, &u)) return ESP_FAIL;
        size_t n = strlen(u.host) + strlen(c->location) + 24;
        next = malloc(n);
        if (next) snprintf(next, n, "%s://%s:%u%s", u.tls ? "https" : "http", u.host, (unsigned)u.port, c->location);
    } else {
        return ESP_FAIL; /* relative-path redirects are not used by the Muse API */
    }
    url_t chk;
    if (!next || !parse_url(next, &chk)) { free(next); return ESP_FAIL; }
    free(c->url);
    c->url = next;
    c->redirect_set = true;
    return ESP_OK;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) {
    if (!c) return ESP_OK;
    for (int i = 0; i < MAX_HEADERS; i++) clear_hdr(&c->hdr[i]);
    free(c->url);
    free(c->location);
    free(c->body);
    free(c);
    return ESP_OK;
}

/* ---- response reader -------------------------------------------------------------------------- */

typedef struct {
    hl_http_conn_t *conn;
    int timeout_ms;
    char buf[512];
    int pos, len;
    bool closed;
} rd_t;

static int rd_fill(rd_t *r) {
    if (r->pos < r->len) return 1;
    if (r->closed) return 0;
    int n = hl_http_plat_recv(r->conn, r->buf, sizeof(r->buf), r->timeout_ms);
    if (n == 0) { r->closed = true; return 0; }
    if (n < 0) return n;
    r->pos = 0;
    r->len = n;
    return 1;
}

/* One CRLF-terminated line without the terminator. 1 ok, 0 EOF, <0 error.
 * truncate=true: a line longer than cap is cut to cap-1 bytes and the rest discarded (used for response headers:
 * Meta's edge sends ~1.3 KB `proxy-status` headers; only Content-Length / Transfer-Encoding / Location matter). */
static int rd_line_ex(rd_t *r, char *out, size_t cap, bool truncate) {
    size_t n = 0;
    size_t total = 0;
    for (;;) {
        int f = rd_fill(r);
        if (f <= 0) return f == 0 ? (total ? -1 : 0) : f;
        char ch = r->buf[r->pos++];
        if (ch == '\n') {
            if (n && out[n - 1] == '\r' && n == total) n--;
            out[n] = 0;
            return 1;
        }
        if (++total > 64 * 1024) return -1; /* runaway line */
        if (n + 1 >= cap) {
            if (!truncate) return -1;
            continue;
        }
        out[n++] = ch;
    }
}

static int rd_line(rd_t *r, char *out, size_t cap) { return rd_line_ex(r, out, cap, false); }

static esp_err_t emit(struct hl_http_client *c, char *data, int len) {
    if (len <= 0 || !c->cfg.event_handler) return ESP_OK;
    esp_http_client_event_t ev = {
        .event_id = HTTP_EVENT_ON_DATA, .client = c, .data = data, .data_len = len, .user_data = c->cfg.user_data,
    };
    return c->cfg.event_handler(&ev);
}

/* Read up to `want` body bytes (want < 0: until close) and emit them. */
static int rd_body(rd_t *r, struct hl_http_client *c, long want) {
    while (want != 0) {
        int f = rd_fill(r);
        if (f == 0) return want < 0 ? 0 : -1;
        if (f < 0) return f;
        int avail = r->len - r->pos;
        int take = (want < 0 || want > avail) ? avail : (int)want;
        if (emit(c, r->buf + r->pos, take) != ESP_OK) return -1;
        r->pos += take;
        if (want > 0) want -= take;
    }
    return 0;
}

static int rd_chunked(rd_t *r, struct hl_http_client *c) {
    char line[64];
    for (;;) {
        if (rd_line(r, line, sizeof(line)) <= 0) return -1;
        char *e = NULL;
        long sz = strtol(line, &e, 16);
        if (e == line || sz < 0 || sz > (1L << 24)) return -1;
        if (sz == 0) {
            /* trailers until empty line */
            for (int i = 0; i < 16; i++) {
                int rc = rd_line(r, line, sizeof(line));
                if (rc <= 0 || !line[0]) return 0;
            }
            return 0;
        }
        if (rd_body(r, c, sz) != 0) return -1;
        if (rd_line(r, line, sizeof(line)) <= 0 || line[0]) return -1;
    }
}

static int send_all(hl_http_conn_t *conn, const char *s, size_t n) {
    return hl_http_plat_send(conn, s, n) == (int)n ? 0 : -1;
}

/* One request/response on a fresh connection. Returns 0 if a status line was read. */
static int do_one(struct hl_http_client *c) {
    url_t u;
    if (!parse_url(c->url, &u)) return -1;
    if (u.tls && !hl_http_plat_tls_ready()) {
        ESP_LOGE(TAG, "TLS refused: no certificate bundle to verify %s", u.host);
        return -1;
    }
    hl_http_conn_t *conn = hl_http_plat_connect(u.host, u.port, u.tls, c->cfg.timeout_ms);
    if (!conn) {
        ESP_LOGW(TAG, "connect %s:%u failed", u.host, (unsigned)u.port);
        return -1;
    }
    int rc = -1;
    char *line = malloc(HDR_LINE_MAX);
    char *req = malloc(512);
    if (!line || !req) goto out;

    bool default_port = (u.tls && u.port == 443) || (!u.tls && u.port == 80);
    int n = snprintf(req, 512, "%s %s HTTP/1.1\r\nHost: %s", c->cfg.method == HTTP_METHOD_POST ? "POST" : "GET",
                     u.path, u.host);
    if (n <= 0 || n >= 400) goto out;
    if (!default_port) n += snprintf(req + n, 512 - (size_t)n, ":%u", (unsigned)u.port);
    n += snprintf(req + n, 512 - (size_t)n, "\r\nUser-Agent: HomeLink616\r\nConnection: close\r\n");
    if (send_all(conn, req, (size_t)n)) goto out;
    for (int i = 0; i < MAX_HEADERS; i++) {
        if (!c->hdr[i].key) continue;
        if (send_all(conn, c->hdr[i].key, strlen(c->hdr[i].key)) || send_all(conn, ": ", 2)
            || send_all(conn, c->hdr[i].value, strlen(c->hdr[i].value)) || send_all(conn, "\r\n", 2)) goto out;
    }
    if (c->cfg.method == HTTP_METHOD_POST || c->body_len) {
        n = snprintf(req, 512, "Content-Length: %d\r\n", c->body_len);
        if (send_all(conn, req, (size_t)n)) goto out;
    }
    if (send_all(conn, "\r\n", 2)) goto out;
    if (c->body_len && send_all(conn, c->body, (size_t)c->body_len)) goto out;

    rd_t *r = calloc(1, sizeof(*r));
    if (!r) goto out;
    r->conn = conn;
    r->timeout_ms = c->cfg.timeout_ms;
    int status = 0;
    if (rd_line(r, line, HDR_LINE_MAX) <= 0 || sscanf(line, "HTTP/%*d.%*d %d", &status) != 1 || status < 100) {
        ESP_LOGW(TAG, "no valid status line from %s", u.host);
        free(r);
        goto out;
    }
    c->status = status;
    /* SYNC 093f5309: vm_api.c notes "the API answered" as soon as the status line is in (ESP-IDF
     * HTTP_EVENT_ON_STATUS_CODE), before headers and body. */
    if (c->cfg.event_handler) {
        esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_STATUS_CODE, .client = c,
                                       .user_data = c->cfg.user_data };
        (void)c->cfg.event_handler(&ev);
    }
    long clen = -1;
    bool chunked = false;
    free(c->location);
    c->location = NULL;
    for (int i = 0; i < 64; i++) {
        int lr = rd_line_ex(r, line, HDR_LINE_MAX, true);
        if (lr <= 0) {
            ESP_LOGW(TAG, "response headers from %s ended early (%d)", u.host, lr);
            free(r);
            goto out;
        }
        if (!line[0]) break;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        char *v = colon + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(line, "Content-Length")) clen = strtol(v, NULL, 10);
        else if (!strcasecmp(line, "Transfer-Encoding") && has_token_ci(v, "chunked")) chunked = true;
        else if (!strcasecmp(line, "Location")) c->location = dup_s(v);
        /* SYNC 14aa2e13: vm_api.c now reads the response's Date header through HTTP_EVENT_ON_HEADER (as ESP-IDF
         * reports every response header). Headers longer than HDR_LINE_MAX were truncated by rd_line_ex above. */
        if (c->cfg.event_handler) {
            esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_HEADER, .client = c,
                                           .user_data = c->cfg.user_data, .header_key = line, .header_value = v };
            (void)c->cfg.event_handler(&ev);
        }
    }
    int br = chunked ? rd_chunked(r, c) : rd_body(r, c, clen);
    if (br != 0) ESP_LOGW(TAG, "body from %s incomplete (status %d)", u.host, status);
    free(r);
    /* A status line was read: ESP-IDF reports body read errors as failures too. */
    rc = br == 0 ? 0 : -2;
out:
    free(line);
    free(req);
    hl_http_plat_close(conn);
    return rc;
}

esp_err_t esp_http_client_perform(esp_http_client_handle_t c) {
    if (!c) return ESP_ERR_INVALID_ARG;
    /* SYNC 093f5309: esp_http_client_config_t.max_redirection_count (redirects followed inside this call). */
    int max_hops = c->cfg.max_redirection_count > 0 ? c->cfg.max_redirection_count : MAX_REDIRECTS;
    for (int hop = 0; hop <= max_hops; hop++) {
        c->status = 0;
        int rc = do_one(c);
        if (rc != 0) {
            if (rc == -1) c->status = 0;
            return ESP_FAIL;
        }
        bool redirect = c->status == 301 || c->status == 302 || c->status == 303 || c->status == 307
                        || c->status == 308;
        if (!redirect || !c->location) return ESP_OK;
        c->redirect_set = false;
        if (c->cfg.disable_auto_redirect) {
            if (c->cfg.event_handler) {
                esp_http_client_event_t ev = { .event_id = HTTP_EVENT_REDIRECT, .client = c,
                                               .user_data = c->cfg.user_data };
                (void)c->cfg.event_handler(&ev); /* ESP-IDF ignores the return value here */
            }
        } else {
            (void)esp_http_client_set_redirection(c);
        }
        if (!c->redirect_set) return ESP_OK;
        if (c->status == 303) {
            c->cfg.method = HTTP_METHOD_GET;
            (void)esp_http_client_set_post_field(c, NULL, 0);
        }
    }
    ESP_LOGW(TAG, "too many redirects");
    return ESP_FAIL;
}
