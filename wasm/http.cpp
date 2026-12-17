#include "moonlight_wasm.hpp"

#include <http.h>
#include <errors.h>
#include <string.h>

#include <mkcert.h>
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <curl/curl.h>

X509* g_Cert;
EVP_PKEY* g_PrivateKey;
char* g_UniqueId;
char* g_CertHex;

MessageResult MoonlightInstance::MakeCert() {
  CERT_KEY_PAIR certKeyPair = mkcert_generate();
  if (certKeyPair.x509 == NULL || certKeyPair.pkey == NULL ||
      EVP_PKEY_base_id(certKeyPair.pkey) != EVP_PKEY_RSA ||
      EVP_PKEY_bits(certKeyPair.pkey) != 2048 ||
      X509_check_private_key(certKeyPair.x509, certKeyPair.pkey) != 1) {
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("Error generating client certificate")));
  }

  BIO* bio = BIO_new(BIO_s_mem());
  BIO* biokey = NULL;
  BUF_MEM* mem = NULL;
  if (bio == NULL || PEM_write_bio_X509(bio, certKeyPair.x509) != 1) {
    BIO_free(bio);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("Error serializing client certificate")));
  }

  if (BIO_get_mem_ptr(bio, &mem) <= 0 || mem == NULL) {
    BIO_free(bio);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("Error serializing client certificate")));
  }
  std::string cert(mem->data, mem->length);
  BIO_free(bio);

  biokey = BIO_new(BIO_s_mem());
  if (biokey == NULL ||
      PEM_write_bio_PrivateKey(biokey, certKeyPair.pkey, NULL, NULL, 0, NULL, NULL) != 1) {
    BIO_free(biokey);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("Error serializing client private key")));
  }

  mem = NULL;
  if (BIO_get_mem_ptr(biokey, &mem) <= 0 || mem == NULL) {
    BIO_free(biokey);
    mkcert_free(certKeyPair);
    return MessageResult::Reject(emscripten::val(std::string("Error serializing client private key")));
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
  if (certStr == NULL || keyStr == NULL || certStr[0] == '\0' || keyStr[0] == '\0')
    return LoadResult::CertErr;

  BIO* certBio = BIO_new_mem_buf((void*)certStr, -1);
  if (certBio == NULL) return LoadResult::OutOfMemory;
  X509* cert = PEM_read_bio_X509(certBio, NULL, NULL, NULL);
  BIO_free(certBio);
  if (cert == NULL) return LoadResult::CertErr;

  BIO* keyBio = BIO_new_mem_buf((void*)keyStr, -1);
  if (keyBio == NULL) {
    X509_free(cert);
    return LoadResult::OutOfMemory;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(keyBio, NULL, NULL, NULL);
  BIO_free(keyBio);
  if (key == NULL) {
    X509_free(cert);
    return LoadResult::PrivateKeyErr;
  }

  if (EVP_PKEY_base_id(key) != EVP_PKEY_RSA || EVP_PKEY_bits(key) != 2048 ||
      X509_check_private_key(cert, key) != 1) {
    X509_free(cert);
    EVP_PKEY_free(key);
    return LoadResult::PrivateKeyErr;
  }

  const size_t certLen = strlen(certStr);
  if (certLen > (static_cast<size_t>(-1) - 1) / 2) {
    X509_free(cert);
    EVP_PKEY_free(key);
    return LoadResult::OutOfMemory;
  }
  char* certHex = reinterpret_cast<char*>(malloc(certLen * 2 + 1));
  if (certHex == NULL) {
    X509_free(cert);
    EVP_PKEY_free(key);
    return LoadResult::OutOfMemory;
  }
  static const char hexDigits[] = "0123456789abcdef";
  for (size_t i = 0; i < certLen; i++) {
    const unsigned char value = static_cast<unsigned char>(certStr[i]);
    certHex[i * 2] = hexDigits[value >> 4];
    certHex[i * 2 + 1] = hexDigits[value & 0x0f];
  }
  certHex[certLen * 2] = '\0';

  /* Publish the new credential set only after every validation/allocation succeeds. */
  X509* oldCert = g_Cert;
  EVP_PKEY* oldKey = g_PrivateKey;
  char* oldCertHex = g_CertHex;
  g_Cert = cert;
  g_PrivateKey = key;
  g_CertHex = certHex;

  X509_free(oldCert);
  EVP_PKEY_free(oldKey);
  free(oldCertHex);
  return LoadResult::Success;
}

MessageResult MoonlightInstance::HttpInit(std::string cert, std::string privateKey, std::string myUniqueId) {
  static bool curlInitialized = false;
  if (myUniqueId.empty()) {
    return MessageResult::Reject(emscripten::val(std::string("Invalid client identifier")));
  }

  char* uniqueId = strdup(myUniqueId.c_str());
  if (uniqueId == NULL) {
    return MessageResult::Reject(emscripten::val(std::string("Out of memory initializing client credentials")));
  }

  if (!curlInitialized) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      free(uniqueId);
      return MessageResult::Reject(emscripten::val(std::string("Error initializing HTTP library")));
    }
    curlInitialized = true;
  }

  LoadResult res = LoadCert(cert.c_str(), privateKey.c_str());
  if (res != LoadResult::Success) {
    free(uniqueId);
    const char* message = res == LoadResult::CertErr
      ? "Error loading client certificate"
      : res == LoadResult::PrivateKeyErr
        ? "Invalid or mismatched RSA-2048 client private key"
        : "Out of memory loading client credentials";
    return MessageResult::Reject(emscripten::val(std::string(message)));
  }

  char* oldUniqueId = g_UniqueId;
  g_UniqueId = uniqueId;
  free(oldUniqueId);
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

void MoonlightInstance::OpenUrl_private(int callbackId, std::string url, std::string ppk, bool binaryResponse) {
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
  err = http_request(url.c_str(), ppk.empty() ? NULL : ppk.c_str(), data);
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

void MoonlightInstance::OpenUrl(int callbackId, std::string url, std::string ppk, bool binaryResponse) {
  const std::string requestPath = GetHttpPathForLog(url);
  ClLogMessage("[http] Request queued callback=%d path=%s\n", callbackId, requestPath.c_str());
  if (!m_Dispatcher.post_job(std::bind(&MoonlightInstance::OpenUrl_private, this, callbackId, url, ppk, binaryResponse), false)) {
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

void openUrl(int callbackId, std::string url, emscripten::val ppk, bool binaryResponse) {
  std::string ppkstr = "";
  if (ppk != emscripten::val::null()) {
    ppkstr = ppk.as<std::string>();
  }
  g_Instance->OpenUrl(callbackId, url, ppkstr, binaryResponse);
}


EMSCRIPTEN_BINDINGS(http) {
  emscripten::function("makeCert", &makeCert);
  emscripten::function("httpInit", &httpInit);
  emscripten::function("openUrl", &openUrl);
}
