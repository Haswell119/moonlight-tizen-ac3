/*
 * engine_ui.c - per-step engine calls for the web UI (see mlengine.h, pkg/ui/PROTOCOL.md).
 * Native equivalent of the WASM fork's http.cpp (MakeCert/HttpInit/OpenUrl) and main.cpp
 * (Pair/CancelRequest). ml_engine_start_session lives in engine_api.c (shares start code).
 * Never log pin, cert, key or rikey values.
 */
#define _GNU_SOURCE
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "Limelight.h"
#include "errors.h"
#include "http.h"
#include "http/http_compat.h"
#include "mlengine.h"
#include "mldiag.h"
#include "mltrace.h"
#include "pairing.h"

extern X509 *g_Cert;          /* client_credentials.c */
extern EVP_PKEY *g_PrivateKey;
extern char *g_UniqueId;
extern char *g_CertHex;
extern void ml_http_cancel_request(void);  /* libgamestream http.c */

static char *bio_to_str(BIO *b) {
  BUF_MEM *m = NULL;
  if (b == NULL || BIO_get_mem_ptr(b, &m) <= 0 || m == NULL || m->data == NULL ||
      m->length == SIZE_MAX)
    return NULL;
  return strndup(m->data, m->length);
}

int ml_engine_make_cert(char **cert_pem, char **key_pem) {
  MLT("ml_engine_make_cert");
  if (!cert_pem || !key_pem) return GS_INVALID;
  *cert_pem = *key_pem = NULL;

  const CLIENT_KEYPAIR_CONFIG config = {
    "RSA", "2048", "NVIDIA GameStream Client", 3650
  };
  PCLIENT_KEYPAIR key_pair = LiGenerateClientKeyPair(&config);
  if (!key_pair || !key_pair->clientCertPem || !key_pair->clientKeyPem) {
    LiFreeClientKeyPair(key_pair);
    MLT("ml_engine_make_cert -> %d (Common C credential generation failed)", GS_FAILED);
    return GS_FAILED;
  }

  *cert_pem = strdup(key_pair->clientCertPem);
  *key_pem = strdup(key_pair->clientKeyPem);
  LiFreeClientKeyPair(key_pair);

  if (!*cert_pem || !*key_pem) {
    free(*cert_pem);
    if (*key_pem) {
      volatile unsigned char *p = (volatile unsigned char *)*key_pem;
      size_t length = strlen(*key_pem);
      while (length-- > 0) *p++ = 0;
      free(*key_pem);
    }
    *cert_pem = *key_pem = NULL;
    MLT("ml_engine_make_cert -> %d (PEM copy failed)", GS_FAILED);
    return GS_FAILED;
  }

  MLT("ml_engine_make_cert -> 0");
  return 0;
}

