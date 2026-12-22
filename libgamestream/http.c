/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "http.h"
#include "errors.h"

#include <string.h>
#include <stdio.h>
#include <curl/curl.h>
#include <pthread.h>

#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>

extern X509 *g_Cert;
extern EVP_PKEY *g_PrivateKey;

/* The request-local flag is passed through CURLOPT_SSL_CTX_DATA and attached
 * to the SSL_CTX, keeping concurrent TLS handshakes fully independent. */
static void ssl_info_callback(const SSL* ssl, int where, int ret)
{
  const char* alert_description;
  SSL_CTX* ctx;
  int* client_certificate_rejected;

  if ((where & SSL_CB_READ) == 0 || (where & SSL_CB_ALERT) == 0) return;

  ctx = SSL_get_SSL_CTX(ssl);
  client_certificate_rejected = ctx != NULL ? (int*)SSL_CTX_get_app_data(ctx) : NULL;
  if (client_certificate_rejected == NULL) return;

  alert_description = SSL_alert_desc_string_long(ret);
  if (alert_description == NULL) return;

  if (strcmp(alert_description, "bad certificate") == 0 ||
      strcmp(alert_description, "unsupported certificate") == 0 ||
      strcmp(alert_description, "certificate revoked") == 0 ||
      strcmp(alert_description, "certificate expired") == 0 ||
      strcmp(alert_description, "certificate unknown") == 0 ||
      strcmp(alert_description, "unknown CA") == 0 ||
      strcmp(alert_description, "access denied") == 0 ||
      strcmp(alert_description, "certificate required") == 0) {
    *client_certificate_rejected = 1;
  }
}

static size_t _write_curl(void *contents, size_t size, size_t nmemb, void *userp)
{
  PHTTP_DATA mem = (PHTTP_DATA)userp;
  size_t realsize;

  /* libcurl supplies a byte count as size * nmemb. Reject multiplication
   * overflow before using it for accounting or memory operations. */
  if (size != 0 && nmemb > (size_t)-1 / size) return 0;
  realsize = size * nmemb;

  if (mem == NULL) return 0;
  if (realsize > (size_t)-1 - mem->bytes_received) return 0;
  mem->bytes_received += realsize;
  if (mem->discard_body) return realsize;

  if (realsize > (size_t)-1 - mem->size - 1) return 0;
  mem->memory = realloc(mem->memory, mem->size + realsize + 1);
  if(mem->memory == NULL)
    return 0;

  memcpy(&(mem->memory[mem->size]), contents, realsize);
  mem->size += realsize;
  mem->memory[mem->size] = 0;
 
  return realsize;
}

static CURLcode sslctx_function(CURL * curl, void * sslctx, void * parm)
{
    SSL_CTX* ctx = (SSL_CTX*)sslctx;

    SSL_CTX_set_app_data(ctx, parm);
    SSL_CTX_set_info_callback(ctx, ssl_info_callback);

    if(!SSL_CTX_use_certificate(ctx, g_Cert))
        printf("SSL_CTX_use_certificate problem\n");
    
    if(!SSL_CTX_use_PrivateKey(ctx, g_PrivateKey))
        printf("Use Key failed\n");
    
    return CURLE_OK;
}

volatile int g_CancelHttpRequest = 0;

struct _HTTP_REQUEST_CONTEXT {
  pthread_mutex_t mutex;
  int cancelled;
  int tls_client_certificate_rejected;
  CURL* curl;
};

HTTP_REQUEST_CONTEXT* http_request_context_create(void) {
  HTTP_REQUEST_CONTEXT* context = calloc(1, sizeof(*context));
  if (context == NULL) return NULL;
  if (pthread_mutex_init(&context->mutex, NULL) != 0) {
    free(context);
    return NULL;
  }
  // This handle belongs exclusively to the hardware-metrics worker. Keeping
  // it alive across polls lets libcurl reuse the HTTPS connection and TLS
  // session instead of repeating a full handshake every second.
  context->curl = curl_easy_init();
  if (context->curl == NULL) {
    pthread_mutex_destroy(&context->mutex);
    free(context);
    return NULL;
  }
  return context;
}

void http_request_context_cancel(HTTP_REQUEST_CONTEXT* context) {
  if (context == NULL) return;
  pthread_mutex_lock(&context->mutex);
  context->cancelled = 1;
  pthread_mutex_unlock(&context->mutex);
}

void http_request_context_reset(HTTP_REQUEST_CONTEXT* context) {
  if (context == NULL) return;
  pthread_mutex_lock(&context->mutex);
  context->cancelled = 0;
  pthread_mutex_unlock(&context->mutex);
}

void http_request_context_free(HTTP_REQUEST_CONTEXT* context) {
  if (context == NULL) return;
  if (context->curl != NULL) {
    curl_easy_cleanup(context->curl);
    context->curl = NULL;
  }
  pthread_mutex_destroy(&context->mutex);
  free(context);
}

