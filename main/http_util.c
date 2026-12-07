#include "http_util.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_tls.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "http";

typedef struct {
    http_chunk_cb cb;
    void         *ctx;
    uint64_t      bytes;
    int64_t       deadline_us;  /* the whole transfer, not one read */
    bool          aborted;
    bool          gzip;
    bool          too_slow;
    bool          saw_first;
} sink_t;

static esp_http_client_handle_t s_slot[HTTP_KEEPALIVE_SLOTS];
/* What the cached connection is to: scheme://host:port, hashed, so neither a
 * long hostname nor an http->https edit can pass for the same target. */
static uint32_t s_slot_key[HTTP_KEEPALIVE_SLOTS];

const char *http_err_text(http_err_class_t k)
{
    switch (k) {
    case HTTP_ERR_DNS:       return "unreachable";
    case HTTP_ERR_TIMEOUT:   return "timeout";
    case HTTP_ERR_TLS:       return "TLS";
    case HTTP_ERR_AUTH:      return "auth";
    case HTTP_ERR_NOTFOUND:  return "not found";
    case HTTP_ERR_SERVER:    return "server error";
    case HTTP_ERR_TRANSPORT: return "connection failed";
    case HTTP_ERR_GZIP:      return "gzip not supported";
    case HTTP_ERR_ABORTED:   return "aborted";
    case HTTP_ERR_STATUS:    return "unexpected HTTP status";
    case HTTP_ERR_TOO_SLOW:  return "too slow";
    case HTTP_ERR_NONE:
    default:                 return "ok";
    }
}

const char *http_url_for_log(const char *url, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return "";
    out[0] = '\0';
    if (url == NULL) return out;

    const char *auth = strstr(url, "://");
    auth = auth ? auth + 3 : url;
    const char *end = auth + strcspn(auth, "/?#");
    const char *at  = NULL;
    for (const char *c = auth; c < end; c++) if (*c == '@') at = c;

    if (at == NULL) snprintf(out, cap, "%s", url);
    else snprintf(out, cap, "%.*s***@%s", (int)(auth - url), url, at + 1);
    return out;
}

const char *http_result_text(const http_result_t *r, char *buf, size_t cap)
{
    if (r == NULL) return "";
    if (r->klass == HTTP_ERR_STATUS && r->status > 0 && buf && cap) {
        snprintf(buf, cap, "HTTP %d", r->status);
        return buf;
    }
    return http_err_text(r->klass);
}

/*
 * Stop the transfer from inside the event handler.
 *
 * Returning an error from here does nothing: http_on_body discards the
 * handler's result, so the body keeps arriving until the server is done.
 * Closing the client is what works -- the next read finds no connection and
 * esp_http_client_perform returns.
 */
static void stop_transfer(esp_http_client_event_t *evt, sink_t *s)
{
    s->aborted = true;
    esp_http_client_close(evt->client);
}

