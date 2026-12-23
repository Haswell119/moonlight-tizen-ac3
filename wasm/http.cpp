#include "moonlight_wasm.hpp"

#include <http.h>
#include <errors.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#include <pthread.h>
#include "network_test.h"

#include <mkcert.h>
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

#include <curl/curl.h>

X509* g_Cert;
EVP_PKEY* g_PrivateKey;
char* g_UniqueId;
char* g_CertHex;
static bool g_HttpIdentityInitialized = false;

MessageResult MoonlightInstance::MakeCert() {
  CERT_KEY_PAIR certKeyPair = mkcert_generate();
  if (!certKeyPair.x509 || !certKeyPair.pkey) {
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }

  BIO* bio = BIO_new(BIO_s_mem());
  if (!bio) {
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }

  if (!PEM_write_bio_X509(bio, certKeyPair.x509)) {
    BIO_free(bio);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }
  BUF_MEM* mem = NULL;
  BIO_get_mem_ptr(bio, &mem);
  if (!mem || !mem->data || mem->length == 0) {
    BIO_free(bio);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }

  std::string cert(mem->data, mem->length);

  BIO_free(bio);

  BIO* biokey = BIO_new(BIO_s_mem());
  if (!biokey || !PEM_write_bio_PrivateKey(biokey, certKeyPair.pkey, NULL, NULL, 0, NULL, NULL)) {
    if (biokey) BIO_free(biokey);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }
  BIO_get_mem_ptr(biokey, &mem);
  if (!mem || !mem->data || mem->length == 0) {
    BIO_free(biokey);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_GENERATION_FAILED")));
  }

  std::string pkey(mem->data, mem->length);

  BIO_free(biokey);
  mkcert_free(certKeyPair);

  emscripten::val ret = emscripten::val::object();
  ret.set("cert", emscripten::val(cert));
  ret.set("privateKey", emscripten::val(pkey));

  return MessageResult::Resolve(ret);
}

LoadResult MoonlightInstance::LoadCert(const char* certStr, const char* keyStr) {
  if (!certStr || !keyStr || !*certStr || !*keyStr) return LoadResult::CertErr;

  BIO* bio = BIO_new_mem_buf((void*)certStr, -1);
  if (!bio) return LoadResult::MemoryErr;
  X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
  BIO_free_all(bio);
  if (!cert) return LoadResult::CertErr;

  bio = BIO_new_mem_buf((void*)keyStr, -1);
  if (!bio) {
    X509_free(cert);
    return LoadResult::MemoryErr;
  }
  EVP_PKEY* privateKey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
  BIO_free_all(bio);
  if (!privateKey) {
    X509_free(cert);
    return LoadResult::PrivateKeyErr;
  }
  if (X509_check_private_key(cert, privateKey) != 1) {
    X509_free(cert);
    EVP_PKEY_free(privateKey);
    return LoadResult::PrivateKeyErr;
  }

  size_t certLength = strlen(certStr);
  char* certHex = reinterpret_cast<char*>(malloc((certLength * 2) + 1));
  if (!certHex) {
    X509_free(cert);
    EVP_PKEY_free(privateKey);
    return LoadResult::MemoryErr;
  }
  for (size_t i = 0; i < certLength; i++)
    sprintf(&certHex[i * 2], "%02x", (unsigned char)certStr[i]);

  if (g_Cert) X509_free(g_Cert);
  if (g_PrivateKey) EVP_PKEY_free(g_PrivateKey);
  free(g_CertHex);
  g_Cert = cert;
  g_PrivateKey = privateKey;
  g_CertHex = certHex;
  return LoadResult::Success;
}

