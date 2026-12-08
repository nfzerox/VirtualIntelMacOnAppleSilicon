/* Finite native-host admission/page-geometry check, not prelink boot qualification. */
#include <mach/mach.h>
#include <stdio.h>
#include "kxld.h"
#include "kxld_util.h"

static kxld_addr_t NoAllocation(size_t size,KXLDAllocateFlags *flags,void *context) {
    (void)size;(void)flags;(void)context;return 0;
}
static void Log(KXLDLogSubsystem subsystem,KXLDLogLevel level,const char *format,va_list arguments,void *context) {
    (void)subsystem;(void)level;(void)context;vfprintf(stderr,format,arguments);
}
int main(void) {
    if(kxld_get_effective_page_size()!=vm_page_size)return 1;
    const cpu_type_t cpus[]={CPU_TYPE_I386,CPU_TYPE_X86_64};
    const cpu_subtype_t subtypes[]={CPU_SUBTYPE_I386_ALL,CPU_SUBTYPE_X86_64_ALL};
    for(unsigned i=0;i<2;i++) {
        KXLDContext *context=NULL;
        kern_return_t status=kxld_create_context(&context,NoAllocation,Log,kKxldFlagDefault,cpus[i],subtypes[i],4096);
        if(status||!context)return 2;
        if(kxld_get_effective_page_size()!=4096||kxld_round_page_cross_safe(4097)!=8192)return 3;
        if(kxld_set_cross_link_page_size(0)||kxld_set_cross_link_page_size(6000))return 4;
        if(kxld_get_effective_page_size()!=4096)return 5;
        kxld_destroy_context(context);
    }
    printf("Native KXLD: i386/x86_64 contexts and 4KB target geometry pass on %lu-byte host pages.\n",(unsigned long)vm_page_size);
    return 0;
}
