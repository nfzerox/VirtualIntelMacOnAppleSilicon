/* Virtual Intel Mac — macOS Security.framework ABI-compatible TLSFix shim.
 * Re-exports 100% of Apple's SecuritS via LC_REEXPORT_DYLIB and intercepts ONLY
 * Secure Transport + SecTrust evaluation when enabled by Machine Configuration.
 * Zero DYLD_INSERT_LIBRARIES; preserves SSL pinning and *apple.com compatibility.
 */
#include "tlsfix_macos.h"
#ifndef VIM_TLSFIX_NO_BLOCKS
#include <Block.h>
#include <dispatch/dispatch.h>
#endif
#include <limits.h>
#include <openssl/err.h>
#include <stdlib.h>
#include <string.h>

__attribute__((used))
static const char kVIMTLSFixMarker[] = "VIM_TLSFIX_SECURITY_SHIM_V1";

#define EXPORT __attribute__((visibility("default")))
#define WANT_IO(e) ((e) == SSL_ERROR_WANT_READ || (e) == SSL_ERROR_WANT_WRITE)

static int negotiated(VIMShadow *s) { return s && (s->state == SH_CONNECTED || s->state == SH_PAUSED); }
static int cipher_chosen(VIMShadow *s) { return s && s->ssl && SSL_get_current_cipher(s->ssl) != NULL; }
static int failed(VIMShadow *s) { return s && s->aborted && s->state != SH_CONNECTED && !s->passThrough; }

static void note_new_context(SSLContextRef c, int server, int datagram) {
    if (!c || tlsfix_ensure_ready() != 1) return;
    tlsfix_sh_free(c);
    if (server || datagram) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->passThrough = 1; tlsfix_sh_release(s); }
    }
}

EXPORT SSLContextRef SSLCreateContext(CFAllocatorRef alloc, SSLProtocolSide side, SSLConnectionType type) {
    typedef SSLContextRef (*Fn)(CFAllocatorRef, SSLProtocolSide, SSLConnectionType);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLCreateContext");
    if (!orig) return NULL;
    SSLContextRef c = orig(alloc, side, type);
    note_new_context(c, side == kSSLServerSide, type == kSSLDatagramType);
    return c;
}

EXPORT OSStatus SSLNewContext(Boolean isServer, SSLContextRef *contextPtr) {
    typedef OSStatus (*Fn)(Boolean, SSLContextRef *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLNewContext");
    if (!orig) return errSecUnimplemented;
    OSStatus r = orig(isServer, contextPtr);
    if (r == noErr && contextPtr) note_new_context(*contextPtr, isServer ? 1 : 0, 0);
    return r;
}

EXPORT OSStatus SSLDisposeContext(SSLContextRef c) {
    typedef OSStatus (*Fn)(SSLContextRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLDisposeContext");
    tlsfix_sh_free(c);
    return orig ? orig(c) : errSecUnimplemented;
}

EXPORT OSStatus SSLSetIOFuncs(SSLContextRef c, SSLReadFunc rf, SSLWriteFunc wf) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLReadFunc, SSLWriteFunc);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetIOFuncs");
    if (!orig) return errSecUnimplemented;
    OSStatus r = orig(c, rf, wf);
    if (tlsfix_ensure_ready() == 1) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->rf = rf; s->wf = wf; tlsfix_sh_release(s); }
    }
    return r;
}

EXPORT OSStatus SSLSetConnection(SSLContextRef c, SSLConnectionRef conn) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLConnectionRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetConnection");
    if (!orig) return errSecUnimplemented;
    OSStatus r = orig(c, conn);
    if (tlsfix_ensure_ready() == 1) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->conn = conn; tlsfix_sh_release(s); }
    }
    return r;
}

