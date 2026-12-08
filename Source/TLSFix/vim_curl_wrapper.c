/* Virtual Intel Mac — TLSFix /usr/bin/curl wrapper for OS X 10.6–10.8.
 * On 10.6–10.8, stock /usr/bin/curl links OpenSSL 0.9.8 instead of Security.framework.
 * When TLSFix is enabled in Machine Configuration, exec the bundled static LibreSSL 4.2.3
 * curl (/usr/bin/curl.vim-libressl); when disabled, exec /usr/bin/curl.vim-stock verbatim.
 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__attribute__((used))
static const char kVIMCurlWrapperMarker[] = "VIM_TLSFIX_CURL_WRAPPER_V1";

int main(int argc, char **argv) {
    (void)argc;
    const char *dis = getenv("VIM_TLSFIX_DISABLE");
    int enabled = !(dis && strcmp(dis, "1") == 0) &&
                  access("/System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled", F_OK) == 0;
    const char *target = enabled ? "/usr/bin/curl.vim-libressl" : "/usr/bin/curl.vim-stock";
    if (access(target, X_OK) != 0) {
        target = "/usr/bin/curl.vim-stock";
    }
    execv(target, argv);
    return 127;
}
