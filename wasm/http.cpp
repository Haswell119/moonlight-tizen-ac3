#include "moonlight_wasm.hpp"

#include <http.h>
#include <errors.h>
#include <string.h>

#include <mkcert.h>
#include <openssl/bio.h>
#include <openssl/pem.h>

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
    PostPromiseMessage(callbackId, "reject", std::to_string(err));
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


EMSCRIPTEN_BINDINGS(http) {
  emscripten::function("makeCert", &makeCert);
  emscripten::function("httpInit", &httpInit);
  emscripten::function("openUrl", &openUrl);
}
