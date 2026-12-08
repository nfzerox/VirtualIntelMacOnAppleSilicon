#pragma once
#include <stddef.h>
/* Apple's raw LZVN interface from lzfse_internal.h; keep implementation-only
 * FSE inline code out of the Objective-C command-line front end. */
size_t lzvn_encode_scratch_size(void);
size_t lzvn_encode_buffer(void *restrict destination,size_t capacity,
    const void *restrict source,size_t length,void *restrict scratch);
