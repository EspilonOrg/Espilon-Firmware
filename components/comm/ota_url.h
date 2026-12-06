/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ota_url.h - which OTA URLs a build accepts.
 *
 * Release images accept https:// only. A dev build composed with
 * configs/profiles/dev-ota-http also accepts http://. This is an allow-list,
 * and the scheme is compared without regard to case, as esp_http_client does
 * when it picks the transport: refusing the exact string "http://" alone would
 * let "HTTP://" through, downloaded in clear.
 *
 * Redirects: esp_https_ota follows every 30x by itself
 * (_http_handle_response_code -> esp_http_client_set_redirection), without
 * looking at the scheme of the target and without honouring
 * disable_auto_redirect, so a release image cannot keep it from connecting.
 * What it can do is refuse the result: ota.c feeds the HTTP client's events to
 * the two checks below and, when either fires, aborts right after
 * esp_https_ota_begin(), before esp_https_ota_perform() has called
 * esp_ota_begin(): nothing is erased or written. A dev build follows whatever
 * IDF follows, as before.
 *
 * Header-only, with no IDF type: it compiles on a host as it is.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <strings.h>

static inline bool ota_url_allowed(const char *url, bool allow_http)
{
    if (!url) return false;
    if (strncasecmp(url, "https://", 8) == 0) return true;
    return allow_http && strncasecmp(url, "http://", 7) == 0;
}

/* A Location target a release image may follow. One that starts with '/' is a
 * path on the current host and keeps the current scheme, https:// in a release
 * image (http_parser reads "//host/x" as a path too); any other target must be
 * https://, compared without regard to case. */
static inline bool ota_redirect_allowed(const char *location, bool allow_http)
{
    if (allow_http) return true;
    if (!location) return false;
    if (location[0] == '/') return true;
    return strncasecmp(location, "https://", 8) == 0;
}

/* HTTP_EVENT_ON_HEADER: true for a Location header that must not be followed.
 * The event comes before the redirect is followed (headers are parsed whole
 * first, the last one flushed by http_on_headers_complete). */
static inline bool ota_header_refused(const char *key, const char *value,
                                      bool allow_http)
{
    if (!key || strcasecmp(key, "Location") != 0) return false;
    return !ota_redirect_allowed(value, allow_http);
}

/* HTTP_EVENT_ON_CONNECTED: true when the connection just opened is not TLS.
 * Independent of the header check: it catches a plain hop however the client
 * got there. */
static inline bool ota_connection_refused(bool over_tls, bool allow_http)
{
    return !allow_http && !over_tls;
}