MessageResult MoonlightInstance::HttpInit(std::string cert, std::string privateKey, std::string myUniqueId) {
  g_HttpIdentityInitialized = false;
  if (cert.empty() || privateKey.empty() || myUniqueId.empty()) {
    return MessageResult::Reject(emscripten::val(std::string("CERTIFICATE_INITIALIZATION_FAILED: incomplete identity")));
  }
  LoadResult res = LoadResult::Success;
  res = LoadCert(cert.c_str(), privateKey.c_str());
  if (res == LoadResult::CertErr) {
    return MessageResult::Reject(emscripten::val(std::string("Error loading cert into memory")));
  } else if (res == LoadResult::PrivateKeyErr) {
    return MessageResult::Reject(emscripten::val(std::string("Error loading private key into memory")));
  } else if (res == LoadResult::MemoryErr) {
    return MessageResult::Reject(emscripten::val(std::string("BACKEND_UNAVAILABLE: certificate identity allocation failed")));
  }

  char* uniqueId = strdup(myUniqueId.c_str());
  if (!uniqueId) {
    return MessageResult::Reject(emscripten::val(std::string("BACKEND_UNAVAILABLE: unique ID allocation failed")));
  }
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    free(uniqueId);
    return MessageResult::Reject(emscripten::val(std::string("BACKEND_UNAVAILABLE: curl initialization failed")));
  }
  free(g_UniqueId);
  g_UniqueId = uniqueId;
  g_HttpIdentityInitialized = true;
  return MessageResult::Resolve();
}

static std::string GetHttpPathForLog(const std::string& url) {
  size_t schemeEnd = url.find("://");
  size_t pathStart = schemeEnd == std::string::npos
    ? url.find('/')
    : url.find('/', schemeEnd + 3);
  if (pathStart == std::string::npos) return "/";
  size_t queryStart = url.find_first_of("?#", pathStart);
  return url.substr(pathStart, queryStart == std::string::npos ? std::string::npos : queryStart - pathStart);
}

void MoonlightInstance::OpenUrl_private(int callbackId, std::string url, std::string ppk, bool binaryResponse,
                                         int connectTimeoutMs, int requestTimeoutMs) {
  if (!g_HttpIdentityInitialized) {
    PostPromiseMessage(callbackId, "reject", "HTTP_IDENTITY_NOT_INITIALIZED");
    return;
  }
  // For launch/resume requests, append the additional query parameters
  if (url.find("/launch?") != std::string::npos || url.find("/resume?") != std::string::npos) {
    url += LiGetLaunchUrlQueryParameters();
  }

  const std::string requestPath = GetHttpPathForLog(url);
  ClLogMessage("[http] Worker started callback=%d path=%s\n", callbackId, requestPath.c_str());
  PHTTP_DATA data = http_create_data();
  int err;

  if (data == NULL) {
    ClLogMessage("[http] Buffer allocation failed callback=%d path=%s\n", callbackId, requestPath.c_str());
    PostPromiseMessage(callbackId, "reject", "Error when creating data buffer.");
    return;
  }

  ClLogMessage("[http] Request started callback=%d path=%s\n", callbackId, requestPath.c_str());
  err = http_request_with_timeouts(url.c_str(), ppk.empty() ? NULL : ppk.c_str(), data,
                                                 connectTimeoutMs, requestTimeoutMs);
  ClLogMessage("[http] Request finished callback=%d path=%s result=%d responseBytes=%zu\n",
               callbackId, requestPath.c_str(), err, data->size);
  if (err) {
    http_free_data(data);
    PostPromiseMessage(callbackId, "reject", err);
    return;
  }

  if (binaryResponse) {
    std::vector<uint8_t> response;
    response.resize(data->size);
    memcpy(response.data(), data->memory, data->size);
    http_free_data(data);
    PostPromiseMessage(callbackId, "resolve", response);
  } else {
    std::string response{data->memory, data->size};
    http_free_data(data);
    PostPromiseMessage(callbackId, "resolve", response);
  }
}

void MoonlightInstance::OpenUrl(int callbackId, std::string url, std::string ppk, bool binaryResponse,
                                int connectTimeoutMs, int requestTimeoutMs) {
  const std::string requestPath = GetHttpPathForLog(url);
  ClLogMessage("[http] Request queued callback=%d path=%s\n", callbackId, requestPath.c_str());
  if (!m_Dispatcher.post_job(std::bind(&MoonlightInstance::OpenUrl_private, this, callbackId, url, ppk, binaryResponse,
                                      connectTimeoutMs, requestTimeoutMs), false)) {
    ClLogMessage("[http] Worker queue rejected callback=%d path=%s\n", callbackId, requestPath.c_str());
    PostPromiseMessage(callbackId, "reject", "HTTP worker queue is full");
  }
}

