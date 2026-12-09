/* Virtual Intel Mac — macOS TLSFix LibreSSL engine & trust bridge.
 * Adapted from ObscureMosquito/TLSFix (https://github.com/ObscureMosquito/TLSFix).
 */
#include "tlsfix_macos.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXSH 512
static VIMShadow *gTab[MAXSH];
static unsigned gClock = 0;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;

static SSL_CTX *gCtx = NULL;
static BIO_METHOD *gBioMeth = NULL;
static int gSslExIdx = -1;
static int gState = 0;
static pthread_once_t gOnce = PTHREAD_ONCE_INIT;

static pthread_mutex_t gAnchorLock = PTHREAD_MUTEX_INITIALIZER;
static X509_STORE *gBundleStore = NULL;
static time_t gBundleMtime = -1;

static void *gSecuritS = NULL;
static pthread_once_t gSecOnce = PTHREAD_ONCE_INIT;

static void init_securits(void) {
    gSecuritS = dlopen(VIM_SECURITS_PATH, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (!gSecuritS)
        gSecuritS = dlopen(VIM_SECURITS_PATH, RTLD_LAZY | RTLD_LOCAL);
}

void *tlsfix_orig_sym(const char *name) {
    pthread_once(&gSecOnce, init_securits);
    if (gSecuritS) {
        void *p = dlsym(gSecuritS, name);
        if (p) return p;
    }
    return dlsym(RTLD_NEXT, name);
}

OSStatus tlsfix_call_orig_trust_eval(SecTrustRef t, SecTrustResultType *res) {
    typedef OSStatus (*Fn)(SecTrustRef, SecTrustResultType *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SecTrustEvaluate");
    if (!orig) return errSecUnimplemented;
    return orig(t, res);
}

int tlsfix_is_enabled(void) {
    static int denied = -1;
    if (denied < 0) {
        const char *env = getenv("VIM_TLSFIX_DISABLE");
        if (env && strcmp(env, "1") == 0) { denied = 1; return 0; }
        const char *pn = getprogname();
        static const char *const kDeny[] = {
            "launchd", "securityd", "trustd", "ocspd", "secd", "authd",
            "kextd", "loginwindow", "WindowServer", "codesign",
            "com.apple.CodeSigningHelper", "kernel_task", NULL
        };
        int d = 0;
        if (pn) {
            for (int i = 0; kDeny[i]; i++) {
                if (strcmp(pn, kDeny[i]) == 0) { d = 1; break; }
            }
        }
        denied = d;
    }
    if (denied) return 0;

    static time_t lastCheck = 0;
    static int cachedEnabled = 0;
    time_t now = time(NULL);
    if (now != lastCheck) {
        cachedEnabled = (access(VIM_TLSFIX_FLAG_PATH, F_OK) == 0) ? 1 : 0;
        lastCheck = now;
    }
    return cachedEnabled;
}

static void sh_free_mem(VIMShadow *s) {
    if (!s) return;
    if (s->ssl) SSL_free(s->ssl);
    if (s->fallbackTrust) CFRelease(s->fallbackTrust);
    free(s->wbuf);
    free(s);
}

void tlsfix_sh_release(VIMShadow *s) {
    if (!s) return;
    int dead = 0;
    pthread_mutex_lock(&gLock);
    if (--s->refcount == 0) dead = 1;
    pthread_mutex_unlock(&gLock);
    if (dead) sh_free_mem(s);
}

VIMShadow *tlsfix_sh_get(SSLContextRef c) {
    if (!c || gState != 1) return NULL;
    VIMShadow *r = NULL;
    pthread_mutex_lock(&gLock);
    for (int i = 0; i < MAXSH; i++) {
        if (gTab[i] && gTab[i]->ctx == c) {
            r = gTab[i];
            r->lastUse = ++gClock;
            r->refcount++;
            break;
        }
    }
    pthread_mutex_unlock(&gLock);
    return r;
}

static int victim_slot(void) {
    int lru = -1;
    for (int i = 0; i < MAXSH; i++) {
        if (gTab[i]->passThrough && (lru < 0 || gTab[i]->lastUse < gTab[lru]->lastUse))
            lru = i;
    }
    if (lru < 0) {
        lru = 0;
        for (int i = 1; i < MAXSH; i++) {
            if (gTab[i]->lastUse < gTab[lru]->lastUse) lru = i;
        }
    }
    return lru;
}

VIMShadow *tlsfix_sh_create(SSLContextRef c) {
    if (!c) return NULL;
    VIMShadow *evicted = NULL;
    int freeEvicted = 0;
    pthread_mutex_lock(&gLock);
    VIMShadow *s = NULL;
    for (int i = 0; i < MAXSH; i++) {
        if (gTab[i] && gTab[i]->ctx == c) {
            s = gTab[i];
            s->lastUse = ++gClock;
            s->refcount++;
            break;
        }
    }
    if (!s) {
        s = (VIMShadow *)calloc(1, sizeof(VIMShadow));
        if (s) {
            s->ctx = c;
            s->lastUse = ++gClock;
            s->refcount = 2;
            int slot = -1;
            for (int i = 0; i < MAXSH; i++) {
                if (!gTab[i]) { slot = i; break; }
            }
            if (slot < 0) {
                slot = victim_slot();
                evicted = gTab[slot];
                if (--evicted->refcount == 0) freeEvicted = 1;
            }
            gTab[slot] = s;
        }
    }
    pthread_mutex_unlock(&gLock);
    if (freeEvicted) sh_free_mem(evicted);
    return s;
}

void tlsfix_sh_free(SSLContextRef c) {
    if (!c || gState != 1) return;
    VIMShadow *s = NULL;
    int dead = 0;
    pthread_mutex_lock(&gLock);
    for (int i = 0; i < MAXSH; i++) {
        if (gTab[i] && gTab[i]->ctx == c) {
            s = gTab[i];
            gTab[i] = NULL;
            if (--s->refcount == 0) dead = 1;
            break;
        }
    }
    pthread_mutex_unlock(&gLock);
    if (dead) sh_free_mem(s);
}

#define MAX_VERIFIED_CERTS 64
static unsigned char gVerifiedCerts[MAX_VERIFIED_CERTS][32];
static unsigned gVerifiedCertCount = 0;
static unsigned gVerifiedCertNext = 0;

#define MAX_PINNED_TRUSTS 64
static SecTrustRef gPinnedTrusts[MAX_PINNED_TRUSTS];
static unsigned gPinnedTrustNext = 0;

static void record_verified_leaf(X509 *leaf) {
    if (!leaf) return;
    unsigned char *der = NULL;
    int dl = i2d_X509(leaf, &der);
    if (dl <= 0 || !der) { if (der) free(der); return; }
    unsigned char digest[32];
    SHA256(der, (size_t)dl, digest);
    free(der);
    pthread_mutex_lock(&gLock);
    for (unsigned i = 0; i < gVerifiedCertCount; i++) {
        if (memcmp(gVerifiedCerts[i], digest, 32) == 0) {
            pthread_mutex_unlock(&gLock);
            return;
        }
    }
    memcpy(gVerifiedCerts[gVerifiedCertNext], digest, 32);
    gVerifiedCertNext = (gVerifiedCertNext + 1) % MAX_VERIFIED_CERTS;
    if (gVerifiedCertCount < MAX_VERIFIED_CERTS) gVerifiedCertCount++;
    pthread_mutex_unlock(&gLock);
}

void tlsfix_sh_mark_pinned(SecTrustRef t) {
    if (!t) return;
    pthread_mutex_lock(&gLock);
    for (unsigned i = 0; i < MAX_PINNED_TRUSTS; i++) {
        if (gPinnedTrusts[i] == t) { pthread_mutex_unlock(&gLock); return; }
    }
    gPinnedTrusts[gPinnedTrustNext] = t;
    gPinnedTrustNext = (gPinnedTrustNext + 1) % MAX_PINNED_TRUSTS;
    pthread_mutex_unlock(&gLock);
}

static int trust_is_pinned_locked(SecTrustRef t) {
    for (unsigned i = 0; i < MAX_PINNED_TRUSTS; i++) {
        if (gPinnedTrusts[i] == t) return 1;
    }
    return 0;
}

typedef struct { size_t Length; uint8_t *Data; } VIMCssmData;

// The leaf certificate's DER bytes, from the trust's certificates or, before
// an evaluation, its result chain. NULL when neither is available.
static CFDataRef copy_leaf_der(SecTrustRef t) {
    typedef SecCertificateRef (*GetAtIdxFn)(SecTrustRef, CFIndex);
    typedef CFIndex (*GetCountFn)(SecTrustRef);
    typedef CFDataRef (*CopyDataFn)(SecCertificateRef);
    typedef OSStatus (*GetDataFn)(SecCertificateRef, VIMCssmData *);
    typedef OSStatus (*GetResultFn)(SecTrustRef, SecTrustResultType *, CFArrayRef *, void **);
    static GetCountFn getCount = NULL;
    static GetAtIdxFn getAtIdx = NULL;
    static CopyDataFn copyData = NULL;
    static GetDataFn getData = NULL;
    static GetResultFn getResult = NULL;
    static int looked = 0;
    if (!looked) {
        getCount = (GetCountFn)tlsfix_orig_sym("SecTrustGetCertificateCount");
        getAtIdx = (GetAtIdxFn)tlsfix_orig_sym("SecTrustGetCertificateAtIndex");
        copyData = (CopyDataFn)tlsfix_orig_sym("SecCertificateCopyData");
        getData = (GetDataFn)tlsfix_orig_sym("SecCertificateGetData");
        getResult = (GetResultFn)tlsfix_orig_sym("SecTrustGetResult");
        looked = 1;
    }
    SecCertificateRef leaf = NULL;
    CFArrayRef chainFromRes = NULL;
    if (getCount && getAtIdx && getCount(t) > 0) {
        leaf = getAtIdx(t, 0);
    } else if (getResult) {
        SecTrustResultType dummyRes = 0;
        void *dummyEv = NULL;
        if (getResult(t, &dummyRes, &chainFromRes, &dummyEv) == errSecSuccess &&
            chainFromRes && CFArrayGetCount(chainFromRes) > 0) {
            leaf = (SecCertificateRef)CFArrayGetValueAtIndex(chainFromRes, 0);
        }
    }
    CFDataRef der = NULL;
    if (leaf && copyData) {
        der = copyData(leaf);
    } else if (leaf && getData) {
        VIMCssmData cd = {0, NULL};
        if (getData(leaf, &cd) == errSecSuccess && cd.Data && cd.Length > 0)
            der = CFDataCreate(NULL, cd.Data, (CFIndex)cd.Length);
    }
    if (chainFromRes) CFRelease(chainFromRes);
    if (der && CFDataGetLength(der) <= 0) { CFRelease(der); der = NULL; }
    return der;
}

static int trust_leaf_matches_verified(SecTrustRef t) {
    CFDataRef der = copy_leaf_der(t);
    if (!der) return 0;
    unsigned char digest[32];
    SHA256(CFDataGetBytePtr(der), (size_t)CFDataGetLength(der), digest);
    CFRelease(der);
    int found = 0;
    pthread_mutex_lock(&gLock);
    for (unsigned i = 0; i < gVerifiedCertCount; i++) {
        if (memcmp(gVerifiedCerts[i], digest, 32) == 0) { found = 1; break; }
    }
    pthread_mutex_unlock(&gLock);
    return found;
}

CFDictionaryRef tlsfix_sh_copy_extended_result(SecTrustRef t) {
    // Only for a trust whose chain LibreSSL verified: SecTrustEvaluate answered
    // it without the legacy evaluator, so the framework has no extended result.
    // Its one field callers read, the leaf subject's organization, comes from
    // that verified leaf. EV status is not claimed.
    if (!tlsfix_sh_trust_verified(t)) return NULL;
    CFStringRef *orgKey = (CFStringRef *)tlsfix_orig_sym("kSecTrustOrganizationName");
    if (!orgKey || !*orgKey) return NULL;
    CFDataRef der = copy_leaf_der(t);
    if (!der) return NULL;
    const unsigned char *p = CFDataGetBytePtr(der);
    X509 *leaf = d2i_X509(NULL, &p, CFDataGetLength(der));
    CFRelease(der);
    if (!leaf) return NULL;
    char org[256];
    int n = X509_NAME_get_text_by_NID(X509_get_subject_name(leaf), NID_organizationName, org, sizeof(org));
    X509_free(leaf);
    if (n <= 0) return NULL;
    CFStringRef value = CFStringCreateWithCString(NULL, org, kCFStringEncodingUTF8);
    if (!value) return NULL;
    const void *keys[] = { *orgKey };
    const void *vals[] = { value };
    CFDictionaryRef d = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);
    CFRelease(value);
    return d;
}

int tlsfix_sh_trust_verified(SecTrustRef t) {
    if (!t || gState != 1) return 0;
    int found = 0, pinned = 0;
    pthread_mutex_lock(&gLock);
    pinned = trust_is_pinned_locked(t);
    for (int i = 0; i < MAXSH && !found; i++) {
        if (gTab[i] && gTab[i]->fallbackTrust == t) found = 1;
    }
    pthread_mutex_unlock(&gLock);
    if (found) return 1;
    if (pinned) return 0;
    return trust_leaf_matches_verified(t);
}

void tlsfix_sh_forget_trust(SecTrustRef t) {
    if (!t || gState != 1) return;
    SecTrustRef dropped = NULL;
    pthread_mutex_lock(&gLock);
    for (int i = 0; i < MAXSH; i++) {
        if (gTab[i] && gTab[i]->fallbackTrust == t) {
            dropped = gTab[i]->fallbackTrust;
            gTab[i]->fallbackTrust = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&gLock);
    if (dropped) CFRelease(dropped);
}

static X509_STORE *copy_bundle_store(void) {
    struct stat st;
    time_t mt = (stat(VIM_TLSFIX_CA_PATH, &st) == 0) ? st.st_mtime : 0;
    pthread_mutex_lock(&gAnchorLock);
    if (mt != gBundleMtime) {
        X509_STORE *store = NULL;
        if (mt > 0) {
            store = X509_STORE_new();
            if (store && X509_STORE_load_locations(store, VIM_TLSFIX_CA_PATH, NULL) != 1) {
                X509_STORE_free(store);
                store = NULL;
            }
        }
        if (gBundleStore) X509_STORE_free(gBundleStore);
        gBundleStore = store;
        gBundleMtime = mt;
    }
    X509_STORE *res = gBundleStore;
    if (res) X509_STORE_up_ref(res);
    pthread_mutex_unlock(&gAnchorLock);
    return res;
}

static int verify_with_bundle(STACK_OF(X509) *chain, const char *host) {
    if (!chain || sk_X509_num(chain) < 1) return 0;
    X509_STORE *anchors = copy_bundle_store();
    if (!anchors) return 0;
    X509_STORE_CTX *ctx = X509_STORE_CTX_new();
    int ok = 0;
    if (ctx && X509_STORE_CTX_init(ctx, anchors, sk_X509_value(chain, 0), chain)) {
        X509_STORE_CTX_set_purpose(ctx, X509_PURPOSE_SSL_SERVER);
        X509_VERIFY_PARAM *param = X509_STORE_CTX_get0_param(ctx);
        unsigned char ip[16];
        if (host && host[0]) {
            int literal = (inet_pton(AF_INET, host, ip) == 1 || inet_pton(AF_INET6, host, ip) == 1);
            if (literal) X509_VERIFY_PARAM_set1_ip_asc(param, host);
            else X509_VERIFY_PARAM_set1_host(param, host, 0);
        }
        ok = (X509_verify_cert(ctx) == 1);
    }
    if (ctx) X509_STORE_CTX_free(ctx);
    X509_STORE_free(anchors);
    return ok;
}

static int bio_bwrite(BIO *b, const char *buf, int len) {
    VIMShadow *s = (VIMShadow *)BIO_get_data(b);
    size_t n = (size_t)len;
    OSStatus os = s->wf(s->conn, buf, &n);
    BIO_clear_retry_flags(b);
    if (n > 0) return (int)n;
    if (os == errSSLWouldBlock || os == noErr) { BIO_set_retry_write(b); return -1; }
    return -1;
}

static int bio_bread(BIO *b, char *buf, int len) {
    VIMShadow *s = (VIMShadow *)BIO_get_data(b);
    size_t n = (size_t)len;
    OSStatus os = s->rf(s->conn, buf, &n);
    BIO_clear_retry_flags(b);
    s->rdStatus = n > 0 ? noErr : os;
    if (n > 0) return (int)n;
    if (os == errSSLWouldBlock || os == noErr) { BIO_set_retry_read(b); return -1; }
    if (os == errSSLClosedGraceful) return 0;
    return -1;
}

static long bio_ctrl(BIO *b, int cmd, long num, void *ptr) {
    (void)b; (void)num; (void)ptr;
    return (cmd == BIO_CTRL_FLUSH) ? 1 : 0;
}
static int bio_create(BIO *b) { BIO_set_init(b, 1); return 1; }
static int bio_destroy(BIO *b) { (void)b; return 1; }

static int openssl_version(SSLProtocol p) {
    switch ((int)p) {
        case kTLSProtocol11: return TLS1_1_VERSION;
        case kTLSProtocol12: return TLS1_2_VERSION;
        case 10:             return TLS1_3_VERSION;
    }
    return 0;
}

static void apply_protocol_min(VIMShadow *s) {
    typedef OSStatus (*GetMinFn)(SSLContextRef, SSLProtocol *);
    static GetMinFn getMin = NULL;
    static int looked = 0;
    if (!looked) { getMin = (GetMinFn)tlsfix_orig_sym("SSLGetProtocolVersionMin"); looked = 1; }
    SSLProtocol p = 0;
    int v = (getMin && getMin(s->ctx, &p) == noErr) ? openssl_version(p) : 0;
    if (v) SSL_set_min_proto_version(s->ssl, v);
}

int tlsfix_ossl_init(VIMShadow *s) {
    free(s->wbuf); s->wbuf = NULL; s->wlen = s->woff = 0;
    s->bundleVerified = 0;
    s->ssl = SSL_new(gCtx);
    if (!s->ssl) return -1;
    SSL_set_ex_data(s->ssl, gSslExIdx, s);
    BIO *bio = BIO_new(gBioMeth);
    if (!bio) { SSL_free(s->ssl); s->ssl = NULL; return -1; }
    BIO_set_data(bio, s);
    BIO_set_init(bio, 1);
    SSL_set_bio(s->ssl, bio, bio);
    SSL_set_mode(s->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (s->host[0]) {
        SSL_set_tlsext_host_name(s->ssl, s->host);
        SSL_set1_host(s->ssl, s->host);
    }
    SSL_set_connect_state(s->ssl);
    apply_protocol_min(s);
    s->inited = 1;
    return 0;
}

static SecCertificateRef create_sec_cert(const unsigned char *der, int dl) {
    if (!der || dl <= 0) return NULL;
    typedef SecCertificateRef (*WithDataFn)(CFAllocatorRef, CFDataRef);
    typedef OSStatus (*FromDataFn)(const VIMCssmData *, uint32_t, uint32_t, SecCertificateRef *);
    static WithDataFn withData = NULL;
    static FromDataFn fromData = NULL;
    static int looked = 0;
    if (!looked) {
        withData = (WithDataFn)tlsfix_orig_sym("SecCertificateCreateWithData");
        fromData = (FromDataFn)tlsfix_orig_sym("SecCertificateCreateFromData");
        looked = 1;
    }
    if (withData) {
        CFDataRef d = CFDataCreate(NULL, der, dl);
        SecCertificateRef sc = d ? withData(NULL, d) : NULL;
        if (d) CFRelease(d);
        return sc;
    }
    if (fromData) {
        VIMCssmData cd = { (size_t)dl, (uint8_t *)der };
        SecCertificateRef sc = NULL;
        // CSSM_CERT_X_509v3 = 3, CSSM_CERT_ENCODING_DER = 3
        if (fromData(&cd, 3, 3, &sc) == errSecSuccess) return sc;
    }
    return NULL;
}

static SecPolicyRef create_ssl_policy(CFStringRef host) {
    typedef SecPolicyRef (*CreateSSLFn)(Boolean, CFStringRef);
    typedef OSStatus (*SearchCreateFn)(uint32_t, const VIMCssmData *, const void *, CFTypeRef *);
    typedef OSStatus (*SearchNextFn)(CFTypeRef, SecPolicyRef *);
    static CreateSSLFn createSSL = NULL;
    static SearchCreateFn searchCreate = NULL;
    static SearchNextFn searchNext = NULL;
    static int looked = 0;
    if (!looked) {
        createSSL = (CreateSSLFn)tlsfix_orig_sym("SecPolicyCreateSSL");
        searchCreate = (SearchCreateFn)tlsfix_orig_sym("SecPolicySearchCreate");
        searchNext = (SearchNextFn)tlsfix_orig_sym("SecPolicySearchCopyNext");
        looked = 1;
    }
    if (createSSL) return createSSL(true, host);
    if (searchCreate && searchNext) {
        // Apple TP SSL OID: 1.2.840.113635.100.1.3
        static uint8_t kSslOidBytes[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x01, 0x03};
        VIMCssmData oid = { sizeof(kSslOidBytes), kSslOidBytes };
        CFTypeRef search = NULL;
        SecPolicyRef pol = NULL;
        if (searchCreate(3, &oid, NULL, &search) == errSecSuccess && search) {
            if (searchNext(search, &pol) != errSecSuccess) pol = NULL;
            CFRelease(search);
        }
        return pol;
    }
    return NULL;
}

static OSStatus create_trust_with_certs(CFTypeRef certs, CFTypeRef pol, SecTrustRef *outTrust) {
    typedef OSStatus (*Fn)(CFTypeRef, CFTypeRef, SecTrustRef *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SecTrustCreateWithCertificates");
    if (!orig) return errSecUnimplemented;
    return orig(certs, pol, outTrust);
}

static CFMutableArrayRef build_cf_certs(STACK_OF(X509) *chain) {
    if (!chain || sk_X509_num(chain) < 1) return NULL;
    CFMutableArrayRef arr = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (!arr) return NULL;
    for (int i = 0; i < sk_X509_num(chain); i++) {
        unsigned char *der = NULL;
        int dl = i2d_X509(sk_X509_value(chain, i), &der);
        if (dl > 0 && der) {
            SecCertificateRef sc = create_sec_cert(der, dl);
            if (sc) { CFArrayAppendValue(arr, sc); CFRelease(sc); }
        }
        if (der) free(der);
    }
    return arr;
}

static int verify_chain(X509_STORE_CTX *sctx, void *arg) {
    (void)arg;
    SSL *ssl = (SSL *)X509_STORE_CTX_get_ex_data(sctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    VIMShadow *s = ssl ? (VIMShadow *)SSL_get_ex_data(ssl, gSslExIdx) : NULL;
    if (s && (s->breakAuth || s->noVerify || s->anyRoot)) return 1;
    STACK_OF(X509) *chain = X509_STORE_CTX_get0_untrusted(sctx);
    if (!chain || sk_X509_num(chain) < 1) return 0;

    // The bundle check runs in LibreSSL and takes milliseconds. The legacy
    // system evaluator verifies ECDSA chains with CDSA's giant-integer code,
    // which costs about half a second per chain under emulation, so it is only
    // the fallback, for roots that exist only in the guest's keychains.
    if (verify_with_bundle(chain, s ? s->host : NULL)) {
        record_verified_leaf(sk_X509_value(chain, 0));
        if (s) s->bundleVerified = 1;
        return 1;
    }

    CFMutableArrayRef arr = build_cf_certs(chain);
    int ok = 0;
    if (arr && CFArrayGetCount(arr) > 0) {
        CFStringRef host = (s && s->host[0]) ? CFStringCreateWithCString(NULL, s->host, kCFStringEncodingUTF8) : NULL;
        SecPolicyRef pol = create_ssl_policy(host);
        SecTrustRef t = NULL;
        if (pol && create_trust_with_certs(arr, pol, &t) == errSecSuccess && t) {
            SecTrustResultType rr = kSecTrustResultInvalid;
            if (tlsfix_call_orig_trust_eval(t, &rr) == errSecSuccess &&
                (rr == kSecTrustResultProceed || rr == kSecTrustResultUnspecified)) {
                ok = 1;
            }
            CFRelease(t);
        }
        if (pol) CFRelease(pol);
        if (host) CFRelease(host);
    }
    if (arr) CFRelease(arr);

    if (!ok) X509_STORE_CTX_set_error(sctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return ok;
}

CFArrayRef tlsfix_sh_cert_array(VIMShadow *s) {
    if (!s || !s->ssl) return NULL;
    STACK_OF(X509) *chain = SSL_get_peer_cert_chain(s->ssl);
    return build_cf_certs(chain);
}

int tlsfix_sh_build_trust(VIMShadow *s, SecTrustRef *trust) {
    CFArrayRef arr = tlsfix_sh_cert_array(s);
    if (!arr) return 0;
    CFStringRef hostStr = s->host[0] ? CFStringCreateWithCString(NULL, s->host, kCFStringEncodingUTF8) : NULL;
    SecPolicyRef pol = create_ssl_policy(hostStr);
    if (hostStr) CFRelease(hostStr);
    SecTrustRef t = NULL;
    OSStatus r = pol ? create_trust_with_certs(arr, pol, &t) : errSecUnimplemented;
    if (pol) CFRelease(pol);
    CFRelease(arr);
    if (r != errSecSuccess || !t) return 0;
    // Try the bundle first: with break-on-server-auth (CFNetwork) the
    // handshake skipped verification, and the legacy evaluator is the slow
    // path, especially for the ECDSA chains LibreSSL negotiates.
    STACK_OF(X509) *chain = SSL_get_peer_cert_chain(s->ssl);
    if (!s->bundleVerified && verify_with_bundle(chain, s->host)) {
        if (chain && sk_X509_num(chain) > 0) record_verified_leaf(sk_X509_value(chain, 0));
        s->bundleVerified = 1;
    }
    if (s->bundleVerified) {
        // Callers evaluate this trust again (some lazily, straight inside the
        // original framework). LibreSSL already verified the chain, and the
        // network CRL/OCSP fetches and checks dominate that evaluation, so keep it local.
        typedef OSStatus (*NetFn)(SecTrustRef, Boolean);
        static NetFn setNet = NULL;
        static int looked = 0;
        if (!looked) { setNet = (NetFn)tlsfix_orig_sym("SecTrustSetNetworkFetchAllowed"); looked = 1; }
        if (setNet) setNet(t, false);
        CFRetain(t);
        pthread_mutex_lock(&gLock);
        SecTrustRef old = s->fallbackTrust;
        s->fallbackTrust = t;
        pthread_mutex_unlock(&gLock);
        if (old) CFRelease(old);
    }
    *trust = t;
    return 1;
}

static const struct { int alert; OSStatus status; } kPeerAlert[] = {
    { SSL3_AD_UNEXPECTED_MESSAGE,       errSSLPeerUnexpectedMsg },
    { SSL3_AD_BAD_RECORD_MAC,           errSSLPeerBadRecordMac },
    { TLS1_AD_DECRYPTION_FAILED,        errSSLPeerDecryptionFail },
    { TLS1_AD_RECORD_OVERFLOW,          errSSLPeerRecordOverflow },
    { SSL3_AD_DECOMPRESSION_FAILURE,    errSSLPeerDecompressFail },
    { SSL3_AD_HANDSHAKE_FAILURE,        errSSLPeerHandshakeFail },
    { SSL3_AD_BAD_CERTIFICATE,          errSSLPeerBadCert },
    { SSL3_AD_UNSUPPORTED_CERTIFICATE,  errSSLPeerUnsupportedCert },
    { SSL3_AD_CERTIFICATE_REVOKED,      errSSLPeerCertRevoked },
    { SSL3_AD_CERTIFICATE_EXPIRED,      errSSLPeerCertExpired },
    { SSL3_AD_CERTIFICATE_UNKNOWN,      errSSLPeerCertUnknown },
    { SSL3_AD_ILLEGAL_PARAMETER,        errSSLIllegalParam },
    { TLS1_AD_UNKNOWN_CA,               errSSLPeerUnknownCA },
    { TLS1_AD_ACCESS_DENIED,            errSSLPeerAccessDenied },
    { TLS1_AD_DECODE_ERROR,             errSSLPeerDecodeError },
    { TLS1_AD_DECRYPT_ERROR,            errSSLPeerDecryptError },
    { TLS1_AD_EXPORT_RESTRICTION,       errSSLPeerExportRestriction },
    { TLS1_AD_PROTOCOL_VERSION,         errSSLPeerProtocolVersion },
    { TLS1_AD_INSUFFICIENT_SECURITY,    errSSLPeerInsufficientSecurity },
    { TLS1_AD_INTERNAL_ERROR,           errSSLPeerInternalError },
    { TLS1_AD_USER_CANCELLED,           errSSLPeerUserCancelled },
    { TLS1_AD_NO_RENEGOTIATION,         errSSLPeerNoRenegotiation },
};

static OSStatus peer_alert(VIMShadow *s, int alert, SSLSessionState *state) {
    *state = kSSLHandshake;
    if (alert == SSL3_AD_CLOSE_NOTIFY) { *state = kSSLClosed; return errSSLClosedGraceful; }
    if (alert == SSL3_AD_NO_CERTIFICATE) { *state = kSSLAborted; return errSSLClosedAbort; }
    if (alert == TLS1_AD_PROTOCOL_VERSION && SSL_get_min_proto_version(s->ssl) > TLS1_VERSION) {
        *state = kSSLAborted;
        return errSSLNegotiation;
    }
    for (size_t i = 0; i < sizeof(kPeerAlert) / sizeof(kPeerAlert[0]); i++)
        if (kPeerAlert[i].alert == alert) return kPeerAlert[i].status;
    return errSSLFatalAlert;
}

static OSStatus classify(VIMShadow *s, int handshake) {
    unsigned long err = ERR_peek_last_error();
    int reason = (ERR_GET_LIB(err) == ERR_LIB_SSL) ? ERR_GET_REASON(err) : 0;
    OSStatus rv = errSSLClosedAbort;
    if (SSL_get_verify_result(s->ssl) != X509_V_OK || reason == SSL_R_CERTIFICATE_VERIFY_FAILED)
        rv = errSSLXCertChainInvalid;
    else if (reason >= SSL_AD_REASON_OFFSET && reason < SSL_AD_REASON_OFFSET + 256) {
        SSLSessionState st;
        rv = peer_alert(s, reason - SSL_AD_REASON_OFFSET, &st);
        if (handshake) s->failState = st;
    } else if (reason == SSL_R_UNSUPPORTED_PROTOCOL || reason == SSL_R_NO_PROTOCOLS_AVAILABLE)
        rv = errSSLNegotiation;
    else if (handshake && reason)
        rv = errSSLProtocol;
    ERR_clear_error();
    return rv;
}

void tlsfix_sh_abort(VIMShadow *s) {
    s->aborted = 1;
    s->failState = kSSLAborted;
}

OSStatus tlsfix_sh_fail_handshake(VIMShadow *s, int sslError) {
    s->state = SH_FAILED;
    tlsfix_sh_abort(s);
    if (sslError == SSL_ERROR_ZERO_RETURN) {
        s->failState = kSSLClosed;
        ERR_clear_error();
        return errSSLClosedGraceful;
    }
    return classify(s, 1);
}

OSStatus tlsfix_sh_fail_read(VIMShadow *s, int sslError) {
    tlsfix_sh_abort(s);
    if (sslError == SSL_ERROR_SYSCALL && s->rdStatus == errSSLClosedGraceful) {
        ERR_clear_error();
        return errSSLClosedGraceful;
    }
    return classify(s, 0);
}

static void do_ready(void) {
    OPENSSL_init_ssl(0, NULL);
    gCtx = SSL_CTX_new(TLS_client_method());
    if (gCtx) {
        SSL_CTX_set_security_level(gCtx, 0);
        SSL_CTX_set_min_proto_version(gCtx, TLS1_VERSION);
        SSL_CTX_set_max_proto_version(gCtx, TLS1_3_VERSION);
        SSL_CTX_set_verify(gCtx, SSL_VERIFY_PEER, NULL);
        gSslExIdx = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
        SSL_CTX_set_cert_verify_callback(gCtx, verify_chain, NULL);
    }
    gBioMeth = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "vim-cfnetwork");
    if (gBioMeth) {
        BIO_meth_set_write(gBioMeth, bio_bwrite);
        BIO_meth_set_read(gBioMeth, bio_bread);
        BIO_meth_set_ctrl(gBioMeth, bio_ctrl);
        BIO_meth_set_create(gBioMeth, bio_create);
        BIO_meth_set_destroy(gBioMeth, bio_destroy);
    }
    gState = (gCtx && gBioMeth) ? 1 : -1;
}

int tlsfix_ensure_ready(void) {
    if (!tlsfix_is_enabled()) return 0;
    pthread_once(&gOnce, do_ready);
    return gState;
}