static esp_err_t on_event(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;

    sink_t *s = evt->user_data;
    if (s == NULL) return ESP_OK;

    const char *d = (const char *)evt->data;
    size_t n = (size_t)evt->data_len;

    /* Counted before anything can turn the chunk away, so the figure is what
     * crossed the wire rather than what the sink accepted. */
    s->bytes += n;
    if (s->aborted) return ESP_OK;

    if (esp_timer_get_time() > s->deadline_us) {
        s->too_slow = true;
        stop_transfer(evt, s);
        return ESP_FAIL;
    }

    /*
     * We send Accept-Encoding: identity, but some servers compress anyway on
     * a permissive or absent header. esp_http_client cannot inflate, so
     * without this check the parser gets 0x1f 0x8b binary and reports
     * "no metrics found" -- a mystifying error to debug from the panel.
     */
    if (!s->saw_first) {
        s->saw_first = true;
        if (n >= 2 && (unsigned char)d[0] == 0x1f && (unsigned char)d[1] == 0x8b) {
            s->gzip = true;
            stop_transfer(evt, s);
            return ESP_FAIL;
        }
    }

    if (!s->cb(s->ctx, d, n)) {
        stop_transfer(evt, s);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static http_err_class_t classify(esp_err_t err, int status)
{
    if (status == 401 || status == 403) return HTTP_ERR_AUTH;
    if (status == 404)                  return HTTP_ERR_NOTFOUND;
    if (status >= 500)                  return HTTP_ERR_SERVER;

    switch (err) {
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME: return HTTP_ERR_DNS;
    case ESP_ERR_HTTP_EAGAIN:                     return HTTP_ERR_TIMEOUT;
    default: break;
    }
    /* The esp_tls error space is contiguous; anything in it that is not a DNS
     * failure is a handshake or certificate problem. */
    if (err >= ESP_ERR_ESP_TLS_BASE && err <= ESP_ERR_ESP_TLS_BASE + 0xFF) {
        return HTTP_ERR_TLS;
    }
    /* A redirect loop is an answer from a server, not a dead cable. */
    if (err == ESP_ERR_HTTP_MAX_REDIRECT) return HTTP_ERR_STATUS;
    if (err == ESP_ERR_HTTP_READ_TIMEOUT) return HTTP_ERR_TIMEOUT;
    if (err != ESP_OK) return HTTP_ERR_TRANSPORT;
    if (status < 200 || status >= 300) return HTTP_ERR_STATUS;
    return HTTP_ERR_NONE;
}

/* FNV-1a over everything up to the path: scheme, host and port. Never 0, so
 * 0 can mean "no connection cached". */
static uint32_t target_key(const char *url)
{
    const char *p = strstr(url, "://");
    const char *end = p ? p + 3 : url;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    uint32_t h = 2166136261u;
    for (const char *c = url; c < end; c++) { h ^= (uint8_t)*c; h *= 16777619u; }
    return h ? h : 1;
}

void http_drop_slot(int slot)
{
    if (slot < 0 || slot >= HTTP_KEEPALIVE_SLOTS) return;
    if (s_slot[slot]) {
        esp_http_client_close(s_slot[slot]);
        esp_http_client_cleanup(s_slot[slot]);
        s_slot[slot] = NULL;
        s_slot_key[slot] = 0;
    }
}

esp_err_t http_get_stream(int slot, const char *url, const char *auth_header,
                          http_chunk_cb cb, void *ctx, int timeout_ms,
                          http_result_t *out)
{
    http_result_t r = {0};
    if (url == NULL || cb == NULL) {
        r.err = ESP_ERR_INVALID_ARG;
        if (out) *out = r;
        return r.err;
    }

    int64_t t0 = esp_timer_get_time();
    bool use_slot = (slot >= 0 && slot < HTTP_KEEPALIVE_SLOTS);

    /* A cached connection is only reusable for the same target. */
    if (use_slot && s_slot[slot] && target_key(url) != s_slot_key[slot]) {
        http_drop_slot(slot);
    }

    int op_ms = timeout_ms > 0 ? timeout_ms : 8000;

    bool reused = use_slot && s_slot[slot] != NULL;

retry:;
    sink_t sink = { .cb = cb, .ctx = ctx };
    /* Per attempt: the stale-socket retry below is a new transfer. */
    sink.deadline_us = esp_timer_get_time()
                     + (int64_t)op_ms * 1000 * HTTP_TOTAL_BUDGET_X;
    esp_http_client_handle_t client = use_slot ? s_slot[slot] : NULL;

    if (client == NULL) {
        esp_http_client_config_t cfg = {
            .url                   = url,
            .event_handler         = on_event,
            .user_data             = &sink,
            .timeout_ms            = op_ms,
            .crt_bundle_attach     = esp_crt_bundle_attach,
            .keep_alive_enable     = use_slot,
            .disable_auto_redirect = false,
            /* The default of 10 invites a redirect loop that eats the whole
             * timeout budget before anything is reported. */
            .max_redirection_count = 3,
            .user_agent            = "prometheus-esp32/0.1",
            /*
             * These buffers are malloc'd internally, and
             * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096 puts anything this
             * size in the scarce internal heap. The defaults (4096 each) would
             * hold 8KB of internal RAM per slot in use; 2048/1024 holds 3KB.
             */
            .buffer_size           = 2048,
            .buffer_size_tx        = 1024,
        };
        client = esp_http_client_init(&cfg);
        if (client == NULL) {
            r.err = ESP_ERR_NO_MEM;
            r.klass = HTTP_ERR_TRANSPORT;
            if (out) *out = r;
            return r.err;
        }
        if (use_slot) {
            s_slot[slot] = client;
            s_slot_key[slot] = target_key(url);
        }
    } else {
        esp_http_client_set_url(client, url);
        esp_http_client_set_user_data(client, &sink);
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Accept", "text/plain;version=0.0.4");
    /* Explicit: esp_http_client cannot gunzip, and some servers compress on an
     * absent Accept-Encoding. */
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    /* Removed as well as set: the handle is cached, and a header set once
     * would otherwise go on being sent after the credential was cleared. */
    if (auth_header && auth_header[0]) {
        esp_http_client_set_header(client, "Authorization", auth_header);
    } else {
        esp_http_client_delete_header(client, "Authorization");
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);

    r.err    = err;
    r.status = status;
    r.bytes  = sink.bytes;

    if (sink.gzip) {
        r.klass = HTTP_ERR_GZIP;
    } else if (sink.too_slow) {
        r.klass = HTTP_ERR_TOO_SLOW;
    } else if (sink.aborted) {
        r.klass = HTTP_ERR_ABORTED;
    } else {
        r.klass = classify(err, status);
    }

    bool ok = (r.klass == HTTP_ERR_NONE);

    if (use_slot) {
        /*
         * Three reasons to drop a cached connection, all learned the hard way
         * in the reference implementation this is modelled on:
         *
         * 1. Any failure at all -- a half-failed connection is not reusable.
         * 2. After a TLS-level error the session context may already be gone,
         *    and reusing the handle crashes inside mbedtls_ssl_write.
         * 3. After WE aborted the read, unread bytes are still queued on the
         *    socket. Reusing it silently corrupts the NEXT response, which is
         *    a genuinely horrible bug to track down.
         */
        if (!ok) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            s_slot[slot] = NULL;
            s_slot_key[slot] = 0;
        }
    } else {
        esp_http_client_cleanup(client);
    }

    /*
     * Stale-socket retry. Servers close idle keep-alive connections between
     * our polls -- nginx's keepalive_timeout defaults to 75s and Go's
     * IdleTimeout often lands near 60s -- so a 60s poll interval sits exactly
     * on the edge and EVERY OTHER poll would fail. One immediate
     * fresh-connection attempt makes that invisible.
     *
     * Only for transport failures on a reused socket: a 404 or a 401 will say
     * the same thing the second time.
     */
    if (!ok && reused && !sink.aborted && !sink.gzip && sink.bytes == 0 &&
        (r.klass == HTTP_ERR_TRANSPORT || r.klass == HTTP_ERR_TIMEOUT)) {
        ESP_LOGD(TAG, "stale keep-alive socket, retrying fresh");
        reused = false;
        goto retry;
    }

    r.duration_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);

    if (!ok) {
        char why[24];
        char lurl[200];
        ESP_LOGW(TAG, "GET %s -> %s (esp_err=%s http=%d, %u bytes, %ums)",
                 http_url_for_log(url, lurl, sizeof(lurl)),
                 http_result_text(&r, why, sizeof(why)),
                 esp_err_to_name(err), status,
                 (unsigned)r.bytes, (unsigned)r.duration_ms);
    } else {
        char lurl[200];
        ESP_LOGD(TAG, "GET %s -> %d, %u bytes in %ums",
                 http_url_for_log(url, lurl, sizeof(lurl)), status,
                 (unsigned)r.bytes, (unsigned)r.duration_ms);
    }

    if (out) *out = r;
    return ok ? ESP_OK : (err != ESP_OK ? err : ESP_FAIL);
}
