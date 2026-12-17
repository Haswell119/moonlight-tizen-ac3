#include "Limelight-internal.h"
#include "PlatformCrypto.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_CLIENT_KEY_RSA_BITS 4096
#define DEFAULT_CLIENT_CERT_CN "NVIDIA GameStream Client"
#define DEFAULT_CLIENT_CERT_VALIDITY_DAYS (365U * 20U)

static void freePrivateKeyPem(char* pem) {
    volatile unsigned char* cursor = (volatile unsigned char*)pem;
    if (cursor != NULL) {
        size_t length = strlen(pem);
        while (length-- > 0) *cursor++ = 0;
        free(pem);
    }
}

PCLIENT_KEYPAIR LiGenerateClientKeyPair(const CLIENT_KEYPAIR_CONFIG* config) {
    const char* algorithm = config != NULL ? config->algorithm : NULL;
    const char* parameter = config != NULL ? config->parameter : NULL;
    const char* commonName = config != NULL ? config->commonName : NULL;
    uint32_t validityDays = config != NULL ? config->validityDays : 0;
    int keyBits = DEFAULT_CLIENT_KEY_RSA_BITS;
    char* end = NULL;
    long parsedBits;
    PPLT_PRIVATE_KEY privateKey = NULL;
    PCLIENT_KEYPAIR keyPair = NULL;
    char* certPem = NULL;
    char* keyPem = NULL;

    if (algorithm != NULL && algorithm[0] != '\\0' && strcmp(algorithm, "RSA") != 0) {
        Limelog("Unsupported client key algorithm: %s\\n", algorithm);
        return NULL;
    }
    if ((algorithm == NULL || algorithm[0] == '\\0') &&
        parameter != NULL && parameter[0] != '\\0') {
        Limelog("Client key parameter requires an explicit algorithm\\n");
        return NULL;
    }
    if (parameter != NULL && parameter[0] != '\\0') {
        parsedBits = strtol(parameter, &end, 10);
        if (end == parameter || *end != '\\0' || parsedBits <= 0 || parsedBits > INT_MAX) {
            Limelog("Invalid RSA client key size\\n");
            return NULL;
        }
        keyBits = (int)parsedBits;
    }

    if (commonName == NULL || commonName[0] == '\\0') commonName = DEFAULT_CLIENT_CERT_CN;
    if (strlen(commonName) > 64) {
        Limelog("Client certificate Common Name exceeds 64 bytes\\n");
        return NULL;
    }
    if (validityDays == 0) validityDays = DEFAULT_CLIENT_CERT_VALIDITY_DAYS;
    if (validityDays > (uint32_t)(INT_MAX - 2)) {
        Limelog("Invalid client certificate validity period\\n");
        return NULL;
    }

    privateKey = PltGenerateRsaPrivateKey(keyBits);
    if (privateKey == NULL) {
        Limelog("Failed to generate RSA client private key\\n");
        goto cleanup;
    }
    if (!PltGenerateSelfSignedCertAndKeyPem(privateKey, commonName, validityDays,
                                             &certPem, &keyPem)) {
        Limelog("Failed to generate client certificate PEM\\n");
        goto cleanup;
    }

    keyPair = calloc(1, sizeof(*keyPair));
    if (keyPair == NULL) goto cleanup;
    keyPair->clientCertPem = certPem;
    keyPair->clientKeyPem = keyPem;
    certPem = NULL;
    keyPem = NULL;

cleanup:
    PltFreePrivateKey(privateKey);
    free(certPem);
    freePrivateKeyPem(keyPem);
    return keyPair;
}

void LiFreeClientKeyPair(PCLIENT_KEYPAIR keyPair) {
    if (keyPair == NULL) return;
    free((void*)keyPair->clientCertPem);
    freePrivateKeyPem((char*)keyPair->clientKeyPem);
    free(keyPair);
}
