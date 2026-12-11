// Checks when a first-boot setup-coordinator outcome may start clipboard
// sharing (VIMSetupClipboardPolicy.h). Run through scripts/test-setup-clipboard-policy.
#import "VIMSetupClipboardPolicy.h"
#include <stdio.h>

static int failures;
static void expect(BOOL condition,const char *name){if(!condition){fprintf(stderr,"FAIL: %s\n",name);failures++;}}

int main(void){@autoreleasepool{
    NSDictionary *desktop=@{@"DesktopRunning":@YES,@"ConsoleUID":@501,@"ConsoleUsername":@"mac",@"BootSessionUUID":@"57E793ED-0093-40A9-86C5-B467A1637EF7"};
    NSNumber *uid=nil;NSString *boot=nil;
    // The waits that held a new Mavericks guest's clipboard for minutes.
    for(NSString *phase in @[@"desktop-services-wait",@"file-sharing-busy"]) {
        uid=nil;boot=nil;
        expect(VIMSetupOutcomeClipboardIdentity(@{@"Phase":phase,@"Report":desktop},@"installed",&uid,&boot),phase.UTF8String);
        expect([uid isEqual:@501]&&[boot isEqual:desktop[@"BootSessionUUID"]],"identity comes from the setup report");
    }
    // Older outcomes carried no report: nothing authorizes a GUI helper.
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait"},@"installed",&uid,&boot),"no report");
    // Not an installed guest's signed-in desktop.
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":desktop},@"installing",NULL,NULL),"installer state");
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-wait",@"Report":desktop},@"installed",NULL,NULL),"desktop-wait");
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"account-busy",@"Report":desktop},@"installed",NULL,NULL),"account-busy");
    NSMutableDictionary *report=[desktop mutableCopy];report[@"DesktopRunning"]=@NO;
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":report},@"installed",NULL,NULL),"no desktop");
    report=[desktop mutableCopy];report[@"ConsoleUID"]=@0;
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":report},@"installed",NULL,NULL),"root console");
    report=[desktop mutableCopy];report[@"ConsoleUID"]=@"501";
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":report},@"installed",NULL,NULL),"non-numeric UID");
    report=[desktop mutableCopy];[report removeObjectForKey:@"BootSessionUUID"];
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":report},@"installed",NULL,NULL),"no boot identity");
    expect(!VIMSetupOutcomeClipboardIdentity(@{@"Phase":@"desktop-services-wait",@"Report":@"text"},@"installed",NULL,NULL),"malformed report");
    if(failures)return 1;
    puts("setup clipboard policy: ok");return 0;
}}
