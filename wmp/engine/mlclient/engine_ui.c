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
#include <openssl/rand.h>
#include <curl/curl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "Limelight.h"
#include "errors.h"
#include "http.h"
#include "mkcert.h"
#include "mlengine.h"
#include "mldiag.h"
#include "mltrace.h"
#include "pairing.h"
#include "network_test.h"
#include <time.h>
#include <pthread.h>

extern X509 *g_Cert;          /* client_credentials.c */
extern EVP_PKEY *g_PrivateKey;
extern char *g_UniqueId;
extern char *g_CertHex;
extern void http_cancel_request(void);  /* libgamestream http.c */

static char *bio_to_str(BIO *b) {
  BUF_MEM *m = NULL; BIO_get_mem_ptr(b, &m);
  return m ? strndup(m->data, m->length) : NULL;
}

int ml_engine_make_cert(char **cert_pem, char **key_pem) {
  MLT("ml_engine_make_cert");
  if (!cert_pem || !key_pem) return GS_INVALID;
  *cert_pem = *key_pem = NULL;
  CERT_KEY_PAIR ck = mkcert_generate();
  BIO *bc = BIO_new(BIO_s_mem()), *bk = BIO_new(BIO_s_mem());
  if (bc && bk && PEM_write_bio_X509(bc, ck.x509) &&
      PEM_write_bio_PrivateKey(bk, ck.pkey, NULL, NULL, 0, NULL, NULL)) {
    *cert_pem = bio_to_str(bc); *key_pem = bio_to_str(bk);
  }
  BIO_free(bc); BIO_free(bk);
  mkcert_free(ck);
  int rc = (*cert_pem && *key_pem) ? 0 : GS_FAILED;
  if (rc) { free(*cert_pem); free(*key_pem); *cert_pem = *key_pem = NULL; }
  MLT("ml_engine_make_cert -> %d", rc);
  return rc;
}

int ml_engine_http_init(const char *cert_pem, const char *key_pem, const char *unique_id) {
  static int curl_ready;
  MLT("ml_engine_http_init cert=%s key=%s id=%s", cert_pem ? "(set)" : "(null)",
      key_pem ? "(set)" : "(null)", unique_id ? "(set)" : "(null)");
  if (!cert_pem || !key_pem || !unique_id || !*unique_id) return GS_INVALID;

  BIO *bio = BIO_new_mem_buf((void *)cert_pem, -1);
  if (!bio) return GS_OUT_OF_MEMORY;
  X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
  BIO_free_all(bio);
  if (!cert) { MLT("ml_engine_http_init -> 1 (cert)"); return 1; }

  bio = BIO_new_mem_buf((void *)key_pem, -1);
  if (!bio) { X509_free(cert); return GS_OUT_OF_MEMORY; }
  EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
  BIO_free_all(bio);
  if (!key) { X509_free(cert); MLT("ml_engine_http_init -> 2 (key)"); return 2; }
  if (X509_check_private_key(cert, key) != 1) {
    X509_free(cert);
    EVP_PKEY_free(key);
    MLT("ml_engine_http_init -> 3 (certificate/private key mismatch)");
    return 3;
  }

  size_t clen = strlen(cert_pem);
  char *hex = malloc(clen * 2 + 1);
  char *unique_id_copy = strdup(unique_id);
  if (!hex || !unique_id_copy) {
    X509_free(cert);
    EVP_PKEY_free(key);
    free(hex);
    free(unique_id_copy);
    return GS_OUT_OF_MEMORY;
  }
  for (size_t i = 0; i < clen; i++)
    sprintf(&hex[i * 2], "%02x", (unsigned char)cert_pem[i]);

  if (!curl_ready) {
    CURLcode curl_rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curl_rc != CURLE_OK) {
      X509_free(cert);
      EVP_PKEY_free(key);
      free(hex);
      free(unique_id_copy);
      MLT("ml_engine_http_init -> %d (curl_global_init)", (int)curl_rc);
      return GS_FAILED;
    }
    curl_ready = 1;
  }

  if (g_Cert) X509_free(g_Cert);
  if (g_PrivateKey) EVP_PKEY_free(g_PrivateKey);
  free(g_CertHex);
  free(g_UniqueId);
  g_Cert = cert;
  g_PrivateKey = key;
  g_CertHex = hex;
  g_UniqueId = unique_id_copy;

  MLT("ml_engine_http_init -> 0");
  return 0;
}

