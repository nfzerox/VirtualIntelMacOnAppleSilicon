#import <Foundation/Foundation.h>
NS_ASSUME_NONNULL_BEGIN
/// PVG-backed guests have additional host requirements.
BOOL VIMGuestRequiresPVGHostSupport(NSString *guest);
NSString *_Nullable VIMHostUpdateNoticeForGuest(NSOperatingSystemVersion version,NSString *guest);
/// UI-only builds may use local resources; packaged apps always use their runtime.
NSString *_Nullable VIMDevelopmentSourceRoot(void);
@class NSWindow;
void VIMPresentHostUpdateRequiredAlert(NSString *notice,NSWindow *_Nullable window);
/// An owned, process-scoped idle-sleep assertion. Release to restore normal sleep.
/// Does not prevent display sleep or explicit user-requested system sleep.
@interface VIMInstallationActivity : NSObject
+ (instancetype)beginWithReason:(NSString *)reason;
@end
NS_ASSUME_NONNULL_END