int ml_engine_http_init(const char *cert_pem, const char *key_pem, const char *unique_id) {
  static int curl_ready;
  BIO *bio = NULL;
  X509 *cert = NULL;
  EVP_PKEY *key = NULL;
  char *hex = NULL;
  char *new_unique_id = NULL;

  MLT("ml_engine_http_init cert=%s key=%s id=%s", cert_pem ? "(set)" : "(null)",
      key_pem ? "(set)" : "(null)", unique_id ? "(set)" : "(null)");
  if (!cert_pem || !key_pem || !unique_id || !cert_pem[0] ||
      !key_pem[0] || !unique_id[0])
    return GS_INVALID;

  bio = BIO_new_mem_buf((void *)cert_pem, -1);
  if (!bio) return GS_OUT_OF_MEMORY;
  cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
  BIO_free(bio);
  bio = NULL;
  if (!cert) return 1;

  bio = BIO_new_mem_buf((void *)key_pem, -1);
  if (!bio) {
    X509_free(cert);
    return GS_OUT_OF_MEMORY;
  }
  key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
  BIO_free(bio);
  bio = NULL;
  if (!key) {
    X509_free(cert);
    return 2;
  }
  if (EVP_PKEY_base_id(key) != EVP_PKEY_RSA || EVP_PKEY_bits(key) != 2048 ||
      X509_check_private_key(cert, key) != 1) {
    X509_free(cert);
    EVP_PKEY_free(key);
    MLT("ml_engine_http_init -> 3 (invalid RSA-2048 certificate/private key pair)");
    return 3;
  }

  size_t clen = strlen(cert_pem);
  if (clen > (SIZE_MAX - 1) / 2) {
    X509_free(cert);
    EVP_PKEY_free(key);
    return GS_OUT_OF_MEMORY;
  }
  hex = malloc(clen * 2 + 1);
  new_unique_id = strdup(unique_id);
  if (!hex || !new_unique_id) {
    X509_free(cert);
    EVP_PKEY_free(key);
    free(hex);
    free(new_unique_id);
    return GS_OUT_OF_MEMORY;
  }
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < clen; i++) {
    unsigned char value = (unsigned char)cert_pem[i];
    hex[i * 2] = digits[value >> 4];
    hex[i * 2 + 1] = digits[value & 0x0f];
  }
  hex[clen * 2] = '\0';

  if (!curl_ready) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      X509_free(cert);
      EVP_PKEY_free(key);
      free(hex);
      free(new_unique_id);
      return GS_FAILED;
    }
    curl_ready = 1;
  }

  /* Keep the previous credentials intact until the complete replacement exists. */
  X509 *old_cert = g_Cert;
  EVP_PKEY *old_key = g_PrivateKey;
  char *old_hex = g_CertHex;
  char *old_unique_id = g_UniqueId;
  g_Cert = cert;
  g_PrivateKey = key;
  g_CertHex = hex;
  g_UniqueId = new_unique_id;

  X509_free(old_cert);
  EVP_PKEY_free(old_key);
  free(old_hex);
  free(old_unique_id);
  MLT("ml_engine_http_init -> 0");
  return 0;
}

static int ml_engine_open_url_internal(const char *url, const char *ppk,
                                       HTTP_REQUEST_CONTEXT *context, int timeout_ms,
                                       unsigned char **out, int *out_len) {
  if (!url || !out || !out_len) return GS_INVALID;
  *out = NULL; *out_len = 0;
  char *full = NULL;
  const char *u = url;
  if (strstr(url, "/launch?") || strstr(url, "/resume?")) {
    if (context != NULL) return GS_INVALID;
    mldiag_note_launch(url);
    const char *q = LiGetLaunchUrlQueryParameters();
    size_t n = strlen(url) + strlen(q) + 1;
    full = malloc(n);
    if (!full) return GS_OUT_OF_MEMORY;
    snprintf(full, n, "%s%s", url, q);
    u = full;
  }
  PHTTP_DATA data = http_create_data();
  if (!data) { free(full); return GS_OUT_OF_MEMORY; }
  int rc = context != NULL
    ? ml_http_request_with_context(u, ppk && *ppk ? ppk : NULL, data, context, timeout_ms)
    : ml_http_request(u, ppk && *ppk ? ppk : NULL, data);
  if (rc == 0) {
    *out = malloc(data->size + 1);
    if (!*out) rc = GS_OUT_OF_MEMORY;
    else {
      if (data->size) memcpy(*out, data->memory, data->size);
      (*out)[data->size] = 0;
      *out_len = (int)data->size;
    }
  }
  http_free_data(data);
  free(full);
  return rc;
}

int ml_engine_open_url(const char *url, const char *ppk, unsigned char **out, int *out_len) {
  { /* the trace stops before rikey= (session key) */
    const char *u0 = url ? url : "(null)", *rk = strstr(u0, "rikey=");
    MLT("ml_engine_open_url url=%.*s%s ppk=%s", rk ? (int)(rk - u0) : (int)strlen(u0), u0, rk ? "rikey=(hidden)" : "",
        ppk && *ppk ? "(set)" : "(none)");
    (void)rk;
  }
  int rc = ml_engine_open_url_internal(url, ppk, NULL, 0, out, out_len);
  MLT("ml_engine_open_url -> %d len=%d", rc, out_len ? *out_len : 0);
  return rc;
}

void* ml_engine_ml_http_request_context_create(void) {
  return ml_http_request_context_create();
}

