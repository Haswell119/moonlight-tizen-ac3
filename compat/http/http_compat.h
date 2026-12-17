/*
 * Project-owned compatibility transport for application HTTP requests.
 *
 * The upstream libgamestream HTTP API remains untouched. This adapter keeps
 * the application's per-request CURL handles, cancellation contexts and
 * IPv6 resolution behavior for WASM/WMP UI and background requests.
 */
#pragma once

#include <http.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _HTTP_REQUEST_CONTEXT HTTP_REQUEST_CONTEXT;

#ifndef GS_CERT_MISMATCH
#define GS_CERT_MISMATCH -100
#endif

int ml_http_request(const char *url, const char *ppkstr, PHTTP_DATA data);
HTTP_REQUEST_CONTEXT *ml_http_request_context_create(void);
void ml_http_request_context_cancel(HTTP_REQUEST_CONTEXT *context);
void ml_http_request_context_reset(HTTP_REQUEST_CONTEXT *context);
void ml_http_request_context_free(HTTP_REQUEST_CONTEXT *context);
int ml_http_request_with_context(const char *url, const char *ppkstr, PHTTP_DATA data,
                                 HTTP_REQUEST_CONTEXT *context, int timeout_ms);
void ml_http_cancel_request(void);
void ml_http_reset_cancel(void);

#ifdef __cplusplus
}
#endif
