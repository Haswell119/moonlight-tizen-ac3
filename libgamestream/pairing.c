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
#include "mkcert.h"
#include "pairing.h"
#include "errors.h"

#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdint.h>
#include <pthread.h>
#include <openssl/sha.h>
#include <openssl/aes.h>
#include <openssl/rand.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/err.h>

const char* gs_error;

extern X509 *g_Cert;
extern EVP_PKEY *g_PrivateKey;
extern char* g_UniqueId;
extern char* g_CertHex;

static void format_address_for_url(const char* address, char* host_for_url, size_t max_len);
static unsigned short sanitize_http_port(unsigned short httpPort);

static pthread_mutex_t pairing_context_mutex = PTHREAD_MUTEX_INITIALIZER;
static HTTP_REQUEST_CONTEXT* active_pairing_context = NULL;

void gs_pair_cancel(void) {
    pthread_mutex_lock(&pairing_context_mutex);
    if (active_pairing_context != NULL)
        http_request_context_cancel(active_pairing_context);
    pthread_mutex_unlock(&pairing_context_mutex);
}

/*
 * Parses the four numeric components used by GameStream appversion strings.
 * Like moonlight-common-c's extractVersionQuadFromString(), each component
 * may have a sign (Sunshine uses a negative fourth component). Unlike the
 * upstream helper, malformed input and integer overflow are rejected.
 */
static int parse_app_version_quad(const char* version, int quad[4]) {
    const char* p;
    int i;

    if (version == NULL || quad == NULL || version[0] == '\0' ||
        strlen(version) > 64)
        return 0;

    p = version;
    for (i = 0; i < 4; i++) {
        unsigned long value = 0;
        unsigned long limit;
        int negative = 0;

        if (*p == '+' || *p == '-') {
            negative = (*p == '-');
            p++;
        }
        if (*p < '0' || *p > '9')
            return 0;

        limit = negative ? (unsigned long)INT_MAX + 1UL : (unsigned long)INT_MAX;
        do {
            unsigned int digit = (unsigned int)(*p - '0');
            if (value > (limit - digit) / 10UL)
                return 0;
            value = value * 10UL + digit;
            p++;
        } while (*p >= '0' && *p <= '9');

        if (negative) {
            quad[i] = value == (unsigned long)INT_MAX + 1UL
                          ? INT_MIN : -(int)value;
        } else {
            quad[i] = (int)value;
        }

        if (i < 3) {
            if (*p != '.')
                return 0;
            p++;
        } else if (*p != '\0') {
            return 0;
        }
    }

    return 1;
}

static int pairing_http_request(const char* url, const char* ppk,
                                PHTTP_DATA data, HTTP_REQUEST_CONTEXT* context,
                                int timeout_ms) {
    return http_request_with_context(url, ppk, data, context, timeout_ms);
}

static void pairing_unpair_with_context(const char* address, unsigned short httpPort,
                                        HTTP_REQUEST_CONTEXT* context) {
    char url[4096];
    char host_for_url[256];
    PHTTP_DATA data = http_create_data();
    int length;
    if (data == NULL || context == NULL) {
        http_free_data(data);
        return;
    }
    format_address_for_url(address, host_for_url, sizeof(host_for_url));
    length = snprintf(url, sizeof(url), "http://%s:%u/unpair?uniqueid=%s",
                     host_for_url, sanitize_http_port(httpPort), g_UniqueId);
    if (length > 0 && (size_t)length < sizeof(url)) {
        /* Cleanup is best-effort, but must not inherit the canceled state. */
        http_request_context_reset(context);
        (void)pairing_http_request(url, NULL, data, context, 5000);
    }
    http_free_data(data);
}


#define PAIRING_XML_MAX_SIZE (16u * 1024u * 1024u)
#define PAIRING_CERT_MAX_SIZE (1024u * 1024u)
#define PAIRING_DATA_MAX_SIZE 4096u

static const char* find_bytes(const char* data, size_t len, const char* needle, size_t needle_len) {
    size_t i;
    if (needle_len == 0 || len < needle_len)
        return NULL;
    for (i = 0; i <= len - needle_len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0)
            return data + i;
    }
    return NULL;
}

static bool is_xml_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Extracts one scalar element from the small XML envelope returned by GFE.
 * This deliberately is not a general XML parser: it accepts the expected
 * <root ...><field>value</field></root> form and rejects markup/entities in
 * scalar values, declarations other than the XML declaration, and ambiguity.
 */