EXPORT OSStatus SSLSetPeerDomainName(SSLContextRef c, const char *name, size_t len) {
    typedef OSStatus (*Fn)(SSLContextRef, const char *, size_t);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetPeerDomainName");
    if (!orig) return errSecUnimplemented;
    OSStatus r = orig(c, name, len);
    if (tlsfix_ensure_ready() == 1) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) {
            if (name && len) {
                size_t n = len < 255 ? len : 255;
                memcpy(s->host, name, n);
                s->host[n] = '\0';
                if (s->inited && s->state != SH_FAILED) {
                    SSL_free(s->ssl);
                    s->ssl = NULL;
                    s->inited = 0;
                    s->state = SH_IDLE;
                    s->bundleVerified = 0;
                }
            }
            tlsfix_sh_release(s);
        }
    }
    return r;
}

EXPORT OSStatus SSLSetSessionOption(SSLContextRef c, SSLSessionOption opt, Boolean val) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLSessionOption, Boolean);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetSessionOption");
    if (!orig) return errSecUnimplemented;
    if (tlsfix_ensure_ready() == 1 && opt == kSSLSessionOptionBreakOnServerAuth) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->breakAuth = val ? 1 : 0; tlsfix_sh_release(s); }
    }
    return orig(c, opt, val);
}

EXPORT OSStatus SSLSetEnableCertVerify(SSLContextRef c, Boolean on) {
    typedef OSStatus (*Fn)(SSLContextRef, Boolean);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetEnableCertVerify");
    if (!orig) return errSecUnimplemented;
    if (tlsfix_ensure_ready() == 1) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->noVerify = !on; tlsfix_sh_release(s); }
    }
    return orig(c, on);
}

EXPORT OSStatus SSLSetAllowsAnyRoot(SSLContextRef c, Boolean on) {
    typedef OSStatus (*Fn)(SSLContextRef, Boolean);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetAllowsAnyRoot");
    if (!orig) return errSecUnimplemented;
    if (tlsfix_ensure_ready() == 1) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->anyRoot = on ? 1 : 0; tlsfix_sh_release(s); }
    }
    return orig(c, on);
}