MessageResult makeCert() {
  return g_Instance->MakeCert();
}

MessageResult httpInit(std::string cert, std::string privateKey, std::string myUniqueId) {
  return g_Instance->HttpInit(cert, privateKey, myUniqueId);
}

void openUrl(int callbackId, std::string url, emscripten::val ppk, bool binaryResponse,
             int connectTimeoutMs, int requestTimeoutMs) {
  std::string ppkstr = "";
  if (ppk != emscripten::val::null()) {
    ppkstr = ppk.as<std::string>();
  }
  g_Instance->OpenUrl(callbackId, url, ppkstr, binaryResponse, connectTimeoutMs, requestTimeoutMs);
}


void networkTest(int callbackId, std::string token, std::string baseUrl,
                 std::string uniqueId, std::string ppk, unsigned int durationMs);
void cancelNetworkTest();

EMSCRIPTEN_BINDINGS(http) {
  emscripten::function("makeCert", &makeCert);
  emscripten::function("httpInit", &httpInit);
  emscripten::function("openUrl", &openUrl);
  emscripten::function("networkTest", &networkTest);
  emscripten::function("cancelNetworkTest", &cancelNetworkTest);
}

/* The shared C algorithm is also used by WASM. This adapter keeps all asset
   response bodies inside the backend and reports only counters to JavaScript. */
typedef struct wasm_network_test_job {
  int callback_id;
  std::string token;
  std::string base_url;
  std::string unique_id;
  std::string ppk;
  uint32_t duration_ms;
} wasm_network_test_job;

typedef struct wasm_network_test_context {
  HTTP_REQUEST_CONTEXT *http;
  std::string token;
} wasm_network_test_context;

static pthread_mutex_t g_network_test_mutex = PTHREAD_MUTEX_INITIALIZER;
static HTTP_REQUEST_CONTEXT *g_network_test_http = NULL;
static volatile int g_network_test_cancelled = 0;
static int g_network_test_active = 0;

static double wasm_network_test_now_ms(void *userdata) {
  struct timespec ts;
  (void)userdata;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}
