// Native, isolated EFI service/fw_cfg fixture. Never touches real I/O or NVRAM.
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

static UINT16 selected;static UINTN position;static CHAR8 policy[8];
static CHAR8 customArgs[512];static UINT32 customArgsLen=0;static BOOLEAN hasPolicyFile=TRUE;
static unsigned writes;static CHAR8 arguments[2048];static BOOLEAN present=TRUE;static BOOLEAN missingBootArgs=FALSE;
EFI_RUNTIME_SERVICES runtime;
EFI_RUNTIME_SERVICES *gRT=&runtime;
VOID * EFIAPI CopyMem(VOID *out,CONST VOID *in,UINTN n){return memmove(out,in,(size_t)n);}
INTN EFIAPI CompareMem(CONST VOID *a,CONST VOID *b,UINTN n){return memcmp(a,b,(size_t)n);}
UINTN EFIAPI AsciiStrLen(CONST CHAR8 *s){return strlen(s);}
UINT16 EFIAPI IoWrite16(UINTN port,UINT16 value){assert(port==0x510);selected=value;position=0;return value;}
UINT8 EFIAPI IoRead8(UINTN port){
    static const CHAR8 policyName[]="opt/org.virtualintelmac/boot-policy";
    static const CHAR8 customName[]="opt/org.virtualintelmac/boot-args";
    UINT8 directory[4+64*2]={0};UINT32 count=0;UINTN off=4;
    if(hasPolicyFile){
        directory[off+3]=8;directory[off+5]=0x20;
        memcpy(directory+off+8,policyName,sizeof(policyName));
        off+=64;++count;
    }
    if(customArgsLen>0){
        directory[off+0]=(UINT8)(customArgsLen>>24);directory[off+1]=(UINT8)(customArgsLen>>16);
        directory[off+2]=(UINT8)(customArgsLen>>8);directory[off+3]=(UINT8)customArgsLen;
        directory[off+5]=0x21;
        memcpy(directory+off+8,customName,sizeof(customName));
        off+=64;++count;
    }
    directory[3]=(UINT8)count;
    assert(port==0x511);
    if(selected==0){assert(position<4);return (present?"QEMU":"none")[position++];}
    if(selected==0x19){assert(position<off);return directory[position++];}
    if(selected==0x20){assert(position<sizeof(policy));return (UINT8)policy[position++];}
    assert(selected==0x21&&position<customArgsLen);return (UINT8)customArgs[position++];
}
static EFI_STATUS EFIAPI get(CHAR16 *name,EFI_GUID *guid,UINT32 *attrs,UINTN *size,VOID *out){
    (void)name;(void)guid;
    if(missingBootArgs)return EFI_NOT_FOUND;
    *attrs=7;UINTN n=strlen(arguments);
    if(*size<n){*size=n;return EFI_BUFFER_TOO_SMALL;}memcpy(out,arguments,(size_t)n);*size=n;return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI set(CHAR16 *name,EFI_GUID *guid,UINT32 attrs,UINTN size,VOID *value){
    (void)name;(void)guid;assert((attrs==7||attrs==(EFI_VARIABLE_BOOTSERVICE_ACCESS|EFI_VARIABLE_RUNTIME_ACCESS))&&size<sizeof(arguments));
    memcpy(arguments,value,(size_t)size);arguments[size]=0;++writes;return EFI_SUCCESS;
}
#include "../compat/BootPolicy/BootPolicy.c"
int main(void){
    runtime.GetVariable=get;runtime.SetVariable=set;
    for(unsigned narrow=0;narrow<2;narrow++)for(unsigned gl=0;gl<2;gl++){
        hasPolicyFile=TRUE;customArgsLen=0;missingBootArgs=FALSE;present=TRUE;
        memcpy(policy,"VIM1L000",8);policy[4]=narrow?'S':'L';policy[5]=gl?'1':'0';
        strcpy(arguments,"npci=0x2000 amfi_get_out_of_my_way=0x1 amfi_allow_any_signature=1 amfi=128 vim_gl=1 -lilubetaall");writes=0;
        assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==1);
        assert(strstr(arguments,"npci=0x2000")&&strstr(arguments,"-lilubetaall"));
        assert((strstr(arguments,"amfi_allow_any_signature=1")!=NULL)==narrow);
        assert((strstr(arguments,"amfi_get_out_of_my_way=0x1")!=NULL)==!narrow);
        assert(!strstr(arguments,"amfi=128"));
        assert(strstr(arguments,gl?"vim_gl=1":"vim_gl=0"));
    }
    for(unsigned byte=0;byte<8;byte++){
        hasPolicyFile=TRUE;customArgsLen=0;
        memcpy(policy,"VIM1S100",8);policy[byte]='?';writes=0;
        assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==0);
    }
    // Policy + custom boot arguments.
    hasPolicyFile=TRUE;memcpy(policy,"VIM1S100",8);
    strcpy(customArgs,"-v debug=0x100");customArgsLen=(UINT32)strlen(customArgs);
    strcpy(arguments,"npci=0x2000");writes=0;
    assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==1);
    assert(strcmp(arguments,"npci=0x2000 amfi_allow_any_signature=1 vim_gl=1 -v debug=0x100")==0);
    // Custom boot arguments only (classic Tiger-High Sierra without boot-policy).
    hasPolicyFile=FALSE;strcpy(customArgs," -v  keepsyms=1 ");customArgsLen=(UINT32)strlen(customArgs);
    strcpy(arguments,"usb=0x3000");writes=0;
    assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==1);
    assert(strcmp(arguments,"usb=0x3000 -v keepsyms=1")==0);
    // Custom boot arguments when NVRAM boot-args does not exist yet.
    missingBootArgs=TRUE;strcpy(customArgs,"-v");customArgsLen=2;writes=0;
    assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==1);
    assert(strcmp(arguments,"-v")==0);
    // Malformed custom boot arguments (control character) are ignored.
    missingBootArgs=FALSE;customArgs[0]='-';customArgs[1]='\n';customArgsLen=2;writes=0;
    assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==0);
    present=FALSE;customArgsLen=0;hasPolicyFile=TRUE;writes=0;
    assert(BootPolicyEntry(NULL,NULL)==EFI_SUCCESS&&writes==0);
    puts("EFI runtime policy: all four states, custom boot-args, argument preservation and malformed/absent input passed.");
    return 0;
}