static int ml_engine_open_url_internal(const char *url, const char *ppk,
                                       HTTP_REQUEST_CONTEXT *context, int connect_timeout_ms, int timeout_ms,
                                       unsigned char **out, int *out_len) {
  if (!url || !out || !out_len) return GS_INVALID;
  if (!g_Cert || !g_PrivateKey || !g_UniqueId || !g_CertHex) {
    MLT("ml_engine_open_url rejected: HTTP client identity is not initialized");
    return GS_FAILED;
  }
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
    ? http_request_with_context(u, ppk && *ppk ? ppk : NULL, data, context, timeout_ms)
    : (timeout_ms > 0
        ? http_request_with_global_cancel_timeouts(u, ppk && *ppk ? ppk : NULL, data,
                                                   connect_timeout_ms, timeout_ms)
        : http_request_with_global_cancel(u, ppk && *ppk ? ppk : NULL, data));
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

int ml_engine_open_url_with_timeouts(const char *url, const char *ppk,
                                      int connect_timeout_ms, int request_timeout_ms,
                                      unsigned char **out, int *out_len) {
  if (connect_timeout_ms <= 0 || request_timeout_ms <= 0 ||
      connect_timeout_ms > request_timeout_ms) return GS_INVALID;
  return ml_engine_open_url_internal(url, ppk, NULL, connect_timeout_ms,
                                     request_timeout_ms, out, out_len);
}

int ml_engine_open_url(const char *url, const char *ppk, unsigned char **out, int *out_len) {
  { /* the trace stops before rikey= (session key) */
    const char *u0 = url ? url : "(null)", *rk = strstr(u0, "rikey=");
    MLT("ml_engine_open_url url=%.*s%s ppk=%s", rk ? (int)(rk - u0) : (int)strlen(u0), u0, rk ? "rikey=(hidden)" : "",
        ppk && *ppk ? "(set)" : "(none)");
    (void)rk;
  }
  int rc = ml_engine_open_url_internal(url, ppk, NULL, 3000, 0, out, out_len);
  MLT("ml_engine_open_url -> %d len=%d", rc, out_len ? *out_len : 0);
  return rc;
}

void* ml_engine_http_request_context_create(void) {
  return http_request_context_create();
}

void ml_engine_http_request_context_cancel(void *context) {
  http_request_context_cancel((HTTP_REQUEST_CONTEXT*)context);
}

void ml_engine_http_request_context_reset(void *context) {
  http_request_context_reset((HTTP_REQUEST_CONTEXT*)context);
}

void ml_engine_http_request_context_free(void *context) {
  http_request_context_free((HTTP_REQUEST_CONTEXT*)context);
}

int ml_engine_open_url_with_context(const char *url, const char *ppk, void *context,
                                    int timeout_ms, unsigned char **out, int *out_len) {
  if (context == NULL || timeout_ms <= 0) return GS_INVALID;
  return ml_engine_open_url_internal(url, ppk, (HTTP_REQUEST_CONTEXT*)context,
                                      3000, timeout_ms, out, out_len);
}

int ml_engine_pair(int server_major, const char *address, int http_port, const char *pin,
                   char **server_cert_pem) {
  MLT("ml_engine_pair major=%d addr=%s port=%d pin=%s", server_major, address ? address : "(null)",
      http_port, pin ? "(set)" : "(null)");
  if (!address || !pin || !server_cert_pem) return GS_INVALID;
  if (!g_Cert || !g_PrivateKey || !g_UniqueId || !g_CertHex) {
    MLT("ml_engine_pair rejected: HTTP client identity is not initialized");
    return GS_FAILED;
  }
  *server_cert_pem = NULL;
  int rc = gs_pair(server_major, address, (unsigned short)http_port, pin, server_cert_pem);
  MLT("ml_engine_pair -> %d", rc);
  return rc;
}


int ml_engine_stun(char **external_ipv4) {
  if (!external_ipv4) return GS_INVALID;
  *external_ipv4 = NULL;
  unsigned int wan_addr = 0;
  if (LiFindExternalAddressIP4("stun.moonlight-stream.org", 3478, &wan_addr) != 0)
    return GS_FAILED;
  char address[INET_ADDRSTRLEN] = {0};
  if (!inet_ntop(AF_INET, &wan_addr, address, sizeof(address)))
    return GS_FAILED;
  *external_ipv4 = strdup(address);
  return *external_ipv4 ? 0 : GS_OUT_OF_MEMORY;
}

int ml_engine_wake_on_lan(const char *mac_address) {
  if (!mac_address) return GS_INVALID;
  unsigned int octets[6];
  char trailing;
  if (sscanf(mac_address, "%x:%x:%x:%x:%x:%x%c",
             &octets[0], &octets[1], &octets[2],
             &octets[3], &octets[4], &octets[5], &trailing) != 6)
    return GS_INVALID;

  unsigned char mac[6];
  int nonzero = 0;
  for (int i = 0; i < 6; ++i) {
    if (octets[i] > 255) return GS_INVALID;
    mac[i] = (unsigned char)octets[i];
    if (mac[i] != 0) nonzero = 1;
  }
  if (!nonzero) return GS_INVALID;

  unsigned char packet[102];
  memset(packet, 0xFF, 6);
  for (int i = 0; i < 16; ++i)
    memcpy(packet + 6 + i * 6, mac, sizeof(mac));

  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return GS_FAILED;
  int broadcast = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) != 0) {
    close(fd);
    return GS_FAILED;
  }

  struct sockaddr_in destination;
  memset(&destination, 0, sizeof(destination));
  destination.sin_family = AF_INET;
  destination.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  destination.sin_port = htons(9);
  ssize_t sent = sendto(fd, packet, sizeof(packet), 0,
                        (struct sockaddr *)&destination, sizeof(destination));
  close(fd);
  int success = sent == (ssize_t)sizeof(packet);

  // Match the existing WASM implementation: also send to IPv6 link-local
  // all-nodes multicast when the device has an IPv6-capable network stack.
  int fd6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (fd6 >= 0) {
    struct sockaddr_in6 destination6;
    memset(&destination6, 0, sizeof(destination6));
    destination6.sin6_family = AF_INET6;
    destination6.sin6_port = htons(9);
    if (inet_pton(AF_INET6, "ff02::1", &destination6.sin6_addr) == 1 &&
        sendto(fd6, packet, sizeof(packet), 0,
               (struct sockaddr *)&destination6, sizeof(destination6)) == (ssize_t)sizeof(packet))
      success = 1;
    close(fd6);
  }
  return success ? 0 : GS_FAILED;
}