void ml_engine_ml_http_request_context_cancel(void *context) {
  ml_http_request_context_cancel((HTTP_REQUEST_CONTEXT*)context);
}

void ml_engine_ml_http_request_context_reset(void *context) {
  ml_http_request_context_reset((HTTP_REQUEST_CONTEXT*)context);
}

void ml_engine_ml_http_request_context_free(void *context) {
  ml_http_request_context_free((HTTP_REQUEST_CONTEXT*)context);
}

int ml_engine_open_url_with_context(const char *url, const char *ppk, void *context,
                                    int timeout_ms, unsigned char **out, int *out_len) {
  if (context == NULL || timeout_ms <= 0) return GS_INVALID;
  return ml_engine_open_url_internal(url, ppk, (HTTP_REQUEST_CONTEXT*)context,
                                     timeout_ms, out, out_len);
}

int ml_engine_pair(int server_major, const char *app_version, const char *gfe_version,
                   int server_family, int https_port, const char *address, int http_port,
                   const char *pin, char **server_cert_pem) {
  MLT("ml_engine_pair major=%d appVersion=%s family=%d httpsPort=%d addr=%s port=%d pin=%s",
      server_major, app_version ? app_version : "(null)", server_family, https_port,
      address ? address : "(null)", http_port, pin ? "(set)" : "(null)");
  if (server_cert_pem == NULL) return GS_INVALID;
  *server_cert_pem = NULL;
  if (!app_version || !address || !pin ||
      http_port <= 0 || http_port > 65535 || https_port <= 5 || https_port > 65535)
    return GS_INVALID;
  GS_PAIRING_SERVER_INFO server_info;
  server_info.server_major_version = server_major;
  server_info.app_version = app_version;
  server_info.gfe_version = gfe_version;
  server_info.server_family = server_family;
  server_info.https_port = (unsigned short)https_port;
  int rc = gs_pair_ex(&server_info, address, (unsigned short)http_port, pin, server_cert_pem);
  MLT("ml_engine_pair -> %d", rc);
  return rc;
}

void ml_engine_cancel_request(void) {
  MLT("ml_engine_cancel_request");
  gs_pair_cancel();
  ml_http_cancel_request();
}

int ml_engine_running(void);

void ml_engine_send_key(int key_code, int key_action, int modifiers) {
  if (!ml_engine_running() || key_code < 0 || key_code > 0xFF ||
      (key_action != KEY_ACTION_DOWN && key_action != KEY_ACTION_UP) ||
      modifiers < 0 || modifiers > 0x1F) return;
  /* Match wasm/input.cpp: browser key codes are Win32 VK values and must be
   * marked with the 0x80 virtual-key prefix before entering Moonlight Common C. */
  const short common_c_key_code = (short)((0x80 << 8) | key_code);
  MLT("ml_engine_send_key code=0x%04X action=%d mod=%d",
      (unsigned short)common_c_key_code, key_action, modifiers);
  (void)LiSendKeyboardEvent(common_c_key_code, (char)key_action, (char)modifiers);
}

void ml_engine_send_mouse_move(int delta_x, int delta_y) {
  if (!ml_engine_running()) return;
  if (delta_x < -32768) delta_x = -32768;
  if (delta_x > 32767) delta_x = 32767;
  if (delta_y < -32768) delta_y = -32768;
  if (delta_y > 32767) delta_y = 32767;
  LiSendMouseMoveEvent((short)delta_x, (short)delta_y);
}

void ml_engine_send_mouse_button(int button, int pressed) {
  char native_button;
  if (!ml_engine_running()) return;
  switch (button) {
    case 0: native_button = BUTTON_LEFT; break;
    case 1: native_button = BUTTON_MIDDLE; break;
    case 2: native_button = BUTTON_RIGHT; break;
    default: return;
  }
  LiSendMouseButtonEvent(pressed ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE,
                         native_button);
}

void ml_engine_send_mouse_scroll(int amount) {
  if (!ml_engine_running()) return;
  if (amount < -127) amount = -127;
  if (amount > 127) amount = 127;
  if (amount != 0) LiSendScrollEvent((signed char)amount);
}

void ml_engine_free(void *p) { free(p); }
