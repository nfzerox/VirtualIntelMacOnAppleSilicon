#pragma once
#include <stdio.h>
extern unsigned VIMOfflineKernelRequests;
static kern_return_t VIMOfflineKextRequest(host_priv_t host,uint32_t flags,vm_offset_t data,mach_msg_type_number_t length,
    vm_offset_t *response,mach_msg_type_number_t *responseLength,vm_offset_t *log,mach_msg_type_number_t *logLength,kern_return_t *result) {
    (void)host;(void)flags;(void)data;(void)length;
    VIMOfflineKernelRequests++;fprintf(stderr,"offline prelink attempted an unexpected host kernel request\n");
    *response=0;*responseLength=0;*log=0;*logLength=0;*result=KERN_NOT_SUPPORTED;return KERN_NOT_SUPPORTED;
}
#define kext_request VIMOfflineKextRequest