int ml_engine_probe_host_ipv4(const char *address, int port, int timeout_ms) {
  if (!address || port <= 0 || port > 65535 || timeout_ms <= 0 || timeout_ms > 10000)
    return GS_INVALID;

  struct sockaddr_in destination;
  memset(&destination, 0, sizeof(destination));
  destination.sin_family = AF_INET;
  destination.sin_port = htons((unsigned short)port);
  if (inet_pton(AF_INET, address, &destination.sin_addr) != 1)
    return GS_INVALID;

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) return GS_FAILED;
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    close(fd);
    return GS_FAILED;
  }

  int rc = connect(fd, (struct sockaddr *)&destination, sizeof(destination));
  if (rc == 0) {
    close(fd);
    return 0;
  }
  if (errno != EINPROGRESS) {
    close(fd);
    return GS_FAILED;
  }

  struct pollfd descriptor;
  descriptor.fd = fd;
  descriptor.events = POLLOUT;
  descriptor.revents = 0;
  rc = poll(&descriptor, 1, timeout_ms);
  int socket_error = 0;
  socklen_t error_length = sizeof(socket_error);
  if (rc > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) == 0 &&
      socket_error == 0) {
    close(fd);
    return 0;
  }
  close(fd);
  return GS_FAILED;
}

void ml_engine_cancel_request(void) { MLT("ml_engine_cancel_request"); http_cancel_request(); }

