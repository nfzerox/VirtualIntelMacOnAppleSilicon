#import "VIMLocalization.h"
#import "VIMHostSupport.h"
#import "VIMAlerts.h"
#import "VIMGuestFamilies.h"
@interface VIMInstallationActivity ()
@property id token;
@end
@implementation VIMInstallationActivity
+ (instancetype)beginWithReason:(NSString *)reason {
    VIMInstallationActivity *activity=[self new];
    activity.token=[NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated reason:reason];
    return activity;
}
- (void)dealloc {if(_token)[NSProcessInfo.processInfo endActivity:_token];}
@end
NSString *VIMDevelopmentSourceRoot(void) {
    NSString *runtime=[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime"];
    // Debug download preferences are shared across builds. They must never
    // redirect a self-contained app to stale or restricted developer binaries.
    if([NSFileManager.defaultManager fileExistsAtPath:runtime])return nil;
    NSUserDefaults *defaults=NSUserDefaults.standardUserDefaults;
    return [defaults boolForKey:@"VIMDebugMode"]?[defaults stringForKey:@"VIMDevelopmentSourceRoot"]:nil;
}
BOOL VIMGuestRequiresPVGHostSupport(NSString *guest) {
    return VIMIsModernGuest(guest);
}
NSString *VIMHostUpdateNoticeForGuest(NSOperatingSystemVersion version,NSString *guest) {
    if(version.majorVersion<28||!VIMGuestRequiresPVGHostSupport(guest))return nil;
    NSString *number=[NSString stringWithFormat:@"%ld",version.majorVersion];
    if(version.minorVersion||version.patchVersion)number=[number stringByAppendingFormat:@".%ld",version.minorVersion];
    if(version.patchVersion)number=[number stringByAppendingFormat:@".%ld",version.patchVersion];
    return [NSString stringWithFormat:VIMLocalized(@"hostsupport.virtual-intel-mac-requires-an-update-for-macos", @"Virtual Intel Mac requires an update for macOS %@."),number];
}
void VIMPresentHostUpdateRequiredAlert(NSString *notice,NSWindow *window) {
    NSAlert *alert=[NSAlert new];alert.messageText=notice;
    alert.informativeText=VIMLocalized(@"app.check-the-virtual-intel-mac-releases-page-for-a-version", @"Check the Virtual Intel Mac releases page for a version compatible with this Mac.");
    [alert addButtonWithTitle:VIMLocalized(@"app.check-for-updates", @"Check for Updates")];[alert addButtonWithTitle:VIMLocalized(@"app.not-now", @"Not Now")];
    VIMPresentAlert(alert,window,^(NSModalResponse response){
        if(response==NSAlertFirstButtonReturn)[NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon/releases"]];
    });
}