static int http_request_context_is_cancelled(HTTP_REQUEST_CONTEXT* context) {
  int cancelled;
  if (context == NULL) return 0;
  pthread_mutex_lock(&context->mutex);
  cancelled = context->cancelled;
  pthread_mutex_unlock(&context->mutex);
  return cancelled;
}

void http_cancel_request() {
  __atomic_store_n(&g_CancelHttpRequest, 1, __ATOMIC_SEQ_CST);
}

void http_reset_cancel() {
  __atomic_store_n(&g_CancelHttpRequest, 0, __ATOMIC_SEQ_CST);
}

static int _progress_callback(void *clientp, double dltotal, double dlnow, double ultotal, double ulnow) {
  HTTP_REQUEST_CONTEXT* context = (HTTP_REQUEST_CONTEXT*)clientp;
  if (context != NULL) {
    return http_request_context_is_cancelled(context);
  }
  return __atomic_load_n(&g_CancelHttpRequest, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static int http_request_internal(const char* url, const char* ppkstr, PHTTP_DATA data,
                                 HTTP_REQUEST_CONTEXT* context, int connect_timeout_ms, int timeout_ms,
                                 int reset_global_cancel) {
  int ret;
  CURL *curl;
  const char* real_url = url;
  char* rewritten_url = NULL;
  char* resolve_string = NULL;
  struct curl_slist *resolve_list = NULL;
  char curl_error_buffer[CURL_ERROR_SIZE] = {0};
  int one_shot_tls_client_certificate_rejected = 0;
  int* tls_client_certificate_rejected = context != NULL
      ? &context->tls_client_certificate_rejected
      : &one_shot_tls_client_certificate_rejected;

  if (context == NULL && reset_global_cancel) {
    http_reset_cancel();
  }

  if (context != NULL) {
    curl = context->curl;
    if (curl == NULL) return GS_FAILED;
    // Reset per-request options without discarding libcurl's connection cache.
    curl_easy_reset(curl);
  } else {
    curl = curl_easy_init();
    if (curl == NULL) return GS_FAILED;
  }

  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error_buffer);
  curl_easy_setopt(curl, CURLOPT_CAINFO, "/curl/ca-bundle.crt");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, _write_curl);
  /* Read error response bodies so explicit GameStream authorization failures
   * can be distinguished from generic HTTP errors below. */
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 0L);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_PROGRESSFUNCTION, _progress_callback);
  if (context != NULL) curl_easy_setopt(curl, CURLOPT_PROGRESSDATA, context);
  if (timeout_ms > 0) {
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
  }
  *tls_client_certificate_rejected = 0;
  curl_easy_setopt(curl, CURLOPT_SSL_CTX_FUNCTION, *sslctx_function);
  curl_easy_setopt(curl, CURLOPT_SSL_CTX_DATA, tls_client_certificate_rejected);
  if (context == NULL) {
    // Preserve the legacy isolation behavior for ordinary Moonlight requests.
    curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 0L);
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
  }
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                   (long)(connect_timeout_ms > 0 ? connect_timeout_ms : 3000));
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_ENABLE_ALPN, 0L);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, data);

  const char* bracket_start = strchr(url, '[');
  const char* bracket_end = strchr(url, ']');

  if (bracket_start != NULL && bracket_end != NULL && bracket_end > bracket_start) {
    int ipv6_len = bracket_end - bracket_start - 1;
    char ipv6_raw[128] = {0};
    if (ipv6_len < sizeof(ipv6_raw)) {
      strncpy(ipv6_raw, bracket_start + 1, ipv6_len);
    }

    const char* port_and_path = bracket_end + 1;
    int scheme_len = bracket_start - url;
    char scheme[32] = {0};
    if (scheme_len < sizeof(scheme)) {
      strncpy(scheme, url, scheme_len);
    }

    int port = 80;
    if (port_and_path[0] == ':') {
      port = atoi(port_and_path + 1);
    } else if (strncmp(scheme, "https://", 8) == 0) {
      port = 443;
    }

    const char* dummy_host = "moonlight-ipv6-host";
    rewritten_url = malloc(strlen(url) + strlen(dummy_host) + 1);
    if (rewritten_url == NULL) {
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }
    sprintf(rewritten_url, "%s%s%s", scheme, dummy_host, port_and_path);

    resolve_string = malloc(strlen(dummy_host) + strlen(ipv6_raw) + 32);
    if (resolve_string == NULL) {
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }
    sprintf(resolve_string, "%s:%d:%s", dummy_host, port, ipv6_raw);

    resolve_list = curl_slist_append(NULL, resolve_string);
    if (resolve_list == NULL) {
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }
    real_url = rewritten_url;
  }

  curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve_list);
  curl_easy_setopt(curl, CURLOPT_URL, real_url);

  // Use the pinned certificate for HTTPS
  if (ppkstr != NULL) {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_PINNEDPUBLICKEY, ppkstr);
  }

  data->bytes_received = 0;
  if (data->discard_body || data->size > 0) {
    /* Discard any previous body before starting a fresh request. */
    free(data->memory);
    data->memory = malloc(1);
    if (data->memory == NULL) {
      data->size = 0;
      ret = GS_OUT_OF_MEMORY;
      goto cleanup;
    }
    data->size = 0;
  }

  CURLcode res = curl_easy_perform(curl);
  long http_response_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_response_code);

  /* Sunshine's HTTPS /serverinfo failure response is an explicit second
   * confirmation. Its plain HTTP /serverinfo deliberately reports PairStatus=0
   * for every client and therefore cannot confirm a revocation. */
  const int is_serverinfo_request =
      strncmp(url, "https://", 8) == 0 && strstr(url, "/serverinfo") != NULL;
  const int has_certificate_verification_failure =
      data->memory != NULL &&
      strstr(data->memory, "Certificate verification failed") != NULL;
  const int sunshine_certificate_rejection =
      is_serverinfo_request &&
      has_certificate_verification_failure &&
      (strstr(data->memory, "status_code=\"401\"") != NULL ||
       http_response_code == 401);

  if (res == CURLE_SSL_PINNEDPUBKEYNOTMATCH) {
    /* This is a server public-key pin mismatch, not client authorization
     * revocation. Keep it separate from GS_CLIENT_CERT_REJECTED. */
    ret = GS_CERT_MISMATCH;
  } else if (*tls_client_certificate_rejected || sunshine_certificate_rejection) {
    ret = GS_CLIENT_CERT_REJECTED;
  } else if (res != CURLE_OK) {
    ret = GS_FAILED;
  } else if (http_response_code >= 400) {
    ret = GS_FAILED;
  } else if (data->memory == NULL) {
    ret = GS_OUT_OF_MEMORY;
  } else {
    ret = GS_OK;
  }

