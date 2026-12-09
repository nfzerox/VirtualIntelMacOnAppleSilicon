/* Virtual Intel Mac — macOS TLSFix (adapted from ObscureMosquito/TLSFix)
 * Modern TLS 1.0–1.3 (LibreSSL 4.2.3) for legacy macOS 10.4–10.14 via
 * ABI-compatible Security.framework re-exporting shim (zero DYLD_INSERT_LIBRARIES).
 */
#ifndef VIM_TLSFIX_MACOS_H
#define VIM_TLSFIX_MACOS_H

#include <Security/SecureTransport.h>
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stddef.h>
#include <stdint.h>

#ifdef VIM_TLSFIX_NO_BLOCKS
// Mac OS X 10.4 / 10.5 SDKs predate errSecSuccess/errSecUnimplemented,
// kTLSProtocol11/12, and the 10.6+ SSLCreateContext / SSLSessionOption enums.
#ifndef errSecSuccess
#define errSecSuccess 0
#endif
#ifndef errSecUnimplemented
#define errSecUnimplemented -4
#endif
#ifndef kTLSProtocol11
#define kTLSProtocol11 ((SSLProtocol)7)
#endif
#ifndef kTLSProtocol12
#define kTLSProtocol12 ((SSLProtocol)8)
#endif
typedef enum {
    kSSLServerSide = 0,
    kSSLClientSide = 1
} SSLProtocolSide;
typedef enum {
    kSSLStreamType = 0,
    kSSLDatagramType = 1
} SSLConnectionType;
typedef enum {
    kSSLSessionOptionBreakOnServerAuth = 0
} SSLSessionOption;
#if !defined(MAC_OS_X_VERSION_10_5) || MAC_OS_X_VERSION_MAX_ALLOWED < MAC_OS_X_VERSION_10_5
typedef struct __CFError *CFErrorRef;
#endif
#endif

#ifndef errSSLWouldBlock
#define errSSLWouldBlock -9803
#endif
#ifndef errSSLClosedGraceful
#define errSSLClosedGraceful -9805
#endif
#ifndef errSSLClosedAbort
#define errSSLClosedAbort -9806
#endif
#ifndef errSSLPeerAuthCompleted
#define errSSLPeerAuthCompleted -9841
#endif
#ifndef errSSLClientCertRequested
#define errSSLClientCertRequested -9842
#endif
#ifndef errSSLClosedNoNotify
#define errSSLClosedNoNotify -9816
#endif

// Placed inside Security.framework/Versions/A/Resources so strictly sandboxed
// processes (com.apple.WebKit.Networking, nsurlsessiond) can always read them.
#define VIM_TLSFIX_FLAG_PATH "/System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled"
#define VIM_TLSFIX_CA_PATH   "/System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixCA.pem"
#define VIM_SECURITS_PATH    "/System/Library/Frameworks/Security.framework/Versions/A/SecuritS"

enum { SH_FAILED = -1, SH_IDLE = 0, SH_HANDSHAKE = 1, SH_CONNECTED = 2, SH_PAUSED = 3 };

typedef struct {
    SSLContextRef    ctx;
    SSLReadFunc      rf;
    SSLWriteFunc     wf;
    SSLConnectionRef conn;
    char             host[256];
    SSL             *ssl;
    int              inited;
    int              state;
    int              refcount;
    unsigned         lastUse;
    int              breakAuth;
    int              approved;
    int              noVerify;
    int              anyRoot;
    int              passThrough;
    int              clientBypass;
    int              aborted;
    int              closed;
    SSLSessionState  failState;
    OSStatus         rdStatus;
    unsigned char   *wbuf;
    size_t           wlen, woff;
    SecTrustRef      fallbackTrust;
    int              bundleVerified;
} VIMShadow;

int       tlsfix_is_enabled(void);
void     *tlsfix_orig_sym(const char *name);
int       tlsfix_ensure_ready(void);
VIMShadow *tlsfix_sh_get(SSLContextRef c);
VIMShadow *tlsfix_sh_create(SSLContextRef c);
void      tlsfix_sh_release(VIMShadow *s);
void      tlsfix_sh_free(SSLContextRef c);
int       tlsfix_ossl_init(VIMShadow *s);
int       tlsfix_sh_build_trust(VIMShadow *s, SecTrustRef *trust);
CFArrayRef tlsfix_sh_cert_array(VIMShadow *s);
int       tlsfix_sh_trust_verified(SecTrustRef t);
CFDictionaryRef tlsfix_sh_copy_extended_result(SecTrustRef t);
void      tlsfix_sh_forget_trust(SecTrustRef t);
void      tlsfix_sh_mark_pinned(SecTrustRef t);
void      tlsfix_sh_abort(VIMShadow *s);
OSStatus  tlsfix_sh_fail_handshake(VIMShadow *s, int sslError);
OSStatus  tlsfix_sh_fail_read(VIMShadow *s, int sslError);
OSStatus  tlsfix_call_orig_trust_eval(SecTrustRef t, SecTrustResultType *res);

#endif