static int wasm_network_test_random_bytes(void *userdata, unsigned char *buffer, size_t length) {
  (void)userdata;
  if (!buffer || length > 0x7fffffffU) return -1;
  return RAND_bytes(buffer, (int)length) == 1 ? 0 : -1;
}
static int wasm_network_test_is_cancelled(void *userdata) {
  (void)userdata;
  return __sync_fetch_and_add(&g_network_test_cancelled, 0) != 0;
}
static int wasm_network_test_request(void *userdata, const char *url,
                                     const char *ppk, int want_body,
                                     ml_network_test_response *response) {
  wasm_network_test_context *ctx = (wasm_network_test_context*)userdata;
  PHTTP_DATA data;
  uint64_t started;
  int rc;
  if (!ctx || !ctx->http) return -1;
  data = http_create_data();
  if (!data) { response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY; return -1; }
  started = wasm_network_test_now_ms(NULL);
  rc = http_request_with_context(url, ppk && *ppk ? ppk : NULL, data, ctx->http,
      strstr(url, "/applist") ? 10000 : 5000);
  response->elapsed_ms = (double)(wasm_network_test_now_ms(NULL) - started);
  if (rc == GS_OUT_OF_MEMORY) response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY;
  response->transport_error = rc;
  response->http_status = rc == 0 ? 200 : 0;
  response->bytes_received = data->size;
  if (rc == 0 && want_body) {
    response->body = (unsigned char*)malloc(data->size + 1);
    if (!response->body) {
      response->internal_error = ML_NETWORK_TEST_ERROR_MEMORY;
      http_free_data(data);
      return -1;
    }
    if (data->size) memcpy(response->body, data->memory, data->size);
    response->body[data->size] = 0;
    response->body_length = data->size;
  }
  /* appasset data is counted and discarded here, never copied to the JS heap. */
  http_free_data(data);
  return rc;
}
static void wasm_network_test_release_body(void *userdata, unsigned char *body) {
  (void)userdata;
  free(body);
}
static void wasm_network_test_progress(void *userdata,
                                       const ml_network_test_progress *p) {
  wasm_network_test_context *ctx = (wasm_network_test_context*)userdata;
  char json[2048];
  char message[2304];
  const char *latency = p->average_latency_ms < 0 ? "null" : NULL;
  if (latency) {
    snprintf(json, sizeof(json),
      "{\"event\":%d,\"completed\":%s,\"cancelled\":%s,\"measurementStarted\":%s,"
      "\"elapsedMs\":%.3f,\"bytes\":%llu,\"successfulRequests\":%llu,\"failedRequests\":%llu,"
      "\"averageMbps\":%.8f,\"averageLatencyMs\":null,\"minPassMbps\":%.8f,\"maxPassMbps\":%.8f,"
      "\"passCount\":%llu,\"baselineBytes\":%llu,\"baselineAssetCount\":%u,\"baselineErrors\":%u,"
      "\"currentAsset\":%u,\"totalAssets\":%u,\"errorCode\":%d}",
      (int)p->event, p->completed ? "true" : "false", p->cancelled ? "true" : "false",
      p->measurement_started ? "true" : "false", p->elapsed_ms,
      (unsigned long long)p->bytes, (unsigned long long)p->successful_requests,
      (unsigned long long)p->failed_requests, p->average_mbps, p->min_pass_mbps, p->max_pass_mbps,
      (unsigned long long)p->pass_count, (unsigned long long)p->baseline_bytes,
      p->baseline_asset_count, p->baseline_errors, p->current_asset, p->total_assets, p->error_code);
  } else {
    snprintf(json, sizeof(json),
      "{\"event\":%d,\"completed\":%s,\"cancelled\":%s,\"measurementStarted\":%s,"
      "\"elapsedMs\":%.3f,\"bytes\":%llu,\"successfulRequests\":%llu,\"failedRequests\":%llu,"
      "\"averageMbps\":%.8f,\"averageLatencyMs\":%.8f,\"minPassMbps\":%.8f,\"maxPassMbps\":%.8f,"
      "\"passCount\":%llu,\"baselineBytes\":%llu,\"baselineAssetCount\":%u,\"baselineErrors\":%u,"
      "\"currentAsset\":%u,\"totalAssets\":%u,\"errorCode\":%d}",
      (int)p->event, p->completed ? "true" : "false", p->cancelled ? "true" : "false",
      p->measurement_started ? "true" : "false", p->elapsed_ms,
      (unsigned long long)p->bytes, (unsigned long long)p->successful_requests,
      (unsigned long long)p->failed_requests, p->average_mbps, p->average_latency_ms,
      p->min_pass_mbps, p->max_pass_mbps, (unsigned long long)p->pass_count,
      (unsigned long long)p->baseline_bytes, p->baseline_asset_count, p->baseline_errors,
      p->current_asset, p->total_assets, p->error_code);
  }
  if (p->error_message) {
    size_t n = strlen(json);
    if (n + 32 < sizeof(json)) {
      json[n - 1] = 0;
      snprintf(json + n - 1, sizeof(json) - n + 1,
        ",\"errorMessage\":\"%s\"}", p->error_message);
    }
  }
  snprintf(message, sizeof(message), "NetworkTestProgressMsg: %s|%s",
           ctx->token.c_str(), json);
  PostToJsAsync(message);
}
static void* wasm_network_test_worker(void *arg) {
  wasm_network_test_job *job = (wasm_network_test_job*)arg;
  wasm_network_test_context ctx;
  ml_network_test_callbacks callbacks;
  ml_network_test_config config;
  int result;
  memset(&ctx, 0, sizeof(ctx));
  ctx.token = job->token;
  ctx.http = http_request_context_create();
  if (!ctx.http) {
    PostPromiseMessageAsync(job->callback_id, "reject", "HTTP_CONTEXT_CREATE_FAILED");
    goto finish_without_context;
  }
  pthread_mutex_lock(&g_network_test_mutex);
  g_network_test_http = ctx.http;
  if (g_network_test_cancelled) http_request_context_cancel(ctx.http);
  pthread_mutex_unlock(&g_network_test_mutex);
  memset(&callbacks, 0, sizeof(callbacks));
  callbacks.userdata = &ctx;
  callbacks.request = wasm_network_test_request;
  callbacks.release_body = wasm_network_test_release_body;
  callbacks.random_bytes = wasm_network_test_random_bytes;
  callbacks.now_ms = wasm_network_test_now_ms;
  callbacks.is_cancelled = wasm_network_test_is_cancelled;
  callbacks.on_progress = wasm_network_test_progress;
  config.base_url_https = job->base_url.c_str();
  config.unique_id = job->unique_id.c_str();
  config.ppk = job->ppk.c_str();
  config.duration_ms = job->duration_ms;
  result = ml_network_test_run(&config, &callbacks);
  pthread_mutex_lock(&g_network_test_mutex);
  g_network_test_http = NULL;
  http_request_context_free(ctx.http);
  pthread_mutex_unlock(&g_network_test_mutex);
  if (result == 0 || result == 1) {
    PostPromiseMessageAsync(job->callback_id, "resolve",
      result == 1 ? "{\"cancelled\":true}" : "{\"cancelled\":false}");
  } else {
    PostPromiseMessageAsync(job->callback_id, "reject", "NETWORK_TEST_FAILED");
  }
finish_without_context:
  pthread_mutex_lock(&g_network_test_mutex);
  g_network_test_active = 0;
  pthread_mutex_unlock(&g_network_test_mutex);
  delete job;
  return NULL;
}
void networkTest(int callbackId, std::string token, std::string baseUrl,
                 std::string uniqueId, std::string ppk, unsigned int durationMs) {
  if (!g_HttpIdentityInitialized || baseUrl.empty() || uniqueId.empty() || uniqueId.size() > 128 || token.empty() || token.size() > 64 || ppk.empty()) {
    PostPromiseMessageAsync(callbackId, "reject", "HTTP_IDENTITY_NOT_INITIALIZED");
    return;
  }
  pthread_mutex_lock(&g_network_test_mutex);
  if (g_network_test_active) {
    pthread_mutex_unlock(&g_network_test_mutex);
    PostPromiseMessageAsync(callbackId, "reject", "NETWORK_TEST_ALREADY_RUNNING");
    return;
  }
  g_network_test_active = 1;
  __sync_lock_test_and_set(&g_network_test_cancelled, 0);
  pthread_mutex_unlock(&g_network_test_mutex);
  wasm_network_test_job *job = new wasm_network_test_job();
  job->callback_id = callbackId;
  job->token = token;
  job->base_url = baseUrl;
  job->unique_id = uniqueId;
  job->ppk = ppk;
  job->duration_ms = durationMs;
  pthread_t thread;
  if (pthread_create(&thread, NULL, wasm_network_test_worker, job) != 0) {
    delete job;
    pthread_mutex_lock(&g_network_test_mutex);
    g_network_test_active = 0;
    pthread_mutex_unlock(&g_network_test_mutex);
    PostPromiseMessageAsync(callbackId, "reject", "NETWORK_TEST_THREAD_CREATE_FAILED");
    return;
  }
  pthread_detach(thread);
}
void cancelNetworkTest() {
  pthread_mutex_lock(&g_network_test_mutex);
  __sync_lock_test_and_set(&g_network_test_cancelled, 1);
  if (g_network_test_http) http_request_context_cancel(g_network_test_http);
  pthread_mutex_unlock(&g_network_test_mutex);
}