cleanup:
  if (rewritten_url) free(rewritten_url);
  if (resolve_string) free(resolve_string);
  if (resolve_list) curl_slist_free_all(resolve_list);
  // Context-owned handles stay alive between polls so their connection cache
  // can be reused. Legacy one-shot requests still destroy their own handle.
  if (context == NULL) curl_easy_cleanup(curl);
  return ret;
}

int http_request(const char* url, const char* ppkstr, PHTTP_DATA data) {
  return http_request_internal(url, ppkstr, data, NULL, 3000, 0, 1);
}

int http_request_with_global_cancel(const char* url, const char* ppkstr, PHTTP_DATA data) {
  return http_request_internal(url, ppkstr, data, NULL, 3000, 0, 0);
}

int http_request_with_global_cancel_timeouts(const char* url, const char* ppkstr, PHTTP_DATA data,
                                             int connect_timeout_ms, int request_timeout_ms) {
  if (connect_timeout_ms <= 0 || request_timeout_ms <= 0 || connect_timeout_ms > request_timeout_ms)
    return GS_INVALID;
  return http_request_internal(url, ppkstr, data, NULL, connect_timeout_ms, request_timeout_ms, 0);
}

int http_request_with_timeouts(const char* url, const char* ppkstr, PHTTP_DATA data,
                               int connect_timeout_ms, int request_timeout_ms) {
  if (connect_timeout_ms <= 0 || request_timeout_ms <= 0 || connect_timeout_ms > request_timeout_ms)
    return GS_INVALID;
  return http_request_internal(url, ppkstr, data, NULL, connect_timeout_ms, request_timeout_ms, 1);
}

int http_request_with_context(const char* url, const char* ppkstr, PHTTP_DATA data,
                              HTTP_REQUEST_CONTEXT* context, int timeout_ms) {
  if (context == NULL || data == NULL) return GS_INVALID;
  data->discard_body = 0;
  return http_request_internal(url, ppkstr, data, context, 3000, timeout_ms, 0);
}

int http_request_with_context_discard(const char* url, const char* ppkstr, PHTTP_DATA data,
                                      HTTP_REQUEST_CONTEXT* context, int timeout_ms) {
  if (context == NULL || data == NULL) return GS_INVALID;
  data->discard_body = 1;
  int result = http_request_internal(url, ppkstr, data, context, 3000, timeout_ms, 0);
  data->discard_body = 0;
  return result;
}

PHTTP_DATA http_create_data() {
  PHTTP_DATA data = malloc(sizeof(HTTP_DATA));
  if (data == NULL)
    return NULL;

  data->memory = malloc(1);
  if(data->memory == NULL) {
    free(data);
    return NULL;
  }
  data->size = 0;
  data->bytes_received = 0;
  data->discard_body = 0;

  return data;
}

void http_free_data(PHTTP_DATA data) {
  if (data != NULL) {
    if (data->memory != NULL)
      free(data->memory);

    free(data);
  }
}