static int xml_search(const char* data, size_t len, const char* node, char** result) {
    const char* p;
    const char* root_end;
    const char* data_end;
    size_t node_len;
    bool found = false;
    bool root_closed = false;
    char wanted_start[64];
    char wanted_end[64];

    if (result == NULL)
        return GS_INVALID;
    *result = NULL;
    if (data == NULL || node == NULL || len == 0 || len > PAIRING_XML_MAX_SIZE)
        return GS_INVALID;
    if (memchr(data, '\0', len) != NULL)
        return GS_INVALID;

    node_len = strlen(node);
    if (node_len == 0 || node_len > 48 ||
        snprintf(wanted_start, sizeof(wanted_start), "<%s>", node) >= (int)sizeof(wanted_start) ||
        snprintf(wanted_end, sizeof(wanted_end), "</%s>", node) >= (int)sizeof(wanted_end))
        return GS_INVALID;

    data_end = data + len;
    p = data;
    while (p < data_end && is_xml_space(*p))
        p++;
    if ((size_t)(data_end - p) >= 5 && memcmp(p, "<?xml", 5) == 0) {
        const char* declaration_end = find_bytes(p, (size_t)(data_end - p), "?>", 2);
        if (declaration_end == NULL)
            return GS_INVALID;
        p = declaration_end + 2;
        while (p < data_end && is_xml_space(*p))
            p++;
    }

    if ((size_t)(data_end - p) < 6 || memcmp(p, "<root", 5) != 0 ||
        (p[5] != '>' && !is_xml_space(p[5])))
        return GS_INVALID;
    root_end = memchr(p, '>', (size_t)(data_end - p));
    if (root_end == NULL || root_end == p || root_end[-1] == '/')
        return GS_INVALID;
    p = root_end + 1;

    /*
     * GFE's pairing response is a root element containing scalar child
     * elements. Walk every child in order, rather than searching arbitrary
     * substrings, so nested, duplicated, mismatched or malformed markup fails.
     */
    while (p < data_end) {
        const char* tag_start;
        const char* tag_end;
        const char* value_start;
        const char* value_end;
        const char* close;
        char close_tag[64];
        size_t tag_len;
        size_t close_len;
        size_t value_len;
        size_t i;

        while (p < data_end && is_xml_space(*p))
            p++;
        if ((size_t)(data_end - p) >= 7 && memcmp(p, "</root>", 7) == 0) {
            p += 7;
            root_closed = true;
            break;
        }
        if (p >= data_end || *p != '<' || (p + 1 < data_end && p[1] == '/'))
            return GS_INVALID;

        tag_start = ++p;
        while (p < data_end &&
               ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            p++;
        tag_end = p;
        tag_len = (size_t)(tag_end - tag_start);
        if (tag_len == 0 || tag_len > 48 || p >= data_end || *p != '>')
            return GS_INVALID;
        p++;

        if (snprintf(close_tag, sizeof(close_tag), "</%.*s>", (int)tag_len, tag_start) >=
            (int)sizeof(close_tag))
            return GS_INVALID;
        close_len = strlen(close_tag);
        close = find_bytes(p, (size_t)(data_end - p), close_tag, close_len);
        if (close == NULL)
            return GS_INVALID;

        value_start = p;
        value_end = close;
        for (i = 0; i < (size_t)(value_end - value_start); i++) {
            if (value_start[i] == '<' || value_start[i] == '>' || value_start[i] == '&')
                return GS_INVALID;
        }
        while (value_start < value_end && is_xml_space(*value_start))
            value_start++;
        while (value_end > value_start && is_xml_space(value_end[-1]))
            value_end--;
        value_len = (size_t)(value_end - value_start);

        if (tag_len == node_len && memcmp(tag_start, node, node_len) == 0) {
            if (found || value_len == 0)
                return GS_INVALID;
            *result = malloc(value_len + 1);
            if (*result == NULL)
                return GS_OUT_OF_MEMORY;
            memcpy(*result, value_start, value_len);
            (*result)[value_len] = '\0';
            found = true;
        }

        p = close + close_len;
    }

    while (p < data_end && is_xml_space(*p))
        p++;
    if (!root_closed || p != data_end) {
        free(*result);
        *result = NULL;
        return GS_INVALID;
    }
    return found ? GS_OK : GS_FAILED;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int hex_decode(const char* input, size_t max_bytes,
                      unsigned char** output, size_t* output_len) {
    size_t input_len;
    size_t i;
    unsigned char* decoded;

    if (output == NULL || output_len == NULL)
        return GS_INVALID;
    *output = NULL;
    *output_len = 0;
    if (input == NULL)
        return GS_INVALID;

    input_len = strlen(input);
    if (input_len == 0 || (input_len & 1) != 0 ||
        input_len / 2 > max_bytes)
        return GS_INVALID;

    decoded = malloc(input_len / 2);
    if (decoded == NULL)
        return GS_OUT_OF_MEMORY;

    for (i = 0; i < input_len; i += 2) {
        int high = hex_value(input[i]);
        int low = hex_value(input[i + 1]);
        if (high < 0 || low < 0) {
            free(decoded);
            return GS_INVALID;
        }
        decoded[i / 2] = (unsigned char)((high << 4) | low);
    }

    *output = decoded;
    *output_len = input_len / 2;
    return GS_OK;
}

static bool constant_time_equal(const unsigned char* a, const unsigned char* b, size_t len) {
    unsigned char difference = 0;
    size_t i;
    for (i = 0; i < len; i++)
        difference |= (unsigned char)(a[i] ^ b[i]);
    return difference == 0;
}

static void bytes_to_hex(const unsigned char* in, char* out, size_t len) {
    static const char digits[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

static int sign_it(const unsigned char* msg, size_t mlen,
                   unsigned char** sig, size_t* slen, EVP_PKEY* pkey) {
    int result = GS_FAILED;
    EVP_MD_CTX* ctx = NULL;
    size_t required = 0;

    if (sig == NULL || slen == NULL || pkey == NULL)
        return GS_INVALID;
    *sig = NULL;
    *slen = 0;

    ctx = EVP_MD_CTX_create();
    if (ctx == NULL)
        return GS_OUT_OF_MEMORY;
    if (EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, pkey) != 1 ||
        EVP_DigestSignUpdate(ctx, msg, mlen) != 1 ||
        EVP_DigestSignFinal(ctx, NULL, &required) != 1 ||
        required == 0)
        goto cleanup;

    *sig = OPENSSL_malloc(required);
    if (*sig == NULL) {
        result = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    *slen = required;
    if (EVP_DigestSignFinal(ctx, *sig, slen) != 1 || *slen != required)
        goto cleanup;

    result = GS_OK;

cleanup:
    if (result != GS_OK && *sig != NULL) {
        OPENSSL_free(*sig);
        *sig = NULL;
        *slen = 0;
    }
    EVP_MD_CTX_destroy(ctx);
    return result;
}

static bool verifySignature(const unsigned char* data, size_t dataLength,
                            const unsigned char* signature, size_t signatureLength,
                            X509* cert) {
    EVP_PKEY* pubKey = NULL;
    EVP_MD_CTX* mdctx = NULL;
    bool valid = false;
    int key_size;

    if (data == NULL || signature == NULL || cert == NULL ||
        dataLength > INT_MAX || signatureLength > INT_MAX)
        return false;

    pubKey = X509_get_pubkey(cert);
    if (pubKey == NULL)
        goto cleanup;
    if (EVP_PKEY_base_id(pubKey) != EVP_PKEY_RSA)
        goto cleanup;
    key_size = EVP_PKEY_size(pubKey);
    if (key_size <= 0 || signatureLength != (size_t)key_size)
        goto cleanup;

    mdctx = EVP_MD_CTX_create();
    if (mdctx == NULL)
        goto cleanup;
    if (EVP_DigestVerifyInit(mdctx, NULL, EVP_sha256(), NULL, pubKey) != 1 ||
        EVP_DigestVerifyUpdate(mdctx, data, dataLength) != 1)
        goto cleanup;
    valid = EVP_DigestVerifyFinal(mdctx, signature, signatureLength) == 1;

cleanup:
    EVP_MD_CTX_destroy(mdctx);
    EVP_PKEY_free(pubKey);
    return valid;
}

X509* get_cert(PHTTP_DATA data) {
    char* pemcerthex = NULL;
    unsigned char* pemcert = NULL;
    size_t pemcert_len = 0;
    BIO* bio = NULL;
    X509* cert = NULL;

    if (data == NULL ||
        xml_search(data->memory, data->size, "plaincert", &pemcerthex) != GS_OK)
        goto cleanup;
    if (hex_decode(pemcerthex, PAIRING_CERT_MAX_SIZE, &pemcert, &pemcert_len) != GS_OK)
        goto cleanup;
    if (pemcert_len > INT_MAX || memchr(pemcert, '\0', pemcert_len) != NULL)
        goto cleanup;

    bio = BIO_new_mem_buf(pemcert, (int)pemcert_len);
    if (bio == NULL)
        goto cleanup;
    cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);

cleanup:
    BIO_free(bio);
    free(pemcert);
    free(pemcerthex);
    return cert;
}

static char* x509_to_curl_ppk_string(X509* x509) {
    BIO* der_bio = NULL;
    BIO* b64_bio = NULL;
    BIO* filter_bio = NULL;
    BUF_MEM* mem = NULL;
    EVP_PKEY* pubkey = NULL;
    unsigned char pubkeyhash[SHA256_DIGEST_LENGTH];
    char* result = NULL;
    const char* prefix = "sha256//";
    size_t prefix_len = strlen(prefix);

    if (x509 == NULL)
        return NULL;
    der_bio = BIO_new(BIO_s_mem());
    if (der_bio == NULL)
        goto cleanup;
    pubkey = X509_get_pubkey(x509);
    if (pubkey == NULL || i2d_PUBKEY_bio(der_bio, pubkey) != 1)
        goto cleanup;
    if (BIO_get_mem_ptr(der_bio, &mem) <= 0 ||
        mem == NULL || mem->data == NULL || mem->length == 0 ||
        SHA256((unsigned char*)mem->data, mem->length, pubkeyhash) == NULL)
        goto cleanup;

    b64_bio = BIO_new(BIO_s_mem());
    filter_bio = BIO_new(BIO_f_base64());
    if (b64_bio == NULL || filter_bio == NULL)
        goto cleanup;
    BIO_set_flags(filter_bio, BIO_FLAGS_BASE64_NO_NL);
    {
        BIO* chain = BIO_push(filter_bio, b64_bio);
        if (chain == NULL)
            goto cleanup;
        filter_bio = chain;
        b64_bio = NULL; /* owned by filter_bio after BIO_push */
    }
    if (BIO_write(filter_bio, pubkeyhash, sizeof(pubkeyhash)) != (int)sizeof(pubkeyhash) ||
        BIO_flush(filter_bio) != 1 ||
        BIO_get_mem_ptr(filter_bio, &mem) <= 0)
        goto cleanup;
    if (mem == NULL || mem->data == NULL || mem->length == 0 ||
        mem->length > SIZE_MAX - prefix_len - 1)
        goto cleanup;

    result = malloc(prefix_len + mem->length + 1);
    if (result == NULL)
        goto cleanup;
    memcpy(result, prefix, prefix_len);
    memcpy(result + prefix_len, mem->data, mem->length);
    result[prefix_len + mem->length] = '\0';

cleanup:
    EVP_PKEY_free(pubkey);
    BIO_free(der_bio);
    BIO_free_all(filter_bio);
    BIO_free(b64_bio);
    return result;
}

// Safely wraps IPv6 addresses in brackets for URL construction.
// IPv4 addresses and DNS hostnames do not contain colons, so they are untouched.
static void format_address_for_url(const char* address, char* host_for_url, size_t max_len) {
  if (strchr(address, ':') != NULL && address[0] != '[') {
      snprintf(host_for_url, max_len, "[%s]", address);
  } else {
      snprintf(host_for_url, max_len, "%s", address);
  }
}

static unsigned short sanitize_http_port(unsigned short httpPort) {
  if (httpPort == 0) {
    return 47989;
  }

  if (httpPort <= 5 || httpPort > 65514) {
    return 47989;
  }

  return httpPort;
}

int gs_unpair(const char* address, unsigned short httpPort) {
  int ret = GS_OK;
  char url[4096];
  unsigned short sanitizedHttpPort = sanitize_http_port(httpPort);
  PHTTP_DATA data = http_create_data();
  if (data == NULL)
    return GS_OUT_OF_MEMORY;

  char host_for_url[256];
  format_address_for_url(address, host_for_url, sizeof(host_for_url));

  snprintf(url, sizeof(url), "http://%s:%u/unpair?uniqueid=%s", host_for_url, sanitizedHttpPort, g_UniqueId);
  ret = http_request(url, NULL, data);

  http_free_data(data);
  return ret;
}

int gs_pair_ex(const GS_PAIRING_SERVER_INFO* server_info, const char* address,
               unsigned short httpPort, const char* pin, char** curl_ppk_string) {
    int ret = GS_FAILED;
    char* result = NULL;
    X509* server_cert = NULL;
    PHTTP_DATA data = NULL;
    HTTP_REQUEST_CONTEXT* request_context = NULL;
    char* temporary_ppk_string = NULL;
    bool pairing_started = false;
    int serverMajorVersion;
    int parsedVersion[4] = { 0 };
    int hash_length;
    unsigned char* challenge_response_enc = NULL;
    unsigned char* challenge_response_data = NULL;
    size_t challenge_response_len = 0;
    unsigned char* pairing_secret = NULL;
    size_t pairing_secret_len = 0;
    unsigned char* signature = NULL;
    size_t signature_len = 0;
    unsigned char* client_pairing_secret = NULL;
    char* client_pairing_secret_hex = NULL;
    unsigned char* hash_input = NULL;
    size_t hash_input_len = 0;
    unsigned char* server_hash_input = NULL;
    size_t server_hash_input_len = 0;
    char url[4096];
    char host_for_url[256];
    unsigned short sanitizedHttpPort = sanitize_http_port(httpPort);
    unsigned char salt_data[16];
    char salt_hex[33];
    unsigned char salt_pin[20];
    unsigned char aes_key_hash[SHA256_DIGEST_LENGTH];
    AES_KEY enc_key, dec_key;
    unsigned char challenge_data[16];
    unsigned char challenge_enc[16];
    char challenge_hex[33];
    unsigned char client_secret_data[16];
    unsigned char challenge_response_hash[32] = {0};
    unsigned char challenge_response_hash_enc[32];
    char challenge_response_hex[65];
    const ASN1_BIT_STRING* client_cert_signature = NULL;
    const ASN1_BIT_STRING* server_cert_signature = NULL;
    const unsigned char* client_cert_signature_data;
    const unsigned char* server_cert_signature_data;
    int client_cert_signature_len;
    int server_cert_signature_len;
    
    EVP_PKEY* server_pubkey = NULL;
    int server_signature_len;
    size_t i;

    if (curl_ppk_string != NULL)
        *curl_ppk_string = NULL;
    if (curl_ppk_string == NULL || server_info == NULL || address == NULL || pin == NULL ||
        g_Cert == NULL || g_PrivateKey == NULL || g_UniqueId == NULL || g_CertHex == NULL ||
        EVP_PKEY_base_id(g_PrivateKey) != EVP_PKEY_RSA ||
        EVP_PKEY_size(g_PrivateKey) != 256 ||
        X509_check_private_key(g_Cert, g_PrivateKey) != 1)
        return GS_INVALID;
    serverMajorVersion = server_info->server_major_version;
    if (serverMajorVersion <= 0 ||
        server_info->server_family < GS_SERVER_FAMILY_UNKNOWN ||
        server_info->server_family > GS_SERVER_FAMILY_COMPATIBLE ||
        (server_info->gfe_version != NULL && strlen(server_info->gfe_version) > 64))
        return GS_INVALID;
    if (server_info->app_version != NULL) {
        if (!parse_app_version_quad(server_info->app_version, parsedVersion) ||
            parsedVersion[0] <= 0)
            return GS_INVALID;

        /*
         * appversion is the protocol's authoritative version quad. The
         * separate server_major_version metadata must not reject valid
         * signed components or override the generation used by pairing.
         */
        serverMajorVersion = parsedVersion[0];
    } else if (serverMajorVersion >= 7) {
        return GS_INVALID;
    }
    if (server_info->https_port <= 5)
        return GS_INVALID;
    if (serverMajorVersion >= 7 &&
        server_info->server_family == GS_SERVER_FAMILY_UNKNOWN)
        return GS_INVALID;
    if (strlen(pin) != 4)
        return GS_INVALID;

    request_context = http_request_context_create();
    if (request_context == NULL)
        return GS_OUT_OF_MEMORY;
    pthread_mutex_lock(&pairing_context_mutex);
    if (active_pairing_context != NULL) {
        pthread_mutex_unlock(&pairing_context_mutex);
        http_request_context_free(request_context);
        return GS_WRONG_STATE;
    }
    active_pairing_context = request_context;
    pthread_mutex_unlock(&pairing_context_mutex);

    hash_length = serverMajorVersion >= 7 ? SHA256_DIGEST_LENGTH : SHA_DIGEST_LENGTH;
    data = http_create_data();
    if (data == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }

    format_address_for_url(address, host_for_url, sizeof(host_for_url));
    if (RAND_bytes(salt_data, sizeof(salt_data)) != 1) {
        ret = GS_FAILED;
        goto cleanup;
    }
    bytes_to_hex(salt_data, salt_hex, sizeof(salt_data));

    pairing_started = true;
    snprintf(url, sizeof(url),
        "http://%s:%u/pair?uniqueid=%s&devicename=roth&updateState=1&phrase=getservercert&salt=%s&clientcert=%s",
        host_for_url, sanitizedHttpPort, g_UniqueId, salt_hex, g_CertHex);
    if ((ret = pairing_http_request(url, NULL, data, request_context, 0)) != GS_OK)
        goto cleanup;

    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK)
        goto cleanup;
    if (strcmp(result, "1") != 0) {
        ret = GS_FAILED;
        goto cleanup;
    }
    free(result);
    result = NULL;

    server_cert = get_cert(data);
    if (server_cert == NULL) {
        ret = GS_INVALID;
        goto cleanup;
    }

    memcpy(salt_pin, salt_data, sizeof(salt_data));
    memcpy(salt_pin + sizeof(salt_data), pin, 4);
    if (serverMajorVersion >= 7) {
        if (SHA256(salt_pin, sizeof(salt_pin), aes_key_hash) == NULL) {
            ret = GS_FAILED;
            goto cleanup;
        }
    } else if (SHA1(salt_pin, sizeof(salt_pin), aes_key_hash) == NULL) {
        ret = GS_FAILED;
        goto cleanup;
    }
    if (AES_set_encrypt_key(aes_key_hash, 128, &enc_key) != 0 ||
        AES_set_decrypt_key(aes_key_hash, 128, &dec_key) != 0) {
        ret = GS_FAILED;
        goto cleanup;
    }

    if (RAND_bytes(challenge_data, sizeof(challenge_data)) != 1) {
        ret = GS_FAILED;
        goto cleanup;
    }
    AES_encrypt(challenge_data, challenge_enc, &enc_key);
    bytes_to_hex(challenge_enc, challenge_hex, sizeof(challenge_enc));

    snprintf(url, sizeof(url),
        "http://%s:%u/pair?uniqueid=%s&devicename=roth&updateState=1&clientchallenge=%s",
        host_for_url, sanitizedHttpPort, g_UniqueId, challenge_hex);
    if ((ret = pairing_http_request(url, NULL, data, request_context, 5000)) != GS_OK)
        goto cleanup;

    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK)
        goto cleanup;
    if (strcmp(result, "1") != 0) {
        ret = GS_FAILED;
        goto cleanup;
    }
    free(result);
    result = NULL;

    if ((ret = xml_search(data->memory, data->size, "challengeresponse", &result)) != GS_OK)
        goto cleanup;
    ret = hex_decode(result, PAIRING_DATA_MAX_SIZE, &challenge_response_enc, &challenge_response_len);
    free(result);
    result = NULL;
    if (ret != GS_OK)
        goto cleanup;
    if (challenge_response_len < (size_t)(hash_length + 16) ||
        (challenge_response_len % AES_BLOCK_SIZE) != 0) {
        ret = GS_INVALID;
        goto cleanup;
    }

    challenge_response_data = malloc(challenge_response_len);
    if (challenge_response_data == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    for (i = 0; i < challenge_response_len; i += AES_BLOCK_SIZE)
        AES_decrypt(challenge_response_enc + i, challenge_response_data + i, &dec_key);

    if (RAND_bytes(client_secret_data, sizeof(client_secret_data)) != 1) {
        ret = GS_FAILED;
        goto cleanup;
    }

    X509_get0_signature(&client_cert_signature, NULL, g_Cert);
    client_cert_signature_data = client_cert_signature != NULL ?
        ASN1_STRING_get0_data(client_cert_signature) : NULL;
    client_cert_signature_len = client_cert_signature != NULL ?
        ASN1_STRING_length(client_cert_signature) : 0;
    if (client_cert_signature_data == NULL || client_cert_signature_len <= 0 ||
        EVP_PKEY_base_id(g_PrivateKey) != EVP_PKEY_RSA ||
        EVP_PKEY_size(g_PrivateKey) != 256 ||
        client_cert_signature_len != EVP_PKEY_size(g_PrivateKey)) {
        ret = GS_FAILED;
        goto cleanup;
    }

    hash_input_len = 16u + (size_t)client_cert_signature_len + sizeof(client_secret_data);
    hash_input = malloc(hash_input_len);
    if (hash_input == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    memcpy(hash_input, challenge_response_data + hash_length, 16);
    memcpy(hash_input + 16, client_cert_signature_data, (size_t)client_cert_signature_len);
    memcpy(hash_input + 16 + client_cert_signature_len, client_secret_data, sizeof(client_secret_data));

    memset(challenge_response_hash, 0, sizeof(challenge_response_hash));
    if (serverMajorVersion >= 7) {
        if (SHA256(hash_input, hash_input_len, challenge_response_hash) == NULL) {
            ret = GS_FAILED;
            goto cleanup;
        }
    } else {
        if (SHA1(hash_input, hash_input_len, challenge_response_hash) == NULL) {
            ret = GS_FAILED;
            goto cleanup;
        }
    }
    for (i = 0; i < sizeof(challenge_response_hash); i += AES_BLOCK_SIZE)
        AES_encrypt(challenge_response_hash + i, challenge_response_hash_enc + i, &enc_key);
    bytes_to_hex(challenge_response_hash_enc, challenge_response_hex, sizeof(challenge_response_hash_enc));

    snprintf(url, sizeof(url),
        "http://%s:%u/pair?uniqueid=%s&devicename=roth&updateState=1&serverchallengeresp=%s",
        host_for_url, sanitizedHttpPort, g_UniqueId, challenge_response_hex);
    if ((ret = pairing_http_request(url, NULL, data, request_context, 5000)) != GS_OK)
        goto cleanup;

    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK)
        goto cleanup;
    if (strcmp(result, "1") != 0) {
        ret = GS_FAILED;
        goto cleanup;
    }
    free(result);
    result = NULL;

    if ((ret = xml_search(data->memory, data->size, "pairingsecret", &result)) != GS_OK)
        goto cleanup;
    ret = hex_decode(result, PAIRING_DATA_MAX_SIZE, &pairing_secret, &pairing_secret_len);
    free(result);
    result = NULL;
    if (ret != GS_OK)
        goto cleanup;

    server_pubkey = X509_get_pubkey(server_cert);
    if (server_pubkey == NULL || EVP_PKEY_base_id(server_pubkey) != EVP_PKEY_RSA) {
        ret = GS_FAILED;
        goto cleanup;
    }
    server_signature_len = EVP_PKEY_size(server_pubkey);
    if (server_signature_len <= 0 ||
        pairing_secret_len != sizeof(client_secret_data) + (size_t)server_signature_len) {
        ret = GS_INVALID;
        goto cleanup;
    }
    if (!verifySignature(pairing_secret, sizeof(client_secret_data),
                         pairing_secret + sizeof(client_secret_data),
                         (size_t)server_signature_len, server_cert)) {
        ret = GS_FAILED;
        goto cleanup;
    }

    /*
     * The server's challenge response carries H(clientChallenge ||
     * serverCertificateSignature || serverSecret). Verify it only after
     * authenticating the server secret's signature.
     */
    X509_get0_signature(&server_cert_signature, NULL, server_cert);
    server_cert_signature_data = server_cert_signature != NULL ?
        ASN1_STRING_get0_data(server_cert_signature) : NULL;
    server_cert_signature_len = server_cert_signature != NULL ?
        ASN1_STRING_length(server_cert_signature) : 0;
    if (server_cert_signature_data == NULL || server_cert_signature_len <= 0) {
        ret = GS_FAILED;
        goto cleanup;
    }

    server_hash_input_len = sizeof(challenge_data) +
        (size_t)server_cert_signature_len + sizeof(client_secret_data);
    server_hash_input = malloc(server_hash_input_len);
    if (server_hash_input == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    memcpy(server_hash_input, challenge_data, sizeof(challenge_data));
    memcpy(server_hash_input + sizeof(challenge_data),
           server_cert_signature_data, (size_t)server_cert_signature_len);
    memcpy(server_hash_input + sizeof(challenge_data) + (size_t)server_cert_signature_len,
           pairing_secret, sizeof(client_secret_data));

    {
        unsigned char expected_server_hash[SHA256_DIGEST_LENGTH] = {0};
        if (serverMajorVersion >= 7) {
            if (SHA256(server_hash_input, server_hash_input_len, expected_server_hash) == NULL) {
                ret = GS_FAILED;
                goto cleanup;
            }
        } else {
            if (SHA1(server_hash_input, server_hash_input_len, expected_server_hash) == NULL) {
                ret = GS_FAILED;
                goto cleanup;
            }
        }
        if (!constant_time_equal(expected_server_hash, challenge_response_data, (size_t)hash_length)) {
            ret = GS_FAILED;
            goto cleanup;
        }
    }

    ret = sign_it(client_secret_data, sizeof(client_secret_data),
                  &signature, &signature_len, g_PrivateKey);
    if (ret != GS_OK)
        goto cleanup;
    if (signature_len != (size_t)EVP_PKEY_size(g_PrivateKey)) {
        ret = GS_FAILED;
        goto cleanup;
    }

    client_pairing_secret = malloc(sizeof(client_secret_data) + signature_len);
    if (client_pairing_secret == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    memcpy(client_pairing_secret, client_secret_data, sizeof(client_secret_data));
    memcpy(client_pairing_secret + sizeof(client_secret_data), signature, signature_len);

    client_pairing_secret_hex = malloc((sizeof(client_secret_data) + signature_len) * 2 + 1);
    if (client_pairing_secret_hex == NULL) {
        ret = GS_OUT_OF_MEMORY;
        goto cleanup;
    }
    bytes_to_hex(client_pairing_secret, client_pairing_secret_hex,
                 sizeof(client_secret_data) + signature_len);

    snprintf(url, sizeof(url),
        "http://%s:%u/pair?uniqueid=%s&devicename=roth&updateState=1&clientpairingsecret=%s",
        host_for_url, sanitizedHttpPort, g_UniqueId, client_pairing_secret_hex);
    if ((ret = pairing_http_request(url, NULL, data, request_context, 5000)) != GS_OK)
        goto cleanup;

    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK)
        goto cleanup;
    if (strcmp(result, "1") != 0) {
        ret = GS_FAILED;
        goto cleanup;
    }
    free(result);
    result = NULL;

    temporary_ppk_string = x509_to_curl_ppk_string(server_cert);
    if (temporary_ppk_string == NULL) {
        ret = GS_FAILED;
        goto cleanup;
    }

    /* Both legacy and modern key-exchange variants require the final pinned
     * mutual-TLS confirmation. Only the key derivation/hash differs by generation. */
    {
        int url_length = snprintf(url, sizeof(url),
            "https://%s:%u/pair?uniqueid=%s&devicename=roth&updateState=1&phrase=pairchallenge",
            host_for_url, server_info->https_port, g_UniqueId);
        if (url_length <= 0 || (size_t)url_length >= sizeof(url)) {
            ret = GS_INVALID;
            goto cleanup;
        }
        if ((ret = pairing_http_request(url, temporary_ppk_string, data,
                                        request_context, 5000)) != GS_OK)
            goto cleanup;
        if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK)
            goto cleanup;
        if (strcmp(result, "1") != 0) {
            ret = GS_FAILED;
            goto cleanup;
        }
        free(result);
        result = NULL;
    }

    *curl_ppk_string = temporary_ppk_string;
    temporary_ppk_string = NULL;
    ret = GS_OK;

cleanup:
    if (ret != GS_OK && pairing_started && request_context != NULL)
        pairing_unpair_with_context(address, sanitizedHttpPort, request_context);

    free(result);
    free(temporary_ppk_string);
    free(challenge_response_enc);
    free(challenge_response_data);
    free(pairing_secret);
    free(client_pairing_secret);
    free(client_pairing_secret_hex);
    free(hash_input);
    free(server_hash_input);
    OPENSSL_free(signature);
    EVP_PKEY_free(server_pubkey);
    X509_free(server_cert);
    http_free_data(data);
    if (request_context != NULL) {
        pthread_mutex_lock(&pairing_context_mutex);
        if (active_pairing_context == request_context)
            active_pairing_context = NULL;
        pthread_mutex_unlock(&pairing_context_mutex);
        http_request_context_free(request_context);
    }
    return ret;
}


int gs_pair(int serverMajorVersion, const char* address, unsigned short httpPort,
            const char* pin, char** server_cert_der_string) {
    (void)serverMajorVersion;
    (void)address;
    (void)httpPort;
    (void)pin;
    if (server_cert_der_string != NULL)
        *server_cert_der_string = NULL;
    /* The legacy signature cannot supply the HTTPS port or server metadata,
     * so it cannot satisfy the complete pairing contract. */
    return GS_INVALID;
}