void ml_engine_reset_cancel_request(void) {
  MLT("ml_engine_reset_cancel_request");
  http_reset_cancel();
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

/* Adapter for the shared algorithm in common/network_test.c. */
typedef void (*ml_engine_network_test_progress_fn)(
    const ml_network_test_progress *progress, void *userdata);
typedef struct ml_engine_network_test_context {
  HTTP_REQUEST_CONTEXT *http;
  ml_engine_network_test_progress_fn progress;
  void *progress_userdata;
} ml_engine_network_test_context;

static pthread_mutex_t g_network_test_gate = PTHREAD_MUTEX_INITIALIZER;
static HTTP_REQUEST_CONTEXT *g_network_test_active_http = NULL;
static volatile int g_network_test_cancelled = 0;

static double ml_network_test_now_ms(void *userdata) {
  struct timespec ts;
  (void)userdata;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}
static int ml_network_test_random_bytes(void *userdata, unsigned char *buffer, size_t length) {
  (void)userdata;
  if (!buffer || length > 0x7fffffffU) return -1;
  return RAND_bytes(buffer, (int)length) == 1 ? 0 : -1;
}
static int ml_network_test_is_cancelled(void *userdata) {
  (void)userdata;
  return __sync_fetch_and_add(&g_network_test_cancelled, 0) != 0;
}
static int ml_network_test_http_request(void *userdata, const char *url,
                                        const char *ppk, int want_body,
                                        ml_network_test_response *response) {
  ml_engine_network_test_context *ctx = (ml_engine_network_test_context*)userdata;
  PHTTP_DATA data;
  uint64_t started;
  int rc;
  if (!ctx || !ctx->http || !response) return GS_INVALID;
  data = http_create_data();
  if (!data) { response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY; return GS_OUT_OF_MEMORY; }
  started = ml_network_test_now_ms(NULL);
  rc = http_request_with_context(url, ppk && *ppk ? ppk : NULL, data, ctx->http,
      strstr(url, "/applist") ? 10000 : 5000);
  response->elapsed_ms = (double)(ml_network_test_now_ms(NULL) - started);
  if (rc == GS_OUT_OF_MEMORY) response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY;
  response->transport_error = rc;
  response->http_status = rc == 0 ? 200 : 0;
  response->bytes_received = data->size;
  if (rc == 0 && want_body) {
    response->body = (unsigned char*)malloc(data->size + 1);
    if (!response->body) {
      response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY;
      http_free_data(data);
      return GS_OUT_OF_MEMORY;
    }
    if (data->size) memcpy(response->body, data->memory, data->size);
    response->body[data->size] = 0;
    response->body_length = data->size;
  }
  /* Asset bodies are discarded here and never cross the backend boundary. */
  http_free_data(data);
  return rc;
}
static void ml_network_test_release_body(void *userdata, unsigned char *body) {
  (void)userdata;
  free(body);
}
static void ml_network_test_on_progress(void *userdata,
                                        const ml_network_test_progress *progress) {
  ml_engine_network_test_context *ctx = (ml_engine_network_test_context*)userdata;
  if (ctx && ctx->progress) ctx->progress(progress, ctx->progress_userdata);
}

int ml_engine_network_test_run(const char *base_url_https, const char *unique_id,
                               const char *ppk, unsigned int duration_ms,
                               ml_engine_network_test_progress_fn progress,
                               void *progress_userdata) {
  ml_engine_network_test_context ctx;
  ml_network_test_callbacks callbacks;
  ml_network_test_config config;
  int result;
  if (!base_url_https || !unique_id || !*unique_id || !ppk || !*ppk) return GS_INVALID;
  memset(&ctx, 0, sizeof(ctx));
  ctx.http = http_request_context_create();
  if (!ctx.http) return GS_FAILED;
  ctx.progress = progress;
  ctx.progress_userdata = progress_userdata;
  pthread_mutex_lock(&g_network_test_gate);
  g_network_test_active_http = ctx.http;
  pthread_mutex_unlock(&g_network_test_gate);
  memset(&callbacks, 0, sizeof(callbacks));
  callbacks.userdata = &ctx;
  callbacks.request = ml_network_test_http_request;
  callbacks.release_body = ml_network_test_release_body;
  callbacks.random_bytes = ml_network_test_random_bytes;
  callbacks.now_ms = ml_network_test_now_ms;
  callbacks.is_cancelled = ml_network_test_is_cancelled;
  callbacks.on_progress = ml_network_test_on_progress;
  config.base_url_https = base_url_https;
  config.unique_id = unique_id;
  config.ppk = ppk;
  config.duration_ms = duration_ms;
  result = ml_network_test_run(&config, &callbacks);
  pthread_mutex_lock(&g_network_test_gate);
  g_network_test_active_http = NULL;
  http_request_context_free(ctx.http);
  pthread_mutex_unlock(&g_network_test_gate);
  return result;
}
void ml_engine_network_test_prepare(void) {
  __sync_lock_test_and_set(&g_network_test_cancelled, 0);
}
void ml_engine_network_test_cancel(void) {
  pthread_mutex_lock(&g_network_test_gate);
  __sync_lock_test_and_set(&g_network_test_cancelled, 1);
  if (g_network_test_active_http)
    http_request_context_cancel(g_network_test_active_http);
  pthread_mutex_unlock(&g_network_test_gate);
}
