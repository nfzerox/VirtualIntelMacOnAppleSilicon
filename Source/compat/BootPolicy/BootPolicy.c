// Normal OpenCore EFI driver: runs after OpenCore's NVRAM Add/Delete, before
// loading boot.efi. One immutable EFI image, with eight boot-time fw_cfg bytes.
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

STATIC EFI_GUID mAppleGuid = {0x7c436110,0xab2a,0x4bbb,{0xa8,0x80,0xfe,0x41,0x99,0x5c,0x9f,0x82}};
#define POLICY_NAME "opt/org.virtualintelmac/boot-policy"
#define CUSTOM_ARGS_NAME "opt/org.virtualintelmac/boot-args"
#define MAX_CUSTOM_ARGS 512

STATIC UINT32 ReadBE32 (VOID) {
  UINT32 Value=0; UINTN Index;
  for (Index=0;Index<4;++Index) Value=(Value<<8)|IoRead8(0x511);
  return Value;
}
STATIC BOOLEAN FindFwCfgFile (CONST CHAR8 *TargetName, UINTN TargetNameSize, OUT UINT16 *OutSelector, OUT UINT32 *OutSize) {
  UINT32 Count,Index,Size; UINT16 Selector,Found=0; UINT32 FoundSize=0; CHAR8 Name[56]; UINTN Byte;
  IoWrite16(0x510,0);
  if (ReadBE32()!=0x51454d55) return FALSE; // QEMU
  IoWrite16(0x510,0x19); Count=ReadBE32(); // FW_CFG_FILE_DIR
  if (Count>4096) return FALSE;
  for (Index=0;Index<Count;++Index) {
    Size=ReadBE32(); Selector=(UINT16)IoRead8(0x511)<<8; Selector|=IoRead8(0x511);
    (VOID)IoRead8(0x511); (VOID)IoRead8(0x511);
    for (Byte=0;Byte<sizeof(Name);++Byte) Name[Byte]=(CHAR8)IoRead8(0x511);
    if (TargetNameSize<=sizeof(Name)&&CompareMem(Name,TargetName,TargetNameSize)==0) {
      if (Found) return FALSE;
      Found=Selector; FoundSize=Size;
    }
  }
  if (!Found) return FALSE;
  *OutSelector=Found; *OutSize=FoundSize;
  return TRUE;
}
STATIC BOOLEAN ReadPolicy (OUT CHAR8 Policy[8]) {
  UINT16 Selector=0; UINT32 Size=0; UINTN Byte;
  if (!FindFwCfgFile(POLICY_NAME,sizeof(POLICY_NAME),&Selector,&Size)||Size!=8) return FALSE;
  IoWrite16(0x510,Selector);
  for (Byte=0;Byte<8;++Byte) Policy[Byte]=(CHAR8)IoRead8(0x511);
  return CompareMem(Policy,"VIM1",4)==0&&(Policy[4]=='L'||Policy[4]=='S')&&
    (Policy[5]=='0'||Policy[5]=='1')&&Policy[6]=='0'&&Policy[7]=='0';
}
STATIC BOOLEAN ReadCustomBootArgs (OUT CHAR8 Custom[MAX_CUSTOM_ARGS], OUT UINTN *OutLen) {
  UINT16 Selector=0; UINT32 Size=0; UINTN Byte;
  *OutLen=0;
  if (!FindFwCfgFile(CUSTOM_ARGS_NAME,sizeof(CUSTOM_ARGS_NAME),&Selector,&Size)||
      !Size||Size>=MAX_CUSTOM_ARGS) return FALSE;
  IoWrite16(0x510,Selector);
  for (Byte=0;Byte<Size;++Byte) {
    CHAR8 Ch=(CHAR8)IoRead8(0x511);
    if ((UINT8)Ch<0x20||(UINT8)Ch>0x7e) return FALSE;
    Custom[Byte]=Ch;
  }
  Custom[Size]=0;
  *OutLen=Size;
  return TRUE;
}
STATIC BOOLEAN Prefix(CONST CHAR8 *Text,UINTN Length,CONST CHAR8 *Match) {
  UINTN Size=AsciiStrLen(Match);
  return Length>=Size&&CompareMem(Text,Match,Size)==0;
}
EFI_STATUS EFIAPI BootPolicyEntry (IN EFI_HANDLE ImageHandle,IN EFI_SYSTEM_TABLE *SystemTable) {
  CHAR8 Policy[8],Custom[MAX_CUSTOM_ARGS],Original[2048],Updated[2048];
  UINTN Size=sizeof(Original),Index,Start,Used=0,Length,CustomLen=0;
  UINT32 Attributes=0; EFI_STATUS Status; CONST CHAR8 *Flag;
  BOOLEAN HasPolicy,HasCustom;
  (VOID)ImageHandle; (VOID)SystemTable;
  HasPolicy=ReadPolicy(Policy);
  HasCustom=ReadCustomBootArgs(Custom,&CustomLen);
  if (!HasPolicy&&!HasCustom) return EFI_SUCCESS; // Qualified legacy fallback.
  Status=gRT->GetVariable(L"boot-args",&mAppleGuid,&Attributes,&Size,Original);
  if (Status==EFI_NOT_FOUND) {
    Size=0;
    Attributes=EFI_VARIABLE_BOOTSERVICE_ACCESS|EFI_VARIABLE_RUNTIME_ACCESS;
    Status=EFI_SUCCESS;
  }
  if (EFI_ERROR(Status)||Size>=sizeof(Original)) return EFI_ERROR(Status)?Status:EFI_BAD_BUFFER_SIZE;
  Original[Size]=0;
  for (Index=0;Index<Size;) {
    while(Index<Size&&Original[Index]==' ')++Index;
    Start=Index;
    while(Index<Size&&Original[Index]!=' '&&Original[Index]!=0)++Index;
    Length=Index-Start;
    if (!Length) break;
    if (HasPolicy&&(Prefix(Original+Start,Length,"amfi_get_out_of_my_way=")||
        Prefix(Original+Start,Length,"amfi_allow_any_signature=")||
        Prefix(Original+Start,Length,"amfi=")||Prefix(Original+Start,Length,"vim_gl="))) continue;
    if (Used+Length+64>=sizeof(Updated)) return EFI_BAD_BUFFER_SIZE;
    if (Used) Updated[Used++]=' ';
    CopyMem(Updated+Used,Original+Start,Length);Used+=Length;
  }
  if (HasPolicy) {
    Flag=Policy[4]=='S'?"amfi_allow_any_signature=1":"amfi_get_out_of_my_way=0x1";
    if (Used) Updated[Used++]=' ';
    Length=AsciiStrLen(Flag);CopyMem(Updated+Used,Flag,Length);Used+=Length;
    Flag=Policy[5]=='1'?" vim_gl=1":" vim_gl=0";
    Length=AsciiStrLen(Flag);CopyMem(Updated+Used,Flag,Length);Used+=Length;
  }
  if (HasCustom) {
    for (Index=0;Index<CustomLen;) {
      while(Index<CustomLen&&Custom[Index]==' ')++Index;
      Start=Index;
      while(Index<CustomLen&&Custom[Index]!=' '&&Custom[Index]!=0)++Index;
      Length=Index-Start;
      if (!Length) break;
      if (Used+Length+2>=sizeof(Updated)) return EFI_BAD_BUFFER_SIZE;
      if (Used) Updated[Used++]=' ';
      CopyMem(Updated+Used,Custom+Start,Length);Used+=Length;
    }
  }
  // These are the ordinary guest boot arguments, not a persistent policy flag.
  // OpenCore reasserts the baseline before this driver on every subsequent boot.
  return gRT->SetVariable(L"boot-args",&mAppleGuid,Attributes,Used,Updated);
}
