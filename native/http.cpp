#include "moonlight.hpp"

#include "ppapi/cpp/var_array_buffer.h"

#include "libgamestream/errors.h"
#include "libgamestream/http.h"
#include "libgamestream/mkcert.h"

#include <curl/curl.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/pem.h>

#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

// Shared with libgamestream
X509* g_Cert;
EVP_PKEY* g_PrivateKey;
char* g_UniqueId;
char* g_CertHex;

static pthread_mutex_t* s_OpenSslMutexes;

static std::string TakeBio(BIO* bio) {
    BUF_MEM* mem = NULL;
    BIO_get_mem_ptr(bio, &mem);
    std::string contents(mem->data, mem->length);
    BIO_free(bio);
    return contents;
}

void MoonlightInstance::MakeCert(int32_t callbackId) {
    CERT_KEY_PAIR pair = mkcert_generate();

    BIO* certBio = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(certBio, pair.x509);
    BIO* keyBio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(keyBio, pair.pkey, NULL, NULL, 0, NULL, NULL);

    pp::VarDictionary result;
    result.Set("cert", TakeBio(certBio));
    result.Set("privateKey", TakeBio(keyBio));
    PostResult(callbackId, true, result);
}

void MoonlightInstance::LoadCert(const char* certStr, const char* keyStr) {
    BIO* bio = BIO_new_mem_buf((void*)certStr, -1);
    g_Cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free_all(bio);

    bio = BIO_new_mem_buf((void*)keyStr, -1);
    g_PrivateKey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free_all(bio);

    const size_t length = strlen(certStr);
    g_CertHex = (char*)malloc(length * 2 + 1);
    for (size_t i = 0; i < length; i++) {
        sprintf(&g_CertHex[i * 2], "%02x", (unsigned char)certStr[i]);
    }
}

void MoonlightInstance::OSSLThreadLock(int mode, int n, const char*, int) {
    if (mode & CRYPTO_LOCK) {
        pthread_mutex_lock(&s_OpenSslMutexes[n]);
    } else {
        pthread_mutex_unlock(&s_OpenSslMutexes[n]);
    }
}

unsigned long MoonlightInstance::OSSLThreadId(void) {
    return (unsigned long)pthread_self();
}

void MoonlightInstance::NvHTTPInit(int32_t callbackId, pp::VarArray args) {
    // The CA bundle is served from the app package
    mount("static/curl", "/curl", "httpfs", 0, "");

    // This will initialize OpenSSL
    curl_global_init(CURL_GLOBAL_DEFAULT);

    LoadCert(args.Get(0).AsString().c_str(), args.Get(1).AsString().c_str());
    g_UniqueId = strdup(args.Get(2).AsString().c_str());

    s_OpenSslMutexes = new pthread_mutex_t[CRYPTO_num_locks()];
    for (int i = 0; i < CRYPTO_num_locks(); i++) {
        pthread_mutex_init(&s_OpenSslMutexes[i], NULL);
    }
    CRYPTO_set_id_callback(OSSLThreadId);
    CRYPTO_set_locking_callback(OSSLThreadLock);

    const bool ok = g_Cert != NULL && g_PrivateKey != NULL;
    PostResult(callbackId, ok, ok ? pp::Var() : pp::Var("The saved client certificate is unreadable"));
}

void MoonlightInstance::NvHTTPRequest(int32_t result, int32_t callbackId, pp::VarArray args) {
    std::string url = args.Get(0).AsString();
    const std::string ppkstr = args.Get(1).is_string() ? args.Get(1).AsString() : "";
    const bool binaryResponse = args.Get(2).is_bool() && args.Get(2).AsBool();

    // For launch/resume requests, append the additional query parameters
    if (url.find("/launch?") != std::string::npos || url.find("/resume?") != std::string::npos) {
        url += LiGetLaunchUrlQueryParameters();
    }

    PHTTP_DATA data = http_create_data();
    if (data == NULL) {
        PostResult(callbackId, false, pp::Var(GS_OUT_OF_MEMORY));
        return;
    }

    const int err = http_request(url.c_str(), ppkstr.empty() ? NULL : ppkstr.c_str(), data);
    if (err) {
        PostResult(callbackId, false, pp::Var(err));
    } else if (binaryResponse) {
        pp::VarArrayBuffer buffer(data->size);
        memcpy(buffer.Map(), data->memory, data->size);
        buffer.Unmap();
        PostResult(callbackId, true, buffer);
    } else {
        PostResult(callbackId, true, pp::Var(data->memory));
    }

    http_free_data(data);
}