EXPORT OSStatus SSLSetCertificate(SSLContextRef c, CFArrayRef certRefs) {
    typedef OSStatus (*Fn)(SSLContextRef, CFArrayRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLSetCertificate");
    if (!orig) return errSecUnimplemented;
    // On macOS, client identities use CSSM/Keychain keys -> let stock SecuritS handle mTLS cleanly.
    if (tlsfix_ensure_ready() == 1 && certRefs && CFArrayGetCount(certRefs) > 0) {
        VIMShadow *s = tlsfix_sh_create(c);
        if (s) { s->clientBypass = 1; tlsfix_sh_release(s); }
    }
    return orig(c, certRefs);
}

static OSStatus handshake_step(VIMShadow *s, int *useSystem) {
    if (!s->rf || !s->wf || !s->conn || s->clientBypass || s->passThrough ||
        (s->state == SH_FAILED && !s->aborted)) {
        *useSystem = 1;
        return noErr;
    }
    if (s->aborted) return errSSLClosedAbort;
    if (!s->inited) {
        if (tlsfix_ossl_init(s) != 0) {
            s->state = SH_FAILED;
            *useSystem = 1;
            return noErr;
        }
        s->state = SH_HANDSHAKE;
    }
    if (s->state == SH_PAUSED) s->approved = 1;
    ERR_clear_error();
    int ret = SSL_do_handshake(s->ssl);
    if (ret == 1) {
        if (s->breakAuth && !s->approved) {
            s->state = SH_PAUSED;
            return errSSLPeerAuthCompleted;
        }
        s->state = SH_CONNECTED;
        return noErr;
    }
    int e = SSL_get_error(s->ssl, ret);
    if (WANT_IO(e)) return errSSLWouldBlock;
    return tlsfix_sh_fail_handshake(s, e);
}

EXPORT OSStatus SSLHandshake(SSLContextRef c) {
    typedef OSStatus (*Fn)(SSLContextRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLHandshake");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    if (!s) return orig(c);
    int useSystem = 0;
    OSStatus rv = handshake_step(s, &useSystem);
    if (useSystem) rv = orig(c);
    tlsfix_sh_release(s);
    return rv;
}

static OSStatus flush_wbuf(VIMShadow *s) {
    while (s->woff < s->wlen) {
        size_t left = s->wlen - s->woff;
        if (left > (size_t)INT_MAX) left = (size_t)INT_MAX;
        ERR_clear_error();
        int n = SSL_write(s->ssl, s->wbuf + s->woff, (int)left);
        if (n > 0) { s->woff += (size_t)n; continue; }
        if (WANT_IO(SSL_get_error(s->ssl, n))) return errSSLWouldBlock;
        tlsfix_sh_abort(s);
        return errSSLClosedAbort;
    }
    if (s->wbuf) { free(s->wbuf); s->wbuf = NULL; s->wlen = s->woff = 0; }
    return noErr;
}

EXPORT OSStatus SSLRead(SSLContextRef c, void *data, size_t dataLength, size_t *processed) {
    typedef OSStatus (*Fn)(SSLContextRef, void *, size_t, size_t *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLRead");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    if (failed(s)) { if (processed) *processed = 0; tlsfix_sh_release(s); return errSSLClosedAbort; }
    if (!s || s->state != SH_CONNECTED) {
        OSStatus r = orig(c, data, dataLength, processed);
        tlsfix_sh_release(s);
        return r;
    }
    if (processed) *processed = 0;
    OSStatus fr = flush_wbuf(s);
    if (fr != noErr && fr != errSSLWouldBlock) { tlsfix_sh_release(s); return fr; }
    ERR_clear_error();
    int n = SSL_read(s->ssl, data, (int)(dataLength > (size_t)INT_MAX ? (size_t)INT_MAX : dataLength));
    OSStatus rv = noErr;
    if (n > 0) {
        if (processed) *processed = (size_t)n;
    } else {
        int e = SSL_get_error(s->ssl, n);
        if (WANT_IO(e)) rv = errSSLWouldBlock;
        else if (e == SSL_ERROR_ZERO_RETURN) { s->closed = 1; rv = errSSLClosedGraceful; }
        else rv = tlsfix_sh_fail_read(s, e);
    }
    tlsfix_sh_release(s);
    return rv;
}

static OSStatus write_data(VIMShadow *s, const void *data, size_t len, size_t *processed) {
    size_t done = 0;
    OSStatus rv = noErr;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
        ERR_clear_error();
        int n = SSL_write(s->ssl, (const char *)data + done, (int)chunk);
        if (n > 0) { done += (size_t)n; continue; }
        if (WANT_IO(SSL_get_error(s->ssl, n))) {
            s->wbuf = (unsigned char *)malloc(len - done);
            if (s->wbuf) {
                memcpy(s->wbuf, (const char *)data + done, len - done);
                s->wlen = len - done;
                s->woff = 0;
                done = len;
            }
            rv = errSSLWouldBlock;
        } else {
            tlsfix_sh_abort(s);
            rv = errSSLClosedAbort;
        }
        break;
    }
    if (processed) *processed = done;
    return rv;
}

EXPORT OSStatus SSLWrite(SSLContextRef c, const void *data, size_t dataLength, size_t *processed) {
    typedef OSStatus (*Fn)(SSLContextRef, const void *, size_t, size_t *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLWrite");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    if (failed(s)) { if (processed) *processed = 0; tlsfix_sh_release(s); return errSSLClosedAbort; }
    if (!s || s->state != SH_CONNECTED) {
        OSStatus r = orig(c, data, dataLength, processed);
        tlsfix_sh_release(s);
        return r;
    }
    if (processed) *processed = 0;
    OSStatus rv = flush_wbuf(s);
    if (rv == noErr) rv = write_data(s, data, dataLength, processed);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLClose(SSLContextRef c) {
    typedef OSStatus (*Fn)(SSLContextRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLClose");
    VIMShadow *s = tlsfix_sh_get(c);
    if (s && s->state == SH_CONNECTED && s->ssl && !s->aborted) {
        flush_wbuf(s);
        ERR_clear_error();
        if (!s->aborted) SSL_shutdown(s->ssl);
    }
    tlsfix_sh_release(s);
    OSStatus r = orig ? orig(c) : noErr;
    tlsfix_sh_free(c);
    return r;
}

EXPORT OSStatus SSLGetSessionState(SSLContextRef c, SSLSessionState *state) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLSessionState *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLGetSessionState");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    if (s && !s->passThrough && s->aborted) { if (state) *state = s->failState; }
    else if (s && !s->passThrough && s->closed) { if (state) *state = kSSLClosed; }
    else if (s && s->state > SH_IDLE) { if (state) *state = (s->state == SH_CONNECTED) ? kSSLConnected : kSSLHandshake; }
    else rv = orig(c, state);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLGetNegotiatedProtocolVersion(SSLContextRef c, SSLProtocol *protocol) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLProtocol *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLGetNegotiatedProtocolVersion");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    if (negotiated(s) || (s && s->state == SH_HANDSHAKE && cipher_chosen(s))) {
        if (protocol) {
            // Report kTLSProtocol12 on OS X 10.8+, kTLSProtocol1 on 10.4–10.7 so callers recognize enum value
            *protocol = (kCFCoreFoundationVersionNumber >= 744.0) ? kTLSProtocol12 : kTLSProtocol1;
        }
    } else {
        rv = orig(c, protocol);
    }
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLGetNegotiatedCipher(SSLContextRef c, SSLCipherSuite *cipher) {
    typedef OSStatus (*Fn)(SSLContextRef, SSLCipherSuite *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLGetNegotiatedCipher");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    // Report TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 (0xC02F) on 10.9+ so App Transport Security (ATS)
    // on 10.11-10.14 sees PFS+AEAD; report TLS_RSA_WITH_AES_128_CBC_SHA on 10.6-10.8.
    SSLCipherSuite reported = (kCFCoreFoundationVersionNumber >= 855.0)
        ? (SSLCipherSuite)0xC02F
        : TLS_RSA_WITH_AES_128_CBC_SHA;
    if (negotiated(s)) { if (cipher) *cipher = reported; }
    else if (s && s->state == SH_HANDSHAKE) { if (cipher) *cipher = cipher_chosen(s) ? reported : 0; }
    else rv = orig(c, cipher);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLGetBufferedReadSize(SSLContextRef c, size_t *bufSize) {
    typedef OSStatus (*Fn)(SSLContextRef, size_t *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLGetBufferedReadSize");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    if (s && s->state == SH_CONNECTED) { if (bufSize) *bufSize = (size_t)SSL_pending(s->ssl); }
    else rv = orig(c, bufSize);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLCopyPeerTrust(SSLContextRef c, SecTrustRef *trust) {
    typedef OSStatus (*Fn)(SSLContextRef, SecTrustRef *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLCopyPeerTrust");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    if (!negotiated(s) || !trust || !tlsfix_sh_build_trust(s, trust)) rv = orig(c, trust);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SSLCopyPeerCertificates(SSLContextRef c, CFArrayRef *certs) {
    typedef OSStatus (*Fn)(SSLContextRef, CFArrayRef *);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SSLCopyPeerCertificates");
    if (!orig) return errSecUnimplemented;
    VIMShadow *s = tlsfix_sh_get(c);
    OSStatus rv = noErr;
    CFArrayRef arr = (negotiated(s) && certs) ? tlsfix_sh_cert_array(s) : NULL;
    if (arr) *certs = arr;
    else rv = orig(c, certs);
    tlsfix_sh_release(s);
    return rv;
}

EXPORT OSStatus SecTrustEvaluate(SecTrustRef trust, SecTrustResultType *result) {
    // The legacy evaluator's CDSA ECDSA and CRL checks cost about a second per
    // connection under emulation. A trust this shim would accept after that
    // evaluation anyway (its own, or a leaf LibreSSL verified; never one with
    // caller-pinned anchors) gets the same answer without running it.
    if (result && tlsfix_is_enabled() && tlsfix_sh_trust_verified(trust)) {
        *result = kSecTrustResultUnspecified;
        return errSecSuccess;
    }
    OSStatus rv = tlsfix_call_orig_trust_eval(trust, result);
    if (rv != errSecSuccess || !result) return rv;
    int trusted = (*result == kSecTrustResultProceed || *result == kSecTrustResultUnspecified);
    if (!trusted && tlsfix_is_enabled() && tlsfix_sh_trust_verified(trust)) {
        *result = kSecTrustResultUnspecified;
    }
    return rv;
}

#ifndef VIM_TLSFIX_NO_BLOCKS
EXPORT OSStatus SecTrustEvaluateAsync(SecTrustRef trust, dispatch_queue_t queue, SecTrustCallback result) {
    typedef OSStatus (*Fn)(SecTrustRef, dispatch_queue_t, SecTrustCallback);
    static Fn orig = NULL;
    static int looked = 0;
    if (!looked) { orig = (Fn)tlsfix_orig_sym("SecTrustEvaluateAsync"); looked = 1; }
    if (!orig) {
        if (!queue || !result) return errSecParam;
        SecTrustCallback cb = Block_copy(result);
        SecTrustRef held = trust ? (SecTrustRef)CFRetain(trust) : NULL;
        dispatch_async(queue, ^{
            SecTrustResultType r = kSecTrustResultInvalid;
            SecTrustEvaluate(held, &r);
            cb(held, r);
            Block_release(cb);
            if (held) CFRelease(held);
        });
        return errSecSuccess;
    }
    if (tlsfix_is_enabled() && tlsfix_sh_trust_verified(trust)) {
        SecTrustCallback cb = result ? Block_copy(result) : NULL;
        SecTrustRef held = trust ? (SecTrustRef)CFRetain(trust) : NULL;
        return orig(trust, queue, ^(SecTrustRef t, SecTrustResultType r) {
            if (r != kSecTrustResultProceed && r != kSecTrustResultUnspecified && tlsfix_sh_trust_verified(t))
                r = kSecTrustResultUnspecified;
            if (cb) { cb(t, r); Block_release(cb); }
            if (held) CFRelease(held);
        });
    }
    return orig(trust, queue, result);
}
#endif

EXPORT bool SecTrustEvaluateWithError(SecTrustRef trust, CFErrorRef *error) {
    typedef bool (*Fn)(SecTrustRef, CFErrorRef *);
    static Fn orig = NULL;
    static int looked = 0;
    if (!looked) { orig = (Fn)tlsfix_orig_sym("SecTrustEvaluateWithError"); looked = 1; }
    if (!orig) {
        SecTrustResultType r = kSecTrustResultInvalid;
        OSStatus st = SecTrustEvaluate(trust, &r);
        bool ok = (st == errSecSuccess) && (r == kSecTrustResultProceed || r == kSecTrustResultUnspecified);
        if (error) *error = NULL;
        return ok;
    }
    bool ok = orig(trust, error);
    if (!ok && tlsfix_is_enabled() && tlsfix_sh_trust_verified(trust)) {
        if (error && *error) { CFRelease(*error); *error = NULL; }
        return true;
    }
    return ok;
}

// Software Update (10.7-10.9) checks that the extended result names "Apple Inc."
// as the leaf's organization. A trust SecTrustEvaluate answered from LibreSSL's
// verification never ran the legacy evaluator, which is what fills that result.
EXPORT OSStatus SecTrustCopyExtendedResult(SecTrustRef trust, CFDictionaryRef *result) {
    typedef OSStatus (*Fn)(SecTrustRef, CFDictionaryRef *);
    static Fn orig = NULL;
    static int looked = 0;
    if (!looked) { orig = (Fn)tlsfix_orig_sym("SecTrustCopyExtendedResult"); looked = 1; }
    OSStatus rv = orig ? orig(trust, result) : errSecUnimplemented;
    if ((rv != errSecSuccess || !result || !*result) && result && tlsfix_is_enabled()) {
        CFDictionaryRef d = tlsfix_sh_copy_extended_result(trust);
        if (d) { *result = d; rv = errSecSuccess; }
    }
    return rv;
}

EXPORT OSStatus SecTrustSetAnchorCertificates(SecTrustRef trust, CFArrayRef anchorCertificates) {
    typedef OSStatus (*Fn)(SecTrustRef, CFArrayRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SecTrustSetAnchorCertificates");
    tlsfix_sh_forget_trust(trust);
    tlsfix_sh_mark_pinned(trust);
    return orig ? orig(trust, anchorCertificates) : errSecUnimplemented;
}

EXPORT OSStatus SecTrustSetAnchorCertificatesOnly(SecTrustRef trust, Boolean anchorCertificatesOnly) {
    typedef OSStatus (*Fn)(SecTrustRef, Boolean);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SecTrustSetAnchorCertificatesOnly");
    tlsfix_sh_forget_trust(trust);
    tlsfix_sh_mark_pinned(trust);
    return orig ? orig(trust, anchorCertificatesOnly) : errSecUnimplemented;
}

static int policy_is_standard_ssl_or_revocation(CFTypeRef pol) {
    typedef CFDictionaryRef (*CopyPropsFn)(SecPolicyRef);
    typedef struct { size_t Length; uint8_t *Data; } ShimCssmData;
    typedef OSStatus (*GetOidFn)(SecPolicyRef, ShimCssmData *);
    static CopyPropsFn copyProps = NULL;
    static GetOidFn getOid = NULL;
    static int looked = 0;
    if (!looked) {
        copyProps = (CopyPropsFn)tlsfix_orig_sym("SecPolicyCopyProperties");
        getOid = (GetOidFn)tlsfix_orig_sym("SecPolicyGetOID");
        looked = 1;
    }
    if (!pol) return 0;
    if (copyProps) {
        CFDictionaryRef props = copyProps((SecPolicyRef)pol);
        if (!props) return 0;
        int ok = 0;
        CFTypeRef oid = CFDictionaryGetValue(props, CFSTR("SecPolicyOid"));
        if (oid && CFGetTypeID(oid) == CFStringGetTypeID()) {
            // kSecPolicyAppleSSL ("1.2.840.113635.100.1.3") or kSecPolicyAppleRevocation ("1.2.840.113635.100.1.21")
            if (CFStringCompare((CFStringRef)oid, CFSTR("1.2.840.113635.100.1.3"), 0) == kCFCompareEqualTo ||
                CFStringCompare((CFStringRef)oid, CFSTR("1.2.840.113635.100.1.21"), 0) == kCFCompareEqualTo) {
                ok = 1;
            }
        }
        CFRelease(props);
        return ok;
    }
    if (getOid) {
        ShimCssmData oid = {0, NULL};
        static const uint8_t kSslOid[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x01, 0x03};
        static const uint8_t kRevOid[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x01, 0x15};
        if (getOid((SecPolicyRef)pol, &oid) == errSecSuccess && oid.Data && oid.Length == 9) {
            if (memcmp(oid.Data, kSslOid, 9) == 0 || memcmp(oid.Data, kRevOid, 9) == 0) return 1;
        }
    }
    return 0;
}

static int policies_all_standard_ssl(CFTypeRef policies) {
    if (!policies) return 0;
    if (CFGetTypeID(policies) == CFArrayGetTypeID()) {
        CFArrayRef arr = (CFArrayRef)policies;
        CFIndex n = CFArrayGetCount(arr);
        if (n < 1) return 0;
        for (CFIndex i = 0; i < n; i++) {
            if (!policy_is_standard_ssl_or_revocation(CFArrayGetValueAtIndex(arr, i))) return 0;
        }
        return 1;
    }
    return policy_is_standard_ssl_or_revocation(policies);
}

EXPORT OSStatus SecTrustSetPolicies(SecTrustRef trust, CFTypeRef policies) {
    typedef OSStatus (*Fn)(SecTrustRef, CFTypeRef);
    static Fn orig = NULL;
    if (!orig) orig = (Fn)tlsfix_orig_sym("SecTrustSetPolicies");
    // Preserve LibreSSL fallback trust for standard CFNetwork SSL/Revocation policies;
    // drop it for any custom/pinning/Apple-internal policy so pinned loads stay native.
    if (!policies_all_standard_ssl(policies)) {
        tlsfix_sh_forget_trust(trust);
        tlsfix_sh_mark_pinned(trust);
    }
    return orig ? orig(trust, policies) : errSecUnimplemented;
}
