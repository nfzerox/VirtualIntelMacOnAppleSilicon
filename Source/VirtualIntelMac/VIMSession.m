#import "VIMLocalization.h"
#import "VIMGuestFamilies.h"
#import "VIMSession.h"
#import "VIMSymbolImages.h"
#import "VIMToolbarAppearance.h"
#import "VIMDeviceToolbarControl.h"
#import "AppDelegate.h"
#import "VIMMachine.h"
#import "VIMMetalView.h"
#import "VIMDisplayConnection.h"
#import "VIMQMPConnection.h"
#import "VIMGuestAgent.h"
#import "VIMCPUBackend.h"
#import "VIMGuestProductImage.h"
#import "VIMGuestPreparation.h"
#import "VIMDiagnosticSession.h"
#import "VIMMojaveOpenGLSelection.h"
#import "VIMSMBService.h"
#import "VIMSharedFolderServer.h"
#import "VIMFeatureFlags.h"
#import "VIMHostUSB.h"
#import "VIMUSBClient.h"
#import "VIMLibraryLocation.h"
#import "VIMGuestInstallation.h"
#import "VIMInstallerAssembly.h"
#import "VIMGuestBootPolicy.h"
#import "VIMGuestProgress.h"
#import "VIMHostSupport.h"
#import "VIMOpenGLRestartEvidence.h"
#import "VIMMachineSettings.h"
#import "VIMDiskMaintenance.h"
#import "VIMSnapshotManager.h"
#import <libproc.h>
#import "VIMSnapshotWindow.h"
#import "VIMPlayButton.h"
#import "VIMAlerts.h"
#import "VIMDiscImage.h"
#import "VIMHostAudio.h"
#import "VIMRefreshPreview.h"
#import <CommonCrypto/CommonDigest.h>
#import "VIMCameraCapture.h"
#import "VIMNetworkDefaults.h"
#import "VIMNetworkClient.h"
#import "VIMClipboardBridge.h"
#import "VIMSetupClipboardPolicy.h"
#import "VIMVideoBridge.h"
#import "VIMWindowGeometry.h"
#import "../compat/VIMForceTermination.h"
#import "../compat/VIMTigerSoftwareUpdatePolicy.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <QuartzCore/QuartzCore.h>
#import <AVFoundation/AVFoundation.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#import "VIMResearchInput.h"
#import "VIMAutomaticSetup.h"
#import "VIMModernSetup.h"
#import "VIMOpenGLSetup.h"
#import "VIMOSNaming.h"
#import "VIMInstallerCatalog.h"
#import "VIMImageSlots.h"
#import "VIMLegacyTabletPolicy.h"
#import "VIMFirmwareBoot.h"
#import "VIMKeyboardLayout.h"

static NSMutableDictionary<NSString *,VIMSession *> *sessions;

@interface VIMSetupNoticeView : NSView
@property(nonatomic,weak) NSButton *closeButton;
@end
@implementation VIMSetupNoticeView
- (NSView *)hitTest:(NSPoint)point {
    // The guest display underneath keeps receiving pointer input. Only the
    // actual dismiss button is interactive, not the material or its text.
    return [self.closeButton hitTest:[self.closeButton.superview convertPoint:point fromView:self.superview]];
}
- (void)layout {
    [super layout];
    CGPathRef shape=CGPathCreateWithRoundedRect(NSRectToCGRect(self.bounds),14,14,NULL);
    self.layer.shadowPath=shape;
    CGPathRelease(shape);
}
@end
// Explicit local opt-in for unattended development; ordinary installs ask.
static BOOL VIMSkipsDevelopmentPowerConfirmation(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:@"VIMSkipPowerConfirmation"]||
        [NSProcessInfo.processInfo.arguments containsObject:@"--development-no-power-confirmation"];
}
typedef NS_ENUM(NSUInteger,VIMBootOperation) {VIMBootStart,VIMBootPrepare,VIMBootInstall,VIMBootRepair};
static NSString *SessionKey(VIMMachine *machine) {return machine.configuration[@"Identifier"]?:machine.URL.URLByResolvingSymlinksInPath.path;}
// Genuine Apple USB multitouch trackpad emulation is deferred past v2.3.
// Keep dormant at runtime unless explicitly opted in so no extra EHCI
// controller, USB device, or indirect touch pipeline runs by default.
static BOOL VIMExperimentalAppleTrackpadEnabled(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:@"VIMEnableExperimentalAppleTrackpad"] ||
           [NSProcessInfo.processInfo.environment[@"VIM_EXPERIMENTAL_APPLE_TRACKPAD"] isEqual:@"1"];
}
static NSString *_Nullable VIMTrackpadModelForGuest(NSString *guest) {
    if(!VIMExperimentalAppleTrackpadEnabled())return nil;
    if([guest isEqual:@"tiger"])return nil;
    if([@[@"leopard",@"snowleopard",@"lion",@"mountainlion",@"mavericks",@"yosemite"] containsObject:guest])
        return @"wellspring";
    return @"mt2";
}
static NSString *VIMOptionPath(NSString *path) { return [path stringByReplacingOccurrencesOfString:@"," withString:@",,"]; }
static NSError *VIMSessionError(NSString *message) {
    return [NSError errorWithDomain:@"VirtualIntelMac.Session" code:1 userInfo:@{NSLocalizedDescriptionKey:message}];
}
static BOOL VIMPrepareOpenGLSurfaceEndpoint(VIMDisplayConnection *connection,pid_t pid,
    NSString *runtimeDirectory,NSError **error) {
    NSError *failure=nil;NSString *service=[connection enableSurfaceTransportForRendererPID:pid error:&failure];
    if(!service){if(error)*error=failure?:VIMSessionError(VIMLocalized(@"session.the-opengl-renderer-could-not-be-connected", @"The OpenGL renderer could not be connected."));return NO;}
    NSMutableArray<NSString *> *paths=[NSMutableArray arrayWithObject:[runtimeDirectory stringByAppendingPathComponent:@"graphics-endpoint.plist"]];
    NSString *explicitEndpoint=NSProcessInfo.processInfo.environment[@"VIM_OPENGL_DISPLAY_ENDPOINT"];
    if(explicitEndpoint.length)[paths addObject:explicitEndpoint];
    NSDictionary *description=@{@"Version":@1,@"Service":service,@"RendererPID":@(pid)};
    for(NSString *path in paths) {
        NSDictionary *attributes=[NSFileManager.defaultManager attributesOfItemAtPath:path.stringByDeletingLastPathComponent error:NULL];
        BOOL privateDirectory=[attributes[NSFileType] isEqual:NSFileTypeDirectory] &&
            [attributes[NSFileOwnerAccountID] unsignedIntValue]==getuid() &&
            !([attributes[NSFilePosixPermissions] unsignedIntValue]&0077);
        if(!privateDirectory || ![description writeToFile:path atomically:YES] ||
           ![NSFileManager.defaultManager setAttributes:@{NSFilePosixPermissions:@0600} ofItemAtPath:path error:NULL]) {
            if(error)*error=VIMSessionError(VIMLocalized(@"session.the-graphics-display-connection-could-not-be-prepared", @"The graphics display connection could not be prepared."));return NO;
        }
    }
    return YES;
}
static NSString *VIMMultiMachineDiagnosticDirectory(NSArray<NSString *> *arguments,VIMMachine *machine) {
    NSUInteger option=[arguments indexOfObject:@"--guest-diagnostics-root"];
    if(option==NSNotFound||option+1>=arguments.count||![arguments[option+1] isAbsolutePath])return nil;
    NSUUID *identifier=[[NSUUID alloc] initWithUUIDString:machine.configuration[@"Identifier"]];
    if(!identifier)return nil;
    NSString *root=arguments[option+1];
    NSString *directory=[root stringByAppendingPathComponent:identifier.UUIDString];
    // Explicit developer opt-in only. Each session retains its own serialized
    // QMP/QGA owners and command files; no shared Result.json/second client.
    for(NSString *path in @[root,directory]) {
        NSError *error=nil;struct stat info;
        if(![NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES
            attributes:@{NSFilePosixPermissions:@0700} error:&error]||
            lstat(path.fileSystemRepresentation,&info)||!S_ISDIR(info.st_mode)||
            info.st_uid!=getuid()||(info.st_mode&077))return nil;
    }
    return directory;
}
@interface VIMStoppedMacView : NSView
@property NSImageView *wallpaper;
@property NSString *guest;
@property VIMPlayButton *playButton;
@property NSImageView *mark;
@property NSTextField *nameField;
- (instancetype)initWithGuest:(NSString *)guest name:(NSString *)name target:(id)target action:(SEL)action;
@end
@implementation VIMStoppedMacView
- (instancetype)initWithGuest:(NSString *)guest name:(NSString *)name target:(id)target action:(SEL)action {
    if((self=[super initWithFrame:NSZeroRect])) {
        self.guest=guest;self.wantsLayer=YES;self.layer.masksToBounds=YES;
        NSImage *image=[NSImage imageNamed:[guest stringByAppendingString:@"Wallpaper"]]?:[NSImage imageNamed:@"tigerWallpaper"];
        self.wallpaper=[NSImageView imageViewWithImage:image];
        self.wallpaper.imageScaling=NSImageScaleProportionallyUpOrDown;
        // This presentation is frame-laid-out, not a sizing contract for the
        // window. Neither wallpaper size nor a capped proportional Play button
        // may propagate a minimum/maximum window width through Auto Layout.
        self.wallpaper.accessibilityElement=NO;
        [self addSubview:self.wallpaper];
        NSVisualEffectView *material=[NSVisualEffectView new];material.material=NSVisualEffectMaterialUnderWindowBackground;
        material.blendingMode=NSVisualEffectBlendingModeWithinWindow;material.state=NSVisualEffectStateActive;
        material.frame=self.bounds;material.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;
        material.accessibilityElement=NO;[self addSubview:material];
        self.playButton=[VIMPlayButton new];self.playButton.target=target;self.playButton.action=action;
        self.playButton.bordered=NO;self.playButton.contentTintColor=NSColor.controlAccentColor;
        self.playButton.imageScaling=NSImageScaleProportionallyDown;
        self.playButton.toolTip=VIMLocalized(@"session.start-this-mac", @"Start this Mac");self.playButton.accessibilityLabel=[NSString stringWithFormat:VIMLocalized(@"ui.start", @"Start %@"),name];self.playButton.keyEquivalent=@"\r";
        [self addSubview:self.playButton];
        NSImage *product=VIMGuestProductImage(guest);
        if(!product&&![@[@"tiger",@"leopard",@"snowleopard"] containsObject:guest])
            product=[NSImage imageNamed:[guest stringByAppendingString:@"Roundel"]];
        self.mark=[NSImageView imageViewWithImage:product?:NSApp.applicationIconImage];
        self.mark.imageScaling=NSImageScaleProportionallyUpOrDown;[self addSubview:self.mark];
        self.nameField=[NSTextField labelWithString:name];self.nameField.font=[NSFont systemFontOfSize:38 weight:NSFontWeightLight];
        self.nameField.textColor=NSColor.labelColor;self.nameField.lineBreakMode=NSLineBreakByTruncatingTail;
        [self addSubview:self.nameField];
    }return self;
}
- (void)layout {
    [super layout];
    NSSize image=self.wallpaper.image.size;
    CGFloat scale=MAX(NSWidth(self.bounds)/MAX(1,image.width),NSHeight(self.bounds)/MAX(1,image.height));
    NSSize size=NSMakeSize(image.width*scale,image.height*scale);
    self.wallpaper.frame=NSMakeRect(NSMidX(self.bounds)-size.width/2,NSMidY(self.bounds)-size.height/2,size.width,size.height);
    CGFloat diameter=MIN(260,MAX(160,NSWidth(self.bounds)*.205));
    diameter=MIN(diameter,MAX(120,NSHeight(self.bounds)-56-28-24));
    CGFloat bottom=NSMidY(self.bounds)-(diameter+28+56)/2;
    self.playButton.frame=NSMakeRect(NSMidX(self.bounds)-diameter/2,bottom+56+28,diameter,diameter);
    // A truncating NSTextField's intrinsic width can depend on its last frame.
    // Measure the full title instead, so repeated layouts never shrink it.
    NSSize titleSize=[self.nameField.stringValue sizeWithAttributes:@{NSFontAttributeName:self.nameField.font}];
    CGFloat nameWidth=MIN(ceil(titleSize.width)+8,MAX(0,NSWidth(self.bounds)-64-56-12));
    CGFloat identityWidth=56+12+nameWidth,nameHeight=ceil(titleSize.height)+4;
    CGFloat left=NSMidX(self.bounds)-identityWidth/2;
    self.mark.frame=NSMakeRect(left,bottom,56,56);
    self.nameField.frame=NSMakeRect(left+56+12,bottom+(56-nameHeight)/2,nameWidth,nameHeight);
}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    self.wallpaper.image=[NSImage imageNamed:[self.guest stringByAppendingString:@"Wallpaper"]];
    self.needsLayout=YES;
}
@end
static NSString *const VIMUSBMenuTitle=@"USB Devices";
static NSString *const VIMToolbarMenuTitleIdentifier=@"VIMToolbarMenuTitle";
static NSString *ToolbarMenuTitle(NSMenu *menu) {
    NSMenuItem *first=menu.itemArray.firstObject;
    return [first.identifier isEqual:VIMToolbarMenuTitleIdentifier]?first.title:nil;
}
static NSMenu *WithToolbarMenuTitle(NSMenu *menu,NSString *title) {
    if(title.length&&!ToolbarMenuTitle(menu)) {
        // Rebuilding a grouped pull-down menu removes AppKit's title slot.
        // Restore it before real actions/devices, or entry zero disappears.
        NSMenuItem *item=[[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
        item.identifier=VIMToolbarMenuTitleIdentifier;item.enabled=NO;
        [menu insertItem:item atIndex:0];
    }
    return menu;
}
// NSMenuToolbarItem/NSToolbarItemGroup copy menus while constructing their
// controls. NSMenu does not retain/copy its delegate contract for us. Preserve
// the logical kind and delegate so these copies stay live, not boot snapshots.
@interface VIMLiveDeviceMenu : NSMenu
@property(copy) NSString *deviceKind;
@end
@implementation VIMLiveDeviceMenu
- (id)copyWithZone:(NSZone *)zone {
    VIMLiveDeviceMenu *copy=[super copyWithZone:zone];
    copy.deviceKind=self.deviceKind;copy.delegate=self.delegate;return copy;
}
@end
@interface VIMSession () <NSWindowDelegate,NSMenuItemValidation,NSMenuDelegate,NSToolbarDelegate,NSPopoverDelegate>
@property VIMMachine *machine;
@property NSTask *task;
@property NSFileHandle *log;
@property VIMMetalView *displayView;
@property VIMDisplayConnection *displayConnection;
@property NSWindow *secondaryWindow;
@property VIMMetalView *secondaryDisplayView;
@property VIMDisplayConnection *secondaryDisplayConnection;
@property NSTimer *secondaryResizeTimer;
@property NSSize lastSecondaryRequestedSize;
@property BOOL inLiveResize;
@property NSPopover *performancePopover;
@property NSTimer *performanceTimer;
@property NSTextField *perfDisplayLabel;
@property NSTextField *perfGPULabel;
@property NSTextField *perfCPULabel;
@property uint64_t perfLastCPUNanos;
@property CFTimeInterval perfLastSampleTime;
@property VIMSharedFolderServer *sharedFolderServer;
@property(copy) NSString *sharedFoldersMountedBoot;
@property BOOL sharedFoldersMountInFlight;
@property BOOL videoProvisionInFlight;
@property BOOL dropPending;
@property BOOL suspendPending;
@property BOOL suspendPollInFlight;
@property BOOL resumingSavedState;
@property NSTimer *suspendPollTimer;
@property VIMQMPConnection *control;
@property VIMGuestAgent *guestAgent;
@property VIMOpenGLSetup *openGLSetup;
@property BOOL developmentSetupDeferred;
@property BOOL openGLDesktopMonitoring;
@property BOOL restoreToolbarAfterFullScreen;
@property BOOL openGLLargeResizeReady;
@property BOOL openGLSetupMediaAttached;
@property BOOL openGLRestartAttempted;
@property BOOL legacyTabletGuest;
@property BOOL legacyTabletObserved;
@property NSUInteger tabletTrim;
@property NSUInteger automaticTabletTrim;
@property BOOL legacyTabletObservationPending;
@property NSUInteger legacyTabletObservationAttempts;
@property BOOL tigerUpdateIgnoresChecked;
@property BOOL tigerUpdateIgnoresPending;
@property NSUInteger tigerUpdateIgnoresFailures;
@property VIMGuestProgress *guestProgress;
@property NSData *guestStatusTool;
@property NSTextField *guestStatus;
@property NSView *setupNotice;
@property(copy) NSString *setupNoticeHeading;
@property(copy) NSString *closedSetupNoticeHeading;
@property BOOL previewSetupNotice;
@property NSTimer *guestTimer;
@property BOOL guestPending;
@property NSURL *pendingHostConnectionURL;
@property(copy) void (^pendingHostConnectionCompletion)(NSError *);
- (void)servicePendingHostConnection;
@property NSString *diagnosticDirectory;
@property BOOL diagnosticPending;
@property NSDictionary *observedDisplayMode;
- (void)applyDisplayMode:(NSString *)mode completion:(void (^)(NSDictionary *,NSError *))completion;
@property(weak) NSWindow *diagnosticAboutWindow;
@property(nonatomic) BOOL preparationRequested;
@property(nonatomic) BOOL installationRequested;
@property BOOL mojaveOpenGLSelectionChecked;
@property BOOL automaticInstallation;
@property BOOL relaunchForGraphics;
@property BOOL relaunchForGuestReboot;
@property NSArray<NSDate *> *recentGuestReboots;
@property NSTimer *handoffTimer;
@property NSString *reconciledBoot;
@property NSString *hostAssemblyCheckedBoot;
@property NSString *hostAssemblyRetryBoot;
@property NSUInteger hostAssemblyTransportFailures;
@property NSTimeInterval hostAssemblyRetryAfter;
@property(nonatomic) NSDictionary *completionGuestReport;
@property(nonatomic) NSUInteger reconciliationAttempts;
@property(nonatomic) BOOL repairRequested;
@property BOOL verifiedUpdateRepair;
@property BOOL explicitRepair;
@property BOOL repairArchivePending;
@property(nonatomic) BOOL preparing;
@property VIMInstallationActivity *sleepActivity;
@property NSString *lastGuestMessage;
@property NSTextField *status;
@property NSString *runtimeDirectory;
@property NSButton *shutdownButton;
@property NSTimer *resizeTimer;
@property NSSize lastRequestedSize;
@property BOOL resizeArmed;
@property BOOL displaySizeLocked;
@property BOOL hostAssemblyDisplayBootstrap;
@property NSString *displaySizedBoot;
@property NSString *displaySelectedBoot;
@property NSDate *displaySelectionRetryAfter;
@property BOOL displayPolicyRestartRequired;
@property NSString *sleepDisabledBoot;
@property NSString *mavericksSMBCheckedBoot;
@property NSString *usernameBoot;
@property VIMClipboardBridge *clipboard;
@property VIMClipboardBridge *powerBridge;
@property VIMVideoBridge *videoBridge;
@property NSString *videoConfiguredBoot;
// Failed acceleration staging/installs in videoFailureBoot. A persistent
// failure must not re-stage and re-install every status poll.
@property NSString *videoFailureBoot;
@property NSUInteger videoFailures;
@property NSString *problemDialogsSuppressedBoot;
@property BOOL problemDialogsSuppressInFlight;
@property NSString *powerConfiguredBoot;
@property NSDate *powerRetryAfter;
@property NSUInteger audioTraceEpoch;
@property NSNumber *clipboardUID;
@property VIMSMBService *smbService;
@property VIMNetworkClient *networkClient;
@property BOOL networkStarting;
@property BOOL networkLinkConnected;
@property BOOL clipboardPending;
@property BOOL clipboardSharingEnabled;
@property BOOL bootPolicyPending;
@property NSString *bootPolicyCheckedBoot;
@property NSString *mojaveAppPolicyBoot;
@property NSString *clipboardFailure;
@property NSString *clipboardConfiguredBoot;
@property NSDate *clipboardRetryAfter;
@property NSMutableDictionary<NSString *,NSString *> *usbAttached;
@property NSArray<NSDictionary *> *audioOutputChoices;
@property NSArray<NSDictionary *> *audioInputChoices;
@property VIMCameraCapture *cameraCapture;
@property BOOL cameraDriverLoaded;
@property NSString *cameraSocketPath;
@property NSInteger bootRefreshRate;
@property NSUInteger cameraFunctions;
@property BOOL audioChoicesPending;
@property NSArray<NSString *> *guestIPAddresses;
@property NSTimer *statusTimer;
@property BOOL statusPending;
@property BOOL runStateQueryFailed;
@property NSString *lastRunState;
@property BOOL wakePending;
@property BOOL shutdownRequested;
@property BOOL forceResetRequested;
@property VIMModernSetup *modernSetup;
@property BOOL modernSetupReportActive;
@property NSTimer *controlRetryTimer;
@property VIMUSBClient *usbClient;
- (void)ensureUSBClient;
@property BOOL usbOperationPending;
@property BOOL closeAfterShutdown;
@property int machineLock;
@property NSStackView *statePanel;
@property NSTextField *stateLabel;
@property NSButton *stateAction;
@property(nonatomic) BOOL retinaEnabled;
@property(nonatomic) NSString *displayMode;
@property NSString *displayToolDirectory;
@property BOOL displayModePending;
@property NSString *insertedMediaPath;
@property NSString *insertedMediaFormat;
@property BOOL mediaChangePending;
@property NSMutableDictionary<NSNumber *,NSDictionary *> *additionalMedia;
@property NSMutableSet<NSNumber *> *imageDevices;
@end
static void VIMPlayAutosenseChime(BOOL start) {
    static NSSound *startSound,*endSound;static dispatch_once_t once;
    dispatch_once(&once,^{
        NSBundle *bundle=NSBundle.mainBundle;
        NSURL *startURL=[bundle URLForResource:@"AutosenseStart" withExtension:@"aif"],*endURL=[bundle URLForResource:@"AutosenseEnd" withExtension:@"aif"];
        startSound=startURL?[[NSSound alloc] initWithContentsOfURL:startURL byReference:YES]:nil;
        endSound=endURL?[[NSSound alloc] initWithContentsOfURL:endURL byReference:YES]:nil;
        startSound.volume=.3;endSound.volume=.3;
    });
    NSSound *sound=start?startSound:endSound;
    [startSound stop];[endSound stop];[sound play];
}
// A shell condition, true when the dyld shared cache is older than an image it
// contains: something replaced a cached library (graphics installation or
// repair, a runtime update) after the last rebuild. Each cache's .map lists its
// images. DyldCacheResult records the last finished rebuild, so an image that a
// rebuild could not include does not start another rebuild at every boot.
static NSString *VIMDyldCacheStaleCheck(NSString *caches) {
    return [NSString stringWithFormat:
        @"(R='/Library/Application Support/Virtual Intel Mac/DyldCacheResult'; "
         "for c in %@; do [ -f \"$c.map\" ] || continue; ref=\"$c\"; "
         "[ -f \"$R\" ] && [ \"$R\" -nt \"$ref\" ] && ref=\"$R\"; "
         "/usr/bin/grep '^/' \"$c.map\" | while IFS= read -r p; do [ \"$p\" -nt \"$ref\" ] && { echo stale; break; }; done "
         "| /usr/bin/grep -q stale && exit 0; done; exit 1)",caches];
}

@implementation VIMSession
+ (void)initialize {
    if(self!=VIMSession.class)return;
    [NSNotificationCenter.defaultCenter addObserverForName:@"VIMMachineRelocated" object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note){
        VIMSession *session=sessions[note.userInfo[@"Identifier"]];
        if(session&&!session.task.running){VIMMachine *fresh=[VIMMachine loadURL:note.userInfo[@"URL"] error:nil];if(fresh){session.machine=fresh;[session showStoppedScreen];}}
    }];
}
- (void)updateInstallationActivity {
    BOOL setup=self.machine.configuration[@"InstallerMedia"]!=nil||
        [self.machine.configuration[@"InstallState"] isEqual:@"patching"]||
        [self.machine.configuration[@"InstallState"] isEqual:@"host-populated"];
    BOOL halted=[@[@"paused",@"suspended",@"shutdown",@"io-error",@"guest-panicked",@"internal-error",@"watchdog"] containsObject:self.lastRunState?:@""];
    BOOL active=self.task.running&&!halted&&(self.preparing||self.preparationRequested||self.installationRequested||
        (setup&&!self.completionGuestReport)||self.machine.hasPendingHostAssemblyVerification||self.machine.hasPendingGuestUpdate);
    if(active&&!self.sleepActivity)self.sleepActivity=[VIMInstallationActivity beginWithReason:VIMLocalized(@"session.installing-macos-in-a-virtual-mac", @"Installing macOS in a virtual Mac")];
    else if(!active)self.sleepActivity=nil;
}
- (void)setPreparing:(BOOL)value {_preparing=value;[self updateInstallationActivity];}
- (void)setPreparationRequested:(BOOL)value {_preparationRequested=value;[self updateInstallationActivity];}
- (void)setInstallationRequested:(BOOL)value {_installationRequested=value;[self updateInstallationActivity];}
- (void)setCompletionGuestReport:(NSDictionary *)value {_completionGuestReport=value;[self updateInstallationActivity];}
- (instancetype)initWithWindow:(NSWindow *)window {
    if((self=[super initWithWindow:window])) {
        _machineLock=-1;
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(refreshUSBToolbar:) name:@"VIMHostUSBChanged" object:nil];
        VIMStartHostUSBNotifications();
        // The VM is frozen while the host sleeps, and macOS reads the hardware
        // clock only at boot, so the guest resumes as far behind as the host slept.
        [NSWorkspace.sharedWorkspace.notificationCenter addObserver:self selector:@selector(hostDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    }
    return self;
}
+ (void)showMachineWindow:(VIMMachine *)machine {
    NSAssert(NSThread.isMainThread,@"Session UI is main-thread owned");
    if(!sessions)sessions=[NSMutableDictionary dictionary];
    NSString *key=SessionKey(machine);
    VIMSession *session=sessions[key];
    if(!session){session=[[self alloc] initWithWindow:nil];session.machine=machine;sessions[key]=session;[session showStoppedScreen];}
    else if(!session.task.running){session.machine=machine;[session showStoppedScreen];}
    [session showWindow:nil];[session.window makeKeyAndOrderFront:nil];
}
- (void)ensureWindow {
    [self refreshAudioChoices];
    BOOL created=self.window==nil;
    if(created)self.window=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,1100,740)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable|NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.releasedWhenClosed=NO;self.window.delegate=self;self.window.windowController=self;self.window.title=self.machine.name;
    self.window.tabbingMode=NSWindowTabbingModeDisallowed;
    self.window.collectionBehavior|=NSWindowCollectionBehaviorFullScreenPrimary;
    // AppKit expands the frame when adding its first toolbar. Install chrome
    // before restoring the saved outer frame, or each new boot grows it again.
    if(created)[self installWindowControls:NO];
    [self.window setFrameAutosaveName:[@"Guest-" stringByAppendingString:(self.machine.configuration[@"Identifier"]?:self.machine.name)]];
    self.window.minSize=NSMakeSize(640,440);self.window.acceptsMouseMovedEvents=YES;
    if(created) {
        BOOL restored=[self.window setFrameUsingName:self.window.frameAutosaveName];
        NSScreen *screen=self.window.screen?:NSScreen.mainScreen;
        NSRect available=NSInsetRect(screen.visibleFrame,24,24);
        CGFloat chrome=NSHeight(self.window.frame)-NSHeight(self.window.contentView.frame);
        NSSize content=self.window.contentView.bounds.size;
        if(!restored) {
            // Standard logical desktop sizes, fitted to usable space (not the
            // physical panel pixels). Leave host Dock/menu bar and room around
            // the window visible. Saved user sizes still take precedence.
            NSSize chosen=VIMDefaultGuestContentSize(screen.visibleFrame.size,chrome);
            [self.window setContentSize:chosen];[self.window center];
        }
        else if(NSWidth(self.window.frame)>NSWidth(available)||NSHeight(self.window.frame)>NSHeight(available)) {
            CGFloat fit=MIN(NSWidth(available)/MAX(1,content.width),
                            (NSHeight(available)-chrome)/MAX(1,content.height));
            [self.window setContentSize:NSMakeSize(floor(content.width*fit),floor(content.height*fit))];
        }
        // A saved frame from a larger/disconnected monitor must remain usable.
        [self.window setFrame:[self.window constrainFrameRect:self.window.frame toScreen:screen] display:NO];
    }
}
- (void)installWindowControls:(BOOL)running {
    while(self.window.titlebarAccessoryViewControllers.count)[self.window removeTitlebarAccessoryViewControllerAtIndex:0];
    NSToolbar *toolbar=[[NSToolbar alloc] initWithIdentifier:running?@"GuestRunning":@"GuestStopped"];
    toolbar.delegate=self;toolbar.displayMode=NSToolbarDisplayModeIconOnly;toolbar.allowsUserCustomization=NO;
    self.window.toolbar=toolbar;VIMApplyToolbarAppearance(self.window);
    if((self.window.styleMask&NSWindowStyleMaskFullScreen)&&[NSUserDefaults.standardUserDefaults boolForKey:@"VIMHideMenuBarInFullScreen"]) {
        self.restoreToolbarAfterFullScreen=YES;toolbar.visible=NO;
    }
}
- (BOOL)deviceToolbarExpanded {
    NSString *key=[@"VIMExpandedToolbar-" stringByAppendingString:SessionKey(self.machine)];
    NSNumber *saved=[NSUserDefaults.standardUserDefaults objectForKey:key];
    return saved?saved.boolValue:YES;
}
- (NSArray<NSToolbarItemIdentifier> *)toolbarDefaultItemIdentifiers:(NSToolbar *)toolbar {
    if(![self deviceToolbarExpanded])return @[NSToolbarFlexibleSpaceItemIdentifier,@"GuestExpand",@"GuestSettings"];
    return @[NSToolbarFlexibleSpaceItemIdentifier,@"GuestDevices",@"GuestExpand",@"GuestSettings"];
}
- (NSArray<NSToolbarItemIdentifier> *)toolbarAllowedItemIdentifiers:(NSToolbar *)toolbar {return [self toolbarDefaultItemIdentifiers:toolbar];}
- (NSToolbarItem *)toolbar:(NSToolbar *)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier willBeInsertedIntoToolbar:(BOOL)insert {
    NSToolbarItem *item=[self deviceToolbar:toolbar itemForIdentifier:identifier inserted:insert];
    if(@available(macOS 26.0,*))return item;
    // AppKit15 and earlier otherwise size standalone items differently from
    // the same symbols in an expanded item group (notably the Configure gear).
    if(item.image) {
        if([identifier isEqual:@"GuestSettings"]||[identifier isEqual:@"GuestExpand"])
            item.view=VIMToolbarButton(item.image,item.label,item.target,item.action);
    }
    return item;
}
- (NSToolbarItem *)deviceToolbar:(NSToolbar *)toolbar itemForIdentifier:(NSToolbarItemIdentifier)identifier inserted:(BOOL)insert {
    if([identifier isEqual:@"GuestDevices"]) {
        NSToolbarItemGroup *group=[[NSToolbarItemGroup alloc] initWithItemIdentifier:identifier];
        group.label=VIMLocalized(@"menu.devices", @"Devices");group.controlRepresentation=NSToolbarItemGroupControlRepresentationExpanded;group.bordered=YES;
        group.selectionMode=NSToolbarItemGroupSelectionModeMomentary;
        NSMutableArray *items=[NSMutableArray new];
        // SDL device selection is currently next-start only. Keep it in Sound
        // settings, not among controls that imply a live device change.
        for(NSString *child in @[@"GuestApps",@"GuestCPU",@"GuestMouse",@"GuestStats",@"GuestUSB",@"GuestOptical",@"GuestNetwork",@"GuestSharing",@"GuestControls"]) {
            if([child isEqual:@"GuestStats"]&&!VIMPerformanceHUDEnabled())continue;
            if([child isEqual:@"GuestMouse"]&&!self.machine.preMetalGuest)continue;
            [items addObject:[self toolbar:toolbar itemForItemIdentifier:child willBeInsertedIntoToolbar:NO]];
        }
        group.subitems=items;
        if(@available(macOS 26.0,*))return group;
        group.view=[[VIMDeviceToolbarControl alloc] initWithItems:items];
        NSMenuItem *overflow=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"menu.devices", @"Devices") action:nil keyEquivalent:@""];
        overflow.submenu=[NSMenu new];
        for(NSToolbarItem *child in items) {
            NSMenuItem *entry=[[NSMenuItem alloc] initWithTitle:child.label action:child.action keyEquivalent:@""];
            entry.target=child.target;entry.image=child.image;
            if([child isKindOfClass:NSMenuToolbarItem.class])entry.submenu=((NSMenuToolbarItem *)child).menu;
            [overflow.submenu addItem:entry];
        }
        group.menuFormRepresentation=overflow;return group;
    }
    if([identifier isEqual:@"GuestMouse"]) {
        BOOL relative=self.displayView.relativeMouseMode;
        NSToolbarItem *item=[[NSToolbarItem alloc] initWithItemIdentifier:identifier];
        item.label=relative?VIMLocalized(@"session.relative-mouse", @"Relative Mouse"):VIMLocalized(@"session.tablet-mouse", @"Tablet Mouse");
        item.toolTip=relative?VIMLocalized(@"session.using-a-relative-mouse-for-games-with-their-own-cursor", @"Using a relative mouse, for games with their own cursor or aim. Click to switch back to the tablet pointer for normal use."):
            VIMLocalized(@"session.using-the-absolute-tablet-pointer-for-normal-use-click-to", @"Using the absolute tablet pointer, for normal use. Click to switch to a relative mouse for games (⌘⇧M).");
        item.image=[NSImage imageWithSystemSymbolName:relative?@"computermouse.fill":@"computermouse" accessibilityDescription:item.label];
        item.target=self;item.action=@selector(toggleRelativeMouse:);return item;
    }
    if([identifier isEqual:@"GuestExpand"]) {
        BOOL expanded=[self deviceToolbarExpanded];
        NSToolbarItem *item=[[NSToolbarItem alloc] initWithItemIdentifier:identifier];item.label=expanded?VIMLocalized(@"session.hide-devices", @"Hide Devices"):VIMLocalized(@"session.show-devices", @"Show Devices");item.toolTip=item.label;
        item.image=[NSImage imageWithSystemSymbolName:expanded?@"chevron.left":@"chevron.down" accessibilityDescription:item.label];item.target=self;item.action=@selector(toggleDeviceToolbar:);return item;
    }
    NSDictionary *devices=@{@"GuestApps":@[VIMLocalized(@"menu.download-apps", @"Download Apps…"),@"appstore",@"downloadApps:"],@"GuestCPU":@[VIMLocalizedLabel(@"CPU & Memory"),@"cpu",@"showCPUSettings:"],@"GuestStats":@[VIMLocalized(@"session.performance", @"Performance"),@"speedometer",@"togglePerformanceHUD:"],@"GuestSharing":@[VIMLocalized(@"session.shared-folders", @"Shared Folders"),@"folder",@"showSharingSettings:"]};
    NSArray *device=devices[identifier];if(device){NSToolbarItem *item=[[NSToolbarItem alloc] initWithItemIdentifier:identifier];item.label=device[0];item.toolTip=device[0];item.image=[identifier isEqual:@"GuestApps"]?VIMAppsSymbolImage():[NSImage imageWithSystemSymbolName:device[1] accessibilityDescription:device[0]];item.target=self;item.action=NSSelectorFromString(device[2]);return item;}
    if([identifier isEqual:@"GuestOptical"]) {
        NSMenuToolbarItem *item=[[NSMenuToolbarItem alloc] initWithItemIdentifier:identifier];item.label=VIMLocalizedLabel(@"CD/DVD");item.toolTip=item.label;item.image=[NSImage imageWithSystemSymbolName:@"opticaldisc" accessibilityDescription:nil];
        item.showsIndicator=NO;
        item.menu=WithToolbarMenuTitle([self deviceMenuForKind:@"CD/DVD"],@"CD/DVD");return item;
    }
    if([identifier isEqual:@"GuestNetwork"]||[identifier isEqual:@"GuestAudio"]) {
        BOOL network=[identifier isEqual:@"GuestNetwork"];
        NSMenuToolbarItem *item=[[NSMenuToolbarItem alloc] initWithItemIdentifier:identifier];item.label=VIMLocalizedLabel(network?@"Network":@"Sound");item.toolTip=item.label;
        item.showsIndicator=NO;
        item.image=[NSImage imageWithSystemSymbolName:network?@"network":@"speaker.wave.2" accessibilityDescription:nil];item.menu=WithToolbarMenuTitle([self deviceMenuForKind:network?@"Network":@"Sound Output"],item.label);return item;
    }
    if([identifier isEqual:@"GuestUSB"]) {
        NSMenuToolbarItem *item=[[NSMenuToolbarItem alloc] initWithItemIdentifier:identifier];item.label=VIMLocalizedLabel(@"USB");item.toolTip=VIMLocalized(@"session.connect-usb-devices-to-this-mac", @"Connect USB devices to this Mac");
        item.showsIndicator=NO;
        item.image=VIMSystemSymbolImage(@"cable.connector",@"USB");
        item.menu=WithToolbarMenuTitle([self deviceMenuForKind:@"USB"],@"USB");return item;
    }
    if([identifier isEqual:@"GuestControls"]) {
        NSMenuToolbarItem *controls=[[NSMenuToolbarItem alloc] initWithItemIdentifier:identifier];controls.label=VIMLocalized(@"ui.controls", @"Controls");controls.toolTip=VIMLocalized(@"session.control-this-mac", @"Control this Mac");
        controls.showsIndicator=NO;
        controls.image=[NSImage imageWithSystemSymbolName:@"power" accessibilityDescription:nil];
        NSMenu *menu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"ui.controls", @"Controls")];
        NSArray *titles=@[VIMLocalized(@"menu.suspend", @"Suspend"),VIMLocalized(@"menu.shut-down", @"Shut Down"),VIMLocalized(@"menu.reset", @"Reset…"),VIMLocalized(@"session.force-stop", @"Force Stop…")];
        NSArray *actions=@[NSStringFromSelector(@selector(suspendMachine:)),NSStringFromSelector(@selector(shutdown:)),NSStringFromSelector(@selector(resetMachine:)),NSStringFromSelector(@selector(forceStop:))];
        for(NSUInteger i=0;i<titles.count;i++){
            if(!VIMSuspendResumeEnabled()&&[actions[i] isEqual:NSStringFromSelector(@selector(suspendMachine:))])continue;
            NSMenuItem *item=[[NSMenuItem alloc] initWithTitle:titles[i] action:NSSelectorFromString(actions[i]) keyEquivalent:@""];item.target=self;[menu addItem:item];
        }
        if(self.machine.preMetalGuest) {
            [menu addItem:NSMenuItem.separatorItem];
            NSMenuItem *relativeMouse=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"session.relative-mouse-for-games", @"Relative Mouse (for Games)") action:@selector(toggleRelativeMouse:) keyEquivalent:@"m"];
            relativeMouse.keyEquivalentModifierMask=NSEventModifierFlagCommand|NSEventModifierFlagShift;
            relativeMouse.target=self;relativeMouse.state=self.displayView.relativeMouseMode?NSControlStateValueOn:NSControlStateValueOff;[menu addItem:relativeMouse];
        }
        menu.delegate=self;controls.menu=menu;return controls;
    }
    NSToolbarItem *gear=[[NSToolbarItem alloc] initWithItemIdentifier:identifier];gear.label=VIMLocalized(@"ui.configure.label", @"Configure");gear.toolTip=VIMLocalized(@"session.configure-this-mac", @"Configure this Mac");
    gear.image=[NSImage imageWithSystemSymbolName:@"gearshape" accessibilityDescription:nil];gear.target=self;gear.action=@selector(configureMachine:);return gear;
}
- (void)showStoppedScreen {
    [self ensureWindow];[self installWindowControls:NO];self.window.subtitle=@"";
    self.displayMode=VIMDisplayMode(self.machine.editableConfiguration);self.retinaEnabled=![self.displayMode isEqual:@"scaled"];
    VIMStoppedMacView *content=[[VIMStoppedMacView alloc] initWithGuest:self.machine.guest name:self.machine.name target:self action:@selector(startAgain:)];
    self.window.contentView=content;
    self.window.minSize=NSMakeSize(440,320);self.window.maxSize=NSMakeSize(100000,100000);
    [self.window makeFirstResponder:content.playButton];
}
+ (NSDictionary *)inspectToolbarForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    [session.window displayIfNeeded];
    VIMDeviceToolbarControl *control=nil;
    for(NSToolbarItem *item in session.window.toolbar.items)
        if([item.view isKindOfClass:VIMDeviceToolbarControl.class])control=(id)item.view;
    if(!control)return @{@"NativeToolbar":@YES,@"Style":@(session.window.toolbarStyle)};
    NSUInteger menus=0;NSMutableArray *symbols=[NSMutableArray new];
    for(NSToolbarItem *item in control.items) {
        if([item isKindOfClass:NSMenuToolbarItem.class]&&((NSMenuToolbarItem *)item).menu)menus++;
        if(item.image)[symbols addObject:@{@"Item":item.itemIdentifier,@"Size":NSStringFromSize(item.image.size),@"Alignment":NSStringFromRect(item.image.alignmentRect)}];
    }
    BOOL images=VIMSystemSymbolImage(@"cable.connector",nil)&&VIMSystemSymbolImage(@"power.circle",nil);
    return @{@"NativeToolbar":@NO,@"MenusWired":@(menus),@"SymbolFallbacks":@(images),@"Symbols":symbols,
        @"Style":@(session.window.toolbarStyle),@"ControlSize":NSStringFromSize(control.bounds.size),
        @"IntrinsicSize":NSStringFromSize(control.intrinsicContentSize),@"GuestRunning":@(session.task.running)};
}
+ (BOOL)openMachine:(VIMMachine *)machine error:(NSError **)error {
    return [self requestMachine:machine operation:VIMBootStart error:error];
}
+ (BOOL)prepareMachine:(VIMMachine *)machine error:(NSError **)error {
    return [self requestMachine:machine operation:VIMBootPrepare error:error];
}
+ (BOOL)installMachine:(VIMMachine *)machine error:(NSError **)error {
    return [self requestMachine:machine operation:VIMBootInstall error:error];
}
+ (BOOL)repairMachine:(VIMMachine *)machine error:(NSError **)error {
    return [self requestMachine:machine operation:VIMBootRepair error:error];
}
+ (BOOL)performBootOperation:(VIMBootOperation)operation machine:(VIMMachine *)machine error:(NSError **)error {
    if([VIMDiskMaintenance isMaintainingPackage:machine.URL]) {
        if(error)*error=VIMSessionError(VIMLocalized(@"diskmaintenance.wait-for-this-mac-s-disk-maintenance-to-finish-before-starting-it", @"Wait for this Mac’s disk maintenance to finish before starting it."));return NO;
    }
    if([VIMSnapshotManager isBusyForPackage:machine.URL]) {
        if(error)*error=VIMSessionError(VIMLocalized(@"snapshots.wait-before-starting", @"Wait for this Mac’s snapshot operation to finish before starting it."));return NO;
    }
    switch(operation) {
        case VIMBootStart:return [self openMachineAfterHostCheck:machine error:error];
        case VIMBootPrepare:return [self prepareMachineAfterHostCheck:machine error:error];
        case VIMBootInstall:return [self installMachineAfterHostCheck:machine error:error];
        case VIMBootRepair:return [self repairMachineAfterHostCheck:machine error:error];
    }
    return NO;
}
+ (BOOL)requestMachine:(VIMMachine *)machine operation:(VIMBootOperation)operation error:(NSError **)error {
    NSAssert(NSThread.isMainThread,@"Session UI is main-thread owned");
    if(!VIMGuestRequiresPVGHostSupport(machine.guest))
        return [self performBootOperation:operation machine:machine error:error];
    NSString *notice=VIMHostUpdateNoticeForGuest(NSProcessInfo.processInfo.operatingSystemVersion,machine.guest);
    if(notice){VIMPresentHostUpdateRequiredAlert(notice,sessions[SessionKey(machine)].window?:NSApp.mainWindow);return YES;}
    return [self performBootOperation:operation machine:machine error:error];
}
+ (BOOL)openMachineAfterHostCheck:(VIMMachine *)machine error:(NSError **)error {
    NSAssert(NSThread.isMainThread,@"Session UI is main-thread owned");
    if(![machine applyPendingChanges:error])return NO;
    machine=[VIMMachine loadURL:machine.URL error:error];if(!machine)return NO;
    if(!sessions)sessions=[NSMutableDictionary dictionary];
    NSString *key=SessionKey(machine);
    VIMSession *existing=sessions[key];
    if(existing.task.running||existing.networkStarting) { [existing showWindow:nil];[existing.window makeKeyAndOrderFront:nil];return YES; }
    NSError *cleanupError=nil;
    [machine retryInstallerCleanup:&cleanupError];
    // Cleanup may have retired routing even when deletion failed. Reload before
    // constructing arguments so a stale library model cannot remount the ISO.
    machine=[VIMMachine loadURL:machine.URL error:error];if(!machine)return NO;
    // Each boot owns fresh asynchronous transports; only the native window is
    // transferred, so callbacks from an old boot cannot mutate the new one.
    VIMSession *session=[[self alloc] initWithWindow:existing.window];session.machine=machine;
    if(![VIMNetworkMode(machine.configuration) isEqual:@"shared"]) {
        session.networkClient=[VIMNetworkClient new];session.networkStarting=YES;
        if(existing)existing.window=nil;sessions[key]=session;[session showStoppedScreen];
        NSString *bridge=machine.configuration[@"BridgeInterface"];
        if(!bridge.length)bridge=VIMNetworkDefaultBridge()?:@"";
        [session.networkClient startMode:VIMNetworkMode(machine.configuration) bridge:bridge completion:^(NSError *failure){
            if(!session.networkStarting)return;session.networkStarting=NO;
            if(!failure&&[session launch:&failure])return;
            [session cleanUp];[session showStoppedScreen];if(failure)VIMPresentError(failure,session.window);
        }];return YES;
    }
    if(![session launch:error]){if(existing)[session showStoppedScreen];return NO;}
    if(existing){existing.window=nil;session.window.windowController=session;session.window.delegate=session;}
    if(cleanupError) {
        session.guestStatus.stringValue=[NSString stringWithFormat:VIMLocalized(@"session.installer-cleanup-pending", @"Installer cleanup pending: %@"),cleanupError.localizedDescription];
        [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Cleanup retry: %@\n",cleanupError.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
    }
    sessions[key]=session;
    NSMutableDictionary *opened=[[NSUserDefaults.standardUserDefaults dictionaryForKey:@"VIMLastOpened"] mutableCopy]?:[NSMutableDictionary dictionary];opened[SessionKey(machine)]=NSDate.date;[NSUserDefaults.standardUserDefaults setObject:opened forKey:@"VIMLastOpened"];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];return YES;
}
+ (BOOL)hasRunningMachines {
    for(VIMSession *session in sessions.allValues)if(session.task.running||session.networkStarting)return YES;
    return NO;
}
+ (BOOL)isRunningMachine:(VIMMachine *)machine {
    return sessions[SessionKey(machine)].task.running;
}
+ (void)enableGuestRemoteLogin:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running||session.preparing||session.guestPending||session.diagnosticPending||session.preparationRequested) {
        completion(VIMSessionError(VIMLocalized(@"session.start-this-mac-and-wait-for-setup-to-finish-then", @"Start this Mac and wait for setup to finish, then try again. You can also enable Remote Login in the virtual Mac’s Sharing preferences.")));return;
    }
    session.guestPending=YES;
    void (^finish)(NSError *)=^(NSError *error){
        session.guestPending=NO;
        // The one-shot readiness timer may have fired while this user action
        // owned the agent. Resume the production loop, including verification.
        [session refreshGuestStatus];completion(error);
    };
    [session.guestAgent connectWithCompletion:^(NSError *error){
        if(error){finish(error);return;}
        [session.guestAgent runExecutable:@"/usr/sbin/systemsetup" arguments:@[@"-setremotelogin",@"on"] timeout:30 completion:^(NSDictionary *result,NSError *failure){
            if(failure||![result[@"exitcode"] isEqual:@0]) {
                finish(failure?:VIMSessionError(VIMLocalized(@"session.macos-could-not-enable-remote-login-automatically-in-the-virtual", @"macOS could not enable Remote Login automatically. In the virtual Mac, open System Preferences → Sharing and select Remote Login.")));return;
            }
            // systemsetup can print an authorization failure yet exit zero.
            // Confirm the actual setting rather than trusting its exit code.
            [session.guestAgent runExecutable:@"/usr/sbin/systemsetup" arguments:@[@"-getremotelogin"] timeout:15 completion:^(NSDictionary *check,NSError *checkError){
                NSString *text=[[NSString alloc] initWithData:check[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding];
                BOOL enabled=[check[@"exitcode"] isEqual:@0]&&text.length&&[text rangeOfString:@"Remote Login: On"].location!=NSNotFound;
                finish(checkError?:(!enabled?VIMSessionError(VIMLocalized(@"session.remote-login-is-still-off-enable-it-in-the-virtual", @"Remote Login is still off. Enable it in the virtual Mac’s System Preferences → Sharing; macOS may require your approval there.")):nil));
            }];
        }];
    }];
}
+ (NSString *)statusForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    if(session.task.running) {
        if([session.lastRunState isEqual:@"suspended"])return VIMLocalized(@"session.sleeping", @"Sleeping");
        if([session.lastRunState isEqual:@"paused"])return VIMLocalized(@"session.paused", @"Paused");
        BOOL installing=machine.preMetalGuest?![machine.configuration[@"InstallState"]?:@"installed" isEqual:@"installed"]:machine.requiresInstallerDisplay;
        return installing?VIMLocalized(@"session.installing-macos", @"Installing macOS"):VIMLocalized(@"session.running", @"Running");
    }
    if(machine.hasSavedState)return VIMLocalized(@"session.suspended", @"Suspended");
    BOOL installing=machine.preMetalGuest?![machine.configuration[@"InstallState"]?:@"installed" isEqual:@"installed"]:machine.requiresInstallerDisplay;
    return installing?VIMLocalized(@"session.installation-in-progress", @"Installation in progress"):VIMLocalized(@"session.shut-down", @"Shut down");
}
+ (void)openGuestPreferences:(NSString *)pane machine:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running||session.preparing||session.guestPending||session.diagnosticPending||session.preparationRequested) {
        completion(VIMSessionError(VIMLocalized(@"session.start-this-mac-sign-in-and-wait-for-setup-to", @"Start this Mac, sign in and wait for setup to finish, then try again. You can also open System Preferences inside the virtual Mac.")));return;
    }
    session.guestPending=YES;
    void (^finish)(NSError *)=^(NSError *error){session.guestPending=NO;[session refreshGuestStatus];completion(error);};
    [session.guestAgent connectWithCompletion:^(NSError *error){
        if(error){finish(error);return;}
        [session.guestAgent openPreferencesPane:pane completion:finish];
    }];
}
+ (void)openHostConnection:(NSURL *)URL inMachine:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running){completion(VIMSessionError(VIMLocalized(@"session.start-the-virtual-mac-and-sign-in-to-its-desktop", @"Start the virtual Mac and sign in to its desktop, then try again.")));return;}
    NSString *host=[self networkDetailsForMachine:machine][@"HostAddress"];
    if(!host.length||![URL.host isEqual:host]){completion(VIMSessionError(VIMLocalized(@"session.this-mac-s-network-address-changed-reopen-file-sharing-or", @"This Mac’s network address changed. Reopen File Sharing or Remote Login and try again.")));return;}
    if(session.pendingHostConnectionURL){completion(VIMSessionError(VIMLocalized(@"session.a-connection-is-already-waiting-to-open-in-this-virtual", @"A connection is already waiting to open in this virtual Mac.")));return;}
    session.pendingHostConnectionURL=URL;session.pendingHostConnectionCompletion=completion;
    [session servicePendingHostConnection];
}
- (void)servicePendingHostConnection {
    if(!self.pendingHostConnectionURL||!self.task.running||self.preparing||self.guestPending||self.diagnosticPending||
       self.preparationRequested||self.bootPolicyPending||self.clipboardPending||self.dropPending||
       [@[@"paused",@"suspended"] containsObject:self.lastRunState])return;
    NSURL *URL=self.pendingHostConnectionURL;void (^completion)(NSError *)=self.pendingHostConnectionCompletion;
    self.pendingHostConnectionURL=nil;self.pendingHostConnectionCompletion=nil;
    NSString *host=[VIMSession networkDetailsForMachine:self.machine][@"HostAddress"];
    if(!host.length||![URL.host isEqual:host]){
        completion(VIMSessionError(VIMLocalized(@"session.this-mac-s-network-address-changed-reopen-file-sharing-or", @"This Mac’s network address changed. Reopen File Sharing or Remote Login and try again.")));return;
    }
    self.guestPending=YES;
    void (^finish)(NSError *)=^(NSError *error){self.guestPending=NO;[self refreshGuestStatus];completion(error);};
    [self.guestAgent connectWithCompletion:^(NSError *error){if(error){finish(error);return;}[self.guestAgent openHostConnection:URL completion:finish];}];
}
+ (BOOL)prepareMachineAfterHostCheck:(VIMMachine *)machine error:(NSError **)error {
    if(!VIMIsModernGuest(machine.guest)) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.guest-preparation-supports-mojave-catalina-and-big-sur", @"Guest preparation supports Mojave, Catalina and Big Sur."));return NO;
    }
    if(![self openMachineAfterHostCheck:machine error:error])return NO;
    VIMSession *session=sessions[SessionKey(machine)];
    if(session.preparing||session.preparationRequested){if(error)*error=VIMSessionError(VIMLocalized(@"session.guest-preparation-is-already-active", @"Guest preparation is already active."));return NO;}
    session.preparationRequested=YES;[session refreshGuestStatus];return YES;
}
+ (void)stopAll { for(VIMSession *session in sessions.allValues){if(session.networkStarting){[session cleanUp];[session showStoppedScreen];}if(session.task.running){session.forceResetRequested=NO;session.relaunchForGraphics=NO;session.relaunchForGuestReboot=NO;session.shutdownRequested=YES;VIMForceTerminateTask(session.task);}} }
+ (NSArray<NSString *> *)runningMachineNames {
    NSMutableArray *names=[NSMutableArray array];for(VIMSession *session in sessions.allValues)if(session.task.running)[names addObject:session.machine.name];return names;
}
+ (void)requestShutdownAll {
    for(VIMSession *session in sessions.allValues)if(session.networkStarting){[session cleanUp];[session showStoppedScreen];}
    for(VIMSession *session in sessions.allValues)if(session.task.running&&!session.preparing&&!session.relaunchForGraphics)[session shutdown:self];
}
+ (BOOL)installMachineAfterHostCheck:(VIMMachine *)machine error:(NSError **)error {
    if(machine.preMetalGuest) {
        // The native installer/bootstrap coordinator is created by launch.
        // Do not send these guests through the newer PVG preparation agent.
        if([machine.configuration[@"InstallState"] isEqual:@"installed"]) {
            if(error)*error=VIMSessionError(VIMLocalized(@"session.this-mac-is-already-installed-start-it-to-check-and", @"This Mac is already installed. Start it to check and repair its graphics support automatically."));return NO;
        }
        return [self openMachineAfterHostCheck:machine error:error];
    }
    NSURL *journal=[machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
    if([NSFileManager.defaultManager fileExistsAtPath:journal.path]) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.an-installation-record-already-exists-check-its-saved-outcome-before", @"An installation record already exists. Check its saved outcome before starting another installation."));return NO;
    }
    if(![self prepareMachineAfterHostCheck:machine error:error])return NO;
    sessions[SessionKey(machine)].installationRequested=YES;
    return YES;
}
+ (BOOL)repairMachineAfterHostCheck:(VIMMachine *)machine error:(NSError **)error {
    if(!VIMIsModernGuest(machine.guest)) {
        if(error)*error=VIMSessionError(VIMLocalized(@"vimsession.repair-supports-macos-mojave-and-later", @"Repair supports macOS Mojave and later."));return NO;
    }
    if(![self openMachineAfterHostCheck:machine error:error])return NO;
    VIMSession *session=sessions[SessionKey(machine)];
    if(session.preparing||session.preparationRequested||session.repairRequested) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.guest-setup-is-already-active", @"Guest setup is already active."));return NO;
    }
    session.repairRequested=YES;session.explicitRepair=YES;[session refreshGuestStatus];return YES;
}
- (BOOL)launch:(NSError **)error {
    NSString *installer=self.machine.configuration[@"InstallerMedia"];
    NSURL *installerURL=nil;
    if(installer.length) {
        NSURL *sharedInstaller=self.machine.sharedInstallerURL;
        installerURL=sharedInstaller?:[self.machine.URL URLByAppendingPathComponent:installer];
        struct stat media;
        if(sharedInstaller&&lstat(installerURL.fileSystemRepresentation,&media)&&errno==ENOENT) {
            if(error)*error=VIMSessionError([NSString stringWithFormat:
                VIMLocalized(@"session.shared-installer-not-found-at-path", @"The installer for this Mac couldn’t be found at:\n\n%@"),installer]);
            return NO;
        }
        if(![VIMInstallerAssembly validatePreparedMedia:installerURL guest:self.machine.guest error:error])return NO;
    }
    // Development root is an explicit debug preference, never an implicit
    // dependency on a developer's checkout in the shipping app.
    NSString *root=VIMDevelopmentSourceRoot();
#if defined(__arm64__)
    BOOL appleSilicon=YES;
#else
    BOOL appleSilicon=NO;
    int translated=0;size_t translatedSize=sizeof(translated);
    if(sysctlbyname("sysctl.proc_translated",&translated,&translatedSize,NULL,0)==0&&translated) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.open-the-apple-silicon-version-of-virtual-intel-mac-the", @"Open the Apple silicon version of Virtual Intel Mac. The Intel app cannot use hardware virtualization through Rosetta."));
        return NO;
    }
#endif
    // Explicit development qualification of recovery/update environments that
    // do not contain the installed system's graphics support. This never edits
    // the VM receipt or discards its verified graphics transaction.
    BOOL installerDisplay=self.machine.requiresInstallerDisplayForBoot||
        [NSProcessInfo.processInfo.arguments containsObject:@"--installer-display"];
    BOOL openGLSVGA=self.machine.preMetalGuest&&
        [self.machine.configuration[@"LegacyDisplayAdapter"] isEqual:@"vmware"]&&
        !self.machine.requiresStandardVGAForUpdate;
    BOOL openGLDirectDisplay=openGLSVGA&&self.machine.passthroughOpenGLEnabled;
    NSString *qemu=[root stringByAppendingPathComponent:installerDisplay?
        @"artifacts/host-arm64/qemu-arm64-app-installer":@"artifacts/host-arm64/qemu-arm64-alternate-lookup-v2"];
    NSString *donor=[root stringByAppendingPathComponent:@"artifacts/host-arm64/donor-v2/Out/System/Library/Frameworks/ParavirtualizedGraphics.framework/Versions/A/ParavirtualizedGraphics"];
    NSString *bios=[root stringByAppendingPathComponent:@"vendor/qemu/pc-bios"];
    // Native ARM64 Mojave AIR repair loads Apple's GPUCompiler libLLVM directly
    // from the host dyld shared cache via dlopen() (not on disk for stat()).
    NSString *llvm=@"/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/Current/Libraries/libLLVM.dylib";
    if(!appleSilicon) {
        qemu=[root stringByAppendingPathComponent:@"artifacts/host-intel/qemu-system-x86_64-app"];
    }
    if(!root.length) {
        NSString *runtime=[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime"];
        qemu=[runtime stringByAppendingPathComponent:@"bin/qemu-system-x86_64"];
        donor=[runtime stringByAppendingPathComponent:@"Donor/ParavirtualizedGraphics.framework/Versions/A/ParavirtualizedGraphics"];
        bios=[runtime stringByAppendingPathComponent:@"pc-bios"];
    }
    NSString *developmentQEMU=nil,*developmentError=nil;
    if(!VIMDevelopmentQEMUForMachine(NSProcessInfo.processInfo.arguments,self.machine.URL,
                                    &developmentQEMU,&developmentError)) {
        if(error)*error=VIMSessionError(developmentError);
        [self cleanUp];return NO;
    }
    if(developmentQEMU)qemu=developmentQEMU;
    // Mojave's optional GL command transport never replaces PVG's display
    // device. The development argument may override only its QEMU executable.
    NSArray *headlessArguments=NSProcessInfo.processInfo.arguments;
    NSUInteger headlessIndex=[headlessArguments indexOfObject:@"--development-headless-opengl-qemu"];
    BOOL headlessOpenGL=[self.machine.guest isEqual:@"mojave"]&&!installerDisplay&&self.machine.passthroughOpenGLEnabled;
    if(headlessIndex!=NSNotFound) {
        NSString *candidate=headlessIndex+1<headlessArguments.count?headlessArguments[headlessIndex+1]:nil;
        if(![self.machine.guest isEqual:@"mojave"]||installerDisplay||!candidate.isAbsolutePath||
           ![NSFileManager.defaultManager isExecutableFileAtPath:candidate]) {
            if(error)*error=VIMSessionError(@"Headless OpenGL development requires an installed Mojave guest and an absolute QEMU executable path.");
            [self cleanUp];return NO;
        }
        qemu=candidate;
    }
    // Apple Silicon runs PVG in-process from the patched 4 KiB-geometry ARM64
    // ParavirtualizedGraphics donor framework (no Rosetta, no helper process).
    // Intel hosts use in-process system ParavirtualizedGraphics directly.
    BOOL extractedDonor=appleSilicon;
    if(!extractedDonor)donor=@"/System/Library/Frameworks/ParavirtualizedGraphics.framework/Versions/A/ParavirtualizedGraphics";
    BOOL mojave=[self.machine.guest isEqual:@"mojave"];
    NSArray *required=installerDisplay?@[qemu,bios]:(appleSilicon?@[qemu,donor,bios]:@[qemu,bios]);
    for(NSString *path in required)if(![NSFileManager.defaultManager fileExistsAtPath:path]) {
        if(error)*error=VIMSessionError([VIMLocalized(@"session.missing-runtime-resource", @"Missing runtime resource: ") stringByAppendingString:path]);return NO;
    }
    // Keep the lock file in place: unlinking it would allow two processes to
    // lock different inodes for the same package. Do not follow a planted link.
    NSURL *lockURL=[self.machine.URL URLByAppendingPathComponent:@"State/Session.lock"];
    self.machineLock=open(lockURL.fileSystemRepresentation,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat lockInfo;
    if(self.machineLock<0||fstat(self.machineLock,&lockInfo)||!S_ISREG(lockInfo.st_mode)||
       lockInfo.st_nlink!=1||flock(self.machineLock,LOCK_EX|LOCK_NB)) {
        if(self.machineLock>=0)close(self.machineLock);self.machineLock=-1;
        if(error)*error=VIMSessionError(VIMLocalized(@"session.this-mac-is-already-in-use-or-its-session-lock", @"This Mac is already in use, or its session lock could not be opened. Close its other session before starting it here."));
        return NO;
    }
    char directory[]="/tmp/vim-session.XXXXXX";
    if(!mkdtemp(directory)) {
        close(self.machineLock);self.machineLock=-1;
        if(error)*error=VIMSessionError(VIMLocalized(@"session.could-not-create-the-vm-session-directory", @"Could not create the VM session directory."));return NO;
    }
    self.runtimeDirectory=@(directory);
    [self ensureWindow];self.window.title=self.machine.name;self.window.contentView=[NSView new];
    NSView *content=self.window.contentView;
    self.displayView=[[VIMMetalView alloc] initWithFrame:NSZeroRect];self.displayView.translatesAutoresizingMaskIntoConstraints=NO;
    NSString *keyboardLayout=VIMHostKeyboardLayout();
    self.displayView.appleISOKeyboard=[keyboardLayout isEqual:@"iso"];
    self.displayView.guestHasNaturalScrolling=![@[@"tiger",@"leopard",@"snowleopard"] containsObject:self.machine.guest];
    self.displayView.trackpadEnabled=(VIMTrackpadModelForGuest(self.machine.guest)!=nil);
    // Apply this to the new view, not the view from the previous launch.
    // VGA draws its cursor into the frame and cannot receive PVG power messages.
    self.displayView.softwareCursor=installerDisplay&&!openGLDirectDisplay;
    self.displayView.nearestNeighborScaling=[self.displayScalingFilter isEqual:@"nearest"];
    self.displayView.colorSpaceMode=VIMDisplayColorSpace(self.machine.editableConfiguration);
    self.displayView.pointerNormalizedRect=CGRectMake(0,0,1,1);
    if(VIMDragAndDropEnabled()) {
        __weak VIMSession *dropWeakSelf=self;
        self.displayView.fileDropHandler=^(NSArray<NSURL *> *urls,CGPoint normalizedPoint){
            [dropWeakSelf handleDroppedHostFiles:urls atNormalizedPoint:normalizedPoint];
        };
        [self.displayView registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    }
    self.status=[NSTextField labelWithString:VIMLocalized(@"session.starting", @"Starting…")];self.status.textColor=NSColor.secondaryLabelColor;
    self.guestStatus=[NSTextField labelWithString:VIMLocalized(@"session.waiting-for-macos", @"Waiting for macOS…")];
    self.guestStatus.textColor=NSColor.secondaryLabelColor;
    self.guestStatus.lineBreakMode=NSLineBreakByTruncatingTail;
    self.shutdownButton=[NSButton buttonWithTitle:VIMLocalized(@"menu.shut-down", @"Shut Down") target:self action:@selector(shutdown:)];self.shutdownButton.enabled=NO;
    // Status labels remain diagnostic models, not permanent guest chrome.
    [content addSubview:self.displayView];
    [NSLayoutConstraint activateConstraints:@[
        [self.displayView.leadingAnchor constraintEqualToAnchor:content.leadingAnchor],
        [self.displayView.trailingAnchor constraintEqualToAnchor:content.trailingAnchor],
        [self.displayView.topAnchor constraintEqualToAnchor:content.topAnchor],
        [self.displayView.bottomAnchor constraintEqualToAnchor:content.bottomAnchor]]];
    self.previewSetupNotice=[NSUserDefaults.standardUserDefaults boolForKey:@"VIMDebugShowSetupNotice"];
    self.closedSetupNoticeHeading=nil;
    if(self.previewSetupNotice)[self showSetupNoticeAutomatic:YES automaticLogin:YES restarting:NO];
    [self installWindowControls:YES];
    // ensureWindow restored the last frame or chose a screen-fitted default.
    // Keep it even during installer/first-boot display handoff. Its fixed
    // 1280x800 framebuffer is scaled by the view, not a reason to overwrite
    // the user's saved window size/position on every unaccelerated launch.
    self.stateLabel=[NSTextField wrappingLabelWithString:@""];self.stateLabel.textColor=NSColor.whiteColor;self.stateLabel.alignment=NSTextAlignmentCenter;
    self.stateAction=[NSButton buttonWithTitle:VIMLocalized(@"library.start", @"Start") target:self action:@selector(startAgain:)];
    self.statePanel=[NSStackView stackViewWithViews:@[self.stateLabel,self.stateAction]];self.statePanel.orientation=NSUserInterfaceLayoutOrientationVertical;self.statePanel.spacing=16;self.statePanel.hidden=YES;
    self.statePanel.translatesAutoresizingMaskIntoConstraints=NO;[content addSubview:self.statePanel];
    [NSLayoutConstraint activateConstraints:@[[self.statePanel.centerXAnchor constraintEqualToAnchor:content.centerXAnchor],[self.statePanel.centerYAnchor constraintEqualToAnchor:content.centerYAnchor],[self.statePanel.widthAnchor constraintLessThanOrEqualToConstant:400]]];
    __weak VIMSession *weakSelf=self;
    self.displayConnection=[[VIMDisplayConnection alloc] initWithView:self.displayView failure:^(NSError *failure) {
        VIMSession *session=weakSelf;if(session.task.running)session.status.stringValue=failure.localizedDescription;
    } error:error];
    if(!self.displayConnection) { [self cleanUp];return NO; }
    // External renderer: authenticate its exact PID before launch.
    // In-process OpenGL instead authenticates the spawned QEMU below,
    // while the guest remains paused. No arbitrary first-peer authentication.
    NSString *rendererPID=NSProcessInfo.processInfo.environment[@"VIM_OPENGL_RENDERER_PID"];
    NSString *inprocessLibrary=NSProcessInfo.processInfo.environment[@"VIM_PASSTHROUGH_OPENGL_INPROCESS_LIBRARY"];
    if(headlessOpenGL&&!inprocessLibrary.length)
        inprocessLibrary=[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/bin/libVIMPassthroughOpenGLHost.dylib"];
    if(openGLDirectDisplay && !inprocessLibrary && !rendererPID.length) {
        NSString *bundled=[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/bin/libVIMPassthroughOpenGLHost.dylib"];
        if([NSFileManager.defaultManager isReadableFileAtPath:bundled])inprocessLibrary=bundled;
    }
    BOOL openGLInprocess=openGLDirectDisplay && inprocessLibrary!=nil;
    if(openGLInprocess && (!inprocessLibrary.isAbsolutePath ||
        ![NSFileManager.defaultManager isReadableFileAtPath:inprocessLibrary])) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.the-opengl-graphics-library-is-missing-or-unreadable", @"The OpenGL graphics library is missing or unreadable."));
        [self cleanUp];return NO;
    }
    if(openGLDirectDisplay && !openGLInprocess && rendererPID.length) {
        int pid=0;NSScanner *scanner=[NSScanner scannerWithString:rendererPID];
        NSError *surfaceError=nil;
        if(![scanner scanInt:&pid] || !scanner.isAtEnd || pid<=0 ||
           !VIMPrepareOpenGLSurfaceEndpoint(self.displayConnection,pid,self.runtimeDirectory,&surfaceError)) {
            if(error)*error=surfaceError?:VIMSessionError(VIMLocalized(@"session.the-opengl-renderer-could-not-be-connected", @"The OpenGL renderer could not be connected."));
            [self cleanUp];return NO;
        }
    }
    self.displayMode=installerDisplay?@"scaled":VIMDisplayMode(self.machine.configuration);self.retinaEnabled=![self.displayMode isEqual:@"scaled"];
    [content layoutSubtreeIfNeeded];
    CGFloat initialScale=[self.displayMode isEqual:@"retina"]?2:(self.retinaEnabled?self.window.backingScaleFactor:1);
    NSSize initialPixels=VIMRequestedGuestPixelSizeWithin(self.displayView.bounds.size,initialScale,
        self.machine.preMetalGuest,[self.displayMode isEqual:@"retina"],NO,self.machine.guestDisplayMaxWidth);
    // A fresh Big Sur WindowServer can compose correctly while the first
    // high-resolution PVG scanout remains black on Apple silicon. Starting
    // with a distinct boot mode makes the verified console selection a real
    // mode change, so the display channel receives a new scanout. Keep the
    // user's requested mode and graphics backend throughout.
    self.hostAssemblyDisplayBootstrap=appleSilicon&&!installerDisplay&&[self.machine.guest isEqual:@"bigsur"]&&
        self.machine.hasHostStagedAssistantGraphics;
    if(self.hostAssemblyDisplayBootstrap)
        initialPixels=NSEqualSizes(initialPixels,NSMakeSize(1280,800))?NSMakeSize(1024,768):NSMakeSize(1280,800);
    // Queue before connection: in-process PVG receives the window size as
    // soon as its private display channel opens.
    if(!installerDisplay)[self.displayConnection requestWidth:initialPixels.width height:initialPixels.height
        density:self.machine.preMetalGuest?([self.displayMode isEqual:@"retina"]?2:1):0];
    if(!installerDisplay&&!self.machine.preMetalGuest&&VIMDisplayCount(self.machine.configuration)>=2) {
        NSRect primaryFrame=self.window.frame;
        NSRect secondFrame=NSMakeRect(NSMaxX(primaryFrame)+24,primaryFrame.origin.y,
            MAX(800,NSWidth(primaryFrame)),MAX(500,NSHeight(primaryFrame)));
        if(NSScreen.screens.count>1) {
            NSRect ext=NSScreen.screens[1].visibleFrame;
            secondFrame=NSMakeRect(ext.origin.x+40,ext.origin.y+40,
                MIN(NSWidth(ext)-80,MAX(1024,NSWidth(primaryFrame))),
                MIN(NSHeight(ext)-80,MAX(640,NSHeight(primaryFrame))));
        }
        NSWindow *win=[[NSWindow alloc] initWithContentRect:secondFrame
            styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskResizable|NSWindowStyleMaskMiniaturizable
            backing:NSBackingStoreBuffered defer:NO];
        win.title=[NSString stringWithFormat:VIMLocalized(@"session.second-display-window-title", @"%@ — Display 2"),self.machine.name];
        win.releasedWhenClosed=NO;
        win.delegate=self;
        win.minSize=NSMakeSize(640,400);
        VIMMetalView *view2=[[VIMMetalView alloc] initWithFrame:win.contentView.bounds];
        view2.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;
        view2.appleISOKeyboard=self.displayView.appleISOKeyboard;
        view2.guestHasNaturalScrolling=self.displayView.guestHasNaturalScrolling;
        view2.trackpadEnabled=self.displayView.trackpadEnabled;
        view2.nearestNeighborScaling=self.displayView.nearestNeighborScaling;
        view2.colorSpaceMode=self.displayView.colorSpaceMode;
        view2.fileDropHandler=self.displayView.fileDropHandler;
        if(view2.fileDropHandler)[view2 registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
        win.contentView=view2;
        NSError *conn2Error=nil;
        VIMDisplayConnection *conn2=[[VIMDisplayConnection alloc] initWithView:view2 failure:^(NSError *failure){
            VIMSession *session=weakSelf;if(session.task.running)session.status.stringValue=failure.localizedDescription;
        } error:&conn2Error];
        if(conn2) {
            self.secondaryWindow=win;
            self.secondaryDisplayView=view2;
            self.secondaryDisplayConnection=conn2;
            self.secondaryDisplayConnection.pvgSurfaceTransportEnabled=YES;
            self.lastSecondaryRequestedSize=initialPixels;
            [conn2 requestWidth:initialPixels.width height:initialPixels.height density:0];
            [self updateMultiDisplayPointerRects];
            [win orderFront:nil];
        }
    }
    NSString *qmp=[self.runtimeDirectory stringByAppendingPathComponent:@"control"];
    self.control=[[VIMQMPConnection alloc] initWithSocketPath:qmp];
    __weak VIMSession *eventSession=self;
    self.control.lifecycleEventHandler=^(NSDictionary *event){
        VIMSession *session=eventSession;if(!session)return;
        NSString *kind=event[@"event"];
        if([kind isEqual:@"DEVICE_DELETED"])[session.usbClient deviceWasDeleted:event[@"data"][@"device"] control:session.control];
        if([kind isEqual:@"DEVICE_DELETED"])for(NSUInteger slot=1;slot<VIMImageSlotCount;slot++)
            if([event[@"data"][@"device"] isEqual:[NSString stringWithFormat:@"image-usb-%lu",(unsigned long)slot]])[session.imageDevices removeObject:@(slot)];
        if([kind isEqual:@"RESET"]) {
            session.guestIPAddresses=nil;
            session.displayToolDirectory=nil;
            session.displayView.displaySleeping=YES;session.displayView.displaySleeping=NO;
        } else if([kind isEqual:@"SUSPEND"]||[kind isEqual:@"SHUTDOWN"]) {
            if([kind isEqual:@"SHUTDOWN"]&&[@[@"guest-reset",@"host-qmp-system-reset"] containsObject:event[@"data"][@"reason"]?:@""]&&
               !session.shutdownRequested&&!session.closeAfterShutdown&&
               ![NSProcessInfo.processInfo.arguments containsObject:@"--trace-boot-exceptions"])session.relaunchForGuestReboot=YES;
            session.displayView.displaySleeping=YES;session.statePanel.hidden=YES;
            if([kind isEqual:@"SUSPEND"]){session.lastRunState=@"suspended";session.status.stringValue=VIMLocalized(@"session.sleeping", @"Sleeping");}
        } else if([kind isEqual:@"WAKEUP"]) {
            session.lastRunState=@"running";session.displayView.displaySleeping=NO;
            session.statePanel.hidden=YES;session.status.stringValue=VIMLocalized(@"session.running", @"Running");
        } else if([kind isEqual:@"DEVICE_TRAY_MOVED"]&&[event[@"data"][@"tray-open"] isEqual:@YES]&&!session.mediaChangePending) {
            NSString *identifier=event[@"data"][@"id"]?:event[@"data"][@"device"];
            NSMutableDictionary *removed=[NSMutableDictionary new];
            if([identifier isEqual:VIMImageSlotDevice(0,session.insertedMediaFormat)]) {
                if(session.insertedMediaPath.length)removed[@0]=session.insertedMediaPath;
                session.insertedMediaPath=@"";session.insertedMediaFormat=nil;
            }
            for(NSUInteger slot=1;slot<VIMImageSlotCount;slot++)
                if([identifier isEqual:VIMImageSlotDevice(slot,@"raw")]||[identifier isEqual:VIMImageSlotDevice(slot,@"dmg")]) {
                    NSString *path=session.additionalMedia[@(slot)][@"Path"];
                    if(path.length)removed[@(slot)]=path;
                    [session.additionalMedia removeObjectForKey:@(slot)];
                }
            NSDictionary *settings=VIMImageClearedSelections(session.machine.editableConfiguration,removed);
            NSError *failure=nil;
            if(settings.count&&![session.machine saveSettings:settings error:&failure])VIMPresentError(failure,session.window);
            if(settings.count)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        }
        NSData *json=[NSJSONSerialization dataWithJSONObject:event options:0 error:NULL];
        NSString *line=[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
        [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Lifecycle: %@\n",line] dataUsingEncoding:NSUTF8StringEncoding]];
    };
    self.guestAgent=[[VIMGuestAgent alloc] initWithSocketPath:[self.runtimeDirectory stringByAppendingPathComponent:@"guest-agent"]];
    if([@[@"mojave",@"catalina"] containsObject:self.machine.guest])
        self.guestAgent.recoverySocketPath=[self.runtimeDirectory stringByAppendingPathComponent:@"recovery-agent"];
    self.openGLDesktopMonitoring=NO;self.openGLSetupMediaAttached=NO;
    self.openGLLargeResizeReady=NO;
    self.mavericksSMBCheckedBoot=nil;
    self.mojaveOpenGLSelectionChecked=NO;
    self.guestAgent.preMetalGuest=self.machine.preMetalGuest;
    self.guestAgent.tigerGuest=[self.machine.guest isEqual:@"tiger"];
    if(self.machine.preMetalGuest)self.guestAgent.processPollInterval=1;
    if(self.machine.preMetalGuest){
        self.openGLSetup=[[VIMOpenGLSetup alloc] initWithMachine:self.machine agent:self.guestAgent control:self.control];
        self.openGLSetup.showProgress=^(BOOL automatic,BOOL automaticLogin){
            VIMSession *session=weakSelf;
            if(session.task.running&&!session.shutdownRequested)
                [session showSetupNoticeAutomatic:automatic automaticLogin:automaticLogin restarting:NO];
        };
        self.openGLSetup.logVerificationFailure=^(NSString *message){
            [weakSelf.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] %@\n",message]
                dataUsingEncoding:NSUTF8StringEncoding]];
        };
    }
    else {
        self.modernSetup=[[VIMModernSetup alloc] initWithMachine:self.machine agent:self.guestAgent];
        // Progress is only reported while Recovery runs the installer, which
        // can take most of the install time before any step completes.
        self.modernSetup.progress=^(NSString *message){weakSelf.guestStatus.stringValue=message;[weakSelf showRecoveryInstallNotice];};
        self.modernSetup.showAccountProgress=^(BOOL automaticLogin){
            VIMSession *session=weakSelf;
            if(!session.task.running||session.shutdownRequested)return;
            [session showSetupNoticeAutomatic:YES automaticLogin:automaticLogin restarting:NO];
        };
    }
    self.developmentSetupDeferred=[NSProcessInfo.processInfo.arguments containsObject:@"--development-defer-guest-setup"];
    NSString *statusTool=self.guestAgent.tigerGuest?[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/OpenGLGuests/tiger/opengl-desktop-status"]:
        self.machine.preMetalGuest?[NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:[NSString stringWithFormat:@"Runtime/OpenGLGuests/%@/opengl-desktop-status",self.machine.guest]]:root.length?[root stringByAppendingPathComponent:@"prebuilt/tools/guest-status"]:
        [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/GuestTools/guest-status"];
    self.guestStatusTool=[NSData dataWithContentsOfFile:statusTool];
    NSDictionary *config=self.machine.configuration;
    NSInteger hostMaxFPS=VIMHostRefreshRate(self.window.screen);
    self.bootRefreshRate=VIMDisplayRefreshRate(config,hostMaxFPS);
    NSArray<NSNumber *> *refreshRates=VIMDisplayRefreshRates(config,hostMaxFPS);
    NSInteger refreshHz=refreshRates.firstObject.integerValue;
    for(VIMDisplayConnection *connection in @[self.displayConnection,self.secondaryDisplayConnection?:self.displayConnection]) {
        connection.preferredRefreshRate=refreshHz;connection.adaptiveRefresh=!self.bootRefreshRate;
    }
    self.displayView.guestRefreshRate=self.secondaryDisplayView.guestRefreshRate=refreshHz;
    self.shutdownRequested=NO;self.closeAfterShutdown=NO;
    BOOL classicInstaller=self.machine.preMetalGuest&&[config[@"InstallerMedia"] length]>0&&[config[@"InstallState"] isEqual:@"installing"];
    self.displayMode=(installerDisplay&&!openGLDirectDisplay)||classicInstaller?@"scaled":VIMDisplayMode(config);
    if(openGLDirectDisplay&&self.supportsRetinaDisplay&&!config[@"DisplayMode"]&&!config[@"RetinaEnabled"]&&self.window.backingScaleFactor<=1)
        self.displayMode=@"scaled";
    self.retinaEnabled=![self.displayMode isEqual:@"scaled"];
    self.observedDisplayMode=nil;
    self.networkLinkConnected=!config[@"NetworkConnected"]||[config[@"NetworkConnected"] boolValue];
    NSString *firmwareRoot=root.length?[root stringByAppendingPathComponent:@"Build/DevelopmentFirmware"]:
        [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/Firmware"];
    NSString *commonFirmware=[firmwareRoot stringByAppendingPathComponent:@"Common"];
    BOOL packageResearchFirmware=self.machine.openGLResearchGuest&&![config[@"FirmwareSource"] isEqual:@"application"];
    firmwareRoot=[firmwareRoot stringByAppendingPathComponent:packageResearchFirmware?@"mojave":self.machine.guest];
    // One immutable EFI per OS. OpenCore reads these eight bytes once through
    // QEMU fw_cfg, after OpenCore's baseline and before macOS starts.
    // No generated EFI, copied template or separate policy variable in NVRAM.
    NSString *firmwareCode=[firmwareRoot stringByAppendingPathComponent:@"CODE.fd"];
    if(![NSFileManager.defaultManager fileExistsAtPath:firmwareCode])
        firmwareCode=[commonFirmware stringByAppendingPathComponent:@"CODE.fd"];
    NSString *firmwareEFI=[commonFirmware stringByAppendingPathComponent:@"EFI.img"];
    if(![NSFileManager.defaultManager fileExistsAtPath:firmwareEFI])
        firmwareEFI=[firmwareRoot stringByAppendingPathComponent:@"EFI.img"];
    // A host-built assistant root needs the OpenGL registration at its very
    // first boot, before VerifyLivePVG can attest the staged drivers.
    // --guest-opengl (with --guest-diagnostics) registers it for a test guest whose drivers were staged
    // outside the app's journal, such as a copied benchmark VM.
    NSArray *diagnosticArguments=NSProcessInfo.processInfo.arguments;
    BOOL forcedGL=[diagnosticArguments containsObject:@"--guest-diagnostics"]&&[diagnosticArguments containsObject:@"--guest-opengl"];
    BOOL preparedGL=VIMIsAssistantGuest(self.machine.guest)&&
        (self.machine.hasPublishedGuestGraphics||self.machine.hasHostStagedAssistantGraphics||forcedGL)&&
        ![NSUserDefaults.standardUserDefaults boolForKey:@"VIMDevelopmentDisableGuestOpenGL"];
    BOOL signatureOnly=[VIMGuestBootPolicy readyAtURL:[self.machine.URL URLByAppendingPathComponent:@"State/BootPolicy.plist"]
        guest:self.machine.guest identifier:config[@"Identifier"]];
    NSString *bootPolicy=[NSString stringWithFormat:@"name=opt/org.virtualintelmac/boot-policy,string=VIM1%c%c00",
        signatureOnly?'S':'L',preparedGL?'1':'0'];
    // Old research guests retain their own known-compatible OpenCore and CODE
    // files. Never apply the supported guests' EFI boot policy or root patches.
    NSString *efiOverride=packageResearchFirmware?
        [self.machine.URL.path stringByAppendingPathComponent:config[@"BootMedia"]]:nil;
    NSArray *launchArguments=NSProcessInfo.processInfo.arguments;
    NSUInteger overrideIndex=[launchArguments indexOfObject:@"--guest-efi"];
    if(overrideIndex!=NSNotFound) {
        efiOverride=overrideIndex+1<launchArguments.count?launchArguments[overrideIndex+1]:nil;
        int fd=efiOverride.isAbsolutePath?open(efiOverride.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_CLOEXEC):-1;
        char signature[8]={0};struct stat information;
        BOOL valid=fd>=0&&!fstat(fd,&information)&&S_ISREG(information.st_mode)&&pread(fd,signature,8,512)==8&&!memcmp(signature,"EFI PART",8);
        if(fd>=0)close(fd);
        if(!valid){if(error)*error=VIMSessionError(@"--guest-efi requires an absolute path to a regular GPT EFI disk image. The VM’s firmware was not changed.");[self cleanUp];return NO;}
    }
    for(NSString *file in @[firmwareCode,efiOverride?:firmwareEFI])if(![NSFileManager.defaultManager fileExistsAtPath:file]) {
        if(error)*error=VIMSessionError(VIMLocalized(@"session.this-app-is-missing-its-firmware-rebuild-or-reinstall-the", @"This app is missing its firmware. Rebuild or reinstall the complete app."));
        [self cleanUp];return NO;
    }
    NSString *(^path)(NSString *)=^NSString *(NSString *key){
        if([key isEqual:@"Firmware"])return VIMOptionPath(packageResearchFirmware?
            [self.machine.URL.path stringByAppendingPathComponent:config[@"Firmware"]]:
            firmwareCode);
        if([key isEqual:@"BootMedia"])return VIMOptionPath(efiOverride?:firmwareEFI);
        if([key isEqual:@"InstallerMedia"])return VIMOptionPath(installerURL.path);
        return VIMOptionPath([self.machine.URL.path stringByAppendingPathComponent:config[key]]);
    };
    NSString *memory=[config[@"MemoryMiB"] stringValue];
    // The documented shared network is IPv4. Do not advertise a second IPv6
    // default route that can black-hole connections on IPv4-only host networks.
    NSMutableString *network=[NSMutableString stringWithString:@"user,id=net0,ipv6=off"];
    NSString *mac=VIMNetworkMACAddress(config);
    if([config[@"SSHEnabled"] boolValue])[network appendFormat:@",hostfwd=tcp:127.0.0.1:%ld-:22",[config[@"SSHPort"] integerValue]];
    if([config[@"FileSharingEnabled"] boolValue])[network appendFormat:@",hostfwd=tcp:127.0.0.1:%ld-:445",[config[@"FileSharingPort"] integerValue]];
    if(![VIMNetworkMode(config) isEqual:@"shared"])network=[NSMutableString stringWithString:@"socket,id=net0,fd=0"];
    NSString *cpu=VIMEmulatedCPUModel(self.machine.guest,appleSilicon);
    if(VIMOlderGuestUsesHaswell(self.machine.guest))
        [self.log writeData:[@"\n[Virtual Intel Mac] CPU: Haswell (VIMEnableHaswellForOlderGuests)\n" dataUsingEncoding:NSUTF8StringEncoding]];
    // Use one virtual timestamp rate on ARM. At the default 1 GHz, early
    // XNU releases can wrap their nanotime multiplier or have no matching
    // commpage routine. This is not an instruction-speed limit. Intel HVF
    // keeps its hardware counter.
    // Mavericks rejects newer Intel models in cpuid_set_info before drivers
    // start (verified "Unsupported CPU" on the Ice Lake HVF host). Keep the
    // same supported Penryn identity as its TCG path; HVF still executes guest
    // instructions natively. Do not change supported production guests.
    if(!appleSilicon&&!self.machine.preMetalGuest)cpu=mojave?@"host,model=94":@"host";
    // Explicit, nonpersistent research comparison. Mavericks knows Haswell;
    // on ARM this also qualifies VEX hand-offs without changing shipping CPUs.
    NSUInteger openGLCPUOption=[launchArguments indexOfObject:@"--opengl-cpu-model"];
    if(openGLCPUOption!=NSNotFound) {
        NSString *model=openGLCPUOption+1<launchArguments.count?launchArguments[openGLCPUOption+1]:@"";
        if(!self.machine.openGLResearchGuest||![@[@"penryn",@"haswell"] containsObject:model]) {
            if(error)*error=VIMSessionError(@"--opengl-cpu-model requires a research Mac and penryn or haswell. The Mac was not started.");
            [self cleanUp];return NO;
        }
        if([model isEqual:@"haswell"])cpu=@"Haswell,vendor=GenuineIntel,+pcid,-hle,-rtm";
        if(appleSilicon&&[model isEqual:@"haswell"])
            cpu=[cpu stringByAppendingString:@",stepping=4,-tsc-deadline,-invpcid,tsc-frequency=1200000000,vmware-cpuid-freq=off"];
        [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Research CPU comparison: %@\n",model] dataUsingEncoding:NSUTF8StringEncoding]];
    }
    NSString *sataDisk=@"ide-hd,bus=ide.1,drive=macos,bootindex=2,rotation_rate=1";
    NSString *nvmeDisk=@"nvme,drive=macos,serial=VIM00000001,bus=pcie.0,addr=0x8,bootindex=2";
    // Big Sur on ARM TCG can hand off to XNU over SATA and then wait
    // indefinitely for its root volume. The same installed disk boots over
    // native NVMe. Keep the controller stable across later update boots;
    // leave Intel, earlier systems and ongoing installations on SATA.
    BOOL installedBigSur=appleSilicon&&VIMIsAssistantGuest(self.machine.guest)&&
        [@[@"installed",@"imported-prepared"] containsObject:config[@"InstallState"]?:@""];
    NSString *systemDiskDevice=installedBigSur?nvmeDisk:sataDisk;
    NSUInteger diskOption=[launchArguments indexOfObject:@"--system-disk-interface"];
    if(diskOption!=NSNotFound) {
        NSString *interface=diskOption+1<launchArguments.count?launchArguments[diskOption+1]:@"";
        if(![@[@"sata",@"nvme"] containsObject:interface]) {
            if(error)*error=VIMSessionError(@"--system-disk-interface requires sata or nvme. The Mac was not started.");
            [self cleanUp];return NO;
        }
        systemDiskDevice=[interface isEqual:@"nvme"]?nvmeDisk:sataDisk;
        [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Development system disk interface: %@\n",interface] dataUsingEncoding:NSUTF8StringEncoding]];
    }
    self.task=[NSTask new];self.task.executableURL=[NSURL fileURLWithPath:qemu];
    // Interactive VM execution is user-initiated work, not a maintenance job.
    // Match UTM's launcher policy; guest realtime audio runs inside ordinary
    // vCPU threads and cannot promote those host threads itself.
    self.task.qualityOfService=NSQualityOfServiceUserInitiated;
    if(self.networkClient.socket)self.task.standardInput=self.networkClient.socket;
    // Input uses USB throughout, including firmware. Do not also publish an
    // unused PS/2 keyboard: the legacy Voodoo driver identifies it as generic
    // and independently triggers Keyboard Setup Assistant despite Apple USB ID.
    // Explicit development isolation: keep the production devices, memory and
    // display path while enabling TCG's guest watchpoints on an Intel builder.
    BOOL developmentTCG=[NSProcessInfo.processInfo.arguments containsObject:@"--development-tcg"];
    NSMutableDictionary *cpuConfiguration=[config mutableCopy];
    NSUInteger backendOption=[launchArguments indexOfObject:@"--cpu-backend"];
    if(backendOption!=NSNotFound) {
        NSString *value=backendOption+1<launchArguments.count?launchArguments[backendOption+1]:@"";
        if(![@[@"hybrid",@"tcg"] containsObject:value]) {
            if(error)*error=VIMSessionError(@"--cpu-backend requires hybrid or tcg.");
            [self cleanUp];return NO;
        }
        cpuConfiguration[@"CPUBackend"]=value;
    }
    BOOL emulation=developmentTCG||VIMCPUUsesEmulation(cpuConfiguration,appleSilicon);
    BOOL earlyAppleXHCI=[@[@"lion",@"mountainlion",@"mavericks",@"yosemite"] containsObject:self.machine.guest];
    NSString *xhciDevice=@"qemu-xhci,id=xhci,bus=pcie.0,addr=0x7";
    // El Capitan binds the 64-bit BAR, but its MSI-X path delays physical
    // storage completions. Classic MSI also serves the earlier driver.
    if(earlyAppleXHCI||[self.machine.guest isEqual:@"elcapitan"])
        xhciDevice=[xhciDevice stringByAppendingString:@",msi=on,msix=off,conditional-intr-mapping=on"];
    // Only the early AppleUSBXHCI stack needs a low BAR and bulk-ring help.
    if(earlyAppleXHCI)xhciDevice=[xhciDevice stringByAppendingString:@",x-bar-32bit=on,x-bulk-event-data=on"];
    NSString *trackpadModel=VIMTrackpadModelForGuest(self.machine.guest);
    BOOL trackpadUsesDedicatedEHCI=trackpadModel && !VIMImageUsesUSB3(self.machine.guest);
    NSMutableArray *baseArguments=[NSMutableArray arrayWithArray:@[@"-name",VIMOptionPath(self.machine.name),@"-L",bios,@"-machine",@"q35,i8042=off",@"-accel",(appleSilicon||emulation)?@"tcg,thread=multi":@"hvf",
        // v1 does not implement reliable S3/S4 resume. Do not advertise these
        // states to macOS in the first place; pmset sleep=0 remains a second
        // safeguard, rather than the sole defense against an idle timer.
        @"-global",@"ICH9-LPC.disable_s3=1",@"-global",@"ICH9-LPC.disable_s4=1",
        @"-cpu",cpu,@"-smp",[config[@"CPUCount"] stringValue],@"-m",memory,
        @"-object",[NSString stringWithFormat:@"memory-backend-ram,id=pvg-ram,size=%@M",memory],
        @"-machine",@"memory-backend=pvg-ram",@"-nodefaults",@"-vga",@"none",
        @"-device",@"apple-gfx-pci",@"-display",@"none",
        // Darwin9's EHCI uses legacy IRQ10. Keep it off VGA's PIRQ F,
        // whose PIC alias is deliberately disabled after _PIC(1). Slot5
        // routes EHCI INTD to PIRQ E instead; newer guests retain their map.
        @"-device",[self.machine.guest isEqual:@"leopard"]?@"ich9-usb-ehci1,id=usb,bus=pcie.0,addr=0x5":@"ich9-usb-ehci1,id=usb",@"-device",[NSString stringWithFormat:@"usb-kbd,id=keyboard,bus=usb.0,port=1,apple-layout=%@",keyboardLayout],
        // USB passthrough bus (USB 2 and 3). A fixed slot after the network
        // adapter's leaves existing device addresses and services unchanged.
        @"-device",xhciDevice,
        @"-device",@"usb-tablet,id=tablet,bus=usb.0,port=2",
        // Apple's Intel guest agent opens this exact VirtIO console name.
        // Keep its control endpoint inside the per-session private directory;
        // unlike network forwarding it is never exposed on a TCP interface.
        @"-device",@"virtio-serial-pci,id=guestserial",
        @"-chardev",[NSString stringWithFormat:@"socket,id=guestagent,path=%@,server=on,wait=off",
            VIMOptionPath([self.runtimeDirectory stringByAppendingPathComponent:@"guest-agent"])],
        // Older systems have Apple16X50Serial but no AppleVirtIOConsole.
        // Keep metadata local and on the same app-owned QGA socket. Graphics
        // and bulk support-media delivery never travel over this slow UART.
        @"-device",self.machine.preMetalGuest?
            @"isa-serial,chardev=guestagent,index=1":
            @"virtserialport,bus=guestserial.0,chardev=guestagent,name=org.qemu.guest_agent.0",
        // A distinct channel, never another client of the guest-agent socket.
        // Present it even when sharing is off so enabling it needs no restart.
        @"-chardev",[NSString stringWithFormat:@"socket,id=clipboard,path=%@,server=on,wait=off",
            VIMOptionPath([self.runtimeDirectory stringByAppendingPathComponent:@"clipboard"])],
        @"-device",self.machine.preMetalGuest?@"isa-serial,chardev=clipboard,index=0":@"virtserialport,bus=guestserial.0,chardev=clipboard,name=org.vim.clipboard",
        // Old donated framebuffer drivers do not report DPMS to host PVG.
        // Dedicated metadata events remain available with clipboard disabled.
        @"-chardev",[NSString stringWithFormat:@"socket,id=displaypower,path=%@,server=on,wait=off",
            VIMOptionPath([self.runtimeDirectory stringByAppendingPathComponent:@"displaypower"])],
        @"-device",@"virtserialport,bus=guestserial.0,chardev=displaypower,name=org.vim.display"]];
    if(!self.machine.preMetalGuest) {
        [baseArguments addObjectsFromArray:@[
            @"-chardev",[NSString stringWithFormat:@"socket,id=video,path=%@,server=on,wait=off",
                VIMOptionPath([self.runtimeDirectory stringByAppendingPathComponent:@"video"])],
            @"-device",@"virtserialport,bus=guestserial.0,chardev=video,name=org.vim.video"]];
    }
    if(trackpadUsesDedicatedEHCI) {
        [baseArguments addObjectsFromArray:@[
            @"-device",@"ich9-usb-ehci2,id=usbtp",
            @"-device",[NSString stringWithFormat:@"usb-apple-trackpad,id=trackpad,bus=usbtp.0,port=1,model=%@",trackpadModel]]];
    } else if(trackpadModel) {
        [baseArguments addObjectsFromArray:@[
            @"-device",[NSString stringWithFormat:@"usb-apple-trackpad,id=trackpad,bus=usb.0,port=3,model=%@",trackpadModel]]];
    }
    // A true relative mouse beside the absolute tablet, for classic games that
    // read the tablet's coordinates as huge deltas. Every port on usb.0 is
    // spoken for, so it has its own controller.
    if(self.machine.preMetalGuest)[baseArguments addObjectsFromArray:@[@"-device",@"ich9-usb-ehci2,id=usb2",
        @"-device",@"usb-mouse,id=relative-mouse,bus=usb2.0,port=2"]];
    if([@[@"mojave",@"catalina"] containsObject:self.machine.guest]) {
        // These Recovery images ship Apple16X50Serial but not Apple's QGA.
        // Installed macOS keeps its native VirtIO channel; only the Recovery
        // service opens COM2. No graphics or payload archive uses this UART.
        [baseArguments addObjectsFromArray:@[@"-chardev",[NSString stringWithFormat:
            @"socket,id=recoveryagent,path=%@,server=on,wait=off",
            VIMOptionPath([self.runtimeDirectory stringByAppendingPathComponent:@"recovery-agent"])],
            @"-device",@"isa-serial,chardev=recoveryagent,index=1"]];
    }
    // Native Tiger's 16X50 driver requires the dedicated ISA edge/high
    // contract, not upstream AML's shared level interrupt. Repeated native
    // boots and verified bulk/control traffic qualify this Tiger-only path.
    if([self.machine.guest isEqual:@"tiger"])
        [baseArguments addObjectsFromArray:@[@"-global",@"isa-serial.acpi-irq-edge=on"]];
    if(!efiOverride&&!self.machine.preMetalGuest)[baseArguments addObjectsFromArray:@[@"-fw_cfg",bootPolicy]];
    NSString *customBootArgs=[config[@"CustomBootArguments"] isKindOfClass:NSString.class]?
        [config[@"CustomBootArguments"] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]:@"";
    if(!efiOverride&&customBootArgs.length>0&&customBootArgs.length<=512) {
        NSString *bootArgsFile=[self.runtimeDirectory stringByAppendingPathComponent:@"boot-args"];
        NSData *bootArgsData=[customBootArgs dataUsingEncoding:NSASCIIStringEncoding];
        if(bootArgsData&&[bootArgsData writeToFile:bootArgsFile atomically:YES]) {
            [baseArguments addObjectsFromArray:@[@"-fw_cfg",[NSString stringWithFormat:@"name=opt/org.virtualintelmac/boot-args,file=%@",VIMOptionPath(bootArgsFile)]]];
        }
    }
    // Boot-time only; older per-OS firmware ignores this named item. The
    // unified image uses it before loading the unchanged OpenCore profile.
    [baseArguments addObjectsFromArray:@[@"-fw_cfg",[NSString stringWithFormat:
        @"name=opt/org.virtualintelmac/firmware-profile,string=%@",self.machine.guest]]];
    if(!installerDisplay) {
        // The existing QEMU property supplies the initial native display mode;
        // no fixed 1920-wide default or wait for the desktop/guest tool.
        NSDictionary *graphics=@{@"driver":@"apple-gfx-pci",@"display-modes":@[
            [NSString stringWithFormat:@"%lux%lu@%ld",(unsigned long)initialPixels.width,(unsigned long)initialPixels.height,(long)refreshHz]]};
        NSData *json=[NSJSONSerialization dataWithJSONObject:graphics options:0 error:NULL];
        baseArguments[[baseArguments indexOfObject:@"apple-gfx-pci"]]=[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
        if(self.secondaryDisplayConnection) {
            NSDictionary *graphics2=@{@"driver":@"apple-gfx-pci",@"romfile":@"",@"display-modes":@[
                [NSString stringWithFormat:@"%lux%lu@%ld",(unsigned long)initialPixels.width,(unsigned long)initialPixels.height,(long)refreshHz]]};
            NSData *json2=[NSJSONSerialization dataWithJSONObject:graphics2 options:0 error:NULL];
            [baseArguments addObjectsFromArray:@[@"-device",[[NSString alloc] initWithData:json2 encoding:NSUTF8StringEncoding]]];
        }
    }
    if([self.machine.guest isEqual:@"elcapitan"]) {
        // Actual15G31 recovery relocates the low halves of 64-bit PCI BARs
        // below4GB but leaves OVMF's high dwords in the device. Its page table
        // maps XHCI at0x88004000 while the device decodes0x888004000; the first
        // capability read returns all ones and Apple's unplug path panics.
        // OVMF's native zero-aperture policy allocates the complete BAR below
        //4GB up front. Keep USB3 and native drivers, not an Apple kext patch.
        [baseArguments addObjectsFromArray:@[@"-fw_cfg",@"name=opt/ovmf/X-PciMmio64Mb,string=0"]];
    }
    // SDL opens the capture device synchronously during QEMU initialization.
    // Do not let a pending host microphone permission prevent even QMP from
    // starting. The existing Microphone settings action can grant access for
    // a subsequent boot; retain the user's saved routing and enable playback.
    NSString *audioInput=VIMAudioSelection(config,YES);
    if(![audioInput isEqual:@"disabled"]&&
       [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]!=AVAuthorizationStatusAuthorized)
        audioInput=@"disabled";
    if(!config[@"AudioEnabled"]||[config[@"AudioEnabled"] boolValue]) {
        NSMutableString *audio=[NSMutableString stringWithString:@"sdl,id=audio0"];
        // QEMU otherwise fixes its mixer at 44.1 kHz even on a 48 kHz host.
        // Match the selected output's current rate: avoid a second converter
        // after guest mixing, without changing the host device or queue size.
        [audio appendFormat:@",out.frequency=%lu",(unsigned long)VIMHostOutputSampleRate(VIMAudioSelection(config,NO))];
        // Capture also follows its selected physical device, independently of
        // output. Avoid SDL's native-input -> 44.1 kHz -> guest-rate chain.
        [audio appendFormat:@",in.frequency=%lu",(unsigned long)VIMHostInputSampleRate(audioInput)];
        if([audioInput isEqual:@"disabled"])[audio appendString:@",in.voices=0"];
        else [audio appendString:@",in.buffer-length=10000"];
        if([VIMAudioSelection(config,NO) isEqual:@"disabled"])[audio appendString:@",out.voices=0"];
        [baseArguments addObjectsFromArray:@[@"-audiodev",audio]];
        // Keep this in the original PCI-device order so existing network
        // service associations are not disturbed by the sound implementation.
        // Big Sur and later ship AppleVirtIOSound (IOVirtIOPrimaryMatch 0x00191af4).
        if(VIMIsAssistantGuest(self.machine.guest))
            [baseArguments addObjectsFromArray:@[@"-device",@"virtio-sound-pci,audiodev=audio0,x-apple-reconfigure=on"]];
        else [baseArguments addObjectsFromArray:@[@"-device",@"intel-hda,id=hda",@"-device",@"hda-duplex,bus=hda.0,audiodev=audio0"]];
        // Explicit development-only cold-codec trace through the normal app
        // launch. No QEMU debugger or additional control connection is needed.
        if(!VIMIsAssistantGuest(self.machine.guest)&&[NSProcessInfo.processInfo.arguments containsObject:@"--trace-hda-codec"])
            [baseArguments addObjectsFromArray:@[@"-global",@"intel-hda.debug=2",@"-global",@"hda-duplex.debug=2"]];
    }
    if(VIMCameraDeviceAdvertised(config)) {
        self.cameraSocketPath=[self.runtimeDirectory stringByAppendingPathComponent:@"camera"];
        NSString *cameraBus=@"usb.0";
        NSUInteger cameraPort=3;
        if(!VIMImageUsesUSB3(self.machine.guest)) {
            NSMutableIndexSet *used=[NSMutableIndexSet indexSetWithIndex:3];
            for(NSUInteger slot=1;slot<VIMImageSlotCount;slot++)
                if(VIMImageSlotPath(config,slot).length)[used addIndex:VIMImageUSBPort(self.machine.guest,slot)];
            cameraPort=0;
            for(NSUInteger candidate=4;candidate<=6;candidate++)
                if(![used containsIndex:candidate]){cameraPort=candidate;break;}
            if(!cameraPort){cameraBus=@"xhci.0";cameraPort=1;}
        }
        NSString *namesPath=[self.runtimeDirectory stringByAppendingPathComponent:@"camera-names"];
        NSMutableString *names=[NSMutableString string];
        NSUInteger functions=0;
        for(NSDictionary *camera in VIMCameraFunctions(config)) {
            NSString *name=[camera[@"Name"] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
            if(name.length){[names appendFormat:@"%@\n",name];functions++;}
        }
        if(!functions||VIMIsPreLionGuest(self.machine.guest))functions=1;
        self.cameraFunctions=functions;
        [names writeToFile:namesPath atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        [baseArguments addObjectsFromArray:@[@"-chardev",[NSString stringWithFormat:
            @"socket,id=camera0,path=%@,server=on,wait=off",VIMOptionPath(self.cameraSocketPath)],
            @"-device",[NSString stringWithFormat:@"usb-camera,chardev=camera0,names=%@,bus=%@,port=%lu%@,fps=%u,mjpeg=%u",VIMOptionPath(namesPath),cameraBus,(unsigned long)cameraPort,VIMCameraDeviceSuffix(self.machine.guest),VIMCameraFrameRate(self.machine.guest),
                VIMCameraOffersMJPEG(self.machine.guest)?VIMCameraMJPEGFrames(config):0]]];
    }
    if(!efiOverride&&[@[@"snowleopard",@"lion",@"mountainlion",@"mavericks",@"yosemite",
                        @"elcapitan",@"sierra",@"highsierra"] containsObject:self.machine.guest]) {
        // The bundled MacPro5,1 profiles preserve the virtual DIMM records.
        // Report a period-appropriate nominal speed in SMBIOS, not a host
        // bandwidth claim. Capacity, memory timing and the TSC are unchanged.
        [baseArguments addObjectsFromArray:@[@"-smbios",@"type=17,speed=1066"]];
    }
    if(!efiOverride&&self.machine.preMetalGuest) {
        // Older bundled profiles leave the serial empty. Supply a clearly
        // virtual, stable identifier without borrowing the host's identity
        // or changing the firmware profile, hardware UUID, or board ID.
        NSUUID *identifier=[[NSUUID alloc] initWithUUIDString:config[@"Identifier"]];
        if(identifier) {
            NSString *uuid=identifier.UUIDString;
            NSString *serial=[uuid substringFromIndex:uuid.length-12];
            [baseArguments addObjectsFromArray:@[@"-smbios",[NSString stringWithFormat:@"type=1,serial=%@",serial]]];
        }
    }
    [baseArguments addObjectsFromArray:@[
        @"-device",@"isa-applesmc,osk=ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc",@"-smbios",@"type=2",
        @"-drive",[NSString stringWithFormat:@"if=pflash,format=raw,readonly=on,file=%@",path(@"Firmware")],
        @"-drive",[NSString stringWithFormat:@"if=pflash,format=raw,file=%@",path(@"NVRAM")],
        @"-drive",[NSString stringWithFormat:@"id=opencore,if=none,format=raw,%@,file=%@",
            @"snapshot=on",path(@"BootMedia")],
        // OVMF has NvmExpressDxe, while native Tiger has no NVMe block driver.
        // Keep the bootloader disk available to firmware, not Disk Arbitration:
        // an ESP-only IDE disk otherwise races Tiger's unreadable-media dialog
        // before its guest agent can register a per-disk no-mount policy.
        // The installed OS disk stays on the same native IDE controller.
        @"-device",[self.machine.guest isEqual:@"tiger"]?
            @"nvme,bus=pcie.0,addr=0x8,drive=opencore,bootindex=1,serial=VIMFirmwareEFI":
            @"ide-hd,bus=ide.0,drive=opencore,bootindex=1,rotation_rate=1",
        @"-drive",[NSString stringWithFormat:@"id=macos,if=none,format=qcow2,l2-cache-size=16M,refcount-cache-size=4M,discard=unmap,detect-zeroes=unmap,file=%@",path(@"Disk")],
        @"-device",systemDiskDevice,
        // On q35 the auto-assigned slot 5 shares INTx with EHCI (IRQ 21).
        // Apple's 8254X filter can consume the masked initial LSC while
        // servicing that unrelated USB interrupt, leaving en0 inactive.
        // Reserve slot 6 / IRQ 22: no emulated-register or guest-driver patch,
        // link reset, or delayed boot-time reconnect is necessary.
        // Ventura removed AppleIntel8254XEthernet; macOS 13 and later drive
        // VirtIO networking instead. Same slot, id (link control) and MAC.
        @"-device",[NSString stringWithFormat:@"%@,id=ethernet,bus=pcie.0,addr=0x6,netdev=net0,mac=%@",
            VIMNetworkDeviceModel(self.machine.guest,config),mac],
        @"-qmp",[NSString stringWithFormat:@"unix:%@,server=on,wait=off",qmp],
        @"-serial",self.machine.preMetalGuest?@"none":[NSString stringWithFormat:@"file:%@",[self.machine.URL.path stringByAppendingPathComponent:@"State/serial.log"]],
        @"-monitor",@"none",@"-action",@"reboot=shutdown"]];
    [baseArguments addObjectsFromArray:@[@"-netdev",network]];
    // Establish an unplugged cable before executing any guest instruction.
    // Keep the backend available so reconnecting never needs a guest reboot.
    if(openGLInprocess || (config[@"NetworkConnected"]&&![config[@"NetworkConnected"] boolValue]))[baseArguments addObject:@"-S"];
    NSMutableArray *mediaArguments=baseArguments;
    // Explicit development diagnosis only: capture boot-time PHY accesses
    // through QEMU's disabled-by-default tracing, not a second QMP client.
    if([NSProcessInfo.processInfo.arguments containsObject:@"--trace-network"])
        [mediaArguments addObjectsFromArray:@[@"-trace",@"enable=e1000_*",@"-trace",@"enable=e1000x_link_negotiation_*"]];
    if([NSProcessInfo.processInfo.arguments containsObject:@"--trace-cursor"])
        [mediaArguments addObjectsFromArray:@[@"-trace",@"enable=vmware_cursor_define"]];
    // Explicit development diagnosis of AHCI stalls: command issue/completion
    // and interrupt delivery only, written to its own file, not session.log.
    if([NSProcessInfo.processInfo.arguments containsObject:@"--trace-storage"]) {
        for(NSString *event in @[@"process_ncq_command",@"ncq_finish",@"execute_ncq_command_*",@"ahci_cmd_done",
                                 @"ahci_start_dma",@"ahci_trigger_irq",@"ahci_check_irq",@"ahci_irq_*",
                                 @"ahci_reset",@"ahci_reset_port",@"handle_cmd_busy",@"ahci_dma_prepare_buf_fail",
                                 @"ahci_populate_sglist_*",@"handle_cmd_bad*"])
            [mediaArguments addObjectsFromArray:@[@"-trace",[@"enable=" stringByAppendingString:event]]];
        [mediaArguments addObjectsFromArray:@[@"-D",[self.machine.URL.path stringByAppendingPathComponent:@"State/storage-trace.log"]]];
    }
    if([NSProcessInfo.processInfo.arguments containsObject:@"--trace-image-enumeration"])
        [mediaArguments addObjectsFromArray:@[@"-trace",@"enable=usb_msd_maxlun"]];
    if([NSProcessInfo.processInfo.arguments containsObject:@"--firmware-diagnostics"])
        [mediaArguments addObjectsFromArray:@[@"-debugcon",[@"file:" stringByAppendingString:[self.machine.URL.path stringByAppendingPathComponent:@"State/firmware.log"]],@"-global",@"isa-debugcon.iobase=0x402"]];
    // Explicit, short boot diagnosis only; no logging cost in normal runs.
    // Captures early traps/triple faults before the guest can write a panic.
    // Stop on the first reset and retain a separate file for this process.
    if([NSProcessInfo.processInfo.arguments containsObject:@"--trace-boot-exceptions"])
        [mediaArguments addObjectsFromArray:@[@"-d",@"int,cpu_reset,guest_errors",@"-D",
            [self.machine.URL.path stringByAppendingPathComponent:@"State/boot-exceptions-%d.log"]]];
    // Kernel debugging for the opt-in legacy harness, bound to loopback only.
    // Does not open a second QMP owner or expose debug access in normal VMs.
    NSInteger openGLGDB=[config[@"LegacyGDBPort"] integerValue];
    if(self.machine.openGLResearchGuest&&openGLGDB>0&&openGLGDB<=65535)
        [mediaArguments addObjectsFromArray:@[@"-gdb",[NSString stringWithFormat:@"tcp:127.0.0.1:%ld",(long)openGLGDB]]];
    // Independent read-only support media: never take over the user's CD/DVD
    // or the macOS installer. Insert only during setup and eject after copying.
    [mediaArguments addObjectsFromArray:@[@"-drive",@"id=setup-support,if=none,media=cdrom,readonly=on",@"-device",@"ide-cd,id=setup-support-device,bus=ide.4,drive=setup-support"]];
    NSString *optical=config[@"OpticalMedia"];
    NSError *opticalFailure=nil;
    NSString *opticalFormat=optical.length?VIMOpticalImageFormat(optical,&opticalFailure):nil;
    NSMutableDictionary<NSNumber *,NSString *> *unavailableImages=[NSMutableDictionary new];
    if(optical.length&&!opticalFormat) {
        // Removable media can disappear when a library moves to another Mac.
        // Boot with an empty drive and forget the unavailable optional image
        // below. This never applies to the system disk or required installer.
        if([opticalFailure.domain isEqual:NSPOSIXErrorDomain]&&(opticalFailure.code==ENOENT||opticalFailure.code==ENOTDIR)) {
            unavailableImages[@0]=optical;optical=nil;
        } else {
            if(error)*error=VIMFriendlyDiscImageError(optical,opticalFailure);
            [self cleanUp];return NO;
        }
    }
    BOOL diskImage=[opticalFormat isEqual:@"dmg"];
    NSString *opticalDrive=optical.length&&!diskImage?[NSString stringWithFormat:@"id=cdrom,if=none,media=cdrom,format=raw,readonly=on,file=%@",VIMOptionPath(optical)]:@"id=cdrom,if=none,media=cdrom,readonly=on";
    [mediaArguments addObjectsFromArray:@[@"-drive",opticalDrive,@"-device",@"ide-cd,id=cdrom-device,bus=ide.3,drive=cdrom"]];
    // DMGs are disks, not optical sectors: preserve their 512-byte geometry
    // through a stock USB/SCSI removable device. Both backends are read-only;
    // the unused drive has no medium, not a converted or cached placeholder.
    NSString *imageDrive=diskImage?[NSString stringWithFormat:@"id=removable-image,if=none,media=disk,format=dmg,readonly=on,file=%@",VIMOptionPath(optical)]:@"id=removable-image,if=none,media=disk,readonly=on";
    [mediaArguments addObjectsFromArray:@[@"-drive",imageDrive,@"-device",[NSString stringWithFormat:@"usb-bot,id=image-usb,bus=%@,port=%lu",VIMImageUSBBus(self.machine.guest),(unsigned long)VIMImageUSBPort(self.machine.guest,0)],@"-device",@"scsi-hd,id=image-device,bus=image-usb.0,drive=removable-image,removable=on,logical_block_size=512,physical_block_size=512"]];
    self.insertedMediaPath=optical?:@"";self.insertedMediaFormat=opticalFormat;
    self.additionalMedia=[NSMutableDictionary new];
    self.imageDevices=[NSMutableSet new];
    for(NSUInteger slot=1;slot<VIMImageSlotCount;slot++) {
        NSString *path=VIMImageSlotPath(config,slot);NSError *failure=nil;
        NSString *format=path.length?VIMOpticalImageFormat(path,&failure):nil;
        if(failure) {
            if([failure.domain isEqual:NSPOSIXErrorDomain]&&(failure.code==ENOENT||failure.code==ENOTDIR)) {
                unavailableImages[@(slot)]=path;path=@"";
            }
            else {if(error)*error=VIMFriendlyDiscImageError(path,failure);[self cleanUp];return NO;}
        }
        if(path.length)self.additionalMedia[@(slot)]=@{@"Path":path,@"Format":format};
        NSString *backend=[NSString stringWithFormat:@"image-backend-%lu",(unsigned long)slot];
        NSString *drive=[NSString stringWithFormat:@"id=%@,if=none,media=disk,readonly=on%@",backend,
            path.length?[NSString stringWithFormat:@",format=%@,file=%@",format,VIMOptionPath(path)]:@""];
        if(path.length) {
            [mediaArguments addObjectsFromArray:@[@"-drive",drive]];
            NSString *transport=[NSString stringWithFormat:@"image-usb-%lu",(unsigned long)slot];
            NSString *device=[NSString stringWithFormat:@"scsi-hd,id=%@,bus=%@.0,drive=%@,removable=on,logical_block_size=512,physical_block_size=512",
                VIMImageSlotDevice(slot,format),transport,backend];
            [mediaArguments addObjectsFromArray:@[@"-device",[NSString stringWithFormat:@"usb-bot,id=%@,bus=%@,port=%lu",transport,VIMImageUSBBus(self.machine.guest),(unsigned long)VIMImageUSBPort(self.machine.guest,slot)],@"-device",device]];
            [self.imageDevices addObject:@(slot)];
        }
    }
    if(self.machine.preMetalGuest&&config[@"InstallerMedia"]) {
        NSError *setupError=nil;NSURL *policy=[VIMAutomaticSetup configurationMediaForMachine:self.machine error:&setupError];
        if(setupError){if(error)*error=setupError;[self cleanUp];return NO;}
        self.openGLSetupMediaAttached=policy!=nil;
        if(policy)[mediaArguments addObjectsFromArray:@[@"-drive",[NSString stringWithFormat:@"id=opengl-setup,if=none,media=cdrom,format=raw,readonly=on,file=%@",VIMOptionPath(policy.path)],
            @"-device",@"ide-cd,id=opengl-setup-device,bus=ide.5,drive=opengl-setup"]];
    }
    self.task.arguments=mediaArguments;
    if(installerDisplay || config[@"InstallerMedia"]) {
        NSMutableArray *arguments=[self.task.arguments mutableCopy];
        if(installerDisplay) {
            NSUInteger vga=[arguments indexOfObject:@"-vga"];
            arguments[vga+1]=openGLSVGA?@"vmware":@"std";
            if(openGLDirectDisplay) {
                [arguments addObjectsFromArray:@[@"-global",@"vmware-svga.passthrough-opengl-bridge=on",
                    @"-global",@"vmware-svga.vgamem_mb=512",
                    @"-global",[NSString stringWithFormat:@"vmware-svga.refresh-mhz=%ld",(long)refreshHz*1000],
                    @"-global",self.bootRefreshRate?@"vmware-svga.adaptive-vblank=off":@"vmware-svga.adaptive-vblank=on",
                    // This research layout's SVGA/EHCI use native GSI21.
                    // Remove only their duplicate PIC fanout after _PIC(1),
                    // preserving SATA's real legacy route and boot PIC mode.
                    @"-global",@"ICH9-LPC.x-apic-pirq-f-native-only=on"]];
                // This installed research guest uses the installer display
                // transport, not installer display semantics. A real panel
                // contract lets Mavericks choose HiDPI without a preference.
                NSString *mode=self.displayMode;
                BOOL explicitMode=config[@"DisplayMode"]!=nil||config[@"RetinaEnabled"]!=nil;
                BOOL retina=[mode isEqual:@"retina"]&&(explicitMode||self.window.backingScaleFactor>1);
                // Panel capability is hardware, not the current UI choice.
                // Booting Scaled must not turn a Retina host into a low-DPI
                // physical panel: 10.8 then omits every native 2x mode and
                // cannot switch back to Retina without another boot. Keep
                // both choices available; guest-display selects the requested
                // 1x/2x mode through the existing production path afterward.
                BOOL retinaPanel=self.supportsRetinaDisplay&&(retina||self.window.backingScaleFactor>1);
                [arguments addObjectsFromArray:@[@"-global",[NSString stringWithFormat:@"vmware-svga.passthrough-opengl-panel-width=%u",retinaPanel?2560:1280],
                    @"-global",[NSString stringWithFormat:@"vmware-svga.passthrough-opengl-panel-height=%u",retinaPanel?1600:800],
                    @"-global",[NSString stringWithFormat:@"vmware-svga.passthrough-opengl-ui-scale=%u",retinaPanel?2:1]]];
            }
            if(!openGLSVGA)
                [arguments addObjectsFromArray:@[@"-global",@"VGA.xres=1280",@"-global",@"VGA.yres=800"]];
            NSUInteger pvg=[arguments indexOfObject:@"apple-gfx-pci"];
            [arguments removeObjectsInRange:NSMakeRange(pvg-1,2)];
        }
        // After startosinstall staged the install, attached installer media
        // gives OpenCore a Recovery entry to fall back to, and it sometimes
        // does, despite efi-boot-device selecting the staged installer.
        // Leave the media off those boots; Recovery is no longer needed.
        NSDictionary *nativeSetup=[NSDictionary dictionaryWithContentsOfURL:[self.machine.URL URLByAppendingPathComponent:@"State/NativeSetup.plist"]];
        BOOL stagedInstall=!self.machine.preMetalGuest&&[nativeSetup[@"InstallDispatched"] isEqual:@YES]&&
            VIMFirmwareHasStagedInstallAtURL([self.machine.URL URLByAppendingPathComponent:config[@"NVRAM"]]);
        if(stagedInstall)[self.log writeData:[@"\n[Virtual Intel Mac] Staged macOS install: installer media left off this boot.\n" dataUsingEncoding:NSUTF8StringEncoding]];
        if(config[@"InstallerMedia"]&&!stagedInstall) [arguments addObjectsFromArray:@[@"-drive",[NSString stringWithFormat:@"id=installer,if=none,format=raw,%@,file=%@",
            [config[@"InstallerMediaKind"] isEqual:@"disk"]?@"snapshot=on":@"readonly=on",path(@"InstallerMedia")],
            @"-device",[config[@"InstallerMediaKind"] isEqual:@"disk"]?
                @"ide-hd,bus=ide.2,unit=0,drive=installer,bootindex=3,rotation_rate=1":
                @"ide-cd,bus=ide.2,unit=0,drive=installer,bootindex=3"]];
        self.task.arguments=arguments;
    }
    NSMutableDictionary *environment=[NSProcessInfo.processInfo.environment mutableCopy];
    // The VM preference, not a leftover research-shell variable, owns the
    // backend. Keep optional experimental modes and diagnostic polling off.
    // Diagnostic launches (benchmark and A/B harnesses) keep the tally and the engine's A/B switches.
    BOOL allowTally=[NSProcessInfo.processInfo.arguments containsObject:@"--guest-diagnostics"];
    NSSet *diagnosticKeys=[NSSet setWithArray:@[@"LC_HVDBT_TALLY",@"LC_HVDBT_NO_KSHARE",@"LC_HVDBT_KSHARE",@"LC_HVDBT_NO_QOS",@"LC_HVDBT_TIGHT",@"LC_HVDBT_CC_MB"]];
    for(NSString *key in environment.allKeys)
        if(([key hasPrefix:@"LC_HVDBT"]&&!(allowTally&&[diagnosticKeys containsObject:key]))||[key hasPrefix:@"ENGINE_"]||
           [key isEqual:@"VIM_HYBRID_WATCHDOG"])[environment removeObjectForKey:key];
    [environment addEntriesFromDictionary:VIMHybridBaselineEnvironment()];
    environment[@"LC_HVDBT"]=appleSilicon&&!emulation?@"1":@"0";
    [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] CPU backend: %@\n",
        emulation?@"Emulation (TCG)":appleSilicon?@"Hybrid Hypervisor (TCG fallback)":@"Native Hypervisor"] dataUsingEncoding:NSUTF8StringEncoding]];
    if(headlessOpenGL) {
        if(![NSFileManager.defaultManager isReadableFileAtPath:inprocessLibrary]) {
            if(error)*error=VIMSessionError(VIMLocalized(@"vimsession.the-passthroughopengl-command-executor-is-missing", @"The PassthroughOpenGL command executor is missing."));
            [self cleanUp];return NO;
        }
        self.task.arguments=[self.task.arguments arrayByAddingObjectsFromArray:@[@"-device",@"vim-gl-headless"]];
        environment[@"VIM_PASSTHROUGH_OPENGL_INPROCESS_LIBRARY"]=inprocessLibrary;
    }
    self.resumingSavedState=NO;
    BOOL installingGuest=self.machine.preMetalGuest?![config[@"InstallState"]?:@"installed" isEqual:@"installed"]:self.machine.requiresInstallerDisplay;
    if(!installingGuest&&!VIMSuspendResumeEnabled()&&self.machine.hasSavedStateOnDisk) {
        // A cold boot moves the disk on, so a state saved before the feature
        // was turned off can never be resumed safely afterwards.
        [self.log writeData:[@"\n[Virtual Intel Mac] Suspend & Instant Resume is off; discarding saved state before a cold boot.\n" dataUsingEncoding:NSUTF8StringEncoding]];
        [self.machine discardSavedState:nil];
    }
    if(!installingGuest&&self.machine.hasSavedState) {
        NSDictionary *meta=[NSDictionary dictionaryWithContentsOfURL:self.machine.savedStateMetadataURL];
        NSString *expectedTrackpad=VIMTrackpadModelForGuest(self.machine.guest)?:@"";
        BOOL matches=meta &&
            [meta[@"Guest"] isEqual:self.machine.guest] &&
            [meta[@"CPUCount"] integerValue]==[config[@"CPUCount"] integerValue] &&
            [meta[@"MemoryMiB"] integerValue]==[config[@"MemoryMiB"] integerValue] &&
            [meta[@"DisplayCount"] unsignedIntegerValue]==VIMDisplayCount(config) &&
            [(meta[@"TrackpadModel"]?:@"") isEqual:expectedTrackpad];
        if(matches) {
            self.resumingSavedState=YES;
            self.task.arguments=[self.task.arguments arrayByAddingObjectsFromArray:@[@"-incoming",[@"file:" stringByAppendingString:self.machine.savedStateURL.path]]];
        } else {
            [self.machine discardSavedState:nil];
        }
    }
    NSArray<NSDictionary *> *sharedFolders=VIMSharedFoldersEnabled()&&[config[@"SharedFolders"] isKindOfClass:NSArray.class]?config[@"SharedFolders"]:@[];
    if(sharedFolders.count) {
        VIMSharedFolderServer *srv=[[VIMSharedFolderServer alloc] initWithFolders:sharedFolders];
        if([srv start:nil])self.sharedFolderServer=srv;
    }
    if(openGLInprocess) {
        environment[@"VIM_PASSTHROUGH_OPENGL_INPROCESS_LIBRARY"]=inprocessLibrary;
        if(!environment[@"VIM_PASSTHROUGH_OPENGL_INLINE"])environment[@"VIM_PASSTHROUGH_OPENGL_INLINE"]=@"1";
        if(!environment[@"VIM_PASSTHROUGH_OPENGL_SURFACE_IMPORT"])environment[@"VIM_PASSTHROUGH_OPENGL_SURFACE_IMPORT"]=@"1";
        if([@[@"tiger",@"leopard",@"snowleopard"] containsObject:self.machine.guest]&&
           !environment[@"VIM_PASSTHROUGH_OPENGL_MAX_VRAM_MB"])
            environment[@"VIM_PASSTHROUGH_OPENGL_MAX_VRAM_MB"]=@"2047";
        if(!environment[@"VIM_DISPLAY_EVENT_DRIVEN"])environment[@"VIM_DISPLAY_EVENT_DRIVEN"]=@"1";
        if(![environment[@"VIM_OPENGL_VRAM_SERVICE"] length])
            environment[@"VIM_OPENGL_VRAM_SERVICE"]=[@"com.mac.virtualintelmac.ram." stringByAppendingString:NSUUID.UUID.UUIDString];
        if(![environment[@"VIM_OPENGL_VRAM_ENDPOINT"] length])
            environment[@"VIM_OPENGL_VRAM_ENDPOINT"]=[self.runtimeDirectory stringByAppendingPathComponent:@"vram-endpoint.plist"];
        if(![environment[@"VIM_OPENGL_DISPLAY_ENDPOINT"] length])
            environment[@"VIM_OPENGL_DISPLAY_ENDPOINT"]=[self.runtimeDirectory stringByAppendingPathComponent:@"graphics-endpoint.plist"];
    }
    // Never inherit a developer's routing override into an unrelated VM.
    [environment removeObjectForKey:@"VIM_AUDIO_OUTPUT_DEVICE"];
    [environment removeObjectForKey:@"VIM_AUDIO_INPUT_DEVICE"];
    for(NSNumber *input in @[@NO,@YES]) {
        NSString *uid=input.boolValue?audioInput:VIMAudioSelection(config,NO);
        if([@[@"default",@"disabled"] containsObject:uid])continue;
        NSArray *devices=VIMHostAudioDevices(input.boolValue);NSDictionary *choice=nil;
        for(NSDictionary *device in devices)if([device[@"UID"] isEqual:uid])choice=device;
        NSUInteger matches=0;for(NSDictionary *device in devices)if([device[@"Name"] isEqual:choice[@"Name"]])matches++;
        if(!choice||matches!=1) {
            if(error)*error=VIMSessionError(VIMLocalized(@"session.the-selected-sound-device-is-unavailable-or-has-a-duplicate", @"The selected sound device is unavailable or has a duplicate name. Choose Default or another device in Sound settings."));
            [self cleanUp];return NO;
        }
        environment[input.boolValue?@"VIM_AUDIO_INPUT_DEVICE":@"VIM_AUDIO_OUTPUT_DEVICE"]=choice[@"Name"];
    }
    environment[@"VIM_INPUT_BACKPRESSURE"]=@"1";
    [environment removeObjectForKey:@"VIM_E1000_LINK_HISTORY"];
    if([NSProcessInfo.processInfo.arguments containsObject:@"--record-network-history"])
        environment[@"VIM_E1000_LINK_HISTORY"]=@"1";
    // Host tuning must not leak between development launches or architectures.
    for(NSString *key in environment.allKeys)
        if([key hasPrefix:@"PVG_"])[environment removeObjectForKey:key];
    [environment removeObjectForKey:@"DYLD_INSERT_LIBRARIES"];
    [environment removeObjectForKey:@"VIM_INSTALLER_DISPLAY_SOCKET"];
    [environment removeObjectForKey:@"VIM_DISPLAY_REFRESH_MS"];
    environment[@"VIM_DISPLAY_REFRESH_RATES"]=[refreshRates componentsJoinedByString:@","];
    [environment addEntriesFromDictionary:@{@"PVG_OOP_DONOR":donor,
        @"PVG_APP_DISPLAY_SOCKET":self.displayConnection.socketPath,@"PVG_TCG_TSO":@"0",
        @"PVG_OOP_REFRESH_RATE":[NSString stringWithFormat:@"%ld",(long)refreshHz],
        @"PVG_TCG_LAZY_JMP_CACHE":@"1",@"PVG_TCG_KEEP_PHYS_TLB":@"1",@"PVG_TCG_INLINE_JMP_CACHE":@"1",
        @"PVG_TCG_NATIVE_FP_FLAGS":@"0",@"PVG_TCG_NATIVE_PACKED_FP":@"1",@"PVG_TCG_NATIVE_EXACT_FP":@"1",
        // Panel capability, not the current logical mode. Creating a1x-only
        // PVG panel prevents macOS from advertising any2x mode for a later
        // live Retina selection. The guest-display tool selects1x or2x.
        @"PVG_OOP_SCALE_FACTOR":@"2",@"PVG_APP_DISPLAY_SCALE":@"2",
        @"PVG_PRESERVE_IOSURFACE":@"1",@"PVG_SHADOW_COALESCE":@"1",
        @"PVG_SHADOW_MAX_CHUNK":@"1048576",@"PVG_SHADOW_TEXTURE_PAGING":@"1"}];
    if(self.secondaryDisplayConnection)environment[@"PVG_APP_DISPLAY_SOCKET_1"]=self.secondaryDisplayConnection.socketPath;
    // The framework cannot raw-blit packed multisample depth/stencil. The
    // ordered transfer adapter was qualified in the CLI harness, but omitted
    // when that harness became this app. Keep its quiet path enabled on Intel;
    // it preserves samples and the original command-buffer event ordering.
    if(!appleSilicon)environment[@"PVG_TEST_MSAA_TRANSFER"]=@"1";
    self.displayConnection.pvgSurfaceTransportEnabled=!installerDisplay;
    if(installerDisplay) {
        [environment removeObjectForKey:@"PVG_APP_DISPLAY_SOCKET"];
        environment[@"VIM_INSTALLER_DISPLAY_SOCKET"]=self.displayConnection.socketPath;
        if(openGLDirectDisplay) {
            // The ordinary embedded display defaults to a 30-ms poll. That
            // caps the accelerated research scanout at ~33 Hz before any
            // rendering/ACK cost. This does not change supported guest paths.
            NSInteger interval=[NSUserDefaults.standardUserDefaults integerForKey:@"VIMLegacyDisplayRefreshMS"];
            environment[@"VIM_DISPLAY_REFRESH_MS"]=[NSString stringWithFormat:@"%ld",(long)(interval>=2&&interval<=1000?interval:MAX(2,1000/refreshHz))];
        }
    }
    // These caches/fast paths are guarded by architectural MMU conditions,
    // not by guest macOS version. The AIR repair is genuinely Mojave-only.
    if(mojave)environment[@"PVG_HOST_AIR_LLVM"]=llvm;
    [environment addEntriesFromDictionary:@{@"PVG_TCG_ALTERNATE_LOOKUP":@"1",
        @"PVG_TCG_PCID_CONTEXTS":@"1",@"PVG_TCG_CONTEXT_JMP_CACHE":@"1",@"PVG_TCG_FAST_PTW":@"1",
        @"PVG_TCG_TLB_FLOOR_BITS":@"12",@"PVG_TCG_TLB_FLOOR_MASK":@"4"}];
    if(!appleSilicon)for(NSString *key in environment.allKeys)
        if([key hasPrefix:@"PVG_TCG_"]||[key hasPrefix:@"PVG_SHADOW_"]||[key hasPrefix:@"PVG_OOP_"]||[key isEqual:@"PVG_HOST_AIR_LLVM"]||[key isEqual:@"PVG_PRESERVE_IOSURFACE"])
            [environment removeObjectForKey:key];
    BOOL referenceTCG=VIMApplyTCGReferenceEnvironment(environment,appleSilicon,emulation,NSProcessInfo.processInfo.arguments);
    self.task.environment=environment;
    if(![self.machine prepareUpdaterDisplayForBoot:error]){[self cleanUp];return NO;}
    NSString *logPath=[self.machine.URL.path stringByAppendingPathComponent:@"State/session.log"];
    if(![NSFileManager.defaultManager fileExistsAtPath:logPath]) [NSFileManager.defaultManager createFileAtPath:logPath contents:nil attributes:nil];
    self.log=[NSFileHandle fileHandleForWritingAtPath:logPath];
    if(!self.log) { if(error)*error=VIMSessionError(VIMLocalized(@"session.could-not-open-the-vm-session-log", @"Could not open the VM session log."));[self cleanUp];return NO; }
    [self.log seekToEndOfFile];self.task.standardOutput=self.log;self.task.standardError=self.log;
    [self.log writeData:[@"\n[Virtual Intel Mac] Memory ordering: normal runtime barriers\n" dataUsingEncoding:NSUTF8StringEncoding]];
    if(referenceTCG)[self.log writeData:[@"\n[Virtual Intel Mac] Development TCG control: optional CPU fast paths disabled; graphics unchanged.\n" dataUsingEncoding:NSUTF8StringEncoding]];
    [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] %@ runtime: %@\n",
        root.length?@"Development override":@"Bundled",qemu] dataUsingEncoding:NSUTF8StringEncoding]];
    self.task.terminationHandler=^(NSTask *task){dispatch_async(dispatch_get_main_queue(), ^{
        VIMSession *session=weakSelf;if(!session||session.task!=task)return;
        session.displayView.inputHandler=nil;
        session.secondaryDisplayView.inputHandler=nil;
        [session.control drainLifecycleEventsAfterExitWithCompletion:^{
        session.status.stringValue=[NSString stringWithFormat:VIMLocalized(@"ui.stopped-exit-d", @"Stopped (exit %d)"),task.terminationStatus];
        session.displayView.displaySleeping=YES;
        session.stateLabel.stringValue=task.terminationStatus==0?VIMLocalized(@"session.this-mac-is-shut-down", @"This Mac is shut down."):VIMLocalized(@"session.this-mac-stopped-unexpectedly-you-can-start-it-again-or", @"This Mac stopped unexpectedly. You can start it again or inspect Session Details.");
        session.statePanel.hidden=NO;session.stateAction.hidden=NO;
        BOOL forcedReset=session.forceResetRequested;
        BOOL guestReboot=(session.relaunchForGuestReboot||forcedReset)&&!session.shutdownRequested&&!session.closeAfterShutdown;
        NSMutableArray *recent=[NSMutableArray array];
        for(NSDate *date in session.recentGuestReboots)if(-date.timeIntervalSinceNow<60)[recent addObject:date];
        BOOL rebootLoop=guestReboot&&!forcedReset&&recent.count>=6;
        if(rebootLoop)guestReboot=NO;
        if(guestReboot)[recent addObject:NSDate.date];session.recentGuestReboots=recent;
        BOOL graphicsRestart=session.relaunchForGraphics&&!session.shutdownRequested&&!session.closeAfterShutdown;
        BOOL relaunch=(graphicsRestart||guestReboot)&&(forcedReset||(task.terminationReason==NSTaskTerminationReasonExit&&task.terminationStatus==0));
        session.forceResetRequested=NO;
        session.relaunchForGraphics=NO;session.relaunchForGuestReboot=NO;
        NSURL *waitingURL=relaunch?session.pendingHostConnectionURL:nil;
        void (^waitingCompletion)(NSError *)=relaunch?session.pendingHostConnectionCompletion:nil;
        if(relaunch){session.pendingHostConnectionURL=nil;session.pendingHostConnectionCompletion=nil;}
        session.shutdownButton.enabled=NO;[session cleanUp];
        if(!relaunch&&task.terminationReason==NSTaskTerminationReasonExit&&task.terminationStatus==0)[session showStoppedScreen];
        if(rebootLoop)VIMPresentError(VIMSessionError(VIMLocalized(@"session.this-mac-restarted-repeatedly-and-was-stopped-open-session-details", @"This Mac restarted repeatedly and was stopped. Open Session Details to check its boot log, then try starting it again.")),session.window);
        if(session.closeAfterShutdown&&task.terminationReason==NSTaskTerminationReasonExit&&task.terminationStatus==0)[session.window close];
        // Successful openMachine publishes its own library notification once
        // the replacement owns the session lock. Do not invite background
        // maintenance into the gap between cleanup and that acquisition.
        if(!relaunch)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        if(relaunch) {
            NSError *failure=nil;
            VIMMachine *fresh=[VIMMachine loadURL:session.machine.URL error:&failure];
            NSWindow *previousWindow=session.window;NSRect previousFrame=previousWindow.frame;
            // The new session chooses its own safe display hardware. A valid
            // setup/privacy restart must also work before graphics publishing;
            // requiring acceleration here strands an otherwise bootable VM.
            if(fresh&&[VIMSession openMachine:fresh error:&failure]) {
                VIMSession *replacement=sessions[SessionKey(fresh)];
                replacement.pendingHostConnectionURL=waitingURL;replacement.pendingHostConnectionCompletion=waitingCompletion;
                if(guestReboot)replacement.recentGuestReboots=recent;
                [replacement.window setFrame:previousFrame display:YES];
                if(replacement.window!=previousWindow)[previousWindow close];
            } else {
                session.guestStatus.stringValue=failure.localizedDescription?:VIMLocalized(@"session.restart-paused-graphics-installation-needs-recovery", @"Restart paused: graphics installation needs recovery.");
                [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
                if(waitingCompletion)waitingCompletion(failure?:VIMSessionError(VIMLocalized(@"session.the-virtual-mac-couldn-t-restart-to-open-the-connection", @"The virtual Mac couldn’t restart to open the connection.")));
            }
        }
        }];
    });};
    if(![self.task launchAndReturnError:error]) { [self cleanUp];return NO; }
    if(self.cameraSocketPath) {
        self.cameraCapture=[VIMCameraCapture new];
        self.cameraCapture.frameRate=VIMCameraFrameRate(self.machine.guest);
        self.cameraCapture.driverChanged=^(BOOL loaded){
            [weakSelf setCameraDriverState:loaded];
        };
        self.cameraCapture.autosenseActivityChanged=^(BOOL active){
            VIMSession *session=weakSelf;
            if(!session||!VIMCameraChimesEnabled(session.machine.editableConfiguration))return;
            VIMPlayAutosenseChime(active);
        };
        [self applyCameraPreferences];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(cameraDevicesChanged:) name:AVCaptureDeviceWasConnectedNotification object:nil];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(cameraDevicesChanged:) name:AVCaptureDeviceWasDisconnectedNotification object:nil];
        [self.cameraCapture startWithSocketPath:self.cameraSocketPath functions:self.cameraFunctions guestOpened:^(NSString *uid){
            VIMSession *session=weakSelf;
            if(!session||![VIMCameraMode(session.machine.editableConfiguration) isEqual:@"autosense"])return;
            if([VIMCameraSelection(session.machine.editableConfiguration) isEqual:uid])return;
            if(![session.machine saveSettings:@{@"CameraDevice":uid} error:NULL])return;
            [session applyCameraPreferences];
            [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        } log:^(NSString *message){
            VIMSession *session=weakSelf;if(!session.log)return;
            [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
        }];
    }
    if(openGLInprocess) {
        rendererPID=[NSString stringWithFormat:@"%d",self.task.processIdentifier];
        if(!VIMPrepareOpenGLSurfaceEndpoint(self.displayConnection,self.task.processIdentifier,self.runtimeDirectory,error)) {
            [self.task terminate];[self cleanUp];return NO;
        }
    }
    if(openGLDirectDisplay) {
        NSDictionary *env=self.task.environment;
        NSString *service=env[@"VIM_OPENGL_VRAM_SERVICE"],*endpoint=env[@"VIM_OPENGL_VRAM_ENDPOINT"];
        int pid=0;NSScanner *scanner=[NSScanner scannerWithString:rendererPID?:@""];
        if(service.length && endpoint.length && [scanner scanInt:&pid] && scanner.isAtEnd && pid>0) {
            NSDictionary *attributes=[NSFileManager.defaultManager attributesOfItemAtPath:endpoint.stringByDeletingLastPathComponent error:NULL];
            BOOL privateDirectory=[attributes[NSFileType] isEqual:NSFileTypeDirectory] &&
                [attributes[NSFileOwnerAccountID] unsignedIntValue]==getuid() &&
                !([attributes[NSFilePosixPermissions] unsignedIntValue]&0077);
            NSDictionary *description=@{@"Version":@1,@"Service":service,@"RendererPID":@(pid),@"ProducerPID":@(self.task.processIdentifier)};
            if(!privateDirectory || ![description writeToFile:endpoint atomically:YES] ||
               ![NSFileManager.defaultManager setAttributes:@{NSFilePosixPermissions:@0600} ofItemAtPath:endpoint error:NULL]) {
                if(openGLInprocess) {
                    if(error)*error=VIMSessionError(VIMLocalized(@"session.the-graphics-memory-connection-could-not-be-prepared", @"The graphics memory connection could not be prepared."));
                    [self.task terminate];[self cleanUp];return NO;
                }
                [self.log writeData:[@"\n[Virtual Intel Mac] Shared graphics memory endpoint unavailable; using copied graphics fallback.\n" dataUsingEncoding:NSUTF8StringEncoding]];
            }
        }
    }
    if([config[@"FileSharingEnabled"] boolValue]&&[VIMNetworkMode(config) isEqual:@"shared"]) {
        self.smbService=[[VIMSMBService alloc] initWithMachine:self.machine port:[config[@"FileSharingPort"] unsignedShortValue]];
        NSError *sharingError=nil;
        if(![self.smbService start:&sharingError])[self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] %@\n",sharingError.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
    }
    [self updateInstallationActivity];
    [self showWindow:nil];[self.window makeKeyAndOrderFront:nil];
    if(unavailableImages.count) {
        NSDictionary *settings=VIMImageClearedSelections(self.machine.editableConfiguration,unavailableImages);
        NSError *failure=nil;
        BOOL forgotten=!settings.count||[self.machine saveSettings:settings error:&failure];
        if(settings.count)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        NSAlert *alert=[NSAlert new];
        alert.messageText=forgotten?(unavailableImages.count==1?VIMLocalized(@"session.an-unavailable-image-was-disconnected", @"An unavailable image was disconnected"):VIMLocalized(@"session.unavailable-images-were-disconnected", @"Unavailable images were disconnected")):VIMLocalized(@"session.an-image-couldn-t-be-found", @"An image couldn’t be found");
        NSMutableArray *names=[NSMutableArray new];
        for(NSNumber *slot in [unavailableImages.allKeys sortedArrayUsingSelector:@selector(compare:)])[names addObject:[unavailableImages[slot] lastPathComponent]];
        alert.informativeText=[NSString stringWithFormat:VIMLocalized(@"session.your-virtual-mac-started-without", @"Your virtual Mac started without %@. %@"),[names componentsJoinedByString:@", "],
            forgotten?VIMLocalized(@"session.to-reconnect-an-image-choose-its-current-location-when-its", @"To reconnect an image, choose its current location when its file or drive is available."):VIMLocalized(@"session.its-saved-selection-couldn-t-be-cleared-you-can-still", @"Its saved selection couldn’t be cleared. You can still disconnect it from CD/DVD or choose it again when its drive is available.")];
        [alert addButtonWithTitle:VIMLocalized(@"common.ok", @"OK")];[alert addButtonWithTitle:VIMLocalized(@"settings.connect-image", @"Connect Image…")];
        VIMPresentAlert(alert,self.window,^(NSModalResponse response){
            if(response==NSAlertSecondButtonReturn)[VIMSession chooseOpticalMediaForMachine:self.machine window:self.window];
        });
    }
    self.resizeArmed=!installerDisplay||(openGLDirectDisplay&&!classicInstaller);
    [self connectControlWithCompletion:^(NSError *failure){
        VIMSession *session=weakSelf;if(!session.task.running)return;
        session.status.stringValue=failure?failure.localizedDescription:VIMLocalized(@"session.running", @"Running");
        session.shutdownButton.enabled=failure==nil;
        if(!failure){
            [session.window.contentView layoutSubtreeIfNeeded];
            [session scheduleResize];
            if(!session.machine.preMetalGuest && !session.videoBridge && session.runtimeDirectory) {
                VIMVideoBridge *vb=[VIMVideoBridge new];
                if([vb startWithSocketPath:[session.runtimeDirectory stringByAppendingPathComponent:@"video"] error:NULL])
                    session.videoBridge=vb;
            }
        }
        // Seed the known installed/installer range before delivering input;
        // the later bound-driver observation can still override it.
        session.legacyTabletGuest=VIMUsesLegacyTabletCalibration(session.machine.guest);
        session.legacyTabletObserved=NO;session.legacyTabletObservationAttempts=0;
        session.tigerUpdateIgnoresChecked=NO;session.tigerUpdateIgnoresFailures=0;
        session.automaticTabletTrim=VIMInitialTabletTrim(session.machine.guest,classicInstaller);
        session.tabletTrim=VIMConfiguredTabletTrim(session.machine.editableConfiguration,session.automaticTabletTrim);
        session.displayView.releaseWithControlOption=![session.machine.editableConfiguration[@"InputReleaseShortcut"] isEqual:@"command-option"];
        session.displayView.supportsRelativeMouseMode=session.machine.preMetalGuest;
        if(!failure){
            session.displayView.relativeMouseModeObserver=^{[weakSelf selectPointerDevice];[weakSelf installWindowControls:weakSelf.task.running];};
            [session selectPointerDevice];
        }
        __block BOOL pointerMoveInFlight=NO;
        __block NSArray *pendingPointerMove=nil;
        __block void (^dispatchPointerMove)(NSArray *)=nil;
        __weak __block void (^weakDispatchPointerMove)(NSArray *)=nil;
        dispatchPointerMove=^(NSArray *moveEvents){
            pointerMoveInFlight=YES;
            [weakSelf.control execute:@"input-send-event" arguments:@{@"events":moveEvents} completion:^(id result,NSError *error){
                pointerMoveInFlight=NO;
                if(error && weakSelf.task.running)weakSelf.status.stringValue=error.localizedDescription;
                NSArray *next=pendingPointerMove;
                if(next&&weakSelf.task.running) {
                    pendingPointerMove=nil;
                    void (^again)(NSArray *)=weakDispatchPointerMove;
                    if(again)again(next);
                }
            }];
        };
        weakDispatchPointerMove=dispatchPointerMove;
        if(!failure)session.displayView.inputHandler=^(NSArray *events){
            if([weakSelf.lastRunState isEqual:@"suspended"]) {
                if(weakSelf.wakePending)return;
                weakSelf.wakePending=YES;
                [weakSelf.control execute:@"system_wakeup" arguments:@{} completion:^(id result,NSError *error){
                    weakSelf.wakePending=NO;
                    if(!error) {
                        weakSelf.lastRunState=nil;
                        [weakSelf.displayView releasePressedKeys];
                        [weakSelf refreshRunState];
                    } else weakSelf.status.stringValue=error.localizedDescription;
                }];
                return;
            }
            NSUInteger trim=weakSelf.tabletTrim;
            if(trim) {
                // IOHIDEventDriver splits its removal percentage between both
                // ends of the tablet range. An installed override may be zero.
                NSMutableArray *calibrated=nil;
                const int64_t maximum=32767,inset=maximum*trim/200,span=maximum-2*inset;
                for(NSUInteger index=0;index<events.count;index++) {
                    NSDictionary *event=events[index],*data=event[@"data"];
                    NSNumber *value=data[@"value"];NSString *axis=data[@"axis"];
                    if(![event[@"type"] isEqual:@"abs"]||
                       (![@"x" isEqual:axis]&&![@"y" isEqual:axis])||
                       ![value isKindOfClass:NSNumber.class]||value.longLongValue<0||value.longLongValue>maximum)continue;
                    if(!calibrated)calibrated=[events mutableCopy];
                    NSMutableDictionary *mapped=[data mutableCopy];
                    mapped[@"value"]=@(inset+(value.longLongValue*span+maximum/2)/maximum);
                    calibrated[index]=@{@"type":@"abs",@"data":mapped};
                }
                if(calibrated)events=calibrated;
            }
            void (^observer)(CFTimeInterval,NSError *)=weakSelf.displayView.diagnosticInputObserver;
            BOOL purePointerMove=(observer==nil&&events.count>0);
            if(purePointerMove) {
                for(NSDictionary *event in events) {
                    if(![event[@"type"] isEqual:@"abs"]){purePointerMove=NO;break;}
                }
            }
            if(purePointerMove) {
                if(pointerMoveInFlight){pendingPointerMove=events;return;}
                dispatchPointerMove(events);
                return;
            }
            if(pendingPointerMove) {
                BOOL startsWithAbs=events.count>=2&&[events[0][@"type"] isEqual:@"abs"]&&[events[1][@"type"] isEqual:@"abs"];
                if(!startsWithAbs)events=[pendingPointerMove arrayByAddingObjectsFromArray:events];
                pendingPointerMove=nil;
            }
            CFTimeInterval inputQueued=observer?CACurrentMediaTime():0;
            [weakSelf.control execute:@"input-send-event" arguments:@{@"events":events} completion:^(id result,NSError *error){
                if(observer)observer(inputQueued,error);
                if(error && weakSelf.task.running)weakSelf.status.stringValue=error.localizedDescription;
            }];
        };
        if(!failure&&session.secondaryDisplayView)session.secondaryDisplayView.inputHandler=session.displayView.inputHandler;
        if(!failure&&VIMTrackpadModelForGuest(session.machine.guest)) {
            __block BOOL trackpadFrameInFlight=NO;
            __block NSDictionary *pendingTrackpadArgs=nil;
            __block __weak void (^weakDispatchTrackpad)(NSDictionary *args)=nil;
            void (^dispatchTrackpad)(NSDictionary *args)=^(NSDictionary *args){
                trackpadFrameInFlight=YES;
                [weakSelf.control execute:@"vim-trackpad-frame" arguments:args completion:^(id result,NSError *error){
                    trackpadFrameInFlight=NO;
                    if(pendingTrackpadArgs) {
                        NSDictionary *next=pendingTrackpadArgs;
                        pendingTrackpadArgs=nil;
                        void (^again)(NSDictionary *)=weakDispatchTrackpad;
                        if(again)again(next);
                    }
                }];
            };
            weakDispatchTrackpad=dispatchTrackpad;
            session.displayView.trackpadFrameHandler=^(uint64_t tsMs,NSArray<NSDictionary *> *fingers){
                NSDictionary *args=@{@"device":@"trackpad",@"ts-ms":@(tsMs),@"fingers":fingers?:@[]};
                BOOL critical=(fingers.count==0);
                if(!critical) {
                    for(NSDictionary *f in fingers) {
                        NSInteger ph=[f[@"phase"] integerValue];
                        if(ph==0||ph==2){critical=YES;break;}
                    }
                }
                if(!critical&&trackpadFrameInFlight) {
                    pendingTrackpadArgs=args;
                    return;
                }
                if(critical) {
                    pendingTrackpadArgs=nil;
                    [weakSelf.control execute:@"vim-trackpad-frame" arguments:args completion:^(id result,NSError *error){}];
                    return;
                }
                dispatchTrackpad(args);
            };
            if(session.secondaryDisplayView)
                session.secondaryDisplayView.trackpadFrameHandler=session.displayView.trackpadFrameHandler;
        }
        if(!failure) {
            if(session.resumingSavedState) {
                [session finishIncomingResume];
            } else {
                if(config[@"NetworkConnected"]&&![config[@"NetworkConnected"] boolValue])
                    [session.control execute:@"set_link" arguments:@{@"name":@"ethernet",@"up":@NO} completion:^(id result,NSError *error){
                        if(error){VIMPresentError(error,session.window);return;}
                        [session.control execute:@"cont" arguments:@{} completion:^(id result,NSError *failure){if(failure)VIMPresentError(failure,session.window);}];
                    }];
                // A newly opened guest accepts typing immediately, without requiring
                // a mouse click on its framebuffer first. Don't steal focus if the
                // user has already switched to another window during startup.
                if(openGLInprocess && !(config[@"NetworkConnected"]&&![config[@"NetworkConnected"] boolValue]))
                    [session.control execute:@"cont" arguments:@{} completion:^(id result,NSError *error){
                        if(error)VIMPresentError(error,session.window);
                    }];
            }
            if(session.window.isKeyWindow)[session.window makeFirstResponder:session.displayView];
            [session refreshRunState];
            [session refreshGuestStatus];
            session.statusTimer=[NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer){
                [weakSelf refreshRunState];
                [weakSelf servicePendingHostConnection];
                [weakSelf serviceDiagnosticRequest];
            }];
            NSArray *args=NSProcessInfo.processInfo.arguments;
            NSUInteger debug=[args indexOfObject:@"--guest-diagnostics"];
            NSUInteger target=NSNotFound;
            for(NSString *operation in @[@"--open-vm",@"--repair-vm",@"--install-vm",@"--prepare-vm"])
                if(target==NSNotFound)target=[args indexOfObject:operation];
            BOOL selected=target!=NSNotFound&&target+1<args.count&&
                [[args[target+1] stringByResolvingSymlinksInPath] isEqual:session.machine.URL.URLByResolvingSymlinksInPath.path];
            if([args containsObject:@"--guest-diagnostics-root"])
                session.diagnosticDirectory=VIMMultiMachineDiagnosticDirectory(args,session.machine);
            else if(selected&&debug!=NSNotFound&&debug+1<args.count&&[args[debug+1] isAbsolutePath])
                session.diagnosticDirectory=args[debug+1];
            if(session.diagnosticDirectory) {
                NSDictionary *identity=@{@"Session":session.runtimeDirectory.lastPathComponent};
                [[NSJSONSerialization dataWithJSONObject:identity options:0 error:nil]
                    writeToFile:[session.diagnosticDirectory stringByAppendingPathComponent:@"Session.json"] atomically:YES];
            }
        }
    }];
    return YES;
}
- (void)connectControlWithCompletion:(void (^)(NSError *))completion {
    if(!self.task.running)return;
    __weak VIMSession *weakSelf=self;
    [self.control connectWithCompletion:^(NSError *error){
        VIMSession *session=weakSelf;if(!session.task.running)return;
        if(!error){completion(nil);return;}
        // Cold helper startup / busy TCG can outlast the initial greeting.
        // Retry the same authenticated app-owned socket, not guest services.
        // Otherwise a visible installer can permanently have no input handler.
        session.status.stringValue=error.localizedDescription;
        [session.controlRetryTimer invalidate];
        session.controlRetryTimer=[NSTimer scheduledTimerWithTimeInterval:2 repeats:NO block:^(NSTimer *timer){
            [weakSelf connectControlWithCompletion:completion];
        }];
    }];
}
- (void)serviceDiagnosticRequest {
    // Explicit development opt-in. Reuse the app-owned serial connection;
    // a second QGA client would steal replies and interrupt guest setup.
    if(!self.diagnosticDirectory||self.diagnosticPending)return;
    NSString *request=[self.diagnosticDirectory stringByAppendingPathComponent:@"Request.json"];
    struct stat st;
    if(lstat(request.fileSystemRepresentation,&st)||!S_ISREG(st.st_mode)||st.st_uid!=getuid()||st.st_size>65536)return;
    NSData *data=[NSData dataWithContentsOfFile:request];
    NSDictionary *command=data?[NSJSONSerialization JSONObjectWithData:data options:0 error:nil]:nil;
    if(![command isKindOfClass:NSDictionary.class])return;
    NSString *diagnosticSession=self.runtimeDirectory.lastPathComponent;
    BOOL stale=!VIMDiagnosticRequestMatchesSession(command,diagnosticSession);
    // Framebuffer/emulator reports need no guest agent. Explicit process-only
    // inspection can also coexist with a provisioning child on the existing
    // multiplexed owner; it never stages files or changes that transaction.
    BOOL independent=[@[@"capture",@"capture-burst",@"trackpad-frame",@"inspect-hardware",@"guest-processes",@"guest-process-sample",@"installer-log",@"cursor-state",@"network-details",@"configuration",@"display-state",@"display-fingerprint",@"display-buffer-count",@"display-acquire-async",@"pointer-workload",@"key-workload",@"fullscreen",@"passthrough-opengl-release-bql",@"opengl-pirq-f-pic",@"suspend-vm",@"performance-hud",@"set-color-space",@"resize-window",@"set-display-pixels",@"secondary-display-state"] containsObject:command[@"Action"]?:@""];
    if(!stale&&!independent&&(self.guestPending||self.preparing||self.bootPolicyPending||self.clipboardPending||self.videoProvisionInFlight||self.dropPending))return;
    NSString *consumed=[self.diagnosticDirectory stringByAppendingPathComponent:@"Running.json"];
    if(rename(request.fileSystemRepresentation,consumed.fileSystemRepresentation))return;
    self.diagnosticPending=YES;
    NSString *output=[self.diagnosticDirectory stringByAppendingPathComponent:@"Result.json"];
    void (^finish)(NSDictionary *)=^(NSDictionary *result){
        NSMutableDictionary *reply=[result mutableCopy];
        reply[@"Session"]=diagnosticSession?:@"";
        if(command[@"RequestID"])reply[@"RequestID"]=command[@"RequestID"];
        [[NSJSONSerialization dataWithJSONObject:reply options:NSJSONWritingPrettyPrinted error:nil] writeToFile:output atomically:YES];
        unlink(consumed.fileSystemRepresentation);self.diagnosticPending=NO;
        // Resume provisioning deferred while this command owned the agent.
        // In particular, an explicit clipboard-on request must not wait for
        // the next minute-long status refresh after releasing that ownership.
        [self updateClipboardForBoot:self.usernameBoot];
    };
    if(stale){finish(@{@"Error":@"This diagnostic belongs to another or unknown VM session. No command was sent. Retry deliberately against the current session."});return;}
    if([command[@"Action"] isEqual:@"capture"]){
        [self.displayView capturePNG:^(NSData *png){
            BOOL saved=[png writeToFile:[self.diagnosticDirectory stringByAppendingPathComponent:@"Frame.png"] atomically:YES];
            finish(@{@"Captured":@(saved)});
        }];return;
    }
    if([command[@"Action"] isEqual:@"sync-guest-clock"]){
        // The same path as a host wake, which a test cannot trigger by itself.
        [self scheduleGuestClockSync:@"a diagnostic request"];finish(@{@"Scheduled":@YES});return;
    }
    if([command[@"Action"] isEqual:@"cursor-state"]){finish([self.displayView cursorDiagnostics]);return;}
    if([command[@"Action"] isEqual:@"display-fingerprint"]){
        if(![command[@"Enabled"] isKindOfClass:NSNumber.class]){finish(@{@"Error":@"Choose fingerprint measurement on or off."});return;}
        BOOL enabled=[command[@"Enabled"] boolValue];NSDictionary *observed=nil;
        if(!enabled)observed=self.displayView.frameDiagnostics;
        [self.displayView setFingerprintMeasurementEnabled:enabled];
        [self.displayView setFingerprintTraceEnabled:enabled];
        // Return the final observed generation/trace before disarming it.
        finish(@{@"Frame":observed?:self.displayView.frameDiagnostics,@"MeasurementEnabledAfter":@(enabled)});return;
    }
    if([command[@"Action"] isEqual:@"pointer-workload"]){
        __weak VIMSession *weakSelf=self;
        VIMResearchPointerWorkload(self.displayView,command,^BOOL{return weakSelf.task.running;},finish);return;
    }
    if([command[@"Action"] isEqual:@"key-workload"]){
        __weak VIMSession *weakSelf=self;
        VIMResearchKeyWorkload(self.displayView,command,^BOOL{return weakSelf.task.running;},finish);return;
    }
    if([command[@"Action"] isEqual:@"display-buffer-count"]){
        NSNumber *count=command[@"Count"];
        if(!self.machine.openGLResearchGuest || ![count isKindOfClass:NSNumber.class] ||
           (count.doubleValue!=2 && count.doubleValue!=3) ||
           ![self.displayView setPresentationDrawableCount:count.unsignedIntegerValue]){
            finish(@{@"Error":@"Choose a Metal swap-queue depth of 2 or 3 for a research Mac."});return;
        }
        finish(@{@"Frame":self.displayView.frameDiagnostics});return;
    }
    if([command[@"Action"] isEqual:@"display-acquire-async"]){
        if(!self.machine.openGLResearchGuest || ![command[@"Enabled"] isKindOfClass:NSNumber.class]){
            finish(@{@"Error":@"This presentation experiment requires a research Mac and Enabled boolean."});return;
        }
        self.displayView.asynchronousDrawableAcquisition=[command[@"Enabled"] boolValue];
        finish(@{@"Frame":self.displayView.frameDiagnostics});return;
    }
    if([@[@"passthrough-opengl-release-bql",@"opengl-pirq-f-pic"] containsObject:command[@"Action"]?:@""]){
        BOOL routing=[command[@"Action"] isEqual:@"opengl-pirq-f-pic"];
        NSNumber *enabled=command[routing?@"Route":@"Enabled"];
        if(!self.machine.openGLResearchGuest||(enabled&&![enabled isKindOfClass:NSNumber.class])){
            finish(@{@"Error":@"This diagnostic requires a research Mac and an optional Enabled boolean."});return;
        }
        if(routing&&enabled&&(enabled.doubleValue!=enabled.unsignedIntegerValue||enabled.unsignedIntegerValue>255)){
            finish(@{@"Error":@"Choose the exact original or masked routing byte (0–255)."});return;
        }
        NSArray *parents=@[@"/machine/peripheral-anon",@"/machine/unattached",@"/machine/peripheral"];
        __block NSUInteger remaining=parents.count;
        NSMutableArray *matches=[NSMutableArray array];
        for(NSString *parent in parents)[self.control execute:@"qom-list" arguments:@{@"path":parent} completion:^(id objects,NSError *error){
            dispatch_async(dispatch_get_main_queue(),^{
                if(!error&&[objects isKindOfClass:NSArray.class])for(NSDictionary *entry in objects)
                    if([entry[@"type"] isEqual:routing?@"child<ICH9-LPC>":@"child<vmware-svga>"]&&[entry[@"name"] isKindOfClass:NSString.class])
                        [matches addObject:[parent stringByAppendingPathComponent:entry[@"name"]]];
                if(--remaining)return;
                if(matches.count!=1){finish(@{@"Error":@"A unique research hardware device was not found."});return;}
                NSMutableDictionary *args=[@{@"path":matches.firstObject,@"property":routing?@"x-pirq-f-pic-route":@"x-passthrough-opengl-release-bql"} mutableCopy];
                if(enabled)args[@"value"]=routing?enabled:@([enabled boolValue]);
                [self.control execute:enabled?@"qom-set":@"qom-get" arguments:args completion:^(id value,NSError *failure){
                    finish(failure?@{@"Error":failure.localizedDescription}:@{routing?@"Route":@"Enabled":enabled?(routing?enabled:@([enabled boolValue])):value?:@NO});
                }];
            });
        }];return;
    }
    if([command[@"Action"] isEqual:@"fullscreen"]) {
        if(![command[@"Enabled"] isKindOfClass:NSNumber.class]){finish(@{@"Error":@"Choose fullscreen on or off."});return;}
        BOOL desired=[command[@"Enabled"] boolValue];
        if(((self.window.styleMask&NSWindowStyleMaskFullScreen)!=0)==desired) {
            finish(@{@"Changed":@NO,@"FullScreen":@(desired),@"Frame":self.displayView.frameDiagnostics?:@{}});return;
        }
        __block BOOL ended=NO;__block id observer=nil;
        __weak VIMSession *weakSelf=self;
        void (^complete)(BOOL)=^(BOOL notified){
            if(ended)return;ended=YES;
            if(observer){[NSNotificationCenter.defaultCenter removeObserver:observer];observer=nil;}
            VIMSession *session=weakSelf;
            BOOL actual=(session.window.styleMask&NSWindowStyleMaskFullScreen)!=0;
            if(!notified||actual!=desired){finish(@{@"Error":@"The fullscreen window transition did not finish.",@"FullScreen":@(actual)});return;}
            finish(@{@"Changed":@YES,@"FullScreen":@(actual),@"Frame":session.displayView.frameDiagnostics?:@{}});
        };
        observer=[NSNotificationCenter.defaultCenter addObserverForName:desired?NSWindowDidEnterFullScreenNotification:NSWindowDidExitFullScreenNotification
            object:self.window queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note){
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,200*NSEC_PER_MSEC),dispatch_get_main_queue(),^{complete(YES);});
            }];
        [NSApp activateIgnoringOtherApps:YES];[self.window makeKeyAndOrderFront:nil];
        // The real View menu targets this exact AppKit action. No alternate
        // emulator/display path, synthetic host input or window geometry hack.
        [self.window toggleFullScreen:nil];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,8*NSEC_PER_SEC),dispatch_get_main_queue(),^{complete(NO);});return;
    }
    if([command[@"Action"] isEqual:@"display-state"]) {
        NSMenu *view=VIMMenuItem(NSApp.mainMenu, @"vim.view").submenu;[view update];
        NSMenu *menu=VIMMenuItem(view, @"vim.resolution").submenu;[menu update];
        NSMutableArray *items=[NSMutableArray new];
        for(NSMenuItem *item in menu.itemArray)if(item.target==self&&item.action==@selector(changeRetinaMode:))
            [items addObject:@{@"Title":item.title,@"Selected":@(item.state==NSControlStateValueOn),@"Enabled":@(item.enabled)}];
        finish(@{@"Mode":self.displayMode?:@"",@"Pending":@(self.displayModePending),@"FullScreen":@((self.window.styleMask&NSWindowStyleMaskFullScreen)!=0),@"Frame":self.displayView.frameDiagnostics?:@{},
            @"PowerObserver":@{@"Connected":@(self.powerBridge.connected),@"Transport":self.powerBridge.diagnosticState?:@{}},
            @"LastVerifiedSelection":self.observedDisplayMode?:@{},@"MenuItems":items,
            @"Refresh":self.displayConnection.refreshDiagnostics?:@{}});return;
    }
    if([command[@"Action"] isEqual:@"display-mode"]) {
        if(!self.task.running){finish(@{@"Error":@"Start the virtual Mac before qualifying its display."});return;}
        [self applyDisplayMode:command[@"Mode"] completion:^(NSDictionary *observed,NSError *error){
            finish(error?@{@"Error":error.localizedDescription}:@{@"Applied":@YES,@"Mode":self.displayMode,@"Observed":observed?:@{}});
        }];return;
    }
    if([command[@"Action"] isEqual:@"network-details"]) {
        NSMutableDictionary *details=[[VIMSession networkDetailsForMachine:self.machine] mutableCopy];
        NSMutableArray *items=[NSMutableArray new];for(NSMenuItem *item in [self deviceMenuForKind:@"Network"].itemArray)if(!item.separatorItem)[items addObject:item.title];
        details[@"MenuItems"]=items;finish(details);return;
    }
    if([command[@"Action"] isEqual:@"configuration"]) {
        NSString *pane=command[@"Pane"];
        if(![@[@"General",@"Graphics",@"Network",@"Sound",@"File Sharing",@"Remote Login",@"Clipboard"] containsObject:pane]){finish(@{@"Error":@"Choose a supported configuration pane."});return;}
        [VIMMachineSettings showForMachine:self.machine section:[@[@"File Sharing",@"Remote Login",@"Clipboard"] containsObject:pane]?@"Sharing":([pane isEqual:@"General"]?@"General":@"Hardware") category:pane window:self.window];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,200*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            NSError *error=nil;BOOL saved=[VIMMachineSettings captureForMachine:self.machine toURL:[NSURL fileURLWithPath:[self.diagnosticDirectory stringByAppendingPathComponent:@"Configuration.png"]] error:&error];
            finish(error?@{@"Error":error.localizedDescription}:@{@"Captured":@(saved)});
        });return;
    }
    if([command[@"Action"] isEqual:@"usb-devices"]) {finish(@{@"Devices":VIMHostUSBDevices(),@"Attached":self.usbAttached?:@{}});return;}
    if([command[@"Action"] isEqual:@"menu-state"]) {
        if([command[@"Context"] isEqual:@"library"])[(id)NSApp.delegate showLibrary:nil];
        else if([command[@"Context"] isEqual:@"about"]) {
            [(id)NSApp.delegate showAbout:nil];
            if([NSApp.keyWindow isKindOfClass:NSPanel.class])self.diagnosticAboutWindow=NSApp.keyWindow;
        } else if([command[@"Context"] isEqual:@"guest"]) {
            [self.diagnosticAboutWindow performClose:nil];self.diagnosticAboutWindow=nil;
            [NSApp activateIgnoringOtherApps:YES];
            [self.window makeKeyAndOrderFront:nil];
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,300*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            NSMutableDictionary *state=[NSMutableDictionary new];
            for(NSString *name in @[@"File",@"Actions",@"Devices"]) {
                NSMenuItem *root=VIMMenuItem(NSApp.mainMenu, [@"vim." stringByAppendingString:name.lowercaseString]);[root.submenu update];
                NSMutableArray *items=[NSMutableArray new];
                for(NSMenuItem *item in root.submenu.itemArray)if(!item.separatorItem)[items addObject:@{@"Title":item.title,@"Enabled":@(item.enabled)}];
                state[name]=@{@"Present":@(root!=nil),@"Hidden":@(root.hidden),@"Items":items};
            }
            finish(state);
        });return;
    }
    if([command[@"Action"] isEqual:@"usb-storage-access"]) {
        NSDictionary *selected=nil;
        for(NSDictionary *device in VIMHostUSBDevices())if([device[@"LocationID"] isEqual:command[@"LocationID"]])selected=device;
        if(!selected){finish(@{@"Error":@"The requested physical USB device is not connected."});return;}
        NSMutableArray *protected=[NSMutableArray new];for(VIMSession *session in sessions.allValues)if(session.machine.URL)[protected addObject:session.machine.URL];
        VIMHostRequestUSBStorageAccess(selected,protected,^(NSError *error){finish(error?@{@"Error":error.localizedDescription}:@{@"PreflightCompleted":@YES,@"CaptureVerified":@NO});});return;
    }
    if([command[@"Action"] isEqual:@"usb-interface-policy"]) {
        NSDictionary *selected=nil;
        for(NSDictionary *device in VIMHostUSBDevices())if([device[@"LocationID"] isEqual:command[@"LocationID"]])selected=device;
        if(!selected){finish(@{@"Error":@"The requested physical USB device is not connected."});return;}
        [self ensureUSBClient];
        [self.usbClient checkStorageInterface:selected inUserSession:[command[@"UserSession"] isEqual:@YES] completion:^(NSDictionary *result,NSError *error){
            finish(error?@{@"Error":error.localizedDescription}:result);
        }];return;
    }
    if([command[@"Action"] isEqual:@"usb-connect"]||[command[@"Action"] isEqual:@"usb-disconnect"]) {
        if(!self.task.running||self.usbOperationPending){finish(@{@"Error":@"USB is not ready for another operation."});return;}
        NSDictionary *selected=nil;
        for(NSDictionary *device in VIMHostUSBDevices())if([device[@"LocationID"] isEqual:command[@"LocationID"]])selected=device;
        if(!selected){finish(@{@"Error":@"The requested physical USB device is not connected."});return;}
        [self ensureUSBClient];
        NSString *identifier=selected[@"Identifier"];self.usbOperationPending=YES;
        void (^done)(NSError *)=^(NSError *error){self.usbOperationPending=NO;if(!error){
            if([command[@"Action"] isEqual:@"usb-disconnect"])[self.usbAttached removeObjectForKey:identifier];
            else {if(!self.usbAttached)self.usbAttached=[NSMutableDictionary new];self.usbAttached[identifier]=selected[@"Name"];}
        }finish(error?@{@"Error":error.localizedDescription}:@{@"Attached":self.usbAttached?:@{}});};
        if([command[@"Action"] isEqual:@"usb-disconnect"]){[self.usbClient disconnectDevice:identifier control:self.control completion:done];return;}
        NSMutableArray *protected=[NSMutableArray arrayWithObject:NSBundle.mainBundle.bundleURL];
        [protected addObjectsFromArray:VIMLibraryLocation.configuredURLs];
        for(VIMSession *session in sessions.allValues)if(session.machine.URL)[protected addObject:session.machine.URL];
        NSError *error=nil;NSDictionary *storage=VIMHostUSBStorageInfo(selected,protected,&error);
        if(!storage||[storage[@"Protected"] boolValue]){done(error?:VIMSessionError(@"The selected USB device contains the app or a virtual Mac library."));return;}
        void (^connect)(void)=^{[self.usbClient prepareWithCompletion:^(NSError *failure){if(failure){done(failure);return;}
            [self.usbClient connectDevice:selected processID:self.task.processIdentifier directory:self.runtimeDirectory control:self.control completion:done];
        }];};
        BOOL mounted=[storage[@"MountedVolumes"] count]>0;
        if(mounted&&![command[@"Unmount"] isEqual:@YES]){done(VIMSessionError(@"Explicit normal-unmount confirmation is required."));return;}
        VIMHostRequestUSBStorageAccess(selected,protected,^(NSError *failure){
            if(failure){done(failure);return;}
            if(!self.task.running){done(VIMSessionError(@"This virtual Mac has stopped."));return;}
            // Developer harness can confirm only normal unmount, never force.
            if(mounted)VIMHostReleaseUSBDisks(selected,protected,NO,^(NSError *error){if(error)done(error);else connect();});
            else connect();
        });return;
    }
    if([command[@"Action"] isEqual:@"insert-disc"]) {
        NSString *path=command[@"Path"];
        if(![path isKindOfClass:NSString.class]||(path.length&&!path.isAbsolutePath)){finish(@{@"Error":@"Choose an absolute disc-image path, or an empty path to eject."});return;}
        NSNumber *slot=command[@"Slot"]?:@0;
        if(![slot isKindOfClass:NSNumber.class]||slot.doubleValue!=slot.unsignedIntegerValue||slot.unsignedIntegerValue>=VIMImageSlotCount){finish(@{@"Error":@"Choose an image drive from0 to3."});return;}
        [VIMSession insertImage:path slot:slot.unsignedIntegerValue machine:self.machine completion:^(NSError *error){
            if(error){finish(@{@"Error":error.localizedDescription});return;}
            NSMutableArray *images=[NSMutableArray new];
            for(NSDictionary *image in [VIMSession connectedImagesForMachine:self.machine]) {
                NSMenuItem *item=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"ui.disconnect", @"Disconnect") action:@selector(ejectOpticalMedia:) keyEquivalent:@""];item.representedObject=image[@"Slot"];
                NSMutableDictionary *entry=[image mutableCopy];entry[@"CanDisconnect"]=@([self validateMenuItem:item]);[images addObject:entry];
            }
            finish(@{@"Inserted":@(path.length>0),@"Images":images,@"MediaChangePending":@(self.mediaChangePending)});
        }];return;
    }
    if([command[@"Action"] isEqual:@"shutdown-vm"]) {
        if(self.preparing||self.preparationRequested){finish(@{@"Error":@"Wait for guest setup to finish before shutting down."});return;}
        [self shutdown:self];finish(@{@"Requested":@(self.shutdownRequested)});return;
    }
    if([command[@"Action"] isEqual:@"suspend-vm"]) {
        if(!VIMSuspendResumeEnabled()){finish(@{@"Error":@"Suspend & Instant Resume is turned off (VIMEnableSuspendResume)."});return;}
        if(!self.task.running||self.preparing||self.suspendPending){finish(@{@"Error":@"VM is not ready to suspend."});return;}
        [self suspendMachine:self];finish(@{@"Requested":@(self.suspendPending)});return;
    }
    if([command[@"Action"] isEqual:@"performance-hud"]) {
        if(!VIMPerformanceHUDEnabled()){finish(@{@"Error":@"Performance HUD is turned off (VIMEnablePerformanceHUD)."});return;}
        [self togglePerformanceHUD:nil];
        finish(@{@"Shown":@(self.performancePopover.shown),
                 @"Snapshot":[self.displayView livePerformanceSnapshot],
                 @"DisplayText":self.perfDisplayLabel.stringValue?:@"",
                 @"GPUText":self.perfGPULabel.stringValue?:@"",
                 @"CPUText":self.perfCPULabel.stringValue?:@""});return;
    }
    if([command[@"Action"] isEqual:@"set-color-space"]) {
        NSString *mode=command[@"Mode"];
        NSError *err=nil;
        if(![@[@"auto",@"p3",@"hdr",@"srgb"] containsObject:mode]||![self.machine saveSettings:@{@"DisplayColorSpace":mode} error:&err]) {
            finish(@{@"Error":err.localizedDescription?:@"Invalid color space mode."});return;
        }
        [VIMSession displayScalingPreferencesChangedForMachine:self.machine];
        finish(@{@"Mode":mode,@"Frame":self.displayView.frameDiagnostics});return;
    }
    if([command[@"Action"] isEqual:@"resize-window"]) {
        NSNumber *w=command[@"Width"],*h=command[@"Height"];
        if(![w isKindOfClass:NSNumber.class]||![h isKindOfClass:NSNumber.class]||w.doubleValue<640||h.doubleValue<400) {
            finish(@{@"Error":@"Invalid window size."});return;
        }
        if(command[@"AutoResize"]) {
            [self.machine saveSettings:@{@"DisplayAutoResize":@([command[@"AutoResize"] boolValue])} error:nil];
            [VIMSession displayScalingPreferencesChangedForMachine:self.machine];
        }
        [self.window setContentSize:NSMakeSize(w.doubleValue,h.doubleValue)];
        finish(@{@"Width":w,@"Height":h,@"AutoResize":@(VIMDisplayAutoResize(self.machine.editableConfiguration))});return;
    }
    if([command[@"Action"] isEqual:@"trackpad-frame"]) {
        if(!self.task.running||!self.displayView.trackpadFrameHandler) {
            finish(@{@"Error":@"Trackpad is not active for this guest."});return;
        }
        NSArray *frames=[command[@"Frames"] isKindOfClass:NSArray.class]?command[@"Frames"]:nil;
        if(frames.count) {
            // Replay a timed sequence of multitouch frames (e.g. smooth 2-finger scroll
            // or pinch) inside the app at native cadence without 1-second Request polling.
            NSMutableArray *seq=[frames mutableCopy];
            __block NSUInteger idx=0;
            __block uint64_t baseTs=(uint64_t)llround(CACurrentMediaTime()*1000.0);
            __weak VIMSession *ws=self;
            __block void (^step)(void)=nil;
            step=^{
                VIMSession *s=ws;
                if(!s||!s.task.running||!s.displayView.trackpadFrameHandler||idx>=seq.count) {
                    void (^done)(NSDictionary *)=finish;NSUInteger sent=idx;
                    step=nil;done(@{@"Sent":@(sent)});return;
                }
                NSDictionary *f=seq[idx++];
                uint64_t ts=[f[@"TsMs"] isKindOfClass:NSNumber.class]?[f[@"TsMs"] unsignedLongLongValue]:(baseTs+(uint64_t)idx*12);
                NSArray *fingers=[f[@"Fingers"] isKindOfClass:NSArray.class]?f[@"Fingers"]:@[];
                s.displayView.trackpadFrameHandler(ts,fingers);
                if(idx>=seq.count){
                    void (^done)(NSDictionary *)=finish;NSUInteger sent=idx;
                    step=nil;done(@{@"Sent":@(sent)});return;
                }
                uint64_t nextDelay=[seq[idx][@"DelayMs"] isKindOfClass:NSNumber.class]?[seq[idx][@"DelayMs"] unsignedLongLongValue]:12;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(MAX(1ULL,nextDelay)*NSEC_PER_MSEC)),dispatch_get_main_queue(),^{
                    if(step)step();
                });
            };
            step();
            return;
        }
        NSArray *fingers=[command[@"Fingers"] isKindOfClass:NSArray.class]?command[@"Fingers"]:@[];
        uint64_t ts=[command[@"TsMs"] isKindOfClass:NSNumber.class]?[command[@"TsMs"] unsignedLongLongValue]:(uint64_t)llround(CACurrentMediaTime()*1000.0);
        self.displayView.trackpadFrameHandler(ts,fingers);
        finish(@{@"Sent":@1,@"Fingers":@(fingers.count)});return;
    }
    if([command[@"Action"] isEqual:@"capture-burst"]) {
        NSString *dir=[command[@"Directory"] isKindOfClass:NSString.class]?command[@"Directory"]:nil;
        NSUInteger count=MIN(120U,MAX(1U,[command[@"Count"] unsignedIntegerValue]?:30U));
        NSUInteger intervalMs=MIN(1000U,MAX(33U,[command[@"IntervalMs"] unsignedIntegerValue]?:66U));
        if(!dir.length){finish(@{@"Error":@"Missing Directory."});return;}
        [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        __block NSUInteger captured=0;
        __block NSMutableArray *files=[NSMutableArray arrayWithCapacity:count];
        __block CFTimeInterval startT=CACurrentMediaTime();
        __weak VIMSession *ws=self;
        __block void (^takeNext)(void)=nil;
        takeNext=^{
            VIMSession *s=ws;
            if(!s||!s.task.running||captured>=count){
                void (^done)(NSDictionary *)=finish;NSArray *outFiles=[files copy];
                takeNext=nil;done(@{@"Frames":outFiles});return;
            }
            NSUInteger n=captured++;
            double dt=CACurrentMediaTime()-startT;
            [s.displayView capturePNG:^(NSData *png){
                if(png.length) {
                    NSString *name=[NSString stringWithFormat:@"burst_%03lu_%.3fs.png",(unsigned long)n,dt];
                    NSString *path=[dir stringByAppendingPathComponent:name];
                    [png writeToFile:path atomically:YES];
                    [files addObject:name];
                }
                if(captured>=count){
                    void (^done)(NSDictionary *)=finish;NSArray *outFiles=[files copy];
                    takeNext=nil;done(@{@"Frames":outFiles});return;
                }
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(intervalMs*NSEC_PER_MSEC)),dispatch_get_main_queue(),^{
                    if(takeNext)takeNext();
                });
            }];
        };
        takeNext();
        return;
    }
    if([command[@"Action"] isEqual:@"set-display-pixels"]) {
        NSNumber *w=command[@"Width"],*h=command[@"Height"],*d=command[@"Density"];
        if(![w isKindOfClass:NSNumber.class]||![h isKindOfClass:NSNumber.class]||w.unsignedIntValue<640||h.unsignedIntValue<400||w.unsignedIntValue>7680||h.unsignedIntValue>4320) {
            finish(@{@"Error":@"Invalid pixel size."});return;
        }
        uint32_t density=([d isKindOfClass:NSNumber.class]&&d.unsignedIntValue>0)?d.unsignedIntValue:2;
        if([command[@"Lock"] boolValue]){self.resizeArmed=NO;self.displaySizeLocked=YES;}
        self.lastRequestedSize=NSMakeSize(w.doubleValue,h.doubleValue);
        [self.displayConnection requestWidth:w.unsignedIntValue height:h.unsignedIntValue density:self.machine.preMetalGuest?density:0];
        finish(@{@"Width":w,@"Height":h,@"Density":@(density)});return;
    }
    if([command[@"Action"] isEqual:@"secondary-display-state"]) {
        finish(@{@"Active":@(self.secondaryDisplayConnection!=nil),
                 @"WindowVisible":@(self.secondaryWindow.visible),
                 @"Frame":self.secondaryDisplayView.frameDiagnostics?:@{}});return;
    }
    if([command[@"Action"] isEqual:@"drop-files"]) {
        if(!VIMDragAndDropEnabled()){finish(@{@"Error":@"Drag-and-drop is turned off (VIMEnableDragAndDrop)."});return;}
        NSArray *paths=command[@"Paths"];
        NSMutableArray<NSURL *> *urls=[NSMutableArray new];
        if([paths isKindOfClass:NSArray.class])for(id p in paths)if([p isKindOfClass:NSString.class])[urls addObject:[NSURL fileURLWithPath:p]];
        if(!urls.count){finish(@{@"Error":@"Provide non-empty Paths array."});return;}
        double dx=[command[@"X"] isKindOfClass:NSNumber.class]?[command[@"X"] doubleValue]:0.5;
        double dy=[command[@"Y"] isKindOfClass:NSNumber.class]?[command[@"Y"] doubleValue]:0.5;
        [self handleDroppedHostFiles:urls atNormalizedPoint:CGPointMake(dx,dy)];
        finish(@{@"Queued":@(urls.count),@"X":@(dx),@"Y":@(dy)});return;
    }
    if([command[@"Action"] isEqual:@"resume-setup"]) {
        if(!self.machine.preMetalGuest||!self.task.running||self.guestPending||self.preparing||self.preparationRequested){
            finish(@{@"Error":@"This Mac is not ready to resume its saved setup."});return;
        }
        // Explicit diagnostic request, same production coordinator and Keychain
        // input path. Never accept a password in the diagnostic request files.
        self.developmentSetupDeferred=NO;
        [self.openGLSetup requestInstallerResume];
        finish(@{@"Requested":@YES});[self checkGraphicsSetup:self];return;
    }
    if([command[@"Action"] isEqual:@"force-stop-vm"]) {
        if(!VIMSkipsDevelopmentPowerConfirmation()){finish(@{@"Error":@"Force-stop diagnostics require VIMSkipPowerConfirmation or --development-no-power-confirmation."});return;}
        [self forceStop:nil];finish(@{@"Requested":@YES});return;
    }
    if([command[@"Action"] isEqual:@"status-probe"]) {
        // Time the exact read-only production status path without creating a
        // second guest-agent connection or triggering installation/repair.
        double started=NSProcessInfo.processInfo.systemUptime;
        [self.guestAgent connectWithCompletion:^(NSError *error){
            if(error){finish(@{@"Error":error.localizedDescription});return;}
            [self.guestAgent collectStatusWithTool:self.guestStatusTool completion:^(NSDictionary *report,NSError *failure){
                finish(failure?@{@"Error":failure.localizedDescription}:@{@"Report":report,
                    @"Seconds":@(NSProcessInfo.processInfo.systemUptime-started)});
            }];
        }];return;
    }
    if([command[@"Action"] isEqual:@"installer-log"]) {
        // Recovery may lack the privileged installed-system status probe.
        // Read the current tail through the same serialized owner. Verbose
        // PackageKit logs can exceed the agent's bounded JSON response when
        // captured in full; an oversized diagnostic must not drop control.
        [self.guestAgent connectWithCompletion:^(NSError *error){
            if(error){finish(@{@"Error":error.localizedDescription});return;}
            [self.guestAgent runExecutable:@"/usr/bin/tail" arguments:@[@"-c",@"49152",@"/var/log/install.log"] timeout:30 completion:^(NSDictionary *result,NSError *failure){
                if(failure){finish(@{@"Error":failure.localizedDescription});return;}
                NSData *bytes=result[@"stdout"]?:NSData.data;
                // The byte-bounded tail can begin within a UTF-8 character.
                const uint8_t *start=bytes.bytes;NSUInteger skip=0;
                while(skip<bytes.length&&skip<3&&(start[skip]&0xc0)==0x80)++skip;
                if(skip)bytes=[bytes subdataWithRange:NSMakeRange(skip,bytes.length-skip)];
                NSString *text=[[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding]?:
                    [[NSString alloc] initWithData:bytes encoding:NSISOLatin1StringEncoding];
                NSString *detail=[[NSString alloc] initWithData:result[@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding];
                finish(@{@"Log":text?:@"",@"Stderr":detail?:@"",@"ExitCode":result[@"exitcode"]?:@-1});
            }];
        }];return;
    }
    if([command[@"Action"] isEqual:@"open-guest-preferences"]) {
        [self.guestAgent connectWithCompletion:^(NSError *error){
            if(error){finish(@{@"Error":error.localizedDescription});return;}
            [self.guestAgent openPreferencesPane:command[@"Pane"] completion:^(NSError *failure){
                finish(failure?@{@"Error":failure.localizedDescription}:@{@"Opened":@YES});
            }];
        }];return;
    }
    if([command[@"Action"] isEqual:@"trace-usb"]) {
        // Metadata-only, bounded, on the existing production QMP owner.
        // This never turns on usbredir's payload/hex-dump logging.
        BOOL enabled=[command[@"Enabled"] boolValue];
        NSArray *events=@[@"usb_xhci_xfer_*",@"usb_xhci_ep_*",@"usb_xhci_irq_*"];
        __block NSError *failure=nil;
        for(NSString *event in events)[self.control execute:@"trace-event-set-state" arguments:@{@"name":event,@"enable":@(enabled)} completion:^(id result,NSError *error){
            if(error&&!failure)failure=error;
            if([event isEqual:events.lastObject]) {
                if(failure){finish(@{@"Error":failure.localizedDescription});return;}
                // QMP dynamic state alone does not enable the log backend's
                // LOG_TRACE mask. Fixed HMP command; no client-supplied text.
                NSString *log=enabled?@"log trace:usb_xhci_xfer_*,trace:usb_xhci_ep_*,trace:usb_xhci_irq_*":@"log none";
                [self.control execute:@"human-monitor-command" arguments:@{@"command-line":log} completion:^(id output,NSError *error){
                    finish(error?@{@"Error":error.localizedDescription}:@{@"Enabled":@(enabled),@"AutomaticStopSeconds":@15});
                }];
            }
        }];
        if(enabled)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC),dispatch_get_main_queue(),^{
            [self.control execute:@"human-monitor-command" arguments:@{@"command-line":@"log none"} completion:^(id result,NSError *error){}];
            for(NSString *event in events)[self.control execute:@"trace-event-set-state" arguments:@{@"name":event,@"enable":@NO} completion:^(id result,NSError *error){}];
        });return;
    }
    if([command[@"Action"] isEqual:@"trace-sound"]||[command[@"Action"] isEqual:@"trace-sound-mix"]||[command[@"Action"] isEqual:@"trace-audio-gaps"]) {
        // Development diagnostics use the existing serialized control channel.
        // Exclude per-buffer logging: tracing must not itself stall the audio.
        BOOL enabled=[command[@"Enabled"] boolValue];
        if([command[@"Action"] isEqual:@"trace-audio-gaps"]) {
            // Exceptional gaps plus one continuity summary per second. FIFO
            // clock adjustment can run every backend callback: leave that
            // trace off, especially with the session log on external storage.
            NSArray *events=@[@"audio_sdl_underrun",@"audio_timer_delayed",@"hda_audio_overrun",@"audio_sdl_continuity"];
            NSUInteger epoch=++self.audioTraceEpoch;
            __block NSError *failure=nil;
            for(NSString *event in events)[self.control execute:@"trace-event-set-state" arguments:@{@"name":event,@"enable":@(enabled)} completion:^(id result,NSError *error){
                if(error&&!failure)failure=error;
                if([event isEqual:events.lastObject])finish(failure?@{@"Error":failure.localizedDescription}:@{@"Enabled":@(enabled),@"AutomaticStopSeconds":@15});
            }];
            if(enabled)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC),dispatch_get_main_queue(),^{
                if(self.audioTraceEpoch!=epoch||!self.task.running)return;
                for(NSString *event in events)[self.control execute:@"trace-event-set-state" arguments:@{@"name":event,@"enable":@NO} completion:^(id result,NSError *error){}];
            });return;
        }
        [self.control execute:@"trace-event-set-state"
            arguments:@{@"name":[command[@"Action"] isEqual:@"trace-sound-mix"]?@"audio_sw_write":@"virtio_snd_handle_code",@"enable":@(enabled)}
            completion:^(id result,NSError *error){
                finish(error?@{@"Error":error.localizedDescription}:@{@"Enabled":@(enabled)});
            }];return;
    }
    if([command[@"Action"] isEqual:@"network-link"]) {
        // Explicit diagnostics only. Isolate device link negotiation without
        // rewriting the guest's DHCP, DNS or user network preferences.
        BOOL enabled=[command[@"Enabled"] isEqual:@YES];
        [VIMSession setNetworkConnected:enabled machine:self.machine completion:^(NSError *error){finish(error?@{@"Error":error.localizedDescription}:@{@"Enabled":@(enabled)});}];return;
    }
    if([@[@"guest-processes",@"guest-process-sample"] containsObject:command[@"Action"]?:@""]) {
        // Explicit read-only development diagnostics while native setup owns
        // a long-running child. Reuse the SAME multiplexed agent owner; no
        // staging, account mutation, input data or second socket is admitted.
        BOOL sample=[command[@"Action"] isEqual:@"guest-process-sample"];
        NSNumber *pid=command[@"PID"];
        if(sample&&(![pid isKindOfClass:NSNumber.class]||pid.longLongValue<2||pid.longLongValue>INT_MAX)){
            finish(@{@"Error":@"Choose a guest process identifier greater than one."});return;
        }
        // Tiger's native ps implements neither etime nor comm. With -c,
        // command is the executable name only; it never includes argv.
        NSArray *processes=[self.machine.guest isEqual:@"tiger"]?
            @[@"-axc",@"-o",@"pid,ppid,state,time,command"]:@[@"-axo",@"pid,ppid,state,etime,time,comm"];
        NSArray *arguments=sample?@[pid.stringValue,@"1",@"-file",@"/dev/stdout"]:processes;
        [self.guestAgent connectWithCompletion:^(NSError *failure){
            if(failure){finish(@{@"Error":failure.localizedDescription});return;}
            [self.guestAgent runExecutable:sample?@"/usr/bin/sample":@"/bin/ps" arguments:arguments timeout:0
                completion:^(NSDictionary *reply,NSError *error){
                    if(error){finish(@{@"Error":error.localizedDescription});return;}
                    NSString *text=[[NSString alloc] initWithData:reply[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding];
                    NSString *detail=[[NSString alloc] initWithData:reply[@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding];
                    finish(@{@"ExitCode":reply[@"exitcode"]?:@(-1),@"Stdout":text?:@"",@"Stderr":detail?:@""});
                }];
        }];return;
    }
    if([command[@"Action"] isEqual:@"inspect-hardware"]) {
        if([@[@"memory-map",@"devices"] containsObject:command[@"Component"]?:@""]) {
            [self.control execute:@"human-monitor-command" arguments:@{@"command-line":[command[@"Component"] isEqual:@"devices"]?@"info qtree":@"info mtree -f"}
                completion:^(id result,NSError *error){finish(error?@{@"Error":error.localizedDescription}:@{@"Report":result?:@""});}];return;
        }
        // Whitelisted read-only QMP reports through the production owner.
        // Available before the guest agent/OS boots; never opens another socket.
        if([@[@"physical-memory",@"kernel-memory"] containsObject:command[@"Component"]?:@""]) {
            BOOL kernel=[command[@"Component"] isEqual:@"kernel-memory"];
            NSNumber *address=command[@"Address"],*words=command[@"Words"];
            uint64_t ram=[self.machine.configuration[@"MemoryMiB"] unsignedLongLongValue]<<20;
            if(![address isKindOfClass:NSNumber.class]||![words isKindOfClass:NSNumber.class]||
               words.longLongValue<1||words.unsignedLongLongValue>64||
               (kernel?(address.unsignedLongLongValue<UINT64_C(0xffffff8000000000)||
                        address.unsignedLongLongValue>UINT64_MAX-words.unsignedLongLongValue*8):
                       (address.longLongValue<0||address.unsignedLongLongValue>ram-words.unsignedLongLongValue*8))) {
                finish(@{@"Error":@"Choose 1–64 words within this virtual Mac’s RAM or its identified x86 kernel mapping."});return;
            }
            NSString *read=[NSString stringWithFormat:@"%@ /%llugx 0x%llx",kernel?@"x":@"xp",words.unsignedLongLongValue,address.unsignedLongLongValue];
            [self.control execute:@"human-monitor-command" arguments:@{@"command-line":read} completion:^(id result,NSError *error){
                finish(error?@{@"Error":error.localizedDescription}:@{@"Report":result?:@""});
            }];return;
        }
        if([@[@"phy",@"link-history"] containsObject:command[@"Component"]?:@""]) {
            [self.control execute:@"qom-get" arguments:@{@"path":@"/machine/peripheral/ethernet",@"property":[command[@"Component"] isEqual:@"phy"]?@"x-phy-state":@"x-link-history"}
                completion:^(id result,NSError *error){finish(error?@{@"Error":error.localizedDescription}:@{@"Report":result?:@""});}];return;
        }
        if([command[@"Component"] isEqual:@"registers"]) {
            [self.control execute:@"human-monitor-command" arguments:@{@"command-line":@"info registers -a"} completion:^(id result,NSError *error){
                finish(error?@{@"Error":error.localizedDescription}:@{@"Report":result?:@""});
            }];return;
        }
        if([command[@"Component"] isEqual:@"serial"]) {
            // Explicit metadata-only UART inspection. Do not read RBR/FIFOs,
            // IIR, LSR or MSR: those reads consume data or clear status. These
            // three configuration registers are non-destructive even if DLAB
            // is set (IER then aliases the divisor's high configuration byte).
            NSArray *ports=@[@0x3f9,@0x3fb,@0x3fc,@0x2f9,@0x2fb,@0x2fc];
            NSMutableArray *values=[NSMutableArray array];
            __block void (^next)(NSUInteger);
            next=^(NSUInteger index){
                if(index==ports.count){finish(@{@"Registers":values});next=nil;return;}
                NSNumber *port=ports[index];
                NSString *read=[NSString stringWithFormat:@"i /b 0x%lx",port.unsignedLongValue];
                [self.control execute:@"human-monitor-command" arguments:@{@"command-line":read} completion:^(id result,NSError *error){
                    if(error){finish(@{@"Error":error.localizedDescription});next=nil;return;}
                    [values addObject:@{@"Port":port,@"Report":result?:@""}];next(index+1);
                }];
            };next(0);return;
        }
        NSString *report=@{@"cpu":@"query-cpus-fast",@"pci":@"query-pci",@"media":@"query-block",@"network":@"x-query-network",@"interrupts":@"x-query-interrupt-controllers"}[command[@"Component"]?:@""];
        if(!report){finish(@{@"Error":@"Choose cpu, pci, network, interrupts, registers, serial, phy, or link-history."});return;}
        [self.control execute:report arguments:@{}
            completion:^(id result,NSError *error){finish(error?@{@"Error":error.localizedDescription}:@{@"Report":result?:@""});}];return;
    }
    if([command[@"Action"] isEqual:@"input"]) {
        NSArray *events=command[@"Events"];
        if(!self.task.running||!self.displayView.inputHandler||![events isKindOfClass:NSArray.class]||!events.count||events.count>64) {
            finish(@{@"Error":@"The guest is not ready for this input batch."});return;
        }
        for(id event in events)if(![event isKindOfClass:NSDictionary.class]||
            ![@[@"abs",@"btn",@"key"] containsObject:event[@"type"]]||![event[@"data"] isKindOfClass:NSDictionary.class]) {
            finish(@{@"Error":@"Invalid guest input event."});return;
        }
        self.displayView.inputHandler(events);finish(@{@"Queued":@YES});return;
    }
    if([command[@"Action"] isEqual:@"clipboard"]) {
        NSNumber *enabled=command[@"Enabled"];NSError *error=nil;
        if(enabled&&![self.machine saveSettings:@{@"ClipboardEnabled":enabled} error:&error]){finish(@{@"Error":error.localizedDescription});return;}
        if(enabled)[self updateClipboardForBoot:self.usernameBoot];
        finish(@{@"Enabled":@(!self.machine.editableConfiguration[@"ClipboardEnabled"]||[self.machine.editableConfiguration[@"ClipboardEnabled"] isEqual:@YES]),@"Connected":@(self.clipboard.isConnected),@"ExchangeAllowed":@(self.clipboard.exchangeAllowed&&self.clipboard.exchangeAllowed()),@"ApplicationActive":@(NSApp.active),@"WindowKey":@(self.window.keyWindow),@"DisplaySleeping":@(self.displayView.displaySleeping),@"Provisioning":@(self.clipboardPending),@"Failure":self.clipboardFailure?:@"",@"Transport":self.clipboard.diagnosticState?:@{}});return;
    }
    if([command[@"Action"] isEqual:@"stage-probe"]) {
        NSURL *input=[NSURL fileURLWithPath:[self.diagnosticDirectory stringByAppendingPathComponent:@"Transfer.bin"]];
        double start=NSProcessInfo.processInfo.systemUptime;
        [self.guestAgent connectWithCompletion:^(NSError *error){
            if(error){finish(@{@"Error":error.localizedDescription});return;}
            // Exercise the production private staging and acknowledged transfer.
            // stageFiles confines output to a fresh root-owned staging dir.
            [self.guestAgent stageFiles:@{@"Transfer.bin":input} progress:nil completion:^(NSDictionary *receipt,NSError *failure){
                if(failure){finish(@{@"Error":failure.localizedDescription});return;}
                finish(@{@"Transfer":receipt,@"Seconds":@(NSProcessInfo.processInfo.systemUptime-start)});
            }];
        }];return;
    }
    NSString *path=command[@"Executable"];NSArray *arguments=command[@"Arguments"];
    if(![path isKindOfClass:NSString.class]||!path.isAbsolutePath||![arguments isKindOfClass:NSArray.class]){finish(@{@"Error":@"Invalid command"});return;}
    for(id argument in arguments)if(![argument isKindOfClass:NSString.class]){finish(@{@"Error":@"Invalid argument"});return;}
    NSData *standardInput=nil;
    if(command[@"PrivateInput"]){
        // Development-only cold operation: secrets go through the existing
        // agent's stdin, never argv/Request.json or diagnostic output. Consume
        // a single private, bounded file inside the already-validated local
        // diagnostics directory; never follow an arbitrary path or symlink.
        if(![command[@"PrivateInput"] isEqual:@"Input.bin"]){finish(@{@"Error":@"Invalid private input"});return;}
        NSString *inputPath=[self.diagnosticDirectory stringByAppendingPathComponent:@"Input.bin"];
        int fd=open(inputPath.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        struct stat inputInfo;NSMutableData *input=[NSMutableData data];BOOL valid=fd>=0;
        if(valid)valid=!fstat(fd,&inputInfo)&&S_ISREG(inputInfo.st_mode)&&inputInfo.st_uid==getuid()&&
            inputInfo.st_nlink==1&&!(inputInfo.st_mode&0077)&&inputInfo.st_size>=0&&inputInfo.st_size<=16384;
        if(valid){
            unsigned char chunk[2048];ssize_t count;
            while((count=read(fd,chunk,sizeof(chunk)))!=0){
                if(count<0){if(errno==EINTR)continue;valid=NO;break;}
                if(input.length+(NSUInteger)count>16384){valid=NO;break;}[input appendBytes:chunk length:(NSUInteger)count];
            }
            if(valid)valid=input.length==(NSUInteger)inputInfo.st_size;
        }
        if(fd>=0)close(fd);
        if(!valid||unlink(inputPath.fileSystemRepresentation)){finish(@{@"Error":@"Private input could not be consumed safely"});return;}
        standardInput=input;
    }
    [self.guestAgent connectWithCompletion:^(NSError *error){
        if(error){finish(@{@"Error":error.localizedDescription});return;}
        // An observation deadline must not discard the process handle for a
        // native installer/cache rebuild which is still legitimately running.
        // The diagnostic CLI can stop observing without cancelling this task.
        [self.guestAgent runExecutable:path arguments:arguments standardInput:standardInput timeout:0 completion:^(NSDictionary *result,NSError *failure){
            if(failure){finish(@{@"Error":failure.localizedDescription});return;}
            finish(@{@"ExitCode":result[@"exitcode"]?:@(-1),@"Signal":result[@"signal"]?:@0,
                @"Stdout":[[NSString alloc] initWithData:result[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding]?:@"",
                @"Stderr":[[NSString alloc] initWithData:result[@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding]?:@""});
        }];
    }];
}
- (void)enforceGuestSleepPolicyForBoot:(NSString *)boot nativeIdleGuard:(BOOL)guarded {
    if(!boot.length||[boot isEqual:self.sleepDisabledBoot]||!self.task.running)return;
    // v1 has no reliable S3/S4 resume on either graphics stack. Apply the
    // same native root-domain policy to Pre-Metal desktops too; their status
    // branch returns before the modern setup path below. Keep display sleep
    // independent. One cold command per boot, no per-frame or idle polling.
    self.sleepDisabledBoot=boot;
    if([self.machine.guest isEqual:@"tiger"]&&guarded)return;
    // Tiger lacks "disablesleep". Its agent normally cancels native idle
    // sleep notifications without changing preferences. Retain a compatible
    // fallback for an older/unavailable guard, not an endlessly failing command.
    NSArray *arguments=[self.machine.guest isEqual:@"tiger"]?@[@"-a",@"sleep",@"0"]:
        @[@"-a",@"sleep",@"0",@"disablesleep",@"1"];
    NSString *runtime=self.runtimeDirectory;
    __weak VIMSession *weakSelf=self;
    [self.guestAgent runExecutable:@"/usr/bin/pmset" arguments:arguments timeout:30 completion:^(NSDictionary *result,NSError *failure){
        VIMSession *session=weakSelf;
        // A late failure from an old session must not clear a newer boot's
        // confirmed policy or schedule work against a replacement VM process.
        if(![session.runtimeDirectory isEqual:runtime]||![session.sleepDisabledBoot isEqual:boot])return;
        if(failure||![result[@"exitcode"] isEqual:@0])session.sleepDisabledBoot=nil;
    }];
}
- (BOOL)verifyHostAssemblyGraphicsWithReport:(NSDictionary *)report {
    NSString *boot=report[@"BootSessionUUID"];
    // Do not retire the download after an offscreen Metal test while the
    // first desktop is still using its temporary boot display mode.
    if(self.hostAssemblyDisplayBootstrap||[boot isEqual:self.hostAssemblyCheckedBoot]||
       ![self.machine hostAssemblyNeedsGraphicsVerificationWithGuestReport:report])return NO;
    if(![boot isEqual:self.hostAssemblyRetryBoot]) {
        self.hostAssemblyRetryBoot=boot;self.hostAssemblyTransportFailures=0;self.hostAssemblyRetryAfter=0;
    }
    if(NSProcessInfo.processInfo.systemUptime<self.hostAssemblyRetryAfter)return NO;
    self.preparing=YES;
    NSString *runtime=self.runtimeDirectory;
    NSURL *tool=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime/GuestTools/guest-install"];
    __weak VIMSession *weakSelf=self;
    void (^finish)(NSDictionary *,NSError *)=^(NSDictionary *result,NSError *failure){
        VIMSession *session=weakSelf;
        if(!session.task.running||![session.runtimeDirectory isEqual:runtime])return;
        session.preparing=NO;
        // A slow first login can temporarily interrupt the agent. Do not
        // mistake a missing reply for a completed GPU test or retry a
        // definitive driver failure. The normal status timer drives retries.
        if(failure||[result[@"exitcode"] isEqual:@75]) {
            session.hostAssemblyTransportFailures=MIN(4,session.hostAssemblyTransportFailures+1);
            session.hostAssemblyRetryAfter=NSProcessInfo.processInfo.systemUptime+
                (30U<<session.hostAssemblyTransportFailures);
        } else session.hostAssemblyCheckedBoot=boot;
        NSData *data=result[@"stdout"];
        id evidence=[result[@"exitcode"] isEqual:@0]&&[data isKindOfClass:NSData.class]?
            [NSJSONSerialization JSONObjectWithData:data options:0 error:nil]:nil;
        NSError *saveError=nil;
        BOOL verified=!failure&&[evidence isKindOfClass:NSDictionary.class]&&
            [session.machine recordHostAssemblyGraphicsVerification:evidence guestReport:report error:&saveError];
        NSString *diagnostic=[[NSString alloc] initWithData:result[@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding];
        NSString *message=verified?@"Host-assembled desktop verified on Apple PVG.":
            (failure.localizedDescription?:saveError.localizedDescription?:(diagnostic.length?diagnostic:@"No matching PVG verification was returned."));
        [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Host assembly: %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
        [session refreshGuestStatus];
    };
    if(self.machine.hasHostStagedPVGVerifier) {
        BOOL initial=self.machine.hasHostStagedInitialPreferences;
        [self.guestAgent runExecutable:@"/Library/Application Support/Virtual Intel Mac/host-assembly-verify"
            arguments:@[initial?@"--prepare-host-desktop":@"--verify-pvg-device"] timeout:0 completion:finish];
        return YES;
    }
    [self.guestAgent stageFiles:@{@"guest-install":tool} progress:nil completion:^(NSDictionary *staged,NSError *error){
        NSString *directory=staged[@"Directory"];
        if(error||!directory.length){finish(nil,error);return;}
        NSString *path=[directory stringByAppendingPathComponent:@"guest-install"];
        [weakSelf.guestAgent runExecutable:@"/bin/sh" arguments:@[@"-c",
            @"/bin/chmod 700 \"$1\" && \"$1\" --verify-pvg-device; result=$?; /bin/rm -f \"$1\"; /bin/rmdir \"${1%/*}\"; exit \"$result\"",
            @"verify-host-assembly",path] timeout:120 completion:finish];
    }];
    return YES;
}
/*
 * Tiger guests created before setup seeded Software Update's ignore list can
 * still be offered updates that replace the files the Tiger graphics support
 * depends on (VIMTigerSoftwareUpdatePolicy.h). Once per boot, as soon as the
 * root guest agent answers, add any missing label to the same InactiveUpdates
 * key Ignore Update writes. Existing ignores are kept; nothing else changes.
 */
- (void)ensureTigerSoftwareUpdateIgnores {
    if(![self.machine.guest isEqual:@"tiger"]||self.tigerUpdateIgnoresChecked||self.tigerUpdateIgnoresPending)return;
    self.tigerUpdateIgnoresPending=YES;
    __weak VIMSession *weakSelf=self;
    VIMGuestAgent *agent=self.guestAgent;
    [agent connectWithCompletion:^(NSError *error){
        VIMSession *session=weakSelf;
        if(!session||session.guestAgent!=agent||!session.task.running||error){if(session)session.tigerUpdateIgnoresPending=NO;return;}
        // $1: the plist path; then the labels. Prints each label it adds.
        NSString *script=@"f=$1; shift; d=${f%.plist}; for label in \"$@\"; do "
            "/usr/bin/defaults read \"$d\" InactiveUpdates 2>/dev/null | /usr/bin/grep -F -q \"$label\" && continue; "
            "/usr/bin/defaults write \"$d\" InactiveUpdates -array-add \"$label\" || exit 1; echo \"$label\"; done; "
            "/usr/bin/chgrp admin \"$f\" 2>/dev/null; /bin/chmod 644 \"$f\" 2>/dev/null; exit 0";
        NSMutableArray *arguments=[@[@"-c",script,@"vim-tiger-update-ignores",
            [@"/" stringByAppendingString:VIMTigerSoftwareUpdatePreferences]] mutableCopy];
        [arguments addObjectsFromArray:VIMTigerIgnoredSoftwareUpdates()];
        [agent runExecutable:@"/bin/sh" arguments:arguments timeout:30 completion:^(NSDictionary *result,NSError *failure){
            VIMSession *current=weakSelf;if(!current)return;
            current.tigerUpdateIgnoresPending=NO;
            BOOL done=!failure&&[result[@"exitcode"] isEqual:@0];
            // A bounded number of real command failures per boot; an agent
            // that is not answering yet simply retries on the next refresh.
            if(done||++current.tigerUpdateIgnoresFailures>=3)current.tigerUpdateIgnoresChecked=YES;
            NSData *output=done?result[@"stdout"]:nil;
            NSString *added=[output isKindOfClass:NSData.class]?[[NSString alloc] initWithData:output encoding:NSUTF8StringEncoding]:nil;
            added=[added stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if(added.length)[current.log writeData:[[NSString stringWithFormat:
                @"\n[Virtual Intel Mac] Software Update: ignoring %@\n",[added stringByReplacingOccurrencesOfString:@"\n" withString:@", "]]
                dataUsingEncoding:NSUTF8StringEncoding]];
        }];
    }];
}
/*
 * The first installed boot after a classic installer still has the
 * installer attached (InstallState "installing"), so the session starts
 * with the installer's 15% fallback. The installed 10.5-10.9 driver binds
 * the tablet with an explicit zero, and Setup Assistant never reaches the
 * desktop check: input was squeezed into the middle 85% (issues #2, #21).
 * Read the bound driver once per boot as soon as the guest agent answers.
 */
- (void)observeLegacyTabletDuringSetup {
    if(!self.legacyTabletGuest||self.legacyTabletObserved||self.legacyTabletObservationPending)return;
    self.legacyTabletObservationPending=YES;
    __weak VIMSession *weakSelf=self;
    VIMGuestAgent *agent=self.guestAgent;
    [agent connectWithCompletion:^(NSError *error){
        VIMSession *session=weakSelf;
        if(!session||session.guestAgent!=agent||!session.task.running){if(session)session.legacyTabletObservationPending=NO;return;}
        if(error){session.legacyTabletObservationPending=NO;return;}
        [session observeLegacyTabletWithAgent:agent completion:^{weakSelf.legacyTabletObservationPending=NO;}];
    }];
}
- (void)observeLegacyTabletWithAgent:(VIMGuestAgent *)agent completion:(void (^)(void))completion {
    // Bounded per boot: the tablet binds early, and polling is every few seconds.
    if(++self.legacyTabletObservationAttempts>40){self.legacyTabletObserved=YES;completion();return;}
    __weak VIMSession *weakSelf=self;
    // Leopard's original driver ignores the zero override; include its
    // actually loaded version in the same one-shot observation.
    BOOL leopard=[self.machine.guest isEqual:@"leopard"];
    [agent runExecutable:leopard?@"/bin/sh":@"/usr/sbin/ioreg"
        arguments:leopard?@[@"-c",@"/usr/sbin/ioreg -r -c IOHIDEventDriver -d 1 -l -w 0; /usr/sbin/kextstat -b com.apple.iokit.IOHIDFamily"]:
            @[@"-r",@"-c",@"IOHIDEventDriver",@"-d",@"1",@"-l",@"-w",@"0"] timeout:0
        completion:^(NSDictionary *reply,NSError *ignored){
            VIMSession *live=weakSelf;if(!live||live.guestAgent!=agent||!live.task.running){completion();return;}
            if(!ignored&&[reply[@"exitcode"] isEqual:@0]){
                NSString *registry=[[NSString alloc] initWithData:reply[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding];
                // Conclusive only once the QEMU tablet's event driver is bound.
                // Without an explicit override (installer safe-boot driver),
                // keep the seeded fallback.
                if([registry containsString:@"\"Product\" = \"QEMU USB Tablet\""]) {
                    live.legacyTabletObserved=YES;
                    NSNumber *trim=VIMObservedTabletTrim(registry);
                    if(trim)live.automaticTabletTrim=trim.unsignedIntegerValue;
                    live.tabletTrim=VIMConfiguredTabletTrim(live.machine.editableConfiguration,live.automaticTabletTrim);
                    [live.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Tablet range removal: %@ (applied %lu%%)\n",
                        trim?:@"none",(unsigned long)live.tabletTrim] dataUsingEncoding:NSUTF8StringEncoding]];
                }
            }
            completion();
        }];
}
- (void)refreshGuestStatus {
    if(self.guestPending||self.preparing||self.shutdownRequested||self.relaunchForGraphics||!self.task.running)return;
    if(self.diagnosticPending||self.clipboardPending||self.bootPolicyPending||self.videoProvisionInFlight||self.dropPending) {
        // A one-shot status timer may fire during a diagnostic command. Keep
        // the normal production readiness/verification loop alive afterward.
        [self.guestTimer invalidate];
        __weak VIMSession *weakSelf=self;
        self.guestTimer=[NSTimer scheduledTimerWithTimeInterval:15 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
        return;
    }
    [self ensureTigerSoftwareUpdateIgnores];
    if(self.machine.preMetalGuest&&!self.openGLDesktopMonitoring){
        if([self.machine.guest isEqual:@"tiger"]&&!self.machine.passthroughOpenGLEnabled){
            // Native Tiger installation is available before its separate GL
            // payload is qualified. Do not run Darwin9 controls or display a
            // false missing-accelerator error during the native installer.
            // Enabling the actual GL profile later must use the normal strict
            // coordinator/verification gates; never mark setup complete here.
            self.guestStatus.stringValue=VIMLocalized(@"session.mac-os-x-tiger-native-installation", @"Mac OS X Tiger — native installation");return;
        }
        // Process-local development opt-in only: keep the real boot, drivers,
        // display and agent available while inspecting a cold native service.
        // Explicit --resume-setup enters the unchanged production coordinator.
        [self observeLegacyTabletDuringSetup];
        if(self.developmentSetupDeferred){
            self.guestStatus.stringValue=VIMLocalized(@"session.automatic-setup-paused-for-diagnostics", @"Automatic setup paused for diagnostics");
            // Deferring installation must not freeze the pre-agent pointer
            // fallback. Stop this diagnostic-only retry once the driver binds.
            if(self.legacyTabletGuest&&!self.legacyTabletObserved) {
                [self.guestTimer invalidate];__weak VIMSession *weakSelf=self;
                self.guestTimer=[NSTimer scheduledTimerWithTimeInterval:15 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
            }
            return;
        }
        [self refreshOpenGLSetup];return;
    }
    if(!self.guestStatusTool.length) {
        self.guestStatus.stringValue=VIMLocalized(@"session.guest-setup-tool-is-missing", @"Guest setup tool is missing");return;
    }
    self.guestPending=YES;
    __weak VIMSession *weakSelf=self;
    [self.guestAgent connectWithCompletion:^(NSError *error) {
        VIMSession *session=weakSelf;if(!session.task.running)return;
        if(error){[session finishGuestStatus:nil error:error];return;}
        if(session.machine.preMetalGuest){
            VIMGuestAgent *agent=session.guestAgent;
            [agent collectInstalledOpenGLDesktopStatus:^(NSDictionary *report,NSError *failure){
                VIMSession *current=weakSelf;if(current.guestAgent!=agent||!current.task.running)return;
                if(failure||!current.legacyTabletGuest||current.legacyTabletObserved){[current finishGuestStatus:report error:failure];return;}
                [current observeLegacyTabletWithAgent:agent completion:^{[weakSelf finishGuestStatus:report error:nil];}];
            }];return;
        }
        [session.guestAgent collectStatusWithTool:session.guestStatusTool completion:^(NSDictionary *report,NSError *failure) {
            [weakSelf finishGuestStatus:report error:failure];
        }];
    }];
}
- (void)dismissSetupNotice {
    if(self.previewSetupNotice)return;
    [self removeSetupNotice];
}
- (void)removeSetupNotice {
    [self.setupNotice removeFromSuperview];self.setupNotice=nil;self.setupNoticeHeading=nil;
}
- (void)closeSetupNotice:(id)sender {
    self.closedSetupNoticeHeading=self.setupNoticeHeading;
    [self removeSetupNotice];
    [self.window makeFirstResponder:self.displayView];
}
- (void)showSetupNoticeAutomatic:(BOOL)automatic automaticLogin:(BOOL)automaticLogin restarting:(BOOL)restarting {
    NSString *title=automatic?VIMLocalized(@"session.automatic-setup-in-progress", @"Automatic Setup in Progress…"):VIMLocalized(@"session.installing-graphics-drivers", @"Installing Graphics Drivers…");
    NSString *detail;
    if(automatic){
        NSString *waiting=self.machine.preMetalGuest?VIMLocalized(@"session.the-language-selection-screen-is-expected-to-stay-visible-during", @"The language selection screen is expected to stay visible during Automatic Setup."):
            VIMLocalized(@"session.the-first-setup-screen-may-stay-visible-during-automatic-setup", @"The first setup screen may stay visible during Automatic Setup.");
        NSString *restart=automaticLogin?VIMLocalized(@"session.your-virtual-mac-will-restart-and-sign-in-automatically-when", @"Your virtual Mac will restart and sign in automatically when it’s ready."):
            self.machine.preMetalGuest?VIMLocalized(@"session.your-virtual-mac-will-restart-and-sign-in-automatically-this", @"Your virtual Mac will restart and sign in automatically this first time."):
            VIMLocalized(@"session.your-virtual-mac-will-restart-automatically-when-it-s-ready", @"Your virtual Mac will restart automatically when it’s ready. If you see the login screen, sign in with the account you chose.");
        detail=[NSString stringWithFormat:VIMLocalized(@"session.please-do-not-interact-with-setup-assistant-setup-may-take", @"Please do not interact with Setup Assistant. %@\n\n%@ Setup may take up to 30 minutes."),waiting,restart];
    }else{
        detail=restarting?VIMLocalized(@"session.your-virtual-mac-will-restart-to-finish-installing-the-graphics", @"Your virtual Mac will restart to finish installing the graphics drivers. Sign in when it starts again. This may take up to 30 minutes."):
            VIMLocalized(@"session.keep-your-virtual-mac-running-while-the-graphics-drivers-install", @"Keep your virtual Mac running while the graphics drivers install. This may take up to 30 minutes. If a restart is needed, you’ll be asked first.");
    }
    [self showSetupNoticeWithTitle:title detail:detail];
}
- (void)showRecoveryInstallNotice {
    [self showSetupNoticeWithTitle:VIMLocalized(@"session.installing-macos-automatically", @"Installing macOS Automatically…")
        detail:VIMLocalized(@"session.please-do-not-interact-with-macos-utilities-or-the-installer", @"Please do not interact with macOS Utilities or the installer. The macOS installer is running in the background, and the macOS Utilities window may stay visible meanwhile.\n\nYour virtual Mac will restart several times on its own. Installation may take up to 2 hours.")];
}
- (void)showSetupNoticeWithTitle:(NSString *)heading detail:(NSString *)message {
    if(self.previewSetupNotice&&(self.setupNotice||self.closedSetupNoticeHeading))return;
    if([self.closedSetupNoticeHeading isEqualToString:heading]||
       [self.setupNoticeHeading isEqualToString:heading])return;
    [self removeSetupNotice];
    NSView *content=self.window.contentView;
    VIMSetupNoticeView *notice=[VIMSetupNoticeView new];
    notice.wantsLayer=YES;
    notice.layer.shadowColor=NSColor.blackColor.CGColor;
    notice.layer.shadowOpacity=.32;notice.layer.shadowRadius=14;
    notice.layer.shadowOffset=CGSizeMake(0,-5);
    notice.translatesAutoresizingMaskIntoConstraints=NO;
    NSVisualEffectView *material=[NSVisualEffectView new];
    material.material=NSVisualEffectMaterialHUDWindow;
    material.blendingMode=NSVisualEffectBlendingModeWithinWindow;
    material.state=NSVisualEffectStateActive;
    material.wantsLayer=YES;material.layer.cornerRadius=14;material.layer.masksToBounds=YES;
    material.translatesAutoresizingMaskIntoConstraints=NO;
    [notice addSubview:material];
    NSTextField *title=[NSTextField labelWithString:heading];
    title.font=[NSFont systemFontOfSize:15 weight:NSFontWeightSemibold];
    NSImageView *symbol=[NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:@"gearshape.fill" accessibilityDescription:nil]];
    symbol.contentTintColor=NSColor.secondaryLabelColor;
    NSStackView *header=[NSStackView stackViewWithViews:@[symbol,title]];
    header.orientation=NSUserInterfaceLayoutOrientationHorizontal;
    header.alignment=NSLayoutAttributeCenterY;header.spacing=7;
    NSTextField *detail=[NSTextField wrappingLabelWithString:message];
    detail.textColor=NSColor.secondaryLabelColor;
    NSProgressIndicator *progress=[NSProgressIndicator new];progress.style=NSProgressIndicatorStyleBar;
    progress.controlSize=NSControlSizeSmall;progress.indeterminate=YES;
    progress.accessibilityLabel=VIMLocalized(@"session.setup-in-progress", @"Setup in progress");
    NSStackView *labels=[NSStackView stackViewWithViews:@[header,progress,detail]];
    labels.orientation=NSUserInterfaceLayoutOrientationVertical;
    labels.alignment=NSLayoutAttributeLeading;labels.spacing=6;
    labels.translatesAutoresizingMaskIntoConstraints=NO;
    NSButton *close=[NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"xmark.circle.fill"
        accessibilityDescription:VIMLocalized(@"session.close-setup-notice", @"Close Setup Notice")] target:self action:@selector(closeSetupNotice:)];
    close.bordered=NO;close.toolTip=VIMLocalized(@"session.close-setup-notice", @"Close Setup Notice");
    [close setAccessibilityLabel:VIMLocalized(@"session.close-setup-notice", @"Close Setup Notice")];
    close.translatesAutoresizingMaskIntoConstraints=NO;
    [material addSubview:labels];[material addSubview:close];notice.closeButton=close;
    [content addSubview:notice positioned:NSWindowAbove relativeTo:self.displayView];
    NSLayoutConstraint *preferredWidth=[notice.widthAnchor constraintEqualToConstant:420];
    preferredWidth.priority=NSLayoutPriorityDefaultHigh;
    [NSLayoutConstraint activateConstraints:@[
        preferredWidth,
        [notice.centerXAnchor constraintEqualToAnchor:content.centerXAnchor],
        [notice.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-24],
        [notice.widthAnchor constraintLessThanOrEqualToAnchor:content.widthAnchor constant:-32],
        [material.leadingAnchor constraintEqualToAnchor:notice.leadingAnchor],
        [material.trailingAnchor constraintEqualToAnchor:notice.trailingAnchor],
        [material.topAnchor constraintEqualToAnchor:notice.topAnchor],
        [material.bottomAnchor constraintEqualToAnchor:notice.bottomAnchor],
        [labels.leadingAnchor constraintEqualToAnchor:notice.leadingAnchor constant:20],
        [labels.trailingAnchor constraintEqualToAnchor:close.leadingAnchor constant:-10],
        [labels.topAnchor constraintEqualToAnchor:notice.topAnchor constant:16],
        [labels.bottomAnchor constraintEqualToAnchor:notice.bottomAnchor constant:-16],
        [close.trailingAnchor constraintEqualToAnchor:notice.trailingAnchor constant:-12],
        [close.topAnchor constraintEqualToAnchor:notice.topAnchor constant:10],
        [close.widthAnchor constraintEqualToConstant:24],
        [close.heightAnchor constraintEqualToConstant:24],
        [detail.widthAnchor constraintEqualToAnchor:labels.widthAnchor],
        [progress.widthAnchor constraintEqualToAnchor:labels.widthAnchor]]];
    [progress startAnimation:nil];
    self.setupNotice=notice;self.setupNoticeHeading=heading;
}
- (void)refreshOpenGLSetup {
    self.guestPending=YES;
    __weak VIMSession *weakSelf=self;
    [self.openGLSetup advance:^(NSDictionary *outcome,NSError *error){
        VIMSession *session=weakSelf;if(!session)return;
        session.guestPending=NO;if(!session.task.running||session.shutdownRequested)return;
        if(error){
            [session dismissSetupNotice];
            session.guestStatus.stringValue=error.localizedDescription;
            VIMPresentError(error,session.window);return; // no ambiguous automatic retry
        }
        NSString *phase=outcome[@"Phase"];
        if([phase isEqual:@"credential-required"]){
            [session dismissSetupNotice];
            NSAlert *alert=[NSAlert new];VIMSetInstallerAlertIcon(alert,session.machine.guest);
            alert.messageText=VIMLocalized(@"session.enter-the-virtual-mac-s-password", @"Enter the virtual Mac’s password");
            alert.informativeText=[NSString stringWithFormat:VIMLocalized(@"session.enter-the-password-you-chose-for-in-this-virtual-mac", @"Enter the password you chose for “%@” in this virtual Mac to resume its saved setup. Your existing account won’t be replaced. This password won’t be saved on this Mac."),outcome[@"Username"]?:@""];
            NSSecureTextField *password=[[NSSecureTextField alloc] initWithFrame:NSMakeRect(0,0,280,24)];
            password.placeholderString=VIMLocalized(@"session.virtual-mac-password", @"Virtual Mac password");alert.accessoryView=password;
            [alert addButtonWithTitle:VIMLocalized(@"ui.continue", @"Continue")];[alert addButtonWithTitle:VIMLocalized(@"app.not-now", @"Not Now")];
            alert.window.initialFirstResponder=password;
            session.guestStatus.stringValue=VIMLocalized(@"session.a-password-is-needed-to-resume-setup", @"A password is needed to resume setup");
            VIMPresentAlert(alert,session.window,^(NSModalResponse response){
                NSString *value=response==NSAlertFirstButtonReturn?password.stringValue:nil;
                password.stringValue=@"";
                if(!value||!session.task.running||session.shutdownRequested)return;
                NSError *failure=nil;
                if(![session.openGLSetup providePassword:value error:&failure]){VIMPresentError(failure,session.window);return;}
                [session refreshOpenGLSetup];
            });return;
        }
        if([@[@"unmanaged",@"unsupported",@"setup-unavailable"] containsObject:phase]){
            [session dismissSetupNotice];
            if([phase isEqual:@"setup-unavailable"])
                [session.log writeData:[@"\n[Virtual Intel Mac] Automatic OpenGL setup left the current system unchanged; continuing desktop monitoring.\n" dataUsingEncoding:NSUTF8StringEncoding]];
            session.openGLDesktopMonitoring=YES;[session refreshGuestStatus];return;
        }
        if([phase isEqual:@"recovery"]){
            [session dismissSetupNotice];
            session.guestStatus.stringValue=[NSString stringWithFormat:VIMLocalized(@"ui.installing", @"Installing %@…"),VIMOperatingSystemName(session.machine.guest)];
            // Apple's installer owns the real progress/UI. The next boot
            // creates a new coordinator; no UART polling while copying an OS.
            return;
        }
        if([phase isEqual:@"needs-restart"]){
            if(session.openGLRestartAttempted)return;
            void (^restart)(void)=^{
                if(!session.task.running||session.shutdownRequested)return;
                NSError *failure=nil;
                if(![session.machine prepareOpenGLRestartWithReport:outcome[@"Report"] error:&failure]){
                    [session dismissSetupNotice];
                    VIMPresentError(failure,session.window);return;
                }
                session.openGLRestartAttempted=YES;session.relaunchForGuestReboot=YES;
                [session updateInstallationActivity];
                session.guestStatus.stringValue=VIMLocalized(@"session.finishing-setup-restarting-this-mac", @"Finishing setup — restarting this Mac…");
                if(![outcome[@"ExistingGuestUpdate"] boolValue]){
                    NSDictionary *profile=[NSDictionary dictionaryWithContentsOfURL:
                        [session.machine.URL URLByAppendingPathComponent:@"State/AutomaticSetup.plist"]];
                    [session showSetupNoticeAutomatic:[outcome[@"Automatic"] boolValue]
                        automaticLogin:[(profile[@"AutomaticLogin"]?:@YES) boolValue] restarting:YES];
                }
                [session.guestAgent requestRestartWithCompletion:^(NSError *issue){
                    if(!issue){NSError *saveError=nil;[session.machine recordOpenGLRestartAcknowledged:&saveError];
                        if(saveError)VIMPresentError(saveError,session.window);
                    }else if(session.task.running){
                        [session dismissSetupNotice];
                        session.guestStatus.stringValue=VIMLocalized(@"session.restart-was-not-confirmed-restart-from-the-apple-menu-to", @"Restart was not confirmed. Restart from the Apple menu to continue setup. Your setup records were retained.");
                    }
                }];
            };
            if(VIMGraphicsSetupRestartsAutomatically([outcome[@"Automatic"] boolValue],NSUserDefaults.standardUserDefaults))restart();
            else {
                [session dismissSetupNotice];
                NSAlert *alert=[NSAlert new];VIMSetAppAlertIcon(alert);
                BOOL updated=[outcome[@"ExistingGuestUpdate"] boolValue];
                alert.messageText=updated?VIMLocalized(@"session.restart-to-use-updated-graphics-support", @"Restart to use updated graphics support?"):VIMLocalized(@"session.restart-to-finish-graphics-setup", @"Restart to finish graphics setup?");
                alert.informativeText=updated?VIMLocalized(@"session.graphics-support-has-been-updated-save-any-open-work-then", @"Graphics support has been updated. Save any open work, then restart this Mac to use it."):VIMLocalized(@"session.graphics-support-is-installed-restart-this-mac-to-load-it", @"Graphics support is installed. Restart this Mac to load it. Save any open work first.");
                [alert addButtonWithTitle:VIMLocalized(@"ui.restart", @"Restart")];[alert addButtonWithTitle:VIMLocalized(@"ui.later", @"Later")];
                [alert beginSheetModalForWindow:session.window completionHandler:^(NSModalResponse result){
                    if(result==NSAlertFirstButtonReturn)restart();
                    else if([outcome[@"ExistingGuestUpdate"] boolValue]) {
                        // The installed update waits for a user-approved restart;
                        // retain normal clipboard/status/services in this boot.
                        session.openGLDesktopMonitoring=YES;[session refreshGuestStatus];
                    }
                }];
            }return;
        }
        if([phase isEqual:@"complete"]){
            [session dismissSetupNotice];
            NSError *failure=nil;
            if(![session.machine finishOpenGLSetupWithReport:outcome[@"Report"] error:&failure]){
                VIMPresentError(failure?:VIMSessionError(VIMLocalized(@"session.setup-could-not-yet-be-verified-its-installer-and-recovery", @"Setup could not yet be verified. Its installer and recovery records were retained.")),session.window);return;
            }
            session.completionGuestReport=outcome[@"Report"];
            session.openGLLargeResizeReady=YES;
            session.lastRequestedSize=NSZeroSize;
            [session scheduleResize];
            session.guestStatus.stringValue=VIMLocalized(@"session.graphics-support-is-ready", @"Graphics support is ready");
            [session retireOpenGLSetupDiscWithReport:outcome[@"Report"]];
            [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
            // The persistent receipt ends setup work for this boot. On a later
            // boot the guest bootstrap checks native files for update repair.
            session.openGLDesktopMonitoring=YES;[session refreshGuestStatus];return;
        }
        if(([@[@"desktop-wait",@"desktop-services-wait",@"file-sharing-busy"] containsObject:phase])&&
           [session.machine.configuration[@"InstallState"] isEqual:@"installed"]){
            NSDictionary *rep=[outcome[@"Report"] isKindOfClass:NSDictionary.class]?outcome[@"Report"]:nil;
            NSString *boot=[rep[@"BootSessionUUID"] isKindOfClass:NSString.class]&&[rep[@"BootSessionUUID"] length]?rep[@"BootSessionUUID"]:@"installed-pre-desktop";
            NSNumber *consoleUID=nil;NSString *desktopBoot=nil;
            if(VIMSetupOutcomeClipboardIdentity(outcome,session.machine.configuration[@"InstallState"],&consoleUID,&desktopBoot)) {
                // First installed boot: setup may wait minutes on desktop
                // services. Start clipboard sharing for the signed-in user now
                // rather than only after setup completes (the same boot UUID
                // keeps it from being provisioned twice afterward).
                [session adoptClipboardConsoleUID:consoleUID];
                [session updateClipboardForBoot:desktopBoot];
            }
            // A started clipboard provision owns the agent; its completion
            // runs these same steps, as after the normal desktop status.
            if(!session.clipboardPending){
                [session suppressProblemDialogsForBoot:boot];
                [session mountSharedFoldersForBoot:boot];
                [session provisionVideoBridgeForBoot:boot];
            }
        }
        session.guestStatus.stringValue=[phase isEqual:@"payload-media-wait"]?VIMLocalized(@"session.waiting-for-the-graphics-update-disc", @"Waiting for the graphics update disc…"):
            [phase isEqual:@"root-volume-wait"]?VIMLocalized(@"session.waiting-for-this-mac-s-startup-disk", @"Waiting for this Mac’s startup disk…"):
            [phase isEqual:@"desktop-wait"]?VIMLocalized(@"session.waiting-for-this-mac-s-desktop", @"Waiting for this Mac’s desktop…"):
            [@[@"desktop-services-wait",@"file-sharing-busy"] containsObject:phase]?VIMLocalized(@"session.finishing-file-sharing-setup", @"Finishing File Sharing setup…"):
            [phase isEqual:@"update-restart-wait"]?VIMLocalized(@"session.restart-this-mac-when-its-system-update-finishes", @"Restart this Mac when its system update finishes…"):
            [phase isEqual:@"account-busy"]?VIMLocalized(@"session.creating-your-mac-account", @"Creating your Mac account…"):
            [phase isEqual:@"restarting"]?VIMLocalized(@"session.restarting-to-finish-setup", @"Restarting to finish setup…"):[NSString stringWithFormat:VIMLocalized(@"ui.starting", @"Starting %@…"),VIMOperatingSystemName(session.machine.guest)];
        [session.guestTimer invalidate];
        session.guestTimer=[NSTimer scheduledTimerWithTimeInterval:15 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
    }];
}
- (void)retireOpenGLSetupDiscWithReport:(NSDictionary *)report {
    if(!self.openGLSetupMediaAttached)return;
    // Only the dedicated configuration-media slot belongs to this flow.
    // The user-controlled CD/DVD drive (including an arbitrary repair disc)
    // is never force-ejected or changed merely because setup has completed.
    NSURL *receipt=[self.machine.URL URLByAppendingPathComponent:@"State/LegacySetupMedia.plist"];
    NSDictionary *owner=[NSDictionary dictionaryWithContentsOfURL:receipt];
    if(![owner[@"MachineIdentifier"] isEqual:self.machine.configuration[@"Identifier"]]||
       ![owner[@"VolumeUUID"] isEqual:report[@"VolumeUUID"]]||![report[@"PixelChecksPassed"] isEqual:@YES])return;
    // XML plist output is native to every supported period guest; Snow's
    // plutil predates JSON conversion. Parse on the host without weakening
    // the owned-media identity and successful-graphics checks below.
    [self.guestAgent runExecutable:@"/usr/bin/plutil" arguments:@[@"-convert",@"xml1",@"-o",@"-",@"/Volumes/VIM Setup/VirtualIntelMac.plist"] timeout:0 completion:^(NSDictionary *result,NSError *error){
        id policy=[NSPropertyListSerialization propertyListWithData:result[@"stdout"]?:NSData.data options:NSPropertyListImmutable format:NULL error:nil];
        if(error||![result[@"exitcode"] isEqual:@0]||![policy isKindOfClass:NSDictionary.class]||
           ![policy[@"MachineIdentifier"] isEqual:owner[@"MachineIdentifier"]]||![policy[@"VolumeUUID"] isEqual:owner[@"VolumeUUID"]])return;
        [self.guestAgent runExecutable:@"/usr/sbin/diskutil" arguments:@[@"eject",@"/Volumes/VIM Setup"] timeout:0 completion:^(NSDictionary *ejected,NSError *failure){
            if(failure||![ejected[@"exitcode"] isEqual:@0])return; // Never force a mounted image.
            [self.control execute:@"eject" arguments:@{@"id":@"opengl-setup-device"} completion:^(id ignored,NSError *unused){if(!unused)self.openGLSetupMediaAttached=NO;}];
        }];
    }];
}
- (BOOL)prepareMavericksSMBForBoot:(NSString *)boot {
    if(![self.machine.guest isEqual:@"mavericks"]||[self.mavericksSMBCheckedBoot isEqual:boot]||
       self.shutdownRequested)return NO;
    self.mavericksSMBCheckedBoot=boot;
    NSURL *tool=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:
        @"Runtime/OpenGLGuests/mavericks/mavericks-smb-compat"];
    // Apple's signed allocator, which a fresh guest without developer tools
    // lacks; the tool uses it only for its own codesign children.
    NSURL *allocator=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime/GuestTools/codesign_allocate"];
    if(![tool checkResourceIsReachableAndReturnError:nil]||![allocator checkResourceIsReachableAndReturnError:nil])return NO;
    self.guestPending=YES;
    VIMGuestAgent *agent=self.guestAgent;
    __weak VIMSession *weakSelf=self;
    void (^finished)(BOOL)=^(BOOL ok){
        VIMSession *session=weakSelf;
        if(session.guestAgent!=agent||!session.task.running)return;
        session.guestPending=NO;
        if(!ok)[session.log writeData:[@"\n[Virtual Intel Mac] Mavericks File Sharing compatibility could not be applied.\n"
            dataUsingEncoding:NSUTF8StringEncoding]];
        [session refreshGuestStatus];
    };
    [agent stageFiles:@{@"mavericks-smb-compat":tool,@"codesign_allocate":allocator} progress:nil completion:^(NSDictionary *receipt,NSError *issue){
        if(issue||!receipt){finished(NO);return;}
        NSString *program=[receipt[@"Directory"] stringByAppendingPathComponent:@"mavericks-smb-compat"];
        NSString *staged=[receipt[@"Directory"] stringByAppendingPathComponent:@"codesign_allocate"];
        [agent runExecutable:@"/bin/chmod" arguments:@[@"0700",program,staged] timeout:0 completion:^(NSDictionary *mode,NSError *failure){
            if(failure||![mode[@"exitcode"] isEqual:@0]){finished(NO);return;}
            [agent runExecutable:program arguments:@[] timeout:0 completion:^(NSDictionary *reply,NSError *failure){
                finished(!failure&&[reply[@"exitcode"] isEqual:@0]);
            }];
        }];
    }];
    return YES;
}
- (void)adoptClipboardConsoleUID:(NSNumber *)uid {
    if(uid==self.clipboardUID||[uid isEqual:self.clipboardUID])return;
    [self.clipboard stop];self.clipboard=nil;self.clipboardConfiguredBoot=nil;
    self.clipboardUID=uid;self.clipboardRetryAfter=nil;
    self.usernameBoot=nil;
    // Preserve an explicitly entered Remote Login account while no
    // console user is known; a fresh valid observation replaces it.
}
- (void)finishGuestStatus:(NSDictionary *)report error:(NSError *)error {
    self.guestPending=NO;if(!self.task.running)return;
    NSArray *previousAddresses=self.guestIPAddresses;
    if(!error&&[report[@"ConsoleUID"] isKindOfClass:NSNumber.class]) {
        [self adoptClipboardConsoleUID:[report[@"ConsoleUID"] unsignedIntValue]>=501?report[@"ConsoleUID"]:nil];
    }
    if(!error&&[report[@"NetworkInterfaces"] isKindOfClass:NSArray.class]) {
        NSMutableArray *addresses=[NSMutableArray new];NSString *mac=VIMNetworkMACAddress(self.machine.configuration);
        for(id interface in report[@"NetworkInterfaces"])if([interface isKindOfClass:NSDictionary.class]&&[interface[@"MACAddress"] isKindOfClass:NSString.class]&&[interface[@"MACAddress"] caseInsensitiveCompare:mac]==NSOrderedSame) {
            for(id address in [interface[@"Addresses"] isKindOfClass:NSArray.class]?interface[@"Addresses"]:@[])
                if(VIMNetworkUsableIPv4(address)&&![addresses containsObject:address])[addresses addObject:address];
        }self.guestIPAddresses=addresses;
    } else if(!error&&[report[@"Network"] isKindOfClass:NSDictionary.class]) {
        NSMutableArray *addresses=[NSMutableArray new];
        for(id value in [report[@"Network"] allValues])if([value isKindOfClass:NSDictionary.class]) {
            id list=value[@"Addresses"];
            if([list isKindOfClass:NSArray.class])for(id address in list)
                if(VIMNetworkUsableIPv4(address)&&![addresses containsObject:address])[addresses addObject:address];
        }
        self.guestIPAddresses=addresses;
    }
    if(error)self.guestIPAddresses=nil;
    if(![previousAddresses?:@[] isEqual:self.guestIPAddresses?:@[]])
        [NSNotificationCenter.defaultCenter postNotificationName:@"VIMNetworkChanged" object:self.machine];
    if(self.machine.preMetalGuest){
        NSString *boot=[report[@"BootSessionUUID"] isKindOfClass:NSString.class]?report[@"BootSessionUUID"]:nil;
        BOOL guestOK=!error&&[report[@"Guest"] isEqual:self.machine.guest]&&boot.length;
        BOOL desktop=guestOK&&[report[@"DesktopRunning"] isEqual:@YES]&&self.clipboardUID;
        self.guestStatus.stringValue=desktop?[NSString stringWithFormat:@"%@ %@",VIMOperatingSystemName(self.machine.guest),report[@"ProductVersion"]?:@""]:VIMLocalized(@"session.waiting-for-guest-desktop-services", @"Waiting for guest desktop services…");
        if(desktop){
            if([self prepareMavericksSMBForBoot:boot])return;
            NSString *username=report[@"ConsoleUsername"];
            if([username isKindOfClass:NSString.class]&&username.length){
                self.usernameBoot=boot;
                NSString *key=[@"VIMGuestUsername-" stringByAppendingString:self.machine.URL.path];
                BOOL changed=![[NSUserDefaults.standardUserDefaults stringForKey:key] isEqual:username];
                [NSUserDefaults.standardUserDefaults setObject:username forKey:key];
                if(changed)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
            }
            self.resizeArmed=YES;
            if(![self.displaySizedBoot isEqual:boot]){self.displaySizedBoot=boot;self.lastRequestedSize=NSZeroSize;[self scheduleResize];}
            [self enforceGuestSleepPolicyForBoot:boot nativeIdleGuard:[report[@"IdleSleepGuardRegistered"] isEqual:@YES]];
            [self mountSharedFoldersForBoot:boot];
            [self updateClipboardForBoot:boot];
            if(!self.clipboardPending){
                [self suppressProblemDialogsForBoot:boot];
                [self provisionVideoBridgeForBoot:boot];
            }
        } else if(guestOK){
            [self suppressProblemDialogsForBoot:boot];
            [self mountSharedFoldersForBoot:boot];
            [self provisionVideoBridgeForBoot:boot];
        }
        [self.guestTimer invalidate];__weak VIMSession *weakSelf=self;
        self.guestTimer=[NSTimer scheduledTimerWithTimeInterval:desktop?60:15 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
        return; // Desktop evidence never authorizes modern Metal patching.
    }
    if(self.completionGuestReport&&(error||
       ![report[@"BootSessionUUID"] isEqual:self.completionGuestReport[@"BootSessionUUID"]]||
       ![report[@"ProductBuildVersion"] isEqual:self.completionGuestReport[@"ProductBuildVersion"]]||
       ![report[@"VolumeUUID"] isEqual:self.completionGuestReport[@"VolumeUUID"]]||
       ![report[@"InstalledSystemCandidate"] isEqual:@YES]))self.completionGuestReport=nil;
    NSString *message=nil;
    if(error) {
        // A stock guest has no agent until its VirtIO driver/launchd are ready.
        // Keep the framebuffer/input live and retry without rebooting the VM.
        message=error.localizedDescription;
        self.guestStatus.stringValue=VIMLocalized(@"session.waiting-for-macos-guest-services", @"Waiting for macOS guest services…");
    } else if(![report[@"Guest"] isEqual:self.machine.guest]) {
        message=VIMLocalized(@"session.the-guest-version-does-not-match-this-mac-s-configuration", @"The guest version does not match this Mac’s configuration.");
        self.guestStatus.stringValue=message;
    } else {
        NSString *version=[report[@"ProductVersion"] isKindOfClass:NSString.class]?report[@"ProductVersion"]:@"";
        BOOL installed=[report[@"InstalledSystemCandidate"] isEqual:@YES] &&
            [report[@"LiveRoot"] isEqual:@YES] && [report[@"KernelMatchesSystem"] isEqual:@YES];
        self.guestStatus.stringValue=[NSString stringWithFormat:@"%@ %@%@",VIMOperatingSystemName(self.machine.guest),version,installed?@"":VIMLocalized(@"session.setup-in-progress-2", @" — setup in progress")];
        // Evidence only. Never modify InstallerMedia/boot routing here: a live
        // desktop is not proof that the required patch transaction succeeded.
        NSDictionary *record=@{@"ObservedAt":NSDate.date,@"Session":self.runtimeDirectory.lastPathComponent,
            @"Transport":self.guestAgent.transportName,@"PrivilegedAgentVerified":@YES,@"Report":report};
        NSError *saveError=nil;
        NSData *data=[NSPropertyListSerialization dataWithPropertyList:record format:NSPropertyListBinaryFormat_v1_0 options:0 error:&saveError];
        if(data)[data writeToURL:[self.machine.URL URLByAppendingPathComponent:@"State/GuestStatus.plist"] options:NSDataWritingAtomic error:&saveError];
        // The guest can start an update without changing QEMU's run state.
        // Reuse this existing cold status observation, not another poller.
        [self updateInstallationActivity];
        message=saveError?saveError.localizedDescription:self.guestStatus.stringValue;
    }
    self.guestStatus.toolTip=message;
    if(![message isEqual:self.lastGuestMessage]) {
        self.lastGuestMessage=message;
        [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Guest status: %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
    }
    [self.guestTimer invalidate];
    if(!error&&!self.shutdownRequested&&!self.preparing&&!self.preparationRequested&&!self.relaunchForGraphics) {
        NSError *nativeError=nil;
        if([self.machine prepareNativeBigSurDisplayWithGuestReport:report error:&nativeError]) {
            [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Installed %@ has native PVG; switching Setup Assistant to accelerated graphics. Guest patches and installer cleanup remain pending.\n",VIMSystemTitleForGuest(self.machine.guest)] dataUsingEncoding:NSUTF8StringEncoding]];
            [self handoffToGraphics];
            self.guestStatus.stringValue=[NSString stringWithFormat:VIMLocalized(@"vimsession.starting-native-graphics-for-setup-assistant", @"Starting native %@ graphics for Setup Assistant…"),VIMSystemTitleForGuest(self.machine.guest)];
            return;
        }
        if(nativeError){self.guestStatus.stringValue=nativeError.localizedDescription;return;}
    }
    if(!error&&self.modernSetup&&!self.modernSetupReportActive&&!self.shutdownRequested&&!self.relaunchForGraphics){
        self.guestPending=YES;NSString *runtime=self.runtimeDirectory;__weak VIMSession *weakSelf=self;
        [self.modernSetup advanceReport:report completion:^(NSDictionary *outcome,NSError *failure){
            VIMSession *session=weakSelf;
            if(!session.task.running||![session.runtimeDirectory isEqual:runtime])return;
            session.guestPending=NO;
            if(failure){[session dismissSetupNotice];session.guestStatus.stringValue=failure.localizedDescription;VIMPresentError(failure,session.window);return;}
            if([outcome[@"Handled"] isEqual:@YES]){
                session.guestStatus.stringValue=outcome[@"Message"]?:VIMLocalized(@"session.installing-macos-2", @"Installing macOS…");
                // Recovery's macOS Utilities stays on screen while startosinstall
                // stages the install behind it. Say so, as Automatic Setup does.
                if([outcome[@"RecoveryInstall"] isEqual:@YES])[session showRecoveryInstallNotice];
                if([outcome[@"Restart"] isEqual:@YES]){
                    [session handoffToGraphics];
                    // First-boot shutdown may wait for native cache/service
                    // work. Keep the one acknowledged handoff pending until
                    // actual exit; do not expire it and dispatch another one.
                    [session.handoffTimer invalidate];session.handoffTimer=nil;
                    session.guestStatus.stringValue=outcome[@"Message"]?:VIMLocalized(@"session.restarting-to-sign-in", @"Restarting to sign in…");
                    return;
                }
                session.guestTimer=[NSTimer scheduledTimerWithTimeInterval:15 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
            }else{
                [session dismissSetupNotice];
                session.modernSetupReportActive=YES;[session finishGuestStatus:report error:nil];session.modernSetupReportActive=NO;
            }
        }];return;
    }
    NSString *boot=[report[@"BootSessionUUID"] isKindOfClass:NSString.class]?report[@"BootSessionUUID"]:nil;
    BOOL priorBootPolicy=[VIMGuestBootPolicy readyAtURL:[self.machine.URL URLByAppendingPathComponent:@"State/BootPolicy.plist"]
        guest:self.machine.guest identifier:self.machine.configuration[@"Identifier"]];
    if(!error&&boot.length&&![boot isEqual:self.bootPolicyCheckedBoot]&&
       [report[@"InstalledSystemCandidate"] isEqual:@YES]&&([report[@"DesktopRunning"] isEqual:@YES]||priorBootPolicy)&&
       [report[@"LiveRoot"] isEqual:@YES]&&[report[@"KernelMatchesSystem"] isEqual:@YES]&&
       [report[@"Guest"] isEqual:self.machine.guest]&&
       ![NSProcessInfo.processInfo.arguments containsObject:@"--guest-efi"]) {
        // Before graphics preparation's normal restart, publish/verify the
        // one guest preference needed by identity-preserving boot firmware.
        // A previously verified, same-volume guest may be checked before the
        // desktop: the missing preference can itself prevent WindowServer.
        // Existing guests are not restarted behind the user's back.
        self.bootPolicyCheckedBoot=boot;self.bootPolicyPending=YES;
        self.guestStatus.stringValue=VIMLocalized(@"session.preparing-guest-privacy-compatibility", @"Preparing guest privacy compatibility…");
        NSString *runtime=self.runtimeDirectory;__weak VIMSession *weakSelf=self;
        [VIMGuestBootPolicy prepareWithAgent:self.guestAgent report:report identifier:self.machine.configuration[@"Identifier"]
            journal:[self.machine.URL URLByAppendingPathComponent:@"State/BootPolicy.plist"]
            tools:[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime/GuestTools"]
            completion:^(BOOL ready,NSError *failure){
                VIMSession *session=weakSelf;if(!session.task.running||![session.runtimeDirectory isEqual:runtime])return;
                session.bootPolicyPending=NO;
                NSString *message=ready?VIMLocalized(@"session.guest-privacy-compatibility-verified", @"Guest privacy compatibility verified."):failure.localizedDescription;
                [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Boot policy: %@\n",message?:@"Verification did not finish; legacy boot retained."] dataUsingEncoding:NSUTF8StringEncoding]];
                NSDictionary *policy=[NSDictionary dictionaryWithContentsOfURL:[session.machine.URL URLByAppendingPathComponent:@"State/BootPolicy.plist"]];
                if(ready&&![report[@"DesktopRunning"] isEqual:@YES]&&
                   [policy[@"RecoveryBootSessionUUID"] isEqual:boot]&&
                   [policy[@"Result"][@"Changed"] isEqual:@YES]) {
                    // amfid/WindowServer may already have cached the earlier
                    // policy. Restart only a known repaired, pre-desktop boot;
                    // use the normal shutdown handoff, never a hard reset.
                    [session handoffToGraphics];
                    session.guestStatus.stringValue=VIMLocalized(@"session.guest-compatibility-restored-restarting-this-mac", @"Guest compatibility restored — restarting this Mac…");
                    return;
                }
                // Collect a fresh boot/build identity after the operation,
                // never feed a stale report back into installation admission.
                [session refreshGuestStatus];
            }];
        return;
    }
    if(!error&&boot.length&&![boot isEqual:self.mojaveAppPolicyBoot]&&
       [self.machine.guest isEqual:@"mojave"]&&[report[@"Guest"] isEqual:@"mojave"]&&
       [report[@"DesktopRunning"] isEqual:@YES]&&[report[@"LiveRoot"] isEqual:@YES]&&
       [report[@"InstalledSystemCandidate"] isEqual:@YES]&&!self.preparing&&!self.preparationRequested) {
        // Retire old per-app root-layer workarounds once per installed boot,
        // for both OpenGL choices. This does not install drivers or caches.
        self.mojaveAppPolicyBoot=boot;self.guestPending=YES;
        NSString *runtime=self.runtimeDirectory;__weak VIMSession *weakSelf=self;
        NSURL *tool=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime/GuestTools/guest-install"];
        [self.guestAgent runTemporaryTool:tool arguments:@[@"--remove-app-layer-overrides"] completion:^(NSDictionary *result,NSError *failure){
            VIMSession *session=weakSelf;
            if(!session.task.running||![session.runtimeDirectory isEqual:runtime])return;
            session.guestPending=NO;
            NSString *message=failure.localizedDescription?:[[NSString alloc] initWithData:
                result[[result[@"exitcode"] isEqual:@0]?@"stdout":@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding];
            [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Mojave app preferences: %@\n",message?:@"No result returned."] dataUsingEncoding:NSUTF8StringEncoding]];
            [session refreshGuestStatus];
        }];return;
    }
    if(!error&&boot.length&&[report[@"DesktopRunning"] isEqual:@YES]&&![boot isEqual:self.displaySizedBoot]) {
        // Guest preferences can restore a saved 1× mode after the initial
        // connection. Reassert the current window's backing size once at login.
        self.displaySizedBoot=boot;self.lastRequestedSize=NSZeroSize;[self scheduleResize];
    }
    if(!error&&!self.repairRequested&&!self.preparationRequested&&[self verifyHostAssemblyGraphicsWithReport:report])return;
    if(!error)[self enforceGuestSleepPolicyForBoot:boot nativeIdleGuard:[report[@"IdleSleepGuardRegistered"] isEqual:@YES]];
    // Reserve initial graphics staging before ancillary display/clipboard
    // helpers can acquire the same agent's transfer owner. Big Sur already
    // has native PVG at this first desktop, unlike unaccelerated older guests.
    if(!error&&!self.preparationRequested&&!self.repairRequested) {
        NSError *claimError=nil;
        if([self.machine claimAutomaticInstallationWithGuestReport:report error:&claimError]) {
            self.preparationRequested=YES;self.installationRequested=YES;self.automaticInstallation=YES;
            [self.log writeData:[@"\n[Virtual Intel Mac] macOS setup completed; beginning initial graphics installation.\n" dataUsingEncoding:NSUTF8StringEncoding]];
        } else if(claimError)self.guestStatus.stringValue=claimError.localizedDescription;
    }
    if(!error&&boot.length&&[report[@"SetupComplete"] isEqual:@YES]) {
        [self updateBridgeForBoot:boot displayPowerOnly:YES];
        [self suppressProblemDialogsForBoot:boot];
        [self mountSharedFoldersForBoot:boot];
        [self provisionVideoBridgeForBoot:boot];
    }
    if(!error&&boot.length&&self.clipboardUID&&[report[@"DesktopRunning"] isEqual:@YES]&&![boot isEqual:self.usernameBoot]) {
        // Remote Login needs the guest account's short name. Learn it from the
        // signed-in console user once per boot/session; invalidate it when
        // the console owner changes. Settings still asks before first login.
        self.usernameBoot=boot;
        NSNumber *expectedUID=self.clipboardUID;NSString *runtime=self.runtimeDirectory;
        __weak VIMSession *weakSelf=self;
        [self.guestAgent runExecutable:@"/usr/bin/stat" arguments:@[@"-f",@"%u %Su",@"/dev/console"] timeout:15 completion:^(NSDictionary *result,NSError *failure){
            VIMSession *session=weakSelf;
            if(!session.task.running||![session.runtimeDirectory isEqual:runtime]||
               ![session.usernameBoot isEqual:boot]||![session.clipboardUID isEqual:expectedUID])return;
            NSString *text=[[NSString alloc] initWithData:result[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding];
            NSArray *fields=[[text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] componentsSeparatedByString:@" "];
            if(failure||![result[@"exitcode"] isEqual:@0]||fields.count!=2||[fields[0] integerValue]<501||
               [fields[0] longLongValue]!=expectedUID.unsignedIntValue||![fields[1] length]) {
                session.usernameBoot=nil;return;
            }
            [NSUserDefaults.standardUserDefaults setObject:fields[1] forKey:[@"VIMGuestUsername-" stringByAppendingString:session.machine.URL.path]];
            session.clipboardUID=@([fields[0] intValue]);[session updateClipboardForBoot:boot];
        }];
    }
    NSURL *installJournal=[self.machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
    if(self.explicitRepair&&self.repairRequested&&!error&&![report[@"DesktopRunning"] isEqual:@YES])
        self.verifiedUpdateRepair=[self.machine canRepairUpdatedSystemWithGuestReport:report error:nil];
    if(!error&&!self.repairRequested&&!self.preparationRequested) {
        NSError *claimError=nil;
        if([self.machine claimAutomaticUpdateRepairWithGuestReport:report error:&claimError]) {
            self.repairRequested=YES;self.verifiedUpdateRepair=YES;
            [self.log writeData:[@"\n[Virtual Intel Mac] Guest macOS build changed; beginning graphics repair from the updated system files.\n" dataUsingEncoding:NSUTF8StringEncoding]];
        } else if(claimError) {
            self.guestStatus.stringValue=claimError.localizedDescription;
            [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Automatic update repair: %@\n",claimError.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
        }
    }
    if(self.repairRequested&&!error&&([report[@"DesktopRunning"] isEqual:@YES]||self.verifiedUpdateRepair)&&
       [report[@"InstalledSystemCandidate"] isEqual:@YES]&&[report[@"Guest"] isEqual:self.machine.guest]) {
        self.repairRequested=NO;self.preparing=YES;self.completionGuestReport=nil;
        void (^beginRepair)(NSError *)=^(NSError *failure){
            self.preparing=NO;
            if(failure){self.guestStatus.stringValue=failure.localizedDescription;VIMPresentError(failure,self.window);return;}
            if(!self.task.running)return;
            self.reconciledBoot=nil;self.preparationRequested=YES;self.installationRequested=YES;
            [self refreshGuestStatus];
        };
        // Imported development VMs may predate transactional installation.
        // A missing receipt is not a malformed receipt: create a new fully
        // backed-up transaction, without inventing a successful old outcome.
        // Existing records must still pass reconciliation before any repair.
        if([NSFileManager.defaultManager fileExistsAtPath:installJournal.path]) {
            self.repairArchivePending=YES;
            NSDictionary *updated=[self.machine canRepairUpdatedSystemWithGuestReport:report error:nil]?report:nil;
            [VIMGuestInstallation checkForRepairWithAgent:self.guestAgent journal:installJournal updatedSystem:updated completion:beginRepair];
        }
        else beginRepair(nil);
        return;
    }
    if(!error&&!self.preparationRequested&&boot.length&&
       (![boot isEqual:self.reconciledBoot]||self.reconciliationAttempts<3)&&
       [report[@"DesktopRunning"] isEqual:@YES]&&
       [report[@"InstalledSystemCandidate"] isEqual:@YES]&&[report[@"Guest"] isEqual:self.machine.guest]&&
       [NSFileManager.defaultManager fileExistsAtPath:installJournal.path]) {
        if(![boot isEqual:self.reconciledBoot])self.reconciliationAttempts=0;
        self.reconciliationAttempts++;
        self.preparing=YES;self.reconciledBoot=boot;self.completionGuestReport=nil;
        NSDictionary *prior=[NSDictionary dictionaryWithContentsOfURL:installJournal];
        BOOL changed=![prior[@"GuestResult"][@"BootSessionUUID"] isEqual:boot];
        __weak VIMSession *weakSession=self;
        [VIMGuestInstallation reconcileWithAgent:self.guestAgent journal:installJournal verifyAfterReboot:changed
            completion:^(NSDictionary *result,NSError *failure) {
                VIMSession *session=weakSession;if(!session)return;session.preparing=NO;
                if(!session.task.running)return;
                BOOL verified=!failure&&[result[@"VerifiedAfterReboot"] isEqual:@YES]&&
                    [result[@"BootSessionUUID"] isEqual:boot];
                BOOL rolledBack=!failure&&[result[@"Phase"] isEqual:@"rolled-back"];
                // Desktop availability can precede Metal readiness. Permit at
                // most three read-only checks per boot, separated by the normal
                // 60-second timer. Never repeat installation or relax hashes.
                if(verified||rolledBack)session.reconciliationAttempts=3;
                // A verification can lift the display limit (private window
                // tiles); size the guest again now rather than at a resize.
                if(verified) {
                    CGFloat limit=session.machine.guestDisplayMaxWidth;
                    [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Display: widest guest display %@\n",
                        limit?[NSString stringWithFormat:@"%.0f pixels",limit]:@"unlimited"] dataUsingEncoding:NSUTF8StringEncoding]];
                    session.lastRequestedSize=NSZeroSize;[session scheduleResize];
                }
                if(verified&&session.machine.configuration[@"InstallerMedia"]) {
                    session.completionGuestReport=report;
                    // The owned backend remains open until shutdown/cleanup,
                    // but its installer volumes need not stay on the desktop.
                    [session ejectInstallerVolumes:@[@"/Volumes/macOS Base System",@"/Volumes/Install macOS Mojave",@"/Volumes/Install macOS Catalina",@"/Volumes/Install macOS Big Sur"]];
                }
                NSString *message=failure.localizedDescription?:(verified?
                    VIMLocalized(@"session.graphics-verified-installer-cleanup-will-finish-when-this-mac-shuts", @"Graphics verified — installer cleanup will finish when this Mac shuts down"):
                    (rolledBack?VIMLocalized(@"vimsession.the-original-system-files-were-restored", @"The original system files were restored."):
                     [result[@"Phase"] isEqual:@"awaiting-reboot"]?VIMLocalized(@"session.installation-status-recovered-restart-required-for-graphics-verification", @"Installation status recovered — restart required for graphics verification"):
                     [NSString stringWithFormat:VIMLocalized(@"session.installation-status", @"Installation status: %@"),result[@"Phase"]?:@"unknown"]));
                session.guestStatus.stringValue=message;
                [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Reconciliation: %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
                // Console discovery may have completed while this read-only
                // check held preparing=YES. Resume clipboard provisioning now,
                // not at the next minute-long desktop status refresh. Do not
                // let a stale callback configure another boot's GUI session.
                if([session.reconciledBoot isEqual:boot]){
                    [session updateClipboardForBoot:boot];
                    [session restoreDisplaySelectionForBoot:boot];
                    [session suppressProblemDialogsForBoot:boot];
                    [session mountSharedFoldersForBoot:boot];
                    [session provisionVideoBridgeForBoot:boot];
                }
                // Rollback cannot become GPU-ready by waiting. Re-enter the
                // normal selection policy once; its per-boot attempt flag
                // prevents a failed preparation from turning into a retry loop.
                session.guestTimer=[NSTimer scheduledTimerWithTimeInterval:rolledBack?0:60 repeats:NO block:^(NSTimer *timer){[weakSession refreshGuestStatus];}];
            }];
        return;
    }
    if(!error&&!self.mojaveOpenGLSelectionChecked&&!self.preparationRequested&&!self.repairRequested&&
       !self.shutdownRequested&&[self.machine.guest isEqual:@"mojave"]) {
        NSURL *state=[self.machine.URL URLByAppendingPathComponent:@"State"];
        VIMMojaveOpenGLDecision decision=VIMMojaveOpenGLSelection(self.machine.passthroughOpenGLEnabled,report,
            [NSDictionary dictionaryWithContentsOfURL:installJournal],
            [NSDictionary dictionaryWithContentsOfURL:[state URLByAppendingPathComponent:@"GuestPreparation.plist"]],
            [NSDictionary dictionaryWithContentsOfURL:[state URLByAppendingPathComponent:@"HostAssembly.plist"]]);
        if(decision!=VIMMojaveOpenGLWait)self.mojaveOpenGLSelectionChecked=YES;
        if(decision==VIMMojaveOpenGLPrepare) {
            // Migrate pre-selector installations once. Subsequent renderer
            // changes only add/remove the PCI endpoint at the next launch.
            self.repairRequested=YES;self.explicitRepair=YES;
            [self.log writeData:[@"\n[Virtual Intel Mac] Installing Mojave boot-time OpenGL selection support.\n" dataUsingEncoding:NSUTF8StringEncoding]];
            [self refreshGuestStatus];return;
        }
    }
    if(self.preparationRequested&&!error&&([report[@"DesktopRunning"] isEqual:@YES]||self.verifiedUpdateRepair)&&[report[@"InstalledSystemCandidate"] isEqual:@YES]&&
       [report[@"Guest"] isEqual:self.machine.guest]) {
        self.preparationRequested=NO;self.preparing=YES;
        self.window.subtitle=VIMLocalized(@"session.finishing-setup", @"Finishing setup…");
        NSURL *runtime=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Runtime"];
        __weak VIMSession *weakSession=self;
        [VIMGuestPreparation prepareWithAgent:self.guestAgent report:report runtime:runtime
            journal:[self.machine.URL URLByAppendingPathComponent:@"State/GuestPreparation.plist"] control:self.control
            allowHeadlessRepair:self.verifiedUpdateRepair&&![report[@"DesktopRunning"] isEqual:@YES]
            progress:^(NSString *progress){
                VIMSession *current=weakSession;current.guestStatus.stringValue=progress;
                if(current.verifiedUpdateRepair&&![report[@"DesktopRunning"] isEqual:@YES]) {
                    current.displayView.displaySleeping=YES;current.statePanel.hidden=NO;current.stateAction.hidden=YES;
                    current.stateLabel.stringValue=[progress stringByAppendingString:VIMLocalized(@"session.keep-this-mac-running-while-graphics-support-is-restored", @"\nKeep this Mac running while graphics support is restored.")];
                }
            }
            completion:^(NSDictionary *receipt,NSError *failure) {
                VIMSession *session=weakSession;if(!session)return;session.preparing=NO;session.window.subtitle=@"";
                if(!session.task.running)return;
                session.guestProgress=[VIMGuestProgress progressWithAgent:session.guestAgent receipt:receipt[@"GuestProgress"]];
                BOOL install=session.installationRequested;session.installationRequested=NO;
                if(install&&!failure) {
                    session.preparing=YES;session.guestStatus.stringValue=VIMLocalized(@"session.installing-graphics-support-do-not-shut-down-this-mac", @"Installing graphics support — do not shut down this Mac…");
                    session.window.subtitle=VIMLocalized(@"session.installing-graphics-drivers", @"Installing Graphics Drivers…");
                    // The visible guest setup app already owns progress on an
                    // installed desktop. Keep the host notice for unattended/
                    // headless setup, not as a second panel over that app.
                    BOOL guestShowsProgress=[report[@"DesktopRunning"] isEqual:@YES]&&session.guestProgress!=nil;
                    if(guestShowsProgress&&!session.previewSetupNotice)[session dismissSetupNotice];
                    else if(!session.verifiedUpdateRepair)
                        [session showSetupNoticeAutomatic:NO automaticLogin:NO restarting:NO];
                    void (^applyPrepared)(NSError *)=^(NSError *archiveError){
                    if(archiveError) {
                        [session dismissSetupNotice];
                        session.preparing=NO;session.window.subtitle=@"";session.guestStatus.stringValue=archiveError.localizedDescription;
                        [session.guestProgress updateMode:@"failed" fraction:0 message:VIMLocalized(@"session.the-previous-installation-record-could-not-be-preserved-nothing-was", @"The previous installation record could not be preserved. Nothing was installed.") completion:nil];
                        VIMPresentError(archiveError,session.window);return;
                    }
                    [VIMGuestInstallation applyWithAgent:session.guestAgent preparation:receipt
                        journal:[session.machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]
                        completion:^(NSDictionary *outcome,NSError *installError) {
                            VIMSession *current=weakSession;if(!current)return;current.preparing=NO;current.window.subtitle=@"";
                            [current dismissSetupNotice];
                            NSString *result=installError.localizedDescription?:VIMLocalized(@"session.graphics-files-installed-restart-required-for-verification", @"Graphics files installed — restart required for verification");
                            current.guestStatus.stringValue=result;
                            if(installError) {
                                BOOL restored=[outcome[@"Phase"] isEqual:@"rolled-back"];
                                [current.guestProgress updateMode:restored?@"failed":@"working" fraction:restored?0:-1
                                    message:restored?VIMLocalized(@"session.setup-couldn-t-finish-the-original-system-files-were-restored", @"Setup couldn’t finish. The original system files were restored."):VIMLocalized(@"session.setup-status-couldn-t-be-confirmed-keep-this-mac-running", @"Setup status couldn’t be confirmed. Keep this Mac running and check Session Details in the Virtual Intel Mac app.")
                                    completion:nil];
                            }
                            [current.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Installation: %@\n",result] dataUsingEncoding:NSUTF8StringEncoding]];
                            current.reconciledBoot=nil;
                            if(!installError&&current.task.running&&
                               [outcome[@"Phase"] isEqual:@"awaiting-reboot"]&&[outcome[@"RebootRequired"] isEqual:@YES]&&
                               !current.machine.requiresInstallerDisplay) {
                                if(current.verifiedUpdateRepair&&![report[@"DesktopRunning"] isEqual:@YES]){[current handoffToGraphics];return;}
                                [current offerGraphicsRestart];return;
                            }
                            current.guestTimer=[NSTimer scheduledTimerWithTimeInterval:60 repeats:NO block:^(NSTimer *timer){[weakSession refreshGuestStatus];}];
                            // No unconditional reboot: uncertain outcomes and
                            // rollback must never be mistaken for success.
                        }];
                    };
                    // Keep the prior valid display handoff until preparation
                    // succeeds. Otherwise a staging-only failure incorrectly
                    // turns the next boot back into an unaccelerated installer.
                    if(session.repairArchivePending) {
                        session.repairArchivePending=NO;
                        [VIMGuestInstallation archiveForRepairWithAgent:session.guestAgent
                            journal:[session.machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"]
                            updatedSystem:([session.machine canRepairUpdatedSystemWithGuestReport:report error:nil]?report:nil) completion:applyPrepared];
                    } else applyPrepared(nil);
                    return;
                }
                NSString *message=failure.localizedDescription?:VIMLocalized(@"session.guest-files-prepared-installation-pending", @"Guest files prepared — installation pending");
                session.guestStatus.stringValue=message;
                if(!failure)[session.guestProgress updateMode:@"complete" fraction:1 message:VIMLocalized(@"session.support-files-are-prepared-no-system-files-were-installed", @"Support files are prepared. No system files were installed.") completion:nil];
                [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Preparation: %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
                // Explicit request runs once. No automatic retry of uncertain writes.
                session.guestTimer=[NSTimer scheduledTimerWithTimeInterval:60 repeats:NO block:^(NSTimer *timer){[weakSession refreshGuestStatus];}];
            }];
        return;
    }
    __weak VIMSession *weakSelf=self;
    if(!error&&[report[@"DesktopRunning"] isEqual:@YES]) {
        [self updateClipboardForBoot:boot];
        [self restoreDisplaySelectionForBoot:boot];
    }
    self.guestTimer=[NSTimer scheduledTimerWithTimeInterval:(error||self.preparationRequested||![report[@"DesktopRunning"] isEqual:@YES]||(!self.guestIPAddresses.count&&self.networkLinkConnected))?15:60 repeats:NO block:^(NSTimer *timer){
        [weakSelf refreshGuestStatus];
    }];
}
- (void)restoreDisplaySelectionForBoot:(NSString *)boot {
    // Updating the PVG panel's pixel size does not select macOS's logical
    //1x/2x mode. Reassert the saved selection once after login, using the same
    // console helper as the menu. Never poll or run a guest tool per resize.
    if(!boot.length||[boot isEqual:self.displaySelectedBoot]||
       self.displayPolicyRestartRequired||
       self.displaySelectionRetryAfter.timeIntervalSinceNow>0||
       !(self.machine.hasPublishedGuestGraphics||self.hostAssemblyDisplayBootstrap)||!self.clipboardUID||
       self.preparing||self.preparationRequested||self.repairRequested||
       self.guestPending||self.clipboardPending||self.bootPolicyPending||self.dropPending||
       self.displayModePending||self.shutdownRequested)return;
    NSString *runtime=self.runtimeDirectory;self.displaySelectedBoot=boot;
    void (^selected)(NSDictionary *,NSError *)=^(NSDictionary *observed,NSError *failure){
        if(!self.task.running||![runtime isEqual:self.runtimeDirectory])return;
        if(failure) {
            self.displaySelectedBoot=nil;
            // Retry only through the ordinary cold readiness pass. A slow TCG
            // hot-plug must not become an immediate status/selection loop.
            self.displaySelectionRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];
            [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Initial display selection pending: %@\n",failure.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
        } else self.displaySelectionRetryAfter=nil;
    };
    [self applyDisplayMode:self.displayMode completion:^(NSDictionary *observed,NSError *failure){
        if(!self.task.running||![runtime isEqual:self.runtimeDirectory])return;
        // Big Sur's first login may need another WindowServer lifetime before
        // its newly prepared native Retina policy exposes2x modes. Select the
        // real available1x mode instead of indefinitely blocking the first
        // desktop's graphics verification/download cleanup behind that policy.
        // The normal selector verifies geometry and saves More Space, so the
        // menu reflects the actual mode. A later explicit Retina choice stays
        // available; no guest restart, driver reinstall or cache rebuild here.
        if(failure&&self.hostAssemblyDisplayBootstrap&&self.displayPolicyRestartRequired&&
           [self.displayMode isEqual:@"retina"]) {
            [self.log writeData:[@"\n[Virtual Intel Mac] Initial Big Sur display: selecting available More Space mode until Retina modes are ready.\n" dataUsingEncoding:NSUTF8StringEncoding]];
            [self applyDisplayMode:@"space" completion:selected];
        } else selected(observed,failure);
    }];
}
- (void)refreshRunState {
    if(self.statusPending||!self.task.running)return;
    self.statusPending=YES;
    __weak VIMSession *weakSelf=self;
    [self.control execute:@"query-status" arguments:@{} completion:^(id result,NSError *error){
        VIMSession *session=weakSelf;session.statusPending=NO;
        if(!session.task.running)return;
        if(error){session.runStateQueryFailed=YES;session.status.stringValue=error.localizedDescription;return;}
        NSString *state=[result isKindOfClass:NSDictionary.class]?result[@"status"]:nil;
        if(![state isKindOfClass:NSString.class]||([state isEqual:session.lastRunState]&&!session.runStateQueryFailed))return;
        // Restore the visible status after a transient control timeout even if
        // the VM stayed running throughout it. Preserve the last known sleep
        // state while disconnected so input can still request a wakeup.
        session.runStateQueryFailed=NO;
        session.lastRunState=state;
        [session updateInstallationActivity];
        [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        session.displayView.displaySleeping=[@[@"suspended",@"shutdown"] containsObject:state];
        session.statePanel.hidden=YES;
        session.stateAction.hidden=YES;
        NSDictionary *labels=@{@"running":VIMLocalized(@"session.running", @"Running"),@"paused":VIMLocalized(@"session.paused", @"Paused"),@"io-error":VIMLocalized(@"session.paused-a-disk-operation-failed", @"Paused: a disk operation failed"),
            @"guest-panicked":VIMLocalized(@"session.the-guest-reported-a-kernel-panic", @"The guest reported a kernel panic"),@"internal-error":VIMLocalized(@"session.stopped-an-internal-emulator-error", @"Stopped: an internal emulator error"),
            @"shutdown":VIMLocalized(@"session.guest-shut-down", @"Guest shut down"),@"suspended":VIMLocalized(@"session.sleeping", @"Sleeping"),@"prelaunch":VIMLocalized(@"session.starting", @"Starting…"),@"watchdog":VIMLocalized(@"session.paused-guest-watchdog-expired", @"Paused: guest watchdog expired")};
        session.status.stringValue=labels[state]?:[NSString stringWithFormat:VIMLocalized(@"session.guest-state", @"Guest state: %@"),state];
        if([@[@"io-error",@"guest-panicked",@"internal-error",@"watchdog"] containsObject:state]) {
            session.displayView.displaySleeping=YES;session.statePanel.hidden=NO;
            session.stateLabel.stringValue=[session.status.stringValue stringByAppendingString:VIMLocalized(@"session.open-controls-session-details-for-more-information", @". Open Controls → Session Details for more information.")];
        }
        NSData *line=[[NSString stringWithFormat:@"\n[Virtual Intel Mac] QEMU state: %@\n",state] dataUsingEncoding:NSUTF8StringEncoding];
        [session.log writeData:line];
    }];
}
- (void)offerGraphicsRestart {
    if(VIMGraphicsSetupRestartsAutomatically(NO,NSUserDefaults.standardUserDefaults)){
        [self handoffToGraphics];return;
    }
    if(self.guestProgress) {
        self.preparing=YES;
        __weak VIMSession *weakSelf=self;
        [self.guestProgress updateMode:@"restart" fraction:1 message:VIMLocalized(@"session.graphics-support-is-installed-restart-your-virtual-mac-to-activate", @"Graphics support is installed. Restart your virtual Mac to activate it.") completion:^(NSError *error){
            VIMSession *session=weakSelf;if(!session.task.running)return;
            if(error){session.preparing=NO;[session offerHostGraphicsRestart];return;}
            [session.guestProgress waitForRestartChoice:^(NSString *choice,NSError *failure){
                VIMSession *current=weakSelf;if(!current.task.running)return;current.preparing=NO;
                if(failure){current.guestStatus.stringValue=failure.localizedDescription;[current offerHostGraphicsRestart];return;}
                [current.guestProgress updateMode:@"close" fraction:1 message:@"" completion:^(NSError *closeError){
                    if([choice isEqual:@"restart"])[current handoffToGraphics];
                    else {
                        current.guestStatus.stringValue=VIMLocalized(@"session.graphics-support-installed-restart-when-you-re-ready-to-finish", @"Graphics support installed. Restart when you’re ready to finish setup.");
                        current.guestTimer=[NSTimer scheduledTimerWithTimeInterval:60 repeats:NO block:^(NSTimer *timer){[weakSelf refreshGuestStatus];}];
                    }
                }];
            }];
        }];return;
    }
    [self offerHostGraphicsRestart];
}
- (void)offerHostGraphicsRestart {
    if(VIMGraphicsSetupRestartsAutomatically(NO,NSUserDefaults.standardUserDefaults)){
        [self handoffToGraphics];return;
    }
    NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.restart-to-finish-graphics-setup", @"Restart to finish graphics setup?");
    alert.informativeText=VIMLocalized(@"session.graphics-support-has-been-installed-save-your-work-before-restarting", @"Graphics support has been installed. Save your work before restarting this virtual Mac. You can also shut down and open it again later.");
    [alert addButtonWithTitle:VIMLocalized(@"session.restart-now", @"Restart Now")];[alert addButtonWithTitle:VIMLocalized(@"ui.later", @"Later")];
    VIMSetInstallerAlertIcon(alert,self.machine.guest);
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response){
        if(response==NSAlertFirstButtonReturn&&self.task.running)[self handoffToGraphics];
        else self.guestStatus.stringValue=VIMLocalized(@"session.graphics-support-installed-restart-when-you-re-ready-to-finish", @"Graphics support installed. Restart when you’re ready to finish setup.");
    }];
}
- (void)handoffToGraphics {
    // A late installation/status callback must not override an explicit user
    // shutdown/close or revive an emulator that has already stopped.
    if(self.shutdownRequested||self.closeAfterShutdown||self.relaunchForGraphics||!self.task.running)return;
    self.automaticInstallation=NO;self.relaunchForGraphics=YES;
    self.guestStatus.stringValue=VIMLocalized(@"session.graphics-support-installed-restarting-this-mac", @"Graphics support installed — restarting this Mac…");
    __weak VIMSession *weakSelf=self;
    // Changing emulated display hardware needs a new QEMU process, not an
    // in-guest reboot. Never force termination if macOS cannot shut down.
    self.handoffTimer=[NSTimer scheduledTimerWithTimeInterval:180 repeats:NO block:^(NSTimer *timer){
        VIMSession *session=weakSelf;
        // A TCG guest can still be finalizing its startup files. Elapsed
        // time is not a failed shutdown: keep waiting for the normal exit.
        if(session.task.running&&session.relaunchForGraphics)
            session.guestStatus.stringValue=VIMLocalized(@"session.macos-is-still-shutting-down-this-mac-will-restart-when", @"macOS is still shutting down. This Mac will restart when it’s ready.");
    }];
    [self.guestAgent runExecutable:@"/sbin/shutdown" arguments:@[@"-h",@"now"] timeout:20
        completion:^(NSDictionary *result,NSError *error){
            // The transport normally disappears during shutdown. Only a
            // definite command failure cancels the handoff immediately.
            VIMSession *session=weakSelf;
            if(session.task.running&&!error&&result&&![result[@"exitcode"] isEqual:@0]) {
                session.relaunchForGraphics=NO;[session.handoffTimer invalidate];
                session.guestStatus.stringValue=VIMLocalized(@"session.automatic-shutdown-failed-shut-down-this-mac-then-open-it", @"Automatic shutdown failed. Shut down this Mac, then open it again to finish setup.");
                [session refreshGuestStatus];
            }
        }];
}
- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if(item.action==@selector(startAgain:)){item.title=self.machine.hasSavedState?VIMLocalized(@"library.resume", @"Resume"):VIMLocalized(@"library.start", @"Start");item.state=self.task.running?NSControlStateValueOn:NSControlStateValueOff;return !self.task.running;}
    if(item.action==@selector(suspendMachine:))return VIMSuspendResumeEnabled()&&self.task.running&&!self.machine.preMetalGuest&&self.shutdownButton.enabled&&!self.preparing&&!self.suspendPending&&!self.shutdownRequested;
    if(item.action==@selector(discardSavedState:))return !self.task.running&&self.machine.hasSavedState;
    if(item.action==@selector(resetMachine:))return self.task.running&&!self.forceResetRequested;
    if(item.action==@selector(sendForceQuitKey:)||item.action==@selector(takeScreenshot:))return self.task.running&&!self.preparing;
    if(item.action==@selector(togglePerformanceHUD:))return VIMPerformanceHUDEnabled()&&self.task.running&&!self.preparing;
    if([@[@"undo:",@"cut:",@"copy:",@"paste:",@"selectAll:"] containsObject:NSStringFromSelector(item.action)])return self.task.running;
    if(item.action==@selector(shutdown:))return self.task.running&&self.shutdownButton.enabled&&!self.preparing&&!self.shutdownRequested;
    if(item.action==@selector(forceStop:))return self.task.running;
    if(item.action==@selector(toggleUSBDevice:))return self.task.running&&self.shutdownButton.enabled;
    if(item.action==@selector(copyGuestIPAddress:))return self.task.running&&self.networkLinkConnected&&[self.guestIPAddresses containsObject:item.representedObject];
    if(item.action==@selector(ejectOpticalMedia:))return !self.mediaChangePending&&[self.class imageRecordForMachine:self.machine slot:[item.representedObject unsignedIntegerValue]]!=nil;
    if(item.action==@selector(sendMenuShortcut:))return self.task.running&&!self.preparing;
    if(item.action==@selector(changeRetinaMode:)) {
        item.state=[self.displayMode isEqual:@[@"space",@"retina",@"scaled"][item.tag]]?NSControlStateValueOn:NSControlStateValueOff;
        return !self.displayModePending&&(item.tag!=1||self.supportsRetinaDisplay);
    }
    if(item.action==@selector(changeDisplayScalingFilter:)) {
        item.state=[self.displayScalingFilter isEqual:item.representedObject]?NSControlStateValueOn:NSControlStateValueOff;
        return YES;
    }
    if(item.action==@selector(showGuestDiagnostics:))return YES;
    BOOL idle=self.task.running&&!self.preparing&&!self.preparationRequested&&!self.guestPending&&!self.relaunchForGraphics;
    BOOL recorded=[NSFileManager.defaultManager fileExistsAtPath:[self.machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"].path];
    if(item.action==@selector(checkGraphicsSetup:))return idle&&recorded;
    if(item.action==@selector(finishGraphicsSetup:))return idle&&VIMIsModernGuest(self.machine.guest);
    return YES;
}
- (void)menuWillOpen:(NSMenu *)menu {
    [self.displayView releasePressedKeys];
    // Toolbar menus can be opened without AppKit requesting menuNeedsUpdate.
    // Enumerate metadata at opening, just like the menu-bar Devices submenu.
    [self menuNeedsUpdate:menu];
}
- (void)ejectInstallerVolumes:(NSArray<NSString *> *)volumes {
    if(!volumes.count||!self.task.running||!self.completionGuestReport)return;
    NSString *volume=volumes.firstObject;
    __weak VIMSession *weakSelf=self;
    // Resolve and check the mounted installer before ejecting. A physical USB
    // volume with the same name must never be mistaken for our QEMU media.
    [self.guestAgent runExecutable:@"/usr/sbin/diskutil" arguments:@[@"info",@"-plist",volume] timeout:15 completion:^(NSDictionary *result,NSError *error){
        NSDictionary *info=(!error&&[result[@"exitcode"] isEqual:@0])?[NSPropertyListSerialization propertyListWithData:result[@"stdout"] options:0 format:NULL error:nil]:nil;
        NSArray *remaining=[volumes subarrayWithRange:NSMakeRange(1,volumes.count-1)];
        NSString *media=info[@"MediaName"];
        BOOL installer=[info[@"MountPoint"] isEqual:volume]&&[media isKindOfClass:NSString.class]&&[media hasPrefix:@"QEMU "];
        if(!installer){[weakSelf ejectInstallerVolumes:remaining];return;}
        [weakSelf.guestAgent runExecutable:@"/usr/sbin/diskutil" arguments:@[@"eject",volume] timeout:30 completion:^(NSDictionary *ignored,NSError *issue){
            // Never force/retry an uncertain guest eject; stopped-VM cleanup
            // remains authoritative for releasing/deleting the owned ISO.
            [weakSelf ejectInstallerVolumes:remaining];
        }];
    }];
}
- (NSMenu *)deviceMenuForKind:(NSString *)kind {
    VIMLiveDeviceMenu *menu=[[VIMLiveDeviceMenu alloc] initWithTitle:VIMLocalizedLabel([kind isEqual:@"USB"]?VIMUSBMenuTitle:kind)];menu.deviceKind=kind;menu.delegate=self;
    if([kind isEqual:@"USB"])[self populateUSBMenu:menu];else [self populateDeviceMenu:menu];return menu;
}
- (NSMenuItem *)addDeviceItem:(NSString *)title action:(SEL)action toMenu:(NSMenu *)menu {
    NSMenuItem *item=[menu addItemWithTitle:title action:action keyEquivalent:@""];item.target=self;return item;
}
- (void)refreshAudioChoices {
    if(self.audioChoicesPending)return;self.audioChoicesPending=YES;
    __weak VIMSession *weakSelf=self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
        NSArray *outputs=VIMHostAudioDevices(NO),*inputs=VIMHostAudioDevices(YES);
        dispatch_async(dispatch_get_main_queue(),^{weakSelf.audioOutputChoices=outputs;weakSelf.audioInputChoices=inputs;weakSelf.audioChoicesPending=NO;});
    });
}
- (void)populateDeviceMenu:(NSMenu *)menu {
    NSString *kind=[menu isKindOfClass:VIMLiveDeviceMenu.class]?((VIMLiveDeviceMenu *)menu).deviceKind:menu.identifier;
    NSString *toolbarTitle=ToolbarMenuTitle(menu);
    [menu removeAllItems];WithToolbarMenuTitle(menu,toolbarTitle);NSDictionary *config=self.machine.editableConfiguration;
    if([kind isEqual:@"CD/DVD"]) {
        NSArray *images=[VIMSession connectedImagesForMachine:self.machine];
        if(!images.count)[self addDeviceItem:VIMLocalized(@"session.no-images-connected", @"No Images Connected") action:nil toMenu:menu].enabled=NO;
        for(NSDictionary *image in images) {
            NSString *path=image[@"Path"];NSNumber *slot=image[@"Slot"];
            if(images.count==1) {
                [self addDeviceItem:path.lastPathComponent action:nil toMenu:menu].enabled=NO;
                [self addDeviceItem:VIMLocalized(@"ui.disconnect", @"Disconnect") action:@selector(ejectOpticalMedia:) toMenu:menu].representedObject=slot;
            } else {
                NSMenuItem *item=[self addDeviceItem:[NSString stringWithFormat:VIMLocalized(@"ui.disconnect.named", @"Disconnect “%@”"),path.lastPathComponent] action:@selector(ejectOpticalMedia:) toMenu:menu];
                item.representedObject=slot;item.image=[NSImage imageWithSystemSymbolName:@"opticaldisc" accessibilityDescription:nil];
            }
        }
        if(images.count<VIMImageSlotCount){[menu addItem:NSMenuItem.separatorItem];[self addDeviceItem:VIMLocalized(@"settings.connect-image", @"Connect Image…") action:@selector(chooseOpticalMedia:) toMenu:menu];}
        [menu addItem:NSMenuItem.separatorItem];[self addDeviceItem:VIMLocalized(@"library.configure", @"Configure…") action:@selector(showOpticalSettings:) toMenu:menu];return;
    }
    if([kind isEqual:@"Network"]) {
        BOOL connected=self.task.running?self.networkLinkConnected:(!config[@"NetworkConnected"]||[config[@"NetworkConnected"] boolValue]);
        NSString *mode=VIMNetworkMode(self.task.running?self.machine.configuration:config);
        NSMenuItem *off=[self addDeviceItem:VIMLocalized(@"ui.disconnect", @"Disconnect") action:@selector(changeNetworkConnection:) toMenu:menu];off.tag=0;off.state=connected?NSControlStateValueOff:NSControlStateValueOn;
        [menu addItem:NSMenuItem.separatorItem];
        NSArray *modes=@[@"shared",@"host",@"bridged"],*titles=@[VIMLocalized(@"settings.shared-network-recommended", @"Shared Network (Recommended)"),VIMLocalized(@"settings.host-only-network", @"Host-Only Network"),VIMLocalized(@"settings.bridged-network", @"Bridged Network")];
        for(NSUInteger i=0;i<modes.count;i++) {
            NSMenuItem *item=[self addDeviceItem:titles[i] action:@selector(changeNetworkConnection:) toMenu:menu];item.tag=i+1;
            item.state=connected&&[mode isEqual:modes[i]]?NSControlStateValueOn:NSControlStateValueOff;
        }
        if(self.task.running&&connected&&self.guestIPAddresses.count) {
            [menu addItem:NSMenuItem.separatorItem];[self addDeviceItem:VIMLocalized(@"session.ip-addresses", @"IP Addresses:") action:nil toMenu:menu].enabled=NO;
            for(NSString *address in self.guestIPAddresses)
                [self addDeviceItem:address action:@selector(copyGuestIPAddress:) toMenu:menu].representedObject=address;
        }
        [menu addItem:NSMenuItem.separatorItem];[self addDeviceItem:VIMLocalized(@"library.configure", @"Configure…") action:@selector(showNetworkSettings:) toMenu:menu];return;
    }
    if([kind isEqual:@"Sound Output"]||[kind isEqual:@"Microphone"]) {
        BOOL input=[kind isEqual:@"Microphone"];NSString *selected=VIMAudioSelection(config,input);
        NSMutableArray *choices=[NSMutableArray arrayWithArray:@[@{@"Name":VIMLocalized(@"app.default", @"Default"),@"UID":@"default"}]];
        [choices addObjectsFromArray:(input?self.audioInputChoices:self.audioOutputChoices)?:@[]];
        for(NSDictionary *choice in choices) {
            NSMenuItem *item=[self addDeviceItem:choice[@"Name"] action:@selector(changeAudioChoice:) toMenu:menu];item.representedObject=@{@"Input":@(input),@"UID":choice[@"UID"]};item.state=[selected isEqual:choice[@"UID"]]?NSControlStateValueOn:NSControlStateValueOff;
        }
        [menu addItem:NSMenuItem.separatorItem];
        NSMenuItem *off=[self addDeviceItem:VIMLocalized(@"settings.disconnected", @"Disconnected") action:@selector(changeAudioChoice:) toMenu:menu];
        off.representedObject=@{@"Input":@(input),@"UID":@"disabled"};off.state=[selected isEqual:@"disabled"]?NSControlStateValueOn:NSControlStateValueOff;
        [self refreshAudioChoices];return;
    }
    if([kind isEqual:@"Camera"]) {
        if(!VIMCameraDeviceAdvertised(config)) {
            [self addDeviceItem:VIMLocalized(@"session.camera-disconnected", @"Camera Disconnected") action:nil toMenu:menu].enabled=NO;
            [menu addItem:NSMenuItem.separatorItem];
            [self addDeviceItem:VIMLocalized(@"session.connect-camera", @"Connect Camera…") action:@selector(showCameraSettings:) toMenu:menu];
            return;
        }
        NSString *selected=VIMCameraSelection(config);
        NSMutableArray *choices=[NSMutableArray arrayWithArray:@[@{@"Name":VIMLocalized(@"app.default", @"Default"),@"UID":@"default"}]];
        [choices addObjectsFromArray:VIMHostCameraDevices()?:@[]];
        for(NSDictionary *choice in choices) {
            NSMenuItem *item=[self addDeviceItem:choice[@"Name"] action:@selector(changeCameraChoice:) toMenu:menu];item.representedObject=choice[@"UID"];item.state=[selected isEqual:choice[@"UID"]]?NSControlStateValueOn:NSControlStateValueOff;
        }
        [menu addItem:NSMenuItem.separatorItem];
        NSString *mode=VIMCameraMode(config);
        NSMenuItem *modeOff=[self addDeviceItem:VIMLocalized(@"settings.camera-mode.off", @"No Picture") action:@selector(changeCameraMode:) toMenu:menu];
        modeOff.representedObject=@"off";modeOff.state=[mode isEqual:@"off"]?NSControlStateValueOn:NSControlStateValueOff;
        NSMenuItem *autosense=[self addDeviceItem:VIMLocalized(@"settings.autosense", @"Autosense") action:@selector(changeCameraMode:) toMenu:menu];
        autosense.representedObject=@"autosense";autosense.state=[mode isEqual:@"autosense"]?NSControlStateValueOn:NSControlStateValueOff;
        NSMenuItem *constant=[self addDeviceItem:VIMLocalized(@"settings.constant-output", @"Constant Output") action:@selector(changeCameraMode:) toMenu:menu];
        constant.representedObject=@"constant";constant.state=[mode isEqual:@"constant"]?NSControlStateValueOn:NSControlStateValueOff;
        if(VIMCameraTestPatternOffered(mode)){
            [menu addItem:NSMenuItem.separatorItem];
            NSMenuItem *pattern=[self addDeviceItem:VIMLocalized(@"settings.test-pattern", @"Test Pattern") action:@selector(changeCameraMode:) toMenu:menu];
            pattern.representedObject=@"testpattern";pattern.state=[mode isEqual:@"testpattern"]?NSControlStateValueOn:NSControlStateValueOff;
        }
        [menu addItem:NSMenuItem.separatorItem];[self addDeviceItem:VIMLocalized(@"library.configure", @"Configure…") action:@selector(showCameraSettings:) toMenu:menu];
        return;
    }
    if([kind isEqual:@"Keyboard"]) {
        NSArray *shortcuts=@[@[@"Command–Option–Escape",@[@"meta_l",@"alt",@"esc"]],
            @[@"Command–Tab",@[@"meta_l",@"tab"]],@[@"Command–Space",@[@"meta_l",@"spc"]],
            @[@"Control–Command–Q",@[@"ctrl",@"meta_l",@"q"]],@[VIMLocalized(@"session.control-up-arrow", @"Control–Up Arrow"),@[@"ctrl",@"up"]],
            @[VIMLocalized(@"session.control-down-arrow", @"Control–Down Arrow"),@[@"ctrl",@"down"]],@[VIMLocalized(@"session.control-left-arrow", @"Control–Left Arrow"),@[@"ctrl",@"left"]],
            @[VIMLocalized(@"session.control-right-arrow", @"Control–Right Arrow"),@[@"ctrl",@"right"]],@[@"Shift–Command–3",@[@"shift",@"meta_l",@"3"]],
            @[@"Shift–Command–4",@[@"shift",@"meta_l",@"4"]],@[@"Shift–Command–5",@[@"shift",@"meta_l",@"5"]]];
        for(NSArray *shortcut in shortcuts)[self addDeviceItem:shortcut[0] action:@selector(sendMenuShortcut:) toMenu:menu].representedObject=shortcut[1];
    }
}
- (void)showCameraSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"Camera" window:self.window];}
- (void)showOpticalSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"CD/DVD" window:self.window];}
- (void)copyGuestIPAddress:(NSMenuItem *)sender {
    // The menu may have stayed open through a network change. Never copy a
    // stale address or a non-address represented object from another action.
    if(!self.task.running||!self.networkLinkConnected||![self.guestIPAddresses containsObject:sender.representedObject])return;
    NSPasteboard *pasteboard=NSPasteboard.generalPasteboard;
    [pasteboard clearContents];[pasteboard setString:sender.representedObject forType:NSPasteboardTypeString];
}
- (void)changeNetworkConnection:(NSMenuItem *)sender {
    NSString *mode=sender.tag?@[@"shared",@"host",@"bridged"][sender.tag-1]:VIMNetworkMode(self.machine.editableConfiguration);
    [VIMSession changeNetworkMode:mode connected:sender.tag!=0 machine:self.machine window:self.window completion:^(NSError *error){if(error)VIMPresentError(error,self.window);}];
}
- (void)changeAudioChoice:(NSMenuItem *)sender {
    NSDictionary *choice=sender.representedObject;NSError *error=nil;
    BOOL input=[choice[@"Input"] boolValue];
    if([VIMAudioSelection(self.machine.editableConfiguration,input) isEqual:choice[@"UID"]])return;
    if(![self.machine saveSettings:@{@"AudioEnabled":@YES,(input?@"AudioInputDevice":@"AudioOutputDevice"):choice[@"UID"]} error:&error]){VIMPresentError(error,self.window);return;}
    if(self.task.running) {
        NSAlert *alert=[NSAlert new];alert.messageText=input?VIMLocalized(@"session.restart-to-change-the-microphone", @"Restart to change the microphone"):VIMLocalized(@"session.restart-to-change-sound-output", @"Restart to change sound output");
        alert.informativeText=VIMLocalized(@"session.your-selection-is-saved-it-will-take-effect-the-next", @"Your selection is saved. It will take effect the next time this virtual Mac starts.");
        [alert addButtonWithTitle:VIMLocalized(@"common.ok", @"OK")];VIMPresentAlert(alert,self.window,nil);
    }
    else [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
}
- (void)changeCameraChoice:(NSMenuItem *)sender {
    NSString *uid=sender.representedObject;NSError *error=nil;
    if(![uid isKindOfClass:NSString.class]||[uid isEqual:@"disabled"]||!VIMCameraDeviceAdvertised(self.machine.editableConfiguration)||
       [VIMCameraSelection(self.machine.editableConfiguration) isEqual:uid])return;
    if(![self.machine saveSettings:@{@"CameraDevice":uid} error:&error]){VIMPresentError(error,self.window);return;}
    [VIMSession cameraPreferencesChangedForMachine:self.machine];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
}
- (void)logCamera:(NSString *)message {
    [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Camera: %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
}
- (void)changeCameraMode:(NSMenuItem *)sender {
    NSString *mode=sender.representedObject;NSError *error=nil;
    if(![mode isKindOfClass:NSString.class]||!VIMCameraDeviceAdvertised(self.machine.editableConfiguration)||
       [VIMCameraMode(self.machine.editableConfiguration) isEqual:mode])return;
    if(![self.machine saveSettings:@{@"CameraMode":mode} error:&error]){VIMPresentError(error,self.window);return;}
    [VIMMachineSettings handleCameraModeSelection:mode fromWindow:self.window];
    [VIMSession cameraPreferencesChangedForMachine:self.machine];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
}
- (void)menuNeedsUpdate:(NSMenu *)menu {
    NSString *kind=[menu isKindOfClass:VIMLiveDeviceMenu.class]?((VIMLiveDeviceMenu *)menu).deviceKind:menu.identifier;
    if([kind isEqual:VIMUSBMenuTitle]||[kind isEqual:@"USB"])[self populateUSBMenu:menu];
    else if([@[@"CD/DVD",@"Network",@"Sound Output",@"Microphone",@"Camera",@"Keyboard"] containsObject:kind])[self populateDeviceMenu:menu];
}
- (void)refreshUSBToolbar:(NSNotification *)notification {
    for(NSToolbarItem *top in self.window.toolbar.items) {
        NSArray *items=[top isKindOfClass:NSToolbarItemGroup.class]?[(NSToolbarItemGroup *)top subitems]:@[top];
        for(NSToolbarItem *item in items)if([item.itemIdentifier isEqual:@"GuestUSB"]&&[item isKindOfClass:NSMenuToolbarItem.class])
            [self populateUSBMenu:((NSMenuToolbarItem *)item).menu];
        // Replacing the group while AppKit is dismissing its pull-down can
        // leave the selected segment drawn as pressed. Update its menu in place.
    }
}
/// Lists host devices; a checkmark means the device is connected to the guest.
- (void)populateUSBMenu:(NSMenu *)menu {
    NSString *toolbarTitle=ToolbarMenuTitle(menu);
    [menu removeAllItems];WithToolbarMenuTitle(menu,toolbarTitle);
    NSArray *devices=VIMHostUSBDevices();
    NSMutableSet *listed=[NSMutableSet set];
    for(NSDictionary *device in devices) {
        NSMenuItem *item=[menu addItemWithTitle:device[@"Name"] action:@selector(toggleUSBDevice:) keyEquivalent:@""];
        item.target=self;item.representedObject=device;[listed addObject:device[@"Identifier"]];
        item.state=self.usbAttached[device[@"Identifier"]]?NSControlStateValueOn:NSControlStateValueOff;
        item.enabled=!self.usbOperationPending;
        if([device[@"Vendor"] length])item.toolTip=device[@"Vendor"];
    }
    // A device unplugged from the Mac while connected can still be released.
    for(NSString *identifier in self.usbAttached) if(![listed containsObject:identifier]) {
        NSMenuItem *item=[menu addItemWithTitle:[self.usbAttached[identifier] stringByAppendingString:@" (unplugged)"] action:@selector(toggleUSBDevice:) keyEquivalent:@""];
        item.target=self;item.representedObject=@{@"Identifier":identifier,@"Name":self.usbAttached[identifier]};item.state=NSControlStateValueOn;
    }
    if(!devices.count&&!self.usbAttached.count) {
        NSMenuItem *empty=[menu addItemWithTitle:VIMLocalized(@"session.no-usb-devices-connected-to-this-mac", @"No USB Devices Connected to This Mac") action:nil keyEquivalent:@""];
        empty.enabled=NO;
    }
}
- (void)ensureUSBClient {
    if(!self.usbClient) {
        self.usbClient=[VIMUSBClient new];
        self.usbClient.useUSB2Storage=[@[@"tiger",@"leopard",@"snowleopard"] containsObject:self.machine.guest];
    }
}
- (void)toggleUSBDevice:(NSMenuItem *)sender {
    if(self.usbOperationPending||!self.task.running)return;
    NSDictionary *device=sender.representedObject;NSString *identifier=device[@"Identifier"];
    if(!self.usbAttached)self.usbAttached=[NSMutableDictionary dictionary];
    __weak VIMSession *weakSelf=self;
    if(self.usbAttached[identifier]) {
        self.usbOperationPending=YES;
        [self.usbClient disconnectDevice:identifier control:self.control completion:^(NSError *error){
            weakSelf.usbOperationPending=NO;
            if(error)VIMPresentError(error,weakSelf.window);else [weakSelf.usbAttached removeObjectForKey:identifier];
        }];
        return;
    }
    NSMutableArray *protected=[NSMutableArray arrayWithObject:NSBundle.mainBundle.bundleURL];
    [protected addObjectsFromArray:VIMLibraryLocation.configuredURLs];
    for(VIMSession *session in sessions.allValues)if(session.machine.URL)[protected addObject:session.machine.URL];
    NSError *failure=nil;NSDictionary *storage=VIMHostUSBStorageInfo(device,protected,&failure);
    if(!storage||[storage[@"Protected"] boolValue]){VIMPresentError(failure?:VIMSessionError(VIMLocalized(@"session.this-device-contains-virtual-intel-mac-a-virtual-mac-or", @"This device contains Virtual Intel Mac, a virtual Mac, or its library and cannot be unmounted. Move those files to another drive first.")),self.window);return;}
    void (^connect)(void)=^{
        VIMSession *session=weakSelf;if(!session.task.running)return;
        session.usbOperationPending=YES;
        [session ensureUSBClient];
        [session.usbClient prepareWithCompletion:^(NSError *error){
            if(error||!weakSelf.task.running){weakSelf.usbOperationPending=NO;if(error)VIMPresentError(error,weakSelf.window);return;}
            [weakSelf.usbClient connectDevice:device processID:weakSelf.task.processIdentifier directory:weakSelf.runtimeDirectory control:weakSelf.control completion:^(NSError *captureError){
                weakSelf.usbOperationPending=NO;
                if(captureError)VIMPresentError(captureError,weakSelf.window);else weakSelf.usbAttached[identifier]=device[@"Name"];
            }];
        }];
    };
    void (^requestAccess)(void (^)(void))=^(void (^next)(void)){
        weakSelf.usbOperationPending=YES;
        VIMHostRequestUSBStorageAccess(device,protected,^(NSError *error){
            weakSelf.usbOperationPending=NO;
            if(error){VIMPresentError(error,weakSelf.window);return;}
            if(weakSelf.task.running)next();
        });
    };
    if(![storage[@"MountedVolumes"] count]){requestAccess(connect);return;}
    NSAlert *alert=[NSAlert new];alert.messageText=[NSString stringWithFormat:VIMLocalized(@"session.connect-to-this-virtual-mac", @"Connect “%@” to this virtual Mac?"),device[@"Name"]];
    alert.informativeText=VIMLocalized(@"session.its-disks-must-first-be-unmounted-from-this-mac-save", @"Its disks must first be unmounted from this Mac. Save your work on this device before continuing. They’ll be available to the virtual Mac instead.");
    [alert addButtonWithTitle:VIMLocalized(@"session.unmount-and-connect", @"Unmount and Connect")];[alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];[alert addButtonWithTitle:VIMLocalized(@"session.force-unmount", @"Force Unmount…")];
    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response==NSAlertSecondButtonReturn)return;
        void (^unmount)(BOOL)=^(BOOL force){
            requestAccess(^{
                weakSelf.usbOperationPending=YES;
                [weakSelf releaseUSBDisks:device protected:protected force:force completion:^{connect();}];
            });
        };
        if(response==NSAlertFirstButtonReturn){unmount(NO);return;}
        NSAlert *confirm=[NSAlert new];confirm.messageText=[NSString stringWithFormat:VIMLocalized(@"session.force-unmount-2", @"Force unmount “%@”?"),device[@"Name"]];
        confirm.informativeText=VIMLocalized(@"session.unsaved-changes-on-this-device-may-be-lost-close-apps", @"Unsaved changes on this device may be lost. Close apps using it first if possible.");
        [confirm addButtonWithTitle:VIMLocalized(@"session.force-unmount-and-connect", @"Force Unmount and Connect")];[confirm addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
        VIMPresentAlert(confirm,weakSelf.window,^(NSModalResponse answer){if(answer==NSAlertFirstButtonReturn)unmount(YES);});
    });
}
- (void)releaseUSBDisks:(NSDictionary *)device protected:(NSArray *)protected force:(BOOL)force completion:(void (^)(void))completion {
    __weak VIMSession *weakSelf=self;
    VIMHostReleaseUSBDisks(device,protected,force,^(NSError *error){
        VIMSession *session=weakSelf;session.usbOperationPending=NO;
        if(!error){completion();return;}
        if(force){VIMPresentError(error,session.window);return;}
        NSAlert *alert=[NSAlert new];alert.messageText=[NSString stringWithFormat:VIMLocalized(@"session.couldn-t-be-unmounted", @"“%@” couldn’t be unmounted"),device[@"Name"]];
        alert.informativeText=VIMLocalized(@"session.close-apps-using-this-device-and-try-again-or-force", @"Close apps using this device and try again, or force unmount it to connect it to the virtual Mac. Forcing an unmount can lose unsaved changes on the device.");
        [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];[alert addButtonWithTitle:VIMLocalized(@"session.force-unmount-and-connect", @"Force Unmount and Connect")];
        VIMPresentAlert(alert,session.window,^(NSModalResponse answer){
            if(answer==NSAlertSecondButtonReturn&&weakSelf.task.running) {
                weakSelf.usbOperationPending=YES;
                [weakSelf releaseUSBDisks:device protected:protected force:YES completion:completion];
            }
        });
    });
}
- (void)releaseGuestKeys {[self.displayView releasePressedKeys];}
- (void)sendShortcut:(NSArray<NSString *> *)keys {
    [self releaseGuestKeys];NSMutableArray *codes=[NSMutableArray array];for(NSString *key in keys)[codes addObject:@{@"type":@"qcode",@"data":key}];
    [self.control execute:@"send-key" arguments:@{@"keys":codes,@"hold-time":@50} completion:^(id result,NSError *error){if(error)VIMPresentError(error,self.window);}];
}
- (void)undo:(id)sender {[self sendShortcut:@[@"meta_l",@"z"]];}
- (void)cut:(id)sender {[self sendShortcut:@[@"meta_l",@"x"]];}
- (void)copy:(id)sender {[self sendShortcut:@[@"meta_l",@"c"]];}
- (void)paste:(id)sender {[self sendShortcut:@[@"meta_l",@"v"]];}
- (void)selectAll:(id)sender {[self sendShortcut:@[@"meta_l",@"a"]];}
- (void)sendForceQuitKey:(id)sender {[self sendShortcut:@[@"meta_l",@"alt",@"esc"]];}
- (void)sendMenuShortcut:(NSMenuItem *)sender {[self sendShortcut:sender.representedObject];}
- (void)resetMachine:(id)sender {
    if(!self.task.running||self.forceResetRequested)return;
    void (^reset)(void)=^{
        if(!self.task.running||self.forceResetRequested)return;
        self.forceResetRequested=YES;self.shutdownRequested=NO;self.closeAfterShutdown=NO;
        self.relaunchForGraphics=NO;[self.displayView releasePressedKeys];
        self.displayView.displaySleeping=YES;
        VIMForceTerminateTask(self.task);
    };
    if(VIMSkipsDevelopmentPowerConfirmation()){reset();return;}
    NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.reset-this-mac", @"Reset this Mac?");alert.informativeText=VIMLocalized(@"session.this-forcibly-restarts-the-virtual-mac-unsaved-work-will-be", @"This forcibly restarts the virtual Mac. Unsaved work will be lost, and an installation in progress may be interrupted.");
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];[alert addButtonWithTitle:VIMLocalized(@"ui.reset", @"Reset")];
    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response==NSAlertSecondButtonReturn)reset();
    });
}
- (void)changeRetinaMode:(NSMenuItem *)sender {
    if(sender.tag<0||sender.tag>2||self.displayModePending)return;
    if(self.diagnosticPending){VIMPresentError(VIMSessionError(VIMLocalized(@"session.wait-for-the-current-guest-operation-to-finish-then-change", @"Wait for the current guest operation to finish, then change the resolution again.")),self.window);return;}
    [self applyDisplayMode:@[@"space",@"retina",@"scaled"][sender.tag] completion:^(NSDictionary *observed,NSError *error){
        if(error)VIMPresentError(error,self.window);
    }];
}
- (BOOL)supportsRetinaDisplay {return VIMGuestSupportsRetinaDisplay(self.machine.editableConfiguration);}
- (NSString *)displayScalingFilter {return VIMDisplayScalingFilter(self.machine.editableConfiguration);}
+ (void)displayScalingPreferencesChangedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    BOOL nearest=[session.displayScalingFilter isEqual:@"nearest"];
    NSString *colorMode=VIMDisplayColorSpace(machine.editableConfiguration);
    session.displayView.nearestNeighborScaling=nearest;
    session.displayView.colorSpaceMode=colorMode;
    session.secondaryDisplayView.nearestNeighborScaling=nearest;
    session.secondaryDisplayView.colorSpaceMode=colorMode;
    if(VIMDisplayAutoResize(machine.editableConfiguration)) {
        session.lastRequestedSize=NSZeroSize;[session scheduleResize];
        if(session.secondaryDisplayConnection){session.lastSecondaryRequestedSize=NSZeroSize;[session scheduleSecondaryResize];}
    }
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
}
+ (void)inputPreferencesChangedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session)return;
    [session.displayView releaseInputCapture];
    [session.secondaryDisplayView releaseInputCapture];
    session.tabletTrim=VIMConfiguredTabletTrim(machine.editableConfiguration,session.automaticTabletTrim);
    BOOL releaseCtrlOpt=![machine.editableConfiguration[@"InputReleaseShortcut"] isEqual:@"command-option"];
    session.displayView.releaseWithControlOption=releaseCtrlOpt;
    session.secondaryDisplayView.releaseWithControlOption=releaseCtrlOpt;
}
+ (void)tlsFixPreferencesChangedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session||!session.task.running||!VIMGuestSupportsTLSFix(machine.guest))return;
    BOOL enabled=VIMTLSFixEnabled(machine.editableConfiguration);
    if(enabled) {
        NSString *boot=session.videoConfiguredBoot;
        session.videoConfiguredBoot=nil;
        session.videoFailures=0; // An explicit user change earns fresh attempts.
        if(boot.length)[session provisionVideoBridgeForBoot:boot];
    } else if(session.guestAgent) {
        [session.guestAgent runExecutable:@"/bin/sh" arguments:@[@"-c",@"rm -f /System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled '/Library/Application Support/Virtual Intel Mac/TLSFix/enabled'"] timeout:15 completion:^(NSDictionary *r,NSError *e){(void)r;(void)e;}];
    }
}
- (void)changeDisplayScalingFilter:(NSMenuItem *)sender {
    NSString *filter=sender.representedObject;
    if(![@[@"linear",@"nearest"] containsObject:filter])return;
    NSError *error=nil;
    if(![self.machine saveSettings:@{@"DisplayScalingFilter":filter} error:&error]){VIMPresentError(error,self.window);return;}
    [VIMSession displayScalingPreferencesChangedForMachine:self.machine];
}
- (void)applyDisplayMode:(NSString *)mode completion:(void (^)(NSDictionary *,NSError *))completion {
    if(![@[@"space",@"retina",@"scaled"] containsObject:mode]){completion(nil,VIMSessionError(VIMLocalized(@"session.choose-more-space-retina-or-scaled", @"Choose More Space, Retina or Scaled.")));return;}
    if([mode isEqual:@"retina"]&&!self.supportsRetinaDisplay){completion(nil,VIMSessionError(VIMLocalized(@"session.this-version-of-mac-os-x-supports-more-space-and", @"This version of Mac OS X supports More Space and Scaled, but not Retina resolution.")));return;}
    NSError *error=nil;
    NSDictionary *settings=@{@"DisplayMode":mode,@"RetinaEnabled":@(![mode isEqual:@"scaled"])};
    if(!self.task.running) {
        if(![self.machine saveSettings:settings error:&error]){completion(nil,error);return;}
        self.displayMode=mode;self.retinaEnabled=![mode isEqual:@"scaled"];
        [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];completion(nil,nil);return;
    }
    if(!self.resizeArmed||self.preparing||self.guestPending||self.preparationRequested||self.clipboardPending||self.bootPolicyPending||self.displayModePending||self.dropPending) {
        completion(nil,VIMSessionError(VIMLocalized(@"session.wait-until-macos-has-reached-the-desktop-and-setup-has", @"Wait until macOS has reached the desktop and setup has finished, then change the resolution again.")));return;
    }
    CGFloat factor=[mode isEqual:@"scaled"]?1:([mode isEqual:@"retina"]?2:self.window.backingScaleFactor);
    NSSize requested=VIMRequestedGuestPixelSizeWithin(self.displayView.bounds.size,factor,self.machine.preMetalGuest,
        [mode isEqual:@"retina"],self.openGLLargeResizeReady,self.machine.guestDisplayMaxWidth);
    NSUInteger width=requested.width,height=requested.height;
    [self.resizeTimer invalidate];self.displayModePending=YES;self.guestPending=YES;
    void (^finished)(NSDictionary *,NSError *)=^(NSDictionary *observed,NSError *failure){
        self.displayModePending=NO;self.guestPending=NO;
        if(!failure) {
            NSError *saveError=nil;
            [self.machine saveSettings:settings error:&saveError];
            self.displayMode=mode;self.retinaEnabled=![mode isEqual:@"scaled"];
            self.lastRequestedSize=NSMakeSize(width,height);
            self.observedDisplayMode=observed;
            if(self.hostAssemblyDisplayBootstrap)
                [self.log writeData:[@"\n[Virtual Intel Mac] Host-assembled Big Sur selected its desktop display mode.\n" dataUsingEncoding:NSUTF8StringEncoding]];
            self.hostAssemblyDisplayBootstrap=NO;
            if(saveError)failure=saveError;
            [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
        } else {self.lastRequestedSize=NSZeroSize;[self scheduleResize];}
        completion(observed,failure);
        [self refreshGuestStatus];
    };
    void (^selectMode)(void)=^{
        // Keep the existing panel/frame transport; choose the 1×/2× mode
        // actually advertised by macOS, rather than recreating the GPU.
        [self.displayConnection requestWidth:width height:height
            density:self.machine.preMetalGuest?([mode isEqual:@"retina"]?2:1):0];
        [self.guestAgent runExecutable:@"/usr/bin/stat" arguments:@[@"-f",@"%u",@"/dev/console"] timeout:10 completion:^(NSDictionary *result,NSError *failure){
            NSString *uid=[[NSString alloc] initWithData:result[@"stdout"]?:NSData.data encoding:NSUTF8StringEncoding];
            uid=[uid stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if(failure||![result[@"exitcode"] isEqual:@0]||uid.integerValue<501||[uid rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location!=NSNotFound) {
                finished(nil,failure?:VIMSessionError(VIMLocalized(@"session.sign-in-to-this-mac-before-changing-its-display-resolution", @"Sign in to this Mac before changing its display resolution.")));return;
            }
            NSString *tool=self.machine.preMetalGuest?@"/Library/Application Support/Virtual Intel Mac/GuestTools/guest-display":[self.displayToolDirectory stringByAppendingPathComponent:@"guest-display"];
            NSArray *arguments=@[@(width).stringValue,@(height).stringValue,[mode isEqual:@"retina"]?@"2":@"1"];
            [self.guestAgent runConsoleExecutable:tool arguments:arguments timeout:15 completion:^(NSDictionary *reply,NSError *issue){
                NSString *detail=[[NSString alloc] initWithData:reply[@"stderr"]?:NSData.data encoding:NSUTF8StringEncoding];
                id observed=[NSJSONSerialization JSONObjectWithData:reply[@"stdout"]?:NSData.data options:0 error:nil];
                BOOL verified=[observed isKindOfClass:NSDictionary.class]&&[observed[@"PixelWidth"] isEqual:@(width)]&&
                    [observed[@"PixelHeight"] isEqual:@(height)]&&[observed[@"Scale"] isEqual:([mode isEqual:@"retina"]?@2:@1)];
                NSString *explanation=self.displayPolicyRestartRequired&&[mode isEqual:@"retina"]?
                    VIMLocalized(@"session.restart-this-virtual-mac-once-to-finish-enabling-retina-display", @"Restart this virtual Mac once to finish enabling Retina display modes."):
                    [VIMLocalized(@"session.macos-couldn-t-apply-and-verify-that-display-resolution", @"macOS couldn’t apply and verify that display resolution. ") stringByAppendingString:detail.length?detail:VIMLocalized(@"session.try-again-after-the-desktop-appears", @"Try again after the desktop appears.")];
                NSError *error=issue?:([reply[@"exitcode"] isEqual:@0]&&verified?nil:VIMSessionError(explanation));
                finished(verified?observed:nil,error);
            }];
        }];
    };
    if(self.machine.preMetalGuest||self.displayToolDirectory){selectMode();return;}
    NSURL *tools=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:self.machine.preMetalGuest?[@"Runtime/OpenGLGuests/" stringByAppendingString:self.machine.guest]:@"Runtime/GuestTools"];
    [self.guestAgent stageFiles:@{@"guest-display":[tools URLByAppendingPathComponent:@"guest-display"]}
        progress:nil completion:^(NSDictionary *receipt,NSError *failure){
        if(failure){finished(nil,failure);return;}
        NSString *directory=receipt[@"Directory"];
        [self.guestAgent runExecutable:@"/bin/chmod" arguments:@[@"0755",[directory stringByAppendingPathComponent:@"guest-display"]] timeout:10 completion:^(NSDictionary *result,NSError *issue){
            if(issue||![result[@"exitcode"] isEqual:@0]){finished(nil,issue?:VIMSessionError(VIMLocalized(@"session.the-display-helper-couldn-t-be-prepared", @"The display helper couldn’t be prepared.")));return;}
            // The verified helper executes as the console user. Permit exact
            // path traversal, not directory listing or modification. This
            // staging directory contains only the two non-secret binaries.
            [self.guestAgent runExecutable:@"/bin/chmod" arguments:@[@"0711",directory] timeout:10 completion:^(NSDictionary *secured,NSError *problem){
                if(problem||![secured[@"exitcode"] isEqual:@0]){finished(nil,problem?:VIMSessionError(VIMLocalized(@"session.the-display-helper-couldn-t-be-made-available-to-the", @"The display helper couldn’t be made available to the desktop.")));return;}
                self.displayToolDirectory=directory;
                [self.guestAgent runExecutable:[directory stringByAppendingPathComponent:@"guest-display"]
                    arguments:@[@"--prepare-policy"] timeout:0 completion:^(NSDictionary *policy,NSError *policyError){
                    id observed=[NSJSONSerialization JSONObjectWithData:policy[@"stdout"]?:NSData.data options:0 error:nil];
                    if(policyError||![policy[@"exitcode"] isEqual:@0]||![observed isKindOfClass:NSDictionary.class]) {
                        finished(nil,policyError?:VIMSessionError(VIMLocalized(@"session.the-native-retina-display-policy-couldn-t-be-prepared-try", @"The native Retina display policy couldn’t be prepared. Try again after restarting this Mac.")));return;
                    }
                    self.displayPolicyRestartRequired=[observed[@"RestartRequired"] isEqual:@YES];
                    selectMode();
                }];
            }];
        }];
    }];
}
- (void)showNetworkSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"Network" window:self.window];}
+ (void)clipboardPreferencesChangedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    [session updateClipboardForBoot:session.usernameBoot];
}
+ (void)cameraPreferencesChangedForMachine:(VIMMachine *)machine {
    [sessions[SessionKey(machine)] applyCameraPreferences];
}
- (void)setCameraDriverState:(BOOL)loaded {
    if(self.cameraDriverLoaded==loaded)return;
    self.cameraDriverLoaded=loaded;
    [self logCamera:loaded?@"the guest driver took the camera":@"the guest driver released the camera"];
    NSString *identifier=self.machine.configuration[@"Identifier"];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMCameraDriverChanged" object:identifier];
}
+ (BOOL)cameraDriverLoadedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    return session.task.running&&session.cameraDriverLoaded;
}
+ (void)offerCameraRestartForMachine:(VIMMachine *)machine window:(NSWindow *)window {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running)return;
    BOOL connect=VIMCameraDeviceAdvertised(machine.editableConfiguration);
    if(connect==(session.cameraSocketPath!=nil))return;
    NSAlert *alert=[NSAlert new];
    alert.messageText=connect?VIMLocalized(@"session.restart-to-enable-the-camera-driver", @"Restart to enable the camera?"):
        VIMLocalized(@"session.restart-to-disable-the-camera-driver", @"Restart to disable the camera?");
    alert.informativeText=VIMLocalized(@"session.the-camera-is-added-or-removed-when-the-virtual-mac-starts", @"The virtual Mac adds or removes its camera when it starts. Save your work before restarting.");
    [alert addButtonWithTitle:VIMLocalized(@"session.restart-now", @"Restart Now")];[alert addButtonWithTitle:VIMLocalized(@"ui.later", @"Later")];
    VIMPresentAlert(alert,window?:session.window,^(NSModalResponse response){
        if(response!=NSAlertFirstButtonReturn||!session.task.running||session.shutdownRequested)return;
        [session.guestAgent requestRestartWithCompletion:^(NSError *error){
            if(error&&session.task.running)VIMPresentError(error,window?:session.window);
        }];
    });
}
+ (void)offerDisplayRefreshRestartForMachine:(VIMMachine *)machine window:(NSWindow *)window {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running||VIMDisplayRefreshRate(machine.editableConfiguration,VIMHostRefreshRate(session.window.screen))==session.bootRefreshRate)return;
    NSAlert *alert=[NSAlert new];
    alert.messageText=VIMLocalized(@"session.restart-to-change-the-refresh-rate", @"Restart to change the refresh rate?");
    alert.informativeText=VIMLocalized(@"session.the-refresh-rate-is-set-when-the-virtual-mac-starts", @"The virtual Mac picks up its display refresh rate when it starts. Save your work before restarting.");
    [alert addButtonWithTitle:VIMLocalized(@"session.restart-now", @"Restart Now")];[alert addButtonWithTitle:VIMLocalized(@"ui.later", @"Later")];
    VIMPresentAlert(alert,window?:session.window,^(NSModalResponse response){
        if(response!=NSAlertFirstButtonReturn||!session.task.running||session.shutdownRequested)return;
        [session.guestAgent requestRestartWithCompletion:^(NSError *error){
            if(error&&session.task.running)VIMPresentError(error,window?:session.window);
        }];
    });
}
+ (void)cameraAccessChanged {
    for(VIMSession *session in sessions.allValues)[session applyCameraPreferences];
}
- (void)cameraDevicesChanged:(NSNotification *)notification {
    (void)notification;[self applyCameraPreferences];
}
- (void)applyCameraPreferences {
    if(!self.cameraCapture)return;
    NSDictionary *config=self.machine.editableConfiguration;
    [self.cameraCapture updateWithCameras:VIMCameraFunctions(config) mode:VIMCameraMode(config) preferredUID:VIMCameraPreferredUID(config) enabled:VIMCameraRoutingEnabled(config)];
}
- (void)updateClipboardForBoot:(NSString *)boot {
    [self updateBridgeForBoot:boot displayPowerOnly:YES];
    [self updateBridgeForBoot:boot displayPowerOnly:NO];
}
- (void)updateBridgeForBoot:(NSString *)boot displayPowerOnly:(BOOL)powerOnly {
    // Installer VGA's legacy wire reader does not implement PVG power requests.
    // Do not send them into that unaccelerated producer.
    if(powerOnly&&(self.displayView.softwareCursor||self.machine.preMetalGuest))return;
    NSDictionary *settings=self.machine.editableConfiguration;
    BOOL enabled=!settings[@"ClipboardEnabled"]||[settings[@"ClipboardEnabled"] isEqual:@YES];
    if(!powerOnly)self.clipboardSharingEnabled=enabled;
    if(!powerOnly&&!enabled){[self.clipboard stop];self.clipboard=nil;self.clipboardConfiguredBoot=nil;self.clipboardRetryAfter=nil;return;}
    if(!boot.length||(!powerOnly&&!self.clipboardUID)||!self.task.running||self.preparing||self.preparationRequested||self.installationRequested||self.clipboardPending||self.diagnosticPending||self.guestPending||self.bootPolicyPending||self.dropPending)return;
    VIMClipboardBridge *current=powerOnly?self.powerBridge:self.clipboard;
    if(current.isConnected&&[boot isEqual:powerOnly?self.powerConfiguredBoot:self.clipboardConfiguredBoot])return;
    if((powerOnly?self.powerRetryAfter:self.clipboardRetryAfter).timeIntervalSinceNow>0)return;
    NSError *failure=nil;
    if(!current) {
        current=[VIMClipboardBridge new];current.displayPowerOnly=powerOnly;
        if(powerOnly)self.powerBridge=current;else self.clipboard=current;
        __weak VIMSession *weakSelf=self;
        // This is evaluated by the 200 ms pasteboard timer and every receive.
        // Settings changes explicitly call updateClipboardForBoot; never read
        // PendingConfiguration.plist from a removable disk in this hot path.
        current.exchangeAllowed=^BOOL{VIMSession *session=weakSelf;return !powerOnly&&session&&session.task.running&&NSApp.active&&session.window.keyWindow&&!session.displayView.displaySleeping&&session.clipboardSharingEnabled;};
        current.displayPowerChanged=^(BOOL sleeping){if(powerOnly)[weakSelf.displayConnection requestDisplaySleeping:sleeping];};
        __weak VIMClipboardBridge *bridge=current;
        current.connectionLost=^{
            VIMSession *session=weakSelf;
            if(!session.task.running||!bridge||(powerOnly?session.powerBridge:session.clipboard)!=bridge)return;
            [bridge stop];
            if(powerOnly){session.powerBridge=nil;session.powerConfiguredBoot=nil;session.powerRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];[session.displayConnection requestDisplaySleeping:NO];}
            else {session.clipboard=nil;session.clipboardConfiguredBoot=nil;session.clipboardRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];}
            if(!powerOnly){session.clipboardUID=nil;session.usernameBoot=nil;}
            // Re-observe the console before provisioning: after logout, the
            // old UID/token is not authority to restart a GUI helper.
            [session refreshGuestStatus];
        };
    }
    if(![current startWithSocketPath:[self.runtimeDirectory stringByAppendingPathComponent:powerOnly?@"displaypower":@"clipboard"] error:&failure]) {
        [current stop];
        if(powerOnly){self.powerBridge=nil;self.powerRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];}
        else {self.clipboard=nil;self.clipboardRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];}return;
    }
    NSString *token=current.token,*configName=powerOnly?@"DisplayPower.json":@"Clipboard.json";
    NSData *data=[NSJSONSerialization dataWithJSONObject:@{@"UID":self.clipboardUID?:@0,@"Transport":self.machine.preMetalGuest?@"isa-serial":@"virtio-serial",@"Token":token,@"DisplayPowerOnly":@(powerOnly)} options:0 error:NULL];
    NSURL *configuration=[NSURL fileURLWithPath:[self.runtimeDirectory stringByAppendingPathComponent:configName]];
    if(![data writeToURL:configuration options:NSDataWritingAtomic error:NULL])return;
    [NSFileManager.defaultManager setAttributes:@{NSFilePosixPermissions:@0600} ofItemAtPath:configuration.path error:NULL];
    NSURL *tools=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:self.machine.preMetalGuest?[@"Runtime/OpenGLGuests/" stringByAppendingString:self.machine.guest]:@"Runtime/GuestTools"];
    self.clipboardPending=YES;
    if(powerOnly)self.powerRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];else self.clipboardRetryAfter=[NSDate dateWithTimeIntervalSinceNow:60];
    __weak VIMSession *weakSelf=self;
    __block NSString *step=@"transfer";
    void (^finish)(BOOL)=^(BOOL ok){
        VIMSession *session=weakSelf;session.clipboardPending=NO;
        VIMClipboardBridge *bridge=powerOnly?session.powerBridge:session.clipboard;
        if(![bridge.token isEqual:token])return;
        if(ok){if(powerOnly)session.powerConfiguredBoot=boot;else {session.clipboardFailure=nil;session.clipboardConfiguredBoot=boot;}[bridge awaitGuestHandshake];}
        else {
            NSString *message=[NSString stringWithFormat:@"Guest %@ %@ did not finish.",powerOnly?@"display-power observer":@"clipboard",step];
            if(![session.clipboardFailure isEqual:message])[session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] %@\n",message] dataUsingEncoding:NSUTF8StringEncoding]];
            [bridge stop];if(powerOnly)session.powerBridge=nil;else {session.clipboardFailure=message;session.clipboard=nil;}
        }
        // Let the independent clipboard provision after display setup releases
        // ownership; do not wait another minute or race the guest-agent channel.
        if(powerOnly){
            if(ok)[session updateBridgeForBoot:boot displayPowerOnly:NO];
            if(!session.clipboardPending){[session suppressProblemDialogsForBoot:boot];[session mountSharedFoldersForBoot:boot];[session provisionVideoBridgeForBoot:boot];}
        }
        if(!powerOnly){
            if(ok)[session restoreDisplaySelectionForBoot:boot];
            [session suppressProblemDialogsForBoot:boot];
            [session mountSharedFoldersForBoot:boot];
            [session provisionVideoBridgeForBoot:boot];
        }
    };
    if(self.machine.preMetalGuest){
        step=@"installed GUI helper setup";
        [self.guestAgent runExecutable:@"/Library/Application Support/Virtual Intel Mac/GuestTools/guest-clipboard" arguments:@[@"--provision-stdin"] standardInput:data timeout:0 completion:^(NSDictionary *result,NSError *error){
            if(result[@"exitcode"])step=[NSString stringWithFormat:@"installed GUI helper setup (exit %@)",result[@"exitcode"]];
            finish(!error&&[result[@"exitcode"] isEqual:@0]);
        }];return;
    }
    [self.guestAgent stageFiles:@{@"guest-clipboard":[tools URLByAppendingPathComponent:@"guest-clipboard"],configName:configuration}
        progress:nil completion:^(NSDictionary *receipt,NSError *error){
        VIMSession *session=weakSelf;
        if(error||!session.task.running||![(powerOnly?session.powerBridge:session.clipboard).token isEqual:token]){finish(NO);return;}
        step=@"executable preparation";
        NSString *directory=receipt[@"Directory"],*helper=[directory stringByAppendingPathComponent:@"guest-clipboard"];
        [session.guestAgent runExecutable:@"/bin/chmod" arguments:@[@"0700",helper] timeout:10 completion:^(NSDictionary *mode,NSError *issue){
            if(issue||![mode[@"exitcode"] isEqual:@0]){finish(NO);return;}
            step=@"private configuration preparation";
            NSString *configuration=[directory stringByAppendingPathComponent:configName];
            // guest-file-open follows the agent's umask, not the source file's
            // mode. Tighten the private configuration explicitly before its
            // native validator reads it (the staging directory is root-only).
            [weakSelf.guestAgent runExecutable:@"/bin/chmod" arguments:@[@"0600",configuration] timeout:10 completion:^(NSDictionary *privacy,NSError *privacyError){
                if(privacyError||![privacy[@"exitcode"] isEqual:@0]){finish(NO);return;}
                step=@"GUI helper setup";
                [weakSelf.guestAgent runExecutable:helper arguments:@[@"--provision",configuration] timeout:30 completion:^(NSDictionary *result,NSError *problem){
                    if(result[@"exitcode"])step=[NSString stringWithFormat:@"GUI helper setup (exit %@)",result[@"exitcode"]];
                    finish(!problem&&[result[@"exitcode"] isEqual:@0]);
                }];
            }];
        }];
    }];
}
static NSString *VIMGuestAccelerationDigest(NSDictionary<NSString *,NSURL *> *files,NSString *guest) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const char *header="vim-accel-v9:";
    CC_SHA256_Update(&ctx,header,(CC_LONG)strlen(header));
    NSData *gdata=[(guest?:@"") dataUsingEncoding:NSUTF8StringEncoding];
    CC_SHA256_Update(&ctx,gdata.bytes,(CC_LONG)gdata.length);
    for(NSString *name in [files.allKeys sortedArrayUsingSelector:@selector(compare:)]){
        NSData *ndata=[name dataUsingEncoding:NSUTF8StringEncoding];
        CC_SHA256_Update(&ctx,ndata.bytes,(CC_LONG)ndata.length);
        NSData *fdata=[NSData dataWithContentsOfURL:files[name] options:NSDataReadingMappedIfSafe error:nil];
        if(fdata.length)CC_SHA256_Update(&ctx,fdata.bytes,(CC_LONG)fdata.length);
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest,&ctx);
    NSMutableString *hex=[NSMutableString stringWithCapacity:CC_SHA256_DIGEST_LENGTH*2];
    for(NSUInteger i=0;i<sizeof(digest);++i)[hex appendFormat:@"%02x",digest[i]];
    return hex;
}
- (void)suppressProblemDialogsForBoot:(NSString *)boot {
    if(!self.task.running||!boot.length||[self.problemDialogsSuppressedBoot isEqual:boot]||self.problemDialogsSuppressInFlight)return;
    if(self.preparing||self.bootPolicyPending)return;
    if(self.machine.preMetalGuest&&![self.machine.configuration[@"InstallState"] isEqual:@"installed"])return;
    self.problemDialogsSuppressInFlight=YES;
    __weak VIMSession *weakSelf=self;
    NSString *script=
        @"umask 022\n"
        "HELPER='/Library/Application Support/Virtual Intel Mac/suppress-problem-dialogs.sh'\n"
        "PLIST='/Library/LaunchDaemons/com.mac.virtualintelmac.suppress-problem-dialogs.plist'\n"
        "mkdir -p '/Library/Application Support/Virtual Intel Mac' /Library/LaunchDaemons 2>/dev/null || true\n"
        "chmod 755 '/Library/Application Support/Virtual Intel Mac' /Library/LaunchDaemons 2>/dev/null || true\n"
        "if ! /usr/bin/grep -q 'VIM_PROBLEM_SUPPRESS_V2' \"$HELPER\" 2>/dev/null || [ ! -f \"$PLIST\" ]; then\n"
        "  cat > \"$HELPER\" <<'VIMEOF'\n"
        "#!/bin/sh\n"
        "# VIM_PROBLEM_SUPPRESS_V2\n"
        "# Clear what triggers the problem dialog, but never delete diagnostics:\n"
        "# move them into a dated folder the guest's user can still open.\n"
        "KEEP='/Library/Logs/DiagnosticReports/Virtual Intel Mac Preserved'\n"
        "STAMP=$(/bin/date +%Y%m%d-%H%M%S)\n"
        "for f in /var/db/PanicReporter/* /var/db/DiagnosticsReporter/* /Library/Logs/DiagnosticReports/.contents.panic /Library/Logs/DiagnosticReports/.display.panic /Library/Logs/CrashReporter/.contents.panic; do\n"
        "  [ -e \"$f\" ] || continue\n"
        "  src=$(/usr/bin/basename \"$(/usr/bin/dirname \"$f\")\")\n"
        "  name=$(/usr/bin/basename \"$f\" | /usr/bin/sed 's/^\\.//')\n"
        "  /bin/mkdir -p \"$KEEP/$STAMP\" 2>/dev/null && /bin/mv -f \"$f\" \"$KEEP/$STAMP/$src-$name\" 2>/dev/null || true\n"
        "done\n"
        "/bin/chmod -R a+rX \"$KEEP\" 2>/dev/null || true\n"
        "/usr/bin/defaults write /Library/Preferences/com.apple.loginwindow SkipRestartTALWarning -bool true 2>/dev/null || true\n"
        "/usr/bin/defaults write /var/root/Library/Preferences/com.apple.loginwindow SkipRestartTALWarning -bool true 2>/dev/null || true\n"
        "/usr/bin/defaults write /Library/Preferences/com.apple.CrashReporter DialogType -string none 2>/dev/null || true\n"
        "/usr/bin/defaults write /Library/Preferences/com.apple.ProblemReporter HidePanicDialog -bool true 2>/dev/null || true\n"
        "for udir in /Users/*; do\n"
        "  [ -d \"$udir/Library/Preferences\" ] || continue\n"
        "  uname=$(basename \"$udir\")\n"
        "  [ \"$uname\" = Shared ] && continue\n"
        "  uid=$(/usr/bin/id -u \"$uname\" 2>/dev/null || echo 0)\n"
        "  [ \"$uid\" -ge 501 ] 2>/dev/null || continue\n"
        "  /usr/bin/defaults write \"$udir/Library/Preferences/com.apple.loginwindow\" SkipRestartTALWarning -bool true 2>/dev/null || true\n"
        "  /usr/bin/defaults write \"$udir/Library/Preferences/com.apple.CrashReporter\" DialogType -string none 2>/dev/null || true\n"
        "  /usr/bin/defaults write \"$udir/Library/Preferences/com.apple.ProblemReporter\" HidePanicDialog -bool true 2>/dev/null || true\n"
        "  chown \"$uid\" \"$udir/Library/Preferences/com.apple.loginwindow.plist\" \"$udir/Library/Preferences/com.apple.CrashReporter.plist\" \"$udir/Library/Preferences/com.apple.ProblemReporter.plist\" 2>/dev/null || true\n"
        "  /bin/launchctl disable \"gui/$uid/com.apple.DiagnosticsReporter\" 2>/dev/null || true\n"
        "  /bin/launchctl disable \"user/$uid/com.apple.DiagnosticsReporter\" 2>/dev/null || true\n"
        "  /bin/launchctl disable \"gui/$uid/com.apple.ReportPanic\" 2>/dev/null || true\n"
        "  /bin/launchctl disable \"user/$uid/com.apple.ReportPanic\" 2>/dev/null || true\n"
        "  /bin/launchctl disable \"gui/$uid/com.apple.ReportGPURestart\" 2>/dev/null || true\n"
        "done\n"
        "/usr/bin/killall 'Problem Reporter' 'Diagnostics Reporter' ReportPanic 2>/dev/null || true\n"
        "exit 0\n"
        "VIMEOF\n"
        "  chmod 755 \"$HELPER\" 2>/dev/null || true\n"
        "  cat > \"$PLIST\" <<'VIMEOF'\n"
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>Label</key><string>com.mac.virtualintelmac.suppress-problem-dialogs</string>\n"
        "<key>ProgramArguments</key><array><string>/bin/sh</string><string>/Library/Application Support/Virtual Intel Mac/suppress-problem-dialogs.sh</string></array>\n"
        "<key>RunAtLoad</key><true/>\n"
        "<key>WatchPaths</key><array><string>/var/db/PanicReporter</string><string>/var/db/DiagnosticsReporter</string></array>\n"
        "</dict></plist>\n"
        "VIMEOF\n"
        "  chmod 644 \"$PLIST\" 2>/dev/null || true\n"
        "  /bin/launchctl bootstrap system \"$PLIST\" 2>/dev/null || /bin/launchctl load -w \"$PLIST\" 2>/dev/null || true\n"
        "fi\n"
        "/bin/sh \"$HELPER\" 2>/dev/null || true\n";
    [self.guestAgent runExecutable:@"/bin/sh" arguments:@[@"-c",script] timeout:20 completion:^(NSDictionary *res,NSError *err){
        VIMSession *done=weakSelf;if(!done)return;
        done.problemDialogsSuppressInFlight=NO;
        if(!err&&[res[@"exitcode"] isEqual:@0]){
            done.problemDialogsSuppressedBoot=boot;
        }
    }];
}
- (void)noteVideoProvisionFailureForBoot:(NSString *)boot {
    if(![self.videoFailureBoot isEqual:boot]){self.videoFailureBoot=boot;self.videoFailures=0;}
    if(++self.videoFailures<3)return;
    self.videoConfiguredBoot=boot;
    [self.log writeData:[@"\n[Virtual Intel Mac] Guest acceleration update failed 3 times; retrying after the next guest restart.\n" dataUsingEncoding:NSUTF8StringEncoding]];
}
- (void)provisionVideoBridgeForBoot:(NSString *)boot {
    if(!self.task.running||!boot.length||[self.videoConfiguredBoot isEqual:boot])return;
    if(self.preparing||self.guestPending||self.bootPolicyPending||self.clipboardPending||self.dropPending||self.diagnosticPending)return;
    NSString *guest=self.machine.guest?:@"";
    if(self.machine.preMetalGuest&&![self.machine.configuration[@"InstallState"] isEqual:@"installed"])return;

    NSString *resRoot=NSBundle.mainBundle.resourcePath;
    NSString *vidRoot=[resRoot stringByAppendingPathComponent:@"Runtime/PassthroughVideo"];
    NSString *clRoot=[resRoot stringByAppendingPathComponent:@"Runtime/PassthroughOpenCL"];
    NSString *mojaveRoot=[resRoot stringByAppendingPathComponent:@"Runtime/PassthroughMojave"];
    NSString *tlsRoot=[resRoot stringByAppendingPathComponent:@"Runtime/TLSFix"];
    NSFileManager *fm=NSFileManager.defaultManager;

    BOOL isPreMetal=self.machine.preMetalGuest;
    BOOL isTiger=[guest isEqual:@"tiger"];
    BOOL isLeopard=[guest isEqual:@"leopard"];
    BOOL isClassicPreSnow=isTiger||isLeopard;
    BOOL isSnow=[guest isEqual:@"snowleopard"];
    BOOL isLion=[guest isEqual:@"lion"];
    BOOL isMojave=[guest isEqual:@"mojave"];
    BOOL isCatalina=[guest isEqual:@"catalina"];
    BOOL supportsTLSFix=VIMGuestSupportsTLSFix(guest);
    BOOL wantsTLSFix=VIMTLSFixEnabled(self.machine.editableConfiguration);
    BOOL wantsTLSFixCurl=wantsTLSFix&&[@[@"tiger",@"leopard",@"snowleopard",@"lion",@"mountainlion",@"highsierra"] containsObject:guest];
    BOOL wantsCodesign=[@[@"elcapitan",@"sierra",@"highsierra",@"mojave"] containsObject:guest];
    BOOL wantsOpenCL=!isClassicPreSnow&&(isPreMetal||isMojave);
    BOOL wantsVDA=!isClassicPreSnow&&isPreMetal;
    BOOL wantsVTPlugin=!isClassicPreSnow&&!isSnow&&!isLion;
    BOOL wantsVTShim=!isClassicPreSnow&&((isPreMetal&&!isSnow&&!isLion)||isMojave);
    BOOL wantsRelay=!isPreMetal;
    BOOL wantsMetalVideoCompat=!isPreMetal&&!isMojave&&!isCatalina;
    BOOL wantsCatalinaMetalCompat=isCatalina;
    BOOL wantsMojaveMetalCompat=isMojave;

    NSMutableDictionary<NSString *,NSURL *> *files=[NSMutableDictionary new];
    if(wantsRelay){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"guest-video-relay"]];
        if([fm isReadableFileAtPath:u.path])files[@"guest-video-relay"]=u;
    }
    if([@[@"sonoma",@"sequoia",@"tahoe"] containsObject:guest]){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"vim-gpu-overlay.sh"]];
        if([fm isReadableFileAtPath:u.path])files[@"vim-gpu-overlay.sh"]=u;
    }
    if(wantsMetalVideoCompat){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"PVGBigSurMetalCompat.dylib"]];
        if([fm isReadableFileAtPath:u.path])files[@"PVGBigSurMetalCompat"]=u;
        NSURL *gl=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"PVGOpenGLMetal-bigsur.dylib"]];
        if([fm isReadableFileAtPath:gl.path])files[@"BigSurGLHelper"]=gl;
    }
    if(wantsCatalinaMetalCompat){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"CatalinaMetalSerializer"]];
        if([fm isReadableFileAtPath:u.path])files[@"CatalinaMetalSerializer"]=u;
        NSURL *gl=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"PVGOpenGLMetal-catalina.dylib"]];
        NSURL *rt=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"libopencl_rt_osx_air2.2.a"]];
        if([fm isReadableFileAtPath:gl.path])files[@"CatalinaGLHelper"]=gl;
        if([fm isReadableFileAtPath:rt.path])files[@"CatalinaOpenCLRuntime"]=rt;
    }
    if(wantsMojaveMetalCompat){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"MojaveMetalSerializer"]];
        if([fm isReadableFileAtPath:u.path])files[@"MojaveMetalSerializer"]=u;
    }
    if(wantsVTPlugin){
        NSURL *b=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo"]];
        NSURL *p=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"VIMHardwareVideo.bundle/Contents/Info.plist"]];
        if([fm isReadableFileAtPath:b.path]&&[fm isReadableFileAtPath:p.path]){
            files[@"VIMHardwareVideo"]=b;
            files[@"Info.plist"]=p;
        }
    }
    if(wantsVTShim){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"VideoToolbox"]];
        if([fm isReadableFileAtPath:u.path])files[@"VideoToolbox"]=u;
    }
    if(wantsVDA){
        NSURL *u=[NSURL fileURLWithPath:[vidRoot stringByAppendingPathComponent:@"VideoDecodeAcceleration"]];
        if([fm isReadableFileAtPath:u.path])files[@"VideoDecodeAcceleration"]=u;
    }
    if(wantsOpenCL){
        NSString *clName=isSnow?@"OpenCL-10.6":@"OpenCL";
        NSURL *u=[NSURL fileURLWithPath:[clRoot stringByAppendingPathComponent:clName]];
        if([fm isReadableFileAtPath:u.path])files[@"OpenCL"]=u;
    }
    if(isMojave){
        NSURL *ge=[NSURL fileURLWithPath:[mojaveRoot stringByAppendingPathComponent:@"GLEngine"]];
        NSURL *be=[NSURL fileURLWithPath:[mojaveRoot stringByAppendingPathComponent:@"libVIMPassthroughOpenGL.dylib"]];
        NSURL *kx=[NSURL fileURLWithPath:[mojaveRoot stringByAppendingPathComponent:@"PassthroughOpenGLTransport"]];
        if([fm isReadableFileAtPath:ge.path])files[@"MojaveGLEngine"]=ge;
        if([fm isReadableFileAtPath:be.path])files[@"MojaveGLBackend"]=be;
        if([fm isReadableFileAtPath:kx.path])files[@"MojaveGLKext"]=kx;
    }
    if(isMojave||isCatalina){
        // The rebuilt IOSurface ABI driver (quiet "resource already has a map").
        // Install media carries it for new VMs; this updates existing ones.
        NSString *abi=[resRoot stringByAppendingPathComponent:[@"Runtime/IOSurfaceABI" stringByAppendingPathComponent:guest]];
        NSDictionary *leaves=@{@"IOSurfaceABIBinary":@"MacOS/PVGIOSurfaceABI",@"IOSurfaceABIInfo":@"Info.plist",
                               @"IOSurfaceABISignature":@"_CodeSignature/CodeResources"};
        BOOL complete=YES;
        for(NSString *leaf in leaves.allValues)complete=complete&&[fm isReadableFileAtPath:[abi stringByAppendingPathComponent:leaf]];
        if(complete)for(NSString *key in leaves)files[key]=[NSURL fileURLWithPath:[abi stringByAppendingPathComponent:leaves[key]]];
    }
    if(wantsTLSFix){
        NSString *secBase=isTiger?@"Security-10.4":(isLeopard?@"Security-10.5":@"Security");
        NSURL *sec=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:[secBase stringByAppendingString:@".gz"]]];
        NSURL *ca=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:@"cacert.pem.gz"]];
        if(![fm isReadableFileAtPath:sec.path])sec=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:secBase]];
        if(![fm isReadableFileAtPath:ca.path])ca=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:@"cacert.pem"]];
        if([fm isReadableFileAtPath:sec.path]&&[fm isReadableFileAtPath:ca.path]){
            files[[sec.path hasSuffix:@".gz"]?@"TLSFixSecurity.gz":@"TLSFixSecurity"]=sec;
            files[[ca.path hasSuffix:@".gz"]?@"TLSFixCerts.gz":@"TLSFixCerts"]=ca;
        }
    }
    if(wantsTLSFixCurl){
        NSString *curlBase=isClassicPreSnow?@"curl-libressl-10.4":@"curl-libressl";
        NSString *wrapName=isClassicPreSnow?@"curl-wrapper-10.4":@"curl-wrapper";
        NSURL *cb=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:[curlBase stringByAppendingString:@".gz"]]];
        NSURL *cw=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:wrapName]];
        if(![fm isReadableFileAtPath:cb.path])cb=[NSURL fileURLWithPath:[tlsRoot stringByAppendingPathComponent:curlBase]];
        if([fm isReadableFileAtPath:cb.path]&&[fm isReadableFileAtPath:cw.path]){
            files[[cb.path hasSuffix:@".gz"]?@"TLSFixCurl.gz":@"TLSFixCurl"]=cb;
            files[@"TLSFixCurlWrapper"]=cw;
        }
    }
    if(wantsCodesign&&(files[@"OpenCL"]||files[@"VideoToolbox"]||files[@"TLSFixSecurity"]||files[@"TLSFixSecurity.gz"])){
        NSURL *alloc=[NSURL fileURLWithPath:[resRoot stringByAppendingPathComponent:@"Runtime/GuestTools/codesign_allocate"]];
        if([fm isReadableFileAtPath:alloc.path])files[@"codesign_allocate"]=alloc;
    }
    if(!files.count)return;

    NSString *expectedStamp=VIMGuestAccelerationDigest(files,guest);
    if(self.videoProvisionInFlight)return;
    self.videoProvisionInFlight=YES;
    __weak VIMSession *weakSelf=self;

    // Build install script on host and stage it alongside binaries so guest-exec
    // only sends a tiny ~100-byte command line (never overflowing 16550A serial
    // TTY buffers on OS X 10.6–10.10) and strips LC_CODE_SIGNATURE directly in
    // Perl without invoking xcrun/codesign_allocate GUI prompts.
    NSMutableString *installScript=[NSMutableString stringWithString:
        @"set -e\n"
        "umask 022\n"
        "dir=\"$1\"\n"
        "mkdir -p '/Library/Application Support/Virtual Intel Mac/GuestTools'\n"
        "chmod 755 '/Library/Application Support/Virtual Intel Mac' '/Library/Application Support/Virtual Intel Mac/GuestTools' 2>/dev/null || true\n"
        "DYLD_CHANGED=0\n"
        "KEXT_CHANGED=0\n"
        "install_atomic() {\n"
        "  src=\"$1\"; dst=\"$2\"; mode=\"$3\"\n"
        "  if [ -f \"$dst\" ] && /usr/bin/cmp -s \"$src\" \"$dst\" 2>/dev/null; then\n"
        "    chmod \"$mode\" \"$dst\" 2>/dev/null || true\n"
        "    return 0\n"
        "  fi\n"
        "  cp \"$src\" \"${dst}.vim-new\"\n"
        "  chmod \"$mode\" \"${dst}.vim-new\"\n"
        "  mv -f \"${dst}.vim-new\" \"$dst\"\n"
        "  case \"$dst\" in\n"
        "    /System/Library/Frameworks/*) DYLD_CHANGED=1 ;;\n"
        "    /Library/Extensions/*) KEXT_CHANGED=1 ;;\n"
        "  esac\n"
        "}\n"
        // Sonoma and later may cover /Library/GPUBundles for this boot (see
        // vim-gpu-overlay.sh); uncover it only when a file actually changes.
        "install_gpubundle() {\n"
        "  if /sbin/mount | /usr/bin/grep -q ' on /Library/GPUBundles ('; then\n"
        "    /usr/bin/cmp -s \"$1\" \"/System/Library/Extensions/$2\" 2>/dev/null && return 0\n"
        "    /sbin/umount /Library/GPUBundles 2>/dev/null || return 0\n"
        "  fi\n"
        "  [ -d \"$(/usr/bin/dirname \"/Library/GPUBundles/$2\")\" ] || return 0\n"
        "  install_atomic \"$1\" \"/Library/GPUBundles/$2\" 755\n"
        "}\n"
        "patch_dylib_id() {\n"
        "  rc=0\n"
        "  keep_cs=0\n"
        "  if [ -f \"$dir/codesign_allocate\" ] && [ -x /usr/bin/codesign ]; then keep_cs=1; fi\n"
        "  /usr/bin/perl -e '\n"
        "    use strict;\n"
        "    my ($path, $old, $new, $keep_cs) = @ARGV;\n"
        "    exit 1 if length($old) != length($new);\n"
        "    open my $fh, \"+<\", $path or exit 1;\n"
        "    binmode $fh;\n"
        "    local $/;\n"
        "    my $buf = <$fh>;\n"
        "    my $changed = 0;\n"
        "    my @offs;\n"
        "    my $magic = unpack(\"N\", substr($buf, 0, 4));\n"
        "    if ($magic == 0xcafebabe) {\n"
        "      my $nfat = unpack(\"N\", substr($buf, 4, 4));\n"
        "      for my $i (0 .. $nfat - 1) {\n"
        "        push @offs, unpack(\"N\", substr($buf, 8 + $i * 20 + 8, 4));\n"
        "      }\n"
        "    } else {\n"
        "      push @offs, 0;\n"
        "    }\n"
        "    for my $base (@offs) {\n"
        "      my $m = unpack(\"V\", substr($buf, $base, 4));\n"
        "      my $hdr = ($m == 0xfeedfacf) ? 32 : ($m == 0xfeedface ? 28 : 0);\n"
        "      next unless $hdr;\n"
        "      my ($ncmds, $sizeofcmds) = unpack(\"VV\", substr($buf, $base + 16, 8));\n"
        "      my $pos = $base + $hdr;\n"
        "      my $slice_changed = 0;\n"
        "      my $cs_pos = -1;\n"
        "      my $cs_size = 0;\n"
        "      for (my $c = 0; $c < $ncmds; $c++) {\n"
        "        my ($cmd, $cmdsize) = unpack(\"VV\", substr($buf, $pos, 8));\n"
        "        last if $cmdsize < 8;\n"
        "        if ($cmd == 0x0d) {\n"
        "          my $stroff = unpack(\"V\", substr($buf, $pos + 8, 4));\n"
        "          my $spos = $pos + $stroff;\n"
        "          my $slen = length($old);\n"
        "          if ($spos + $slen <= $pos + $cmdsize && substr($buf, $spos, $slen) eq $old) {\n"
        "            substr($buf, $spos, $slen) = $new;\n"
        "            $changed = 1;\n"
        "            $slice_changed = 1;\n"
        "          }\n"
        "        } elsif ($cmd == 0x1d) {\n"
        "          $cs_pos = $pos;\n"
        "          $cs_size = $cmdsize;\n"
        "        }\n"
        "        $pos += $cmdsize;\n"
        "      }\n"
        "      if (!$keep_cs && $slice_changed && $cs_pos >= 0 && $ncmds > 0 && $sizeofcmds >= $cs_size) {\n"
        "        my $cmds_end = $base + $hdr + $sizeofcmds;\n"
        "        my $after = $cs_pos + $cs_size;\n"
        "        if ($after < $cmds_end) {\n"
        "          substr($buf, $cs_pos, $cmds_end - $after) = substr($buf, $after, $cmds_end - $after);\n"
        "        }\n"
        "        substr($buf, $cmds_end - $cs_size, $cs_size) = \"\\0\" x $cs_size;\n"
        "        substr($buf, $base + 16, 8) = pack(\"VV\", $ncmds - 1, $sizeofcmds - $cs_size);\n"
        "      }\n"
        "    }\n"
        "    if ($changed) {\n"
        "      seek $fh, 0, 0;\n"
        "      print $fh $buf;\n"
        "      truncate $fh, length($buf);\n"
        "    }\n"
        "    close $fh;\n"
        "    exit($changed ? 0 : 2);\n"
        "  ' \"$1\" \"$2\" \"$3\" \"$keep_cs\" || rc=$?\n"
        "  [ \"$rc\" -eq 0 ] || [ \"$rc\" -eq 2 ]\n"
        "}\n"
        "repair_linkedit() {\n"
        "  /usr/bin/perl -e '\n"
        "    use strict;\n"
        "    my ($path) = @ARGV;\n"
        "    open my $fh, \"+<\", $path or exit 1;\n"
        "    binmode $fh; local $/; my $buf = <$fh>;\n"
        "    my $magic = unpack(\"N\", substr($buf, 0, 4));\n"
        "    my @slices;\n"
        "    if ($magic == 0xcafebabe) {\n"
        "      my $nfat = unpack(\"N\", substr($buf, 4, 4));\n"
        "      for my $i (0 .. $nfat - 1) {\n"
        "        my ($cpu, $sub, $off, $sz, $al) = unpack(\"NNNNN\", substr($buf, 8 + $i * 20, 20));\n"
        "        push @slices, [$i, $off, $sz, $al];\n"
        "      }\n"
        "    } else { push @slices, [-1, 0, length($buf), 12]; }\n"
        "    my @repaired;\n"
        "    for my $sl (@slices) {\n"
        "      my ($idx, $base, $slsz, $al) = @$sl;\n"
        "      my $sbuf = substr($buf, $base, $slsz);\n"
        "      my $m = unpack(\"V\", substr($sbuf, 0, 4));\n"
        "      my $is64 = ($m == 0xfeedfacf);\n"
        "      my $hdr = $is64 ? 32 : ($m == 0xfeedface ? 28 : 0);\n"
        "      if ($hdr) {\n"
        "        my ($ncmds, $sizeofcmds) = unpack(\"VV\", substr($sbuf, 16, 8));\n"
        "        my $pos = $hdr;\n"
        "        my ($le_pos, $le_off, $le_fsz, $max_end) = (-1, 0, 0, 0);\n"
        "        for (my $c = 0; $c < $ncmds; $c++) {\n"
        "          my ($cmd, $cmdsize) = unpack(\"VV\", substr($sbuf, $pos, 8));\n"
        "          last if $cmdsize < 8;\n"
        "          if (($is64 && $cmd == 0x19) || (!$is64 && $cmd == 0x01)) {\n"
        "            my $name = substr($sbuf, $pos + 8, 16); $name =~ s/\\0.*//s;\n"
        "            if ($name eq \"__LINKEDIT\") {\n"
        "              $le_pos = $pos;\n"
        "              if ($is64) { ($le_off, $le_fsz) = unpack(\"Q<Q<\", substr($sbuf, $pos + 40, 16)); }\n"
        "              else { ($le_off, $le_fsz) = unpack(\"VV\", substr($sbuf, $pos + 32, 8)); }\n"
        "            }\n"
        "          } elsif ($cmd == 0x02) {\n"
        "            my ($symoff, $nsyms, $stroff, $strsize) = unpack(\"VVVV\", substr($sbuf, $pos + 8, 16));\n"
        "            my $e1 = $symoff + $nsyms * ($is64 ? 16 : 12); my $e2 = $stroff + $strsize;\n"
        "            $max_end = $e1 if $e1 > $max_end; $max_end = $e2 if $e2 > $max_end;\n"
        "          } elsif ($cmd == 0x0b) {\n"
        "            my @f = unpack(\"V18\", substr($sbuf, $pos + 8, 72));\n"
        "            for my $pair ([$f[6],$f[7]*8],[$f[8],$f[9]*52],[$f[10],$f[11]*4],[$f[12],$f[13]*8],[$f[14],$f[15]*4],[$f[16],$f[17]*8]) {\n"
        "              my $e = $pair->[0] + $pair->[1]; $max_end = $e if $pair->[1] > 0 && $e > $max_end;\n"
        "            }\n"
        "          } elsif ($cmd == 0x22 || $cmd == 0x80000022) {\n"
        "            my @f = unpack(\"V10\", substr($sbuf, $pos + 8, 40));\n"
        "            for (my $k = 0; $k < 10; $k += 2) {\n"
        "              my $e = $f[$k] + $f[$k+1]; $max_end = $e if $f[$k+1] > 0 && $e > $max_end;\n"
        "            }\n"
        "          } elsif ($cmd == 0x1d || $cmd == 0x1e || $cmd == 0x26 || $cmd == 0x29 || $cmd == 0x2b || $cmd == 0x2e) {\n"
        "            my ($doff, $dsz) = unpack(\"VV\", substr($sbuf, $pos + 8, 8));\n"
        "            my $e = $doff + $dsz; $max_end = $e if $dsz > 0 && $e > $max_end;\n"
        "          }\n"
        "          $pos += $cmdsize;\n"
        "        }\n"
        "        if ($le_pos >= 0 && $max_end >= $le_off && $max_end < $le_off + $le_fsz) {\n"
        "          my $new_fsz = $max_end - $le_off;\n"
        "          my $new_vmsz = ($new_fsz + 4095) & ~4095; $new_vmsz = 4096 if $new_vmsz == 0;\n"
        "          if ($is64) {\n"
        "            substr($sbuf, $le_pos + 32, 8) = pack(\"Q<\", $new_vmsz);\n"
        "            substr($sbuf, $le_pos + 48, 8) = pack(\"Q<\", $new_fsz);\n"
        "          } else {\n"
        "            substr($sbuf, $le_pos + 28, 4) = pack(\"V\", $new_vmsz);\n"
        "            substr($sbuf, $le_pos + 36, 4) = pack(\"V\", $new_fsz);\n"
        "          }\n"
        "          $sbuf = substr($sbuf, 0, $max_end);\n"
        "        }\n"
        "      }\n"
        "      push @repaired, [$idx, $sbuf, $al];\n"
        "    }\n"
        "    my $out;\n"
        "    if ($magic == 0xcafebabe) {\n"
        "      my $nfat = scalar(@repaired);\n"
        "      $out = substr($buf, 0, 8 + $nfat * 20);\n"
        "      for my $r (@repaired) {\n"
        "        my ($idx, $sbuf, $al) = @$r;\n"
        "        my $align = 1 << ($al > 20 ? 12 : $al);\n"
        "        my $pad = ($align - (length($out) % $align)) % $align;\n"
        "        $out .= \"\\0\" x $pad if $pad;\n"
        "        my $new_off = length($out);\n"
        "        my $new_sz = length($sbuf);\n"
        "        $out .= $sbuf;\n"
        "        substr($out, 8 + $idx * 20 + 8, 8) = pack(\"NN\", $new_off, $new_sz);\n"
        "      }\n"
        "    } else { $out = $repaired[0][1]; }\n"
        "    seek $fh, 0, 0; print $fh $out; truncate $fh, length($out); close $fh;\n"
        "  ' \"$1\"\n"
        "}\n"
        "ensure_adhoc_signed() {\n"
        "  target=\"$1\"\n"
        "  if [ ! -f \"$dir/codesign_allocate\" ] || [ ! -x /usr/bin/codesign ]; then return 0; fi\n"
        "  chmod 700 \"$dir/codesign_allocate\"\n"
        "  if ! /usr/bin/codesign -v \"$target\" >/dev/null 2>&1; then\n"
        "    # Sign outside the .framework directory so codesign treats it as a standalone Mach-O.\n"
        "    cp -p \"$target\" \"$dir/vim-sign.tmp\"\n"
        "    if ! CODESIGN_ALLOCATE=\"$dir/codesign_allocate\" /usr/bin/codesign --force --sign - \"$dir/vim-sign.tmp\" 2>/dev/null; then\n"
        "      repair_linkedit \"$dir/vim-sign.tmp\"\n"
        "      CODESIGN_ALLOCATE=\"$dir/codesign_allocate\" /usr/bin/codesign --force --sign - \"$dir/vim-sign.tmp\"\n"
        "    fi\n"
        "    cp -p \"$dir/vim-sign.tmp\" \"${target}.vim-sign\"\n"
        "    rm -f \"$dir/vim-sign.tmp\"\n"
        "    chmod 755 \"${target}.vim-sign\"\n"
        "    mv -f \"${target}.vim-sign\" \"$target\"\n"
        "    DYLD_CHANGED=1\n"
        "  fi\n"
        "}\n"
        "merge_ppc_slices() {\n"
        "  /usr/bin/perl -e '\n"
        "    use strict;\n"
        "    my ($shim_path, $orig_path, $out_path) = @ARGV;\n"
        "    open my $sf, \"<\", $shim_path or exit 1; binmode $sf; local $/; my $sbuf = <$sf>; close $sf;\n"
        "    open my $of, \"<\", $orig_path or exit 1; binmode $of; local $/; my $obuf = <$of>; close $of;\n"
        "    my @ppc;\n"
        "    if (length($obuf) >= 8 && unpack(\"N\", substr($obuf, 0, 4)) == 0xcafebabe) {\n"
        "      my $nfat = unpack(\"N\", substr($obuf, 4, 4));\n"
        "      for my $i (0 .. $nfat - 1) {\n"
        "        last if 8 + ($i + 1) * 20 > length($obuf);\n"
        "        my ($cpu, $sub, $off, $sz, $al) = unpack(\"NNNNN\", substr($obuf, 8 + $i * 20, 20));\n"
        "        if (($cpu == 0x12 || $cpu == 0x01000012) && $sz > 0 && $off + $sz <= length($obuf)) {\n"
        "          push @ppc, [$cpu, $sub, $al, substr($obuf, $off, $sz)];\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "    my $out = $sbuf;\n"
        "    if (@ppc) {\n"
        "      my (@slices, %seen);\n"
        "      if (length($sbuf) >= 8 && unpack(\"N\", substr($sbuf, 0, 4)) == 0xcafebabe) {\n"
        "        my $nfat = unpack(\"N\", substr($sbuf, 4, 4));\n"
        "        for my $i (0 .. $nfat - 1) {\n"
        "          last if 8 + ($i + 1) * 20 > length($sbuf);\n"
        "          my ($cpu, $sub, $off, $sz, $al) = unpack(\"NNNNN\", substr($sbuf, 8 + $i * 20, 20));\n"
        "          next unless $sz > 0 && $off + $sz <= length($sbuf);\n"
        "          push @slices, [$cpu, $sub, $al, substr($sbuf, $off, $sz)];\n"
        "          $seen{$cpu} = 1;\n"
        "        }\n"
        "      } elsif (length($sbuf) >= 12) {\n"
        "        my $m = unpack(\"V\", substr($sbuf, 0, 4));\n"
        "        if ($m == 0xfeedface || $m == 0xfeedfacf) {\n"
        "          my ($cpu, $sub) = unpack(\"VV\", substr($sbuf, 4, 8));\n"
        "          push @slices, [$cpu, $sub, 12, $sbuf];\n"
        "          $seen{$cpu} = 1;\n"
        "        }\n"
        "      }\n"
        "      if (@slices) {\n"
        "        for my $p (@ppc) {\n"
        "          next if $seen{$p->[0]};\n"
        "          push @slices, $p;\n"
        "          $seen{$p->[0]} = 1;\n"
        "        }\n"
        "        my $n = scalar(@slices);\n"
        "        $out = pack(\"NN\", 0xcafebabe, $n) . (\"\\0\" x ($n * 20));\n"
        "        for my $i (0 .. $n - 1) {\n"
        "          my ($cpu, $sub, $al, $data) = @{$slices[$i]};\n"
        "          $al = 12 if $al < 12;\n"
        "          $al = 14 if $al > 14;\n"
        "          my $page = 1 << $al;\n"
        "          my $pad = ($page - (length($out) % $page)) % $page;\n"
        "          $out .= \"\\0\" x $pad if $pad;\n"
        "          my $off = length($out);\n"
        "          my $sz = length($data);\n"
        "          $out .= $data;\n"
        "          substr($out, 8 + $i * 20, 20) = pack(\"NNNNN\", $cpu, $sub, $off, $sz, $al);\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "    open my $wf, \">\", $out_path or exit 1; binmode $wf; print $wf $out; close $wf;\n"
        "  ' \"$1\" \"$2\" \"$3\"\n"
        "}\n"];
    if(files[@"VIMHardwareVideo"]&&files[@"Info.plist"]){
        [installScript appendString:
            @"mkdir -p '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS'\n"
            "chmod 755 /Library/Video /Library/Video/Plug-Ins '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle' '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents' '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS' 2>/dev/null || true\n"
            "install_atomic \"$dir/Info.plist\" '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/Info.plist' 644\n"
            "install_atomic \"$dir/VIMHardwareVideo\" '/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo' 755\n"
            "install_gpubundle \"$dir/VIMHardwareVideo\" AppleParavirtGPUMetal.bundle/Contents/MacOS/VIMHardwareVideo.dylib\n"
            "if [ -d '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A' ]; then\n"
            "  [ -w '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A' ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  install_atomic \"$dir/VIMHardwareVideo\" '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/VIMHardwareVideo.dylib' 755 2>/dev/null || true\n"
            "fi\n"];
    }
    if(files[@"CatalinaMetalSerializer"]){
        [installScript appendString:
            @"if [ -f '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/MetalSerializerOriginal' ]; then\n"
            "  [ -w '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A' ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  install_atomic \"$dir/CatalinaMetalSerializer\" '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/MetalSerializer' 755\n"
            "fi\n"];
    }
    if(files[@"MojaveMetalSerializer"]){
        [installScript appendString:
            @"if [ -f '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/MetalSerializerOriginal' ]; then\n"
            "  [ -w '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A' ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  install_atomic \"$dir/MojaveMetalSerializer\" '/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/MetalSerializer' 755\n"
            "fi\n"];
    }
    if(files[@"PVGBigSurMetalCompat"]){
        [installScript appendString:
            @"install_gpubundle \"$dir/PVGBigSurMetalCompat\" AppleParavirtGPUMetal.bundle/Contents/MacOS/PVGBigSurMetalCompat.dylib\n"];
    }
    // The OpenGL/OpenCL renderer's helper: only where guest preparation already
    // installed the renderer bundle, so an update never adds a renderer.
    if(files[@"BigSurGLHelper"]){
        [installScript appendString:
            @"install_gpubundle \"$dir/BigSurGLHelper\" AppleMetalOpenGLRenderer.bundle/Contents/MacOS/PVGOpenGLMetal.dylib\n"];
    }
    if(files[@"CatalinaGLHelper"]){
        [installScript appendString:
            @"R=/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS\n"
            "if [ -f \"$R/PVGOpenGLMetal.dylib\" ]; then\n"
            "  [ -w \"$R\" ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  install_atomic \"$dir/CatalinaGLHelper\" \"$R/PVGOpenGLMetal.dylib\" 755\n"
            "  RT=/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/lib/clang/902.14/lib/darwin\n"
            "  if [ -n \"$(ls \"$dir/CatalinaOpenCLRuntime\" 2>/dev/null)\" ] && [ -d \"$RT\" ]; then\n"
            "    install_atomic \"$dir/CatalinaOpenCLRuntime\" \"$RT/libopencl_rt_osx_air2.2.a\" 644\n"
            "  fi\n"
            "fi\n"];
    }
    if(files[@"OpenCL"]){
        [installScript appendString:
            @"if [ -d /System/Library/Frameworks/OpenCL.framework/Versions/A ]; then\n"
            "  if [ -f /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL ] && ! /usr/bin/grep -a -q 'VIM_PASSTHROUGH_OPENCL_' /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL 2>/dev/null; then\n"
            "    cp -p /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS.vim-new\n"
            "    patch_dylib_id /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS.vim-new /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS.vim-new\n"
            "    chmod 755 /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS.vim-new\n"
            "    mv -f /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS.vim-new /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS\n"
            "    DYLD_CHANGED=1\n"
            "  fi\n"
            "  if [ -f /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS ]; then\n"
            "    patch_dylib_id /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS\n"
            "    merge_ppc_slices \"$dir/OpenCL\" /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS \"$dir/OpenCL.merged\"\n"
            "    install_atomic \"$dir/OpenCL.merged\" /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL 755\n"
            "  fi\n"
            "fi\n"];
    }
    if(files[@"VideoDecodeAcceleration"]){
        [installScript appendString:
            @"if [ -d /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A ]; then\n"
            "  if [ -f /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration ] && ! /usr/bin/grep -a -q 'VIM_PASSTHROUGH_VIDEO_' /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration 2>/dev/null; then\n"
            "    cp -p /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleratioS\n"
            "  fi\n"
            "  if [ -f /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleratioS ]; then\n"
            "    merge_ppc_slices \"$dir/VideoDecodeAcceleration\" /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleratioS \"$dir/VDA.merged\"\n"
            "    install_atomic \"$dir/VDA.merged\" /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration 755\n"
            "  else\n"
            "    install_atomic \"$dir/VideoDecodeAcceleration\" /System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration 755\n"
            "  fi\n"
            "fi\n"];
    }
    if(files[@"VideoToolbox"]){
        [installScript appendString:
            @"if [ -d /System/Library/Frameworks/VideoToolbox.framework/Versions/A ]; then\n"
            "  [ -w /System/Library/Frameworks/VideoToolbox.framework/Versions/A ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  if [ -f /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox ] && ! /usr/bin/grep -a -q 'VIM_PASSTHROUGH_VIDEO_' /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox 2>/dev/null; then\n"
            "    cp -p /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS.vim-new\n"
            "    patch_dylib_id /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS.vim-new /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS.vim-new\n"
            "    chmod 755 /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS.vim-new\n"
            "    mv -f /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS.vim-new /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS\n"
            "    DYLD_CHANGED=1\n"
            "  fi\n"
            "  if [ -f /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS ]; then\n"
            "    patch_dylib_id /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS\n"
            "    install_atomic \"$dir/VideoToolbox\" /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox 755\n"
            "  fi\n"
            "fi\n"];
    }
    if((files[@"TLSFixSecurity"]||files[@"TLSFixSecurity.gz"])&&(files[@"TLSFixCerts"]||files[@"TLSFixCerts.gz"])){
        [installScript appendString:
            @"if [ -f \"$dir/TLSFixCerts.gz\" ]; then /usr/bin/gunzip -c \"$dir/TLSFixCerts.gz\" > \"$dir/TLSFixCerts\"; fi\n"
            "if [ -f \"$dir/TLSFixSecurity.gz\" ]; then /usr/bin/gunzip -c \"$dir/TLSFixSecurity.gz\" > \"$dir/TLSFixSecurity\"; fi\n"
            "if [ -d /System/Library/Frameworks/Security.framework/Versions/A ]; then\n"
            "  [ -w /System/Library/Frameworks/Security.framework/Versions/A ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  mkdir -p /System/Library/Frameworks/Security.framework/Versions/A/Resources\n"
            "  chmod 755 /System/Library/Frameworks/Security.framework/Versions/A/Resources 2>/dev/null || true\n"
            "  install_atomic \"$dir/TLSFixCerts\" /System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixCA.pem 644\n"
            "  if [ -f /System/Library/Frameworks/Security.framework/Versions/A/Security ] && ! /usr/bin/grep -a -q 'VIM_TLSFIX_SECURITY_SHIM_' /System/Library/Frameworks/Security.framework/Versions/A/Security 2>/dev/null; then\n"
            "    cp -p /System/Library/Frameworks/Security.framework/Versions/A/Security /System/Library/Frameworks/Security.framework/Versions/A/SecuritS.vim-new\n"
            "    patch_dylib_id /System/Library/Frameworks/Security.framework/Versions/A/SecuritS.vim-new /System/Library/Frameworks/Security.framework/Versions/A/Security /System/Library/Frameworks/Security.framework/Versions/A/SecuritS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/Security.framework/Versions/A/SecuritS.vim-new\n"
            "    chmod 755 /System/Library/Frameworks/Security.framework/Versions/A/SecuritS.vim-new\n"
            "    mv -f /System/Library/Frameworks/Security.framework/Versions/A/SecuritS.vim-new /System/Library/Frameworks/Security.framework/Versions/A/SecuritS\n"
            "    DYLD_CHANGED=1\n"
            "  fi\n"
            "  if [ -f /System/Library/Frameworks/Security.framework/Versions/A/SecuritS ]; then\n"
            "    patch_dylib_id /System/Library/Frameworks/Security.framework/Versions/A/SecuritS /System/Library/Frameworks/Security.framework/Versions/A/Security /System/Library/Frameworks/Security.framework/Versions/A/SecuritS\n"
            "    ensure_adhoc_signed /System/Library/Frameworks/Security.framework/Versions/A/SecuritS\n"
            "    merge_ppc_slices \"$dir/TLSFixSecurity\" /System/Library/Frameworks/Security.framework/Versions/A/SecuritS \"$dir/TLSFixSecurity.merged\"\n"
            "    install_atomic \"$dir/TLSFixSecurity.merged\" /System/Library/Frameworks/Security.framework/Versions/A/Security 755\n"
            "  fi\n"
            "  touch /System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled\n"
            "  chmod 644 /System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled\n"
            "fi\n"];
    } else if(supportsTLSFix) {
        [installScript appendString:
            @"rm -f /System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixEnabled '/Library/Application Support/Virtual Intel Mac/TLSFix/enabled'\n"
            "if [ -f /System/Library/Frameworks/Security.framework/Versions/A/Security ] && [ -f /System/Library/Frameworks/Security.framework/Versions/A/SecuritS ] && /usr/bin/grep -a -q 'VIM_TLSFIX_SECURITY_SHIM_' /System/Library/Frameworks/Security.framework/Versions/A/Security 2>/dev/null; then\n"
            "  merge_ppc_slices /System/Library/Frameworks/Security.framework/Versions/A/Security /System/Library/Frameworks/Security.framework/Versions/A/SecuritS \"$dir/TLSFixSecurity.merged\"\n"
            "  install_atomic \"$dir/TLSFixSecurity.merged\" /System/Library/Frameworks/Security.framework/Versions/A/Security 755\n"
            "fi\n"];
    }
    if((files[@"TLSFixCurl"]||files[@"TLSFixCurl.gz"])&&files[@"TLSFixCurlWrapper"]){
        [installScript appendString:
            @"if [ -f \"$dir/TLSFixCurl.gz\" ]; then /usr/bin/gunzip -c \"$dir/TLSFixCurl.gz\" > \"$dir/TLSFixCurl\"; fi\n"
            "if [ -d /usr/bin ]; then\n"
            "  [ -w /usr/bin ] || /sbin/mount -uw / 2>/dev/null || true\n"
            "  if [ -f /usr/bin/curl ] && ! /usr/bin/grep -a -q 'VIM_TLSFIX_CURL_WRAPPER_' /usr/bin/curl 2>/dev/null; then\n"
            "    cp -p /usr/bin/curl /usr/bin/curl.vim-stock\n"
            "  fi\n"
            "  if [ -f /usr/bin/curl.vim-stock ]; then\n"
            "    install_atomic \"$dir/TLSFixCurl\" /usr/bin/curl.vim-libressl 755\n"
            "    install_atomic \"$dir/TLSFixCurlWrapper\" /usr/bin/curl 755\n"
            "  fi\n"
            "fi\n"];
    }
    BOOL hasEditableDyldCache=[@[@"leopard",@"snowleopard",@"lion",@"mountainlion",@"mavericks",@"yosemite",@"elcapitan",@"sierra",@"highsierra",@"mojave"] containsObject:guest];
    NSString *dyldCacheList=isLeopard?@"/var/db/dyld/dyld_shared_cache_i386":@"/var/db/dyld/dyld_shared_cache_x86_64h /var/db/dyld/dyld_shared_cache_x86_64";
    if(hasEditableDyldCache&&(files[@"OpenCL"]||files[@"VideoDecodeAcceleration"]||files[@"VideoToolbox"]||files[@"TLSFixSecurity"]||files[@"TLSFixSecurity.gz"])){
        [installScript appendFormat:
            @"dyld_cache_healthy() {\n"
            "  for c in %@; do\n"
            "    if [ -f \"${c}.map\" ]; then\n"
            "      /usr/bin/grep -q '/AppKit.framework/' \"${c}.map\" 2>/dev/null && return 0\n"
            "    elif [ -f \"$c\" ]; then\n"
            "      /usr/bin/head -c 1048576 \"$c\" 2>/dev/null | /usr/bin/grep -a -q '/AppKit.framework/' 2>/dev/null && return 0\n"
            "    fi\n"
            "  done\n"
            "  return 1\n"
            "}\n"
            // Graphics installation and repair replace cached system images
            // (SkyLight, CoreDisplay, IOAccelerator) without setting
            // DYLD_CHANGED, and dyld then loads every one of them from disk.
            // %@ is the same check the boot-time fast path runs.
            "dyld_cache_stale() { %@; }\n"
            "if [ -x /usr/bin/update_dyld_shared_cache ]; then\n"
            "  if [ \"$DYLD_CHANGED\" = \"1\" ] || [ -f '/Library/Application Support/Virtual Intel Mac/DyldCachePending' ] || ! dyld_cache_healthy || dyld_cache_stale; then\n"
            "    touch '/Library/Application Support/Virtual Intel Mac/DyldCachePending' 2>/dev/null || true\n"
            // The guest agent ends the script's process group when the script
            // exits, which killed a plain background rebuild every time, so the
            // marker was never cleared and every boot re-provisioned and started
            // another rebuild. Detach it into its own session. Clear the marker
            // whenever the rebuild finishes, not only on success: some guests
            // fail deterministically (a Mojave guest whose SkyLight had been
            // replaced by a copy extracted from the shared cache: without split
            // segment information it cannot be cached, and AppKit and over a
            // thousand images that depend on it are rejected with it).
            // A rebuild killed by shutdown keeps the marker and retries.
            "    VIM_SUPPORT='/Library/Application Support/Virtual Intel Mac'\n"
            "    rm -f \"$VIM_SUPPORT/DyldCacheResult\"\n"
            "    VIM_JOB=\"/usr/bin/update_dyld_shared_cache -force >/dev/null 2>&1; echo \\$? > '$VIM_SUPPORT/DyldCacheResult'; rm -f '$VIM_SUPPORT/DyldCachePending'\"\n"
            "    if [ -x /usr/bin/python ]; then\n"
            "      /usr/bin/python -c 'import os,sys\nif os.fork(): sys.exit(0)\nos.setsid()\nos.execv(\"/bin/sh\",[\"sh\",\"-c\",sys.argv[1]])' \"$VIM_JOB\" </dev/null >/dev/null 2>&1\n"
            "    else\n"
            "      (/bin/sh -c \"$VIM_JOB\" </dev/null >/dev/null 2>&1 &)\n"
            "    fi\n"
            "  fi\n"
            "fi\n",dyldCacheList,VIMDyldCacheStaleCheck(dyldCacheList)];
    }
    if(files[@"MojaveGLEngine"]&&files[@"MojaveGLBackend"]){
        [installScript appendString:
            @"if [ -f /System/Library/Frameworks/OpenGL.framework/Versions/A/Resources/GLEngine.bundle/GLEnginePassthrough ]; then\n"
            "  install_atomic \"$dir/MojaveGLEngine\" /System/Library/Frameworks/OpenGL.framework/Versions/A/Resources/GLEngine.bundle/GLEnginePassthrough 755\n"
            "  install_atomic \"$dir/MojaveGLBackend\" /System/Library/Frameworks/OpenGL.framework/Versions/A/Resources/GLEngine.bundle/libVIMPassthroughOpenGL.dylib 755\n"
            "fi\n"];
    }
    if(files[@"MojaveGLKext"]){
        [installScript appendString:
            @"if [ -f /Library/Extensions/PassthroughOpenGLTransport.kext/Contents/MacOS/PassthroughOpenGLTransport ]; then\n"
            "  install_atomic \"$dir/MojaveGLKext\" /Library/Extensions/PassthroughOpenGLTransport.kext/Contents/MacOS/PassthroughOpenGLTransport 755\n"
            "  chown -R root:wheel /Library/Extensions/PassthroughOpenGLTransport.kext 2>/dev/null || true\n"
            "fi\n"];
    }
    if(files[@"IOSurfaceABIBinary"]){
        // Only replace a driver the guest already has; it loads at next boot.
        [installScript appendString:
            @"K=/Library/Extensions/PVGIOSurfaceABI.kext/Contents\n"
            "if [ -f \"$K/MacOS/PVGIOSurfaceABI\" ]; then\n"
            "  mkdir -p \"$K/_CodeSignature\"\n"
            "  install_atomic \"$dir/IOSurfaceABIBinary\" \"$K/MacOS/PVGIOSurfaceABI\" 755\n"
            "  install_atomic \"$dir/IOSurfaceABIInfo\" \"$K/Info.plist\" 644\n"
            "  install_atomic \"$dir/IOSurfaceABISignature\" \"$K/_CodeSignature/CodeResources\" 644\n"
            "  chown -R root:wheel /Library/Extensions/PVGIOSurfaceABI.kext 2>/dev/null || true\n"
            "fi\n"];
    }
    if(files[@"MojaveGLKext"]||files[@"IOSurfaceABIBinary"]){
        // A running kextcache can hold the volume lock that shutdown waits on.
        // Refresh once after all driver writes, and skip byte-identical updates.
        [installScript appendString:
            @"if [ \"$KEXT_CHANGED\" = 1 ]; then\n"
            "  touch /Library/Extensions\n"
            "  (/usr/sbin/kextcache -i / >/dev/null 2>&1 &)\n"
            "fi\n"];
    }
    if(files[@"guest-video-relay"]){
        [installScript appendString:
            @"mkdir -p /Library/LaunchDaemons\n"
            "install_atomic \"$dir/guest-video-relay\" '/Library/Application Support/Virtual Intel Mac/GuestTools/guest-video-relay' 755\n"
            "cat > /Library/LaunchDaemons/com.mac.virtualintelmac.video-relay.plist <<'EOF'\n"
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>Label</key><string>com.mac.virtualintelmac.video-relay</string>\n"
            "<key>ProgramArguments</key><array><string>/Library/Application Support/Virtual Intel Mac/GuestTools/guest-video-relay</string></array>\n"
            "<key>RunAtLoad</key><true/>\n"
            "<key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n"
            "</dict></plist>\n"
            "EOF\n"
            "chmod 644 /Library/LaunchDaemons/com.mac.virtualintelmac.video-relay.plist\n"
            "launchctl bootout system/com.mac.virtualintelmac.video-relay 2>/dev/null || launchctl unload /Library/LaunchDaemons/com.mac.virtualintelmac.video-relay.plist 2>/dev/null || true\n"
            "launchctl bootstrap system /Library/LaunchDaemons/com.mac.virtualintelmac.video-relay.plist 2>/dev/null || launchctl load -w /Library/LaunchDaemons/com.mac.virtualintelmac.video-relay.plist 2>/dev/null || true\n"
            "killall -9 VTDecoderXPCService VTEncoderXPCService WallpaperVideoExtension 2>/dev/null || true\n"];
    }
    if(!isPreMetal){
        [installScript appendString:
            @"mkdir -p /Library/LaunchDaemons\n"
            "cat > /Library/LaunchDaemons/com.mac.virtualintelmac.frame-timers.plist <<'EOF'\n"
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>Label</key><string>com.mac.virtualintelmac.frame-timers</string>\n"
            "<key>ProgramArguments</key><array><string>/usr/sbin/sysctl</string>"
            "<string>kern.timer_coalesce_kt_scale=30</string><string>kern.timer_coalesce_fp_scale=30</string>"
            "<string>kern.timer_coalesce_ts_scale=30</string><string>kern.timer_coalesce_tier0_scale=30</string></array>\n"
            "<key>RunAtLoad</key><true/>\n"
            "</dict></plist>\n"
            "EOF\n"
            "chmod 644 /Library/LaunchDaemons/com.mac.virtualintelmac.frame-timers.plist\n"
            "launchctl bootout system/com.mac.virtualintelmac.frame-timers 2>/dev/null || true\n"
            "launchctl bootstrap system /Library/LaunchDaemons/com.mac.virtualintelmac.frame-timers.plist 2>/dev/null || true\n"];
    }
    if(files[@"vim-gpu-overlay.sh"]){
        [installScript appendString:
            @"mkdir -p /Library/LaunchDaemons\n"
            "install_atomic \"$dir/vim-gpu-overlay.sh\" '/Library/Application Support/Virtual Intel Mac/GuestTools/vim-gpu-overlay.sh' 755\n"
            "cat > /Library/LaunchDaemons/com.mac.virtualintelmac.gpu-overlay.plist <<'EOF'\n"
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>Label</key><string>com.mac.virtualintelmac.gpu-overlay</string>\n"
            "<key>ProgramArguments</key><array><string>/bin/sh</string><string>/Library/Application Support/Virtual Intel Mac/GuestTools/vim-gpu-overlay.sh</string></array>\n"
            "<key>RunAtLoad</key><true/>\n"
            "</dict></plist>\n"
            "EOF\n"
            "chmod 644 /Library/LaunchDaemons/com.mac.virtualintelmac.gpu-overlay.plist\n"
            // Run now too: the first boot after install gets the fix without a restart.
            "launchctl bootout system/com.mac.virtualintelmac.gpu-overlay 2>/dev/null || true\n"
            "launchctl bootstrap system /Library/LaunchDaemons/com.mac.virtualintelmac.gpu-overlay.plist 2>/dev/null || true\n"];
    }
    if(!isPreMetal&&(files[@"VIMHardwareVideo"]||files[@"CatalinaMetalSerializer"]||files[@"MojaveMetalSerializer"]||files[@"PVGBigSurMetalCompat"]||files[@"MojaveGLEngine"]||files[@"MojaveGLBackend"]||files[@"MojaveGLKext"]||files[@"IOSurfaceABIBinary"]||files[@"BigSurGLHelper"]||files[@"CatalinaGLHelper"])){
        // Keep any existing guest-install VIMFileTransaction journal in sync when
        // auto-provisioning updates MetalSerializer.framework, OpenGL.framework,
        // PassthroughOpenGLTransport.kext, or AppleParavirtGPUMetal.bundle, so
        // per-boot reconciliation never fails with "Transaction file changed".
        [installScript appendString:
            @"PY=$(command -v /usr/bin/python 2>/dev/null || command -v /usr/bin/python3 2>/dev/null || true)\n"
            "if [ -n \"$PY\" ]; then\n"
            "  \"$PY\" - <<'VIM_TX_PY' 2>/dev/null || true\n"
            "import glob, hashlib, os, plistlib, stat, subprocess, tempfile\n"
            "TARGETS = set(['System/Library/PrivateFrameworks/MetalSerializer.framework', 'System/Library/Frameworks/OpenGL.framework', 'Library/Extensions/PassthroughOpenGLTransport.kext', 'Library/Extensions/PVGIOSurfaceABI.kext', 'System/Library/Extensions/AppleParavirtGPUMetal.bundle', 'Library/GPUBundles/AppleParavirtGPUMetal.bundle', 'System/Library/Extensions/AppleMetalOpenGLRenderer.bundle', 'Library/GPUBundles/AppleMetalOpenGLRenderer.bundle', 'System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/lib/clang/902.14/lib/darwin/libopencl_rt_osx_air2.2.a'])\n"
            "def fp(p):\n"
            "    st = os.lstat(p)\n"
            "    m = st.st_mode\n"
            "    if stat.S_ISREG(m):\n"
            "        h = hashlib.sha256()\n"
            "        with open(p, 'rb') as f:\n"
            "            while True:\n"
            "                b = f.read(65536)\n"
            "                if not b: break\n"
            "                h.update(b)\n"
            "        return {'Type': 'file', 'SHA256': h.hexdigest(), 'Mode': m & 511}\n"
            "    if stat.S_ISLNK(m):\n"
            "        return {'Type': 'link', 'Target': os.readlink(p)}\n"
            "    ch = {}\n"
            "    for n in os.listdir(p):\n"
            "        ch[n] = fp(os.path.join(p, n))\n"
            "    return {'Type': 'directory', 'Mode': m & 511, 'Children': ch}\n"
            "for jp in glob.glob('/private/var/db/VirtualIntelMac.*/InstallTransaction.plist'):\n"
            "    tmp = jp + '.vim-xml'\n"
            "    try:\n"
            "        subprocess.check_call(['/usr/bin/plutil', '-convert', 'xml1', '-o', tmp, jp])\n"
            "        if hasattr(plistlib, 'load'):\n"
            "            with open(tmp, 'rb') as f: rec = plistlib.load(f)\n"
            "        else:\n"
            "            rec = plistlib.readPlist(tmp)\n"
            "        changed = False\n"
            "        for e in rec.get('Entries', []):\n"
            "            if e.get('RelativePath') in TARGETS and os.path.exists(e.get('Target', '')):\n"
            "                nf = fp(e['Target'])\n"
            "                if e.get('Replacement') != nf:\n"
            "                    e['Replacement'] = nf\n"
            "                    changed = True\n"
            "        if changed:\n"
            "            if hasattr(plistlib, 'dump'):\n"
            "                with open(tmp, 'wb') as f: plistlib.dump(rec, f)\n"
            "            else:\n"
            "                plistlib.writePlist(rec, tmp)\n"
            "            nb = jp + '.vim-new'\n"
            "            subprocess.check_call(['/usr/bin/plutil', '-convert', 'binary1', '-o', nb, tmp])\n"
            "            os.chmod(nb, 384)\n"
            "            os.rename(nb, jp)\n"
            "    except Exception:\n"
            "        pass\n"
            "    finally:\n"
            "        if os.path.exists(tmp):\n"
            "            try: os.unlink(tmp)\n"
            "            except Exception: pass\n"
            "VIM_TX_PY\n"
            "fi\n"];
    }
    [installScript appendFormat:@"printf '%%s:%%s\\n' \"$(/usr/bin/sw_vers -buildVersion 2>/dev/null || echo unknown)\" '%@' > '/Library/Application Support/Virtual Intel Mac/AccelerationStamp.txt'\n",expectedStamp];
    NSURL *scriptURL=[NSURL fileURLWithPath:[self.runtimeDirectory stringByAppendingPathComponent:@"vim-accel-install.sh"]];
    if(![[installScript dataUsingEncoding:NSUTF8StringEncoding] writeToURL:scriptURL options:NSDataWritingAtomic error:nil]){
        self.videoProvisionInFlight=NO;
        return;
    }
    files[@"vim-accel-install.sh"]=scriptURL;

    // Fast path (~50ms): skip staging and daemon restarts when both guest OS
    // build version (sw_vers -buildVersion) and bundled acceleration digest match.
    // Any in-guest Software Update changes sw_vers -buildVersion and automatically
    // re-heals OpenCL / VideoToolbox / VDA / Mojave OpenGL on the next boot.
    NSString *checkCmd=[NSString stringWithFormat:
        @"B=$(/usr/bin/sw_vers -buildVersion 2>/dev/null || echo unknown); "
         "S=$(/bin/cat '/Library/Application Support/Virtual Intel Mac/AccelerationStamp.txt' 2>/dev/null || true); "
         "if [ \"$S\" = \"${B}:%@\" ]; then %@; else echo \"NEED:${B}\"; fi",
         expectedStamp,
         hasEditableDyldCache?
            [NSString stringWithFormat:
                @"if [ -f '/Library/Application Support/Virtual Intel Mac/DyldCachePending' ]; then echo NEED:DYLD_PENDING; "
                 "elif %@; then echo NEED:DYLD_STALE; "
                 "elif (for c in %@; do "
                 "if [ -f \"${c}.map\" ]; then /usr/bin/grep -q '/AppKit.framework/' \"${c}.map\" 2>/dev/null && exit 0; "
                 "elif [ -f \"$c\" ]; then /usr/bin/head -c 1048576 \"$c\" 2>/dev/null | /usr/bin/grep -a -q '/AppKit.framework/' 2>/dev/null && exit 0; fi; "
                 "done; exit 1); then echo MATCH; "
                 // A finished rebuild that could not include AppKit is not
                 // retried at every boot; an OS update changes the stamp.
                 "elif [ -f '/Library/Application Support/Virtual Intel Mac/DyldCacheResult' ]; then echo MATCH; "
                 "else echo NEED:DYLD_INCOMPLETE; fi", VIMDyldCacheStaleCheck(dyldCacheList), dyldCacheList]:
            @"echo MATCH"];
    [self.guestAgent connectWithCompletion:^(NSError *connErr){
        VIMSession *connSession=weakSelf;
        if(!connSession||!connSession.task.running||connErr){
            if(connSession)connSession.videoProvisionInFlight=NO;
            return;
        }
        [connSession.guestAgent runExecutable:@"/bin/sh" arguments:@[@"-c",checkCmd] timeout:30 completion:^(NSDictionary *check,NSError *checkErr){
        VIMSession *session=weakSelf;
        if(!session||!session.task.running){session.videoProvisionInFlight=NO;return;}
        if(checkErr){
            session.videoProvisionInFlight=NO;
            [session.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Guest acceleration check error (%@): %@\n",guest,checkErr.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
            return;
        }
        if([check[@"exitcode"] isEqual:@0]){
            NSData *out=check[@"stdout"];
            NSString *current=out?[[[NSString alloc] initWithData:out encoding:NSUTF8StringEncoding] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]:@"";
            if([current isEqualToString:@"MATCH"]){session.videoConfiguredBoot=boot;session.videoProvisionInFlight=NO;return;}
        }
        [session.guestAgent stageFiles:files progress:nil completion:^(NSDictionary *receipt,NSError *error){
            VIMSession *s=weakSelf;
            if(error||!s||!s.task.running||![receipt[@"Directory"] isKindOfClass:NSString.class]){
                if(s){
                    s.videoProvisionInFlight=NO;
                    [s.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Guest acceleration staging failed (%@): %@\n",guest,error.localizedDescription?:@"no directory"] dataUsingEncoding:NSUTF8StringEncoding]];
                    if(s.task.running)[s noteVideoProvisionFailureForBoot:boot];
                }
                return;
            }
            NSString *dir=receipt[@"Directory"];
            [s.guestAgent runExecutable:@"/bin/sh" arguments:@[[dir stringByAppendingPathComponent:@"vim-accel-install.sh"],dir] timeout:120 completion:^(NSDictionary *res,NSError *err){
                VIMSession *done=weakSelf;if(!done)return;
                done.videoProvisionInFlight=NO;
                if(err||![res[@"exitcode"] isEqual:@0]){
                    NSString *stderrStr=res[@"stderr"]?[[NSString alloc] initWithData:res[@"stderr"] encoding:NSUTF8StringEncoding]:@"";
                    [done.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Guest acceleration auto-update skipped (exit=%@, err=%@, stderr=%@)\n",res[@"exitcode"]?:@(-1),err.localizedDescription?:@"",stderrStr] dataUsingEncoding:NSUTF8StringEncoding]];
                    [done noteVideoProvisionFailureForBoot:boot];
                }else{
                    done.videoConfiguredBoot=boot;
                    [done.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Updated guest acceleration support (%@)\n",guest] dataUsingEncoding:NSUTF8StringEncoding]];
                }
            }];
        }];
    }];
    }];
}
+ (void)setNetworkConnected:(BOOL)connected machine:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session.task.running){completion(nil);return;}
    [session.control execute:@"set_link" arguments:@{@"name":@"ethernet",@"up":@(connected)} completion:^(id result,NSError *error){
        if(!error){session.networkLinkConnected=connected;if(!connected)session.guestIPAddresses=nil;
            [NSNotificationCenter.defaultCenter postNotificationName:@"VIMNetworkChanged" object:machine];
            if(connected)[session refreshGuestStatus];
        }completion(error);
    }];
}
+ (NSDictionary *)networkDetailsForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];BOOL running=session.task.running;
    NSDictionary *config=running?session.machine.configuration:machine.editableConfiguration;
    NSString *mode=VIMNetworkMode(config),*host=nil;
    if([mode isEqual:@"shared"])host=@"10.0.2.2";
    else if(running)host=[mode isEqual:@"bridged"]?VIMNetworkHostAddress(session.networkClient.details[@"BridgeInterface"]):session.networkClient.details[@"HostAddress"];
    BOOL connected=running&&session.networkLinkConnected;
    return @{@"Mode":mode,@"Running":@(running),@"Connected":@(connected),@"HostAddress":host?:@"",@"GuestAddresses":connected?(session.guestIPAddresses?:@[]):@[]};
}
+ (void)changeNetworkMode:(NSString *)mode connected:(BOOL)connected machine:(VIMMachine *)machine window:(NSWindow *)window completion:(void (^)(NSError *))completion {
    VIMSession *session=sessions[SessionKey(machine)];BOOL different=session.task.running&&![VIMNetworkMode(session.machine.configuration) isEqual:mode];
    NSError *error=nil;
    if(![machine saveSettings:@{@"NetworkMode":mode,@"NetworkConnected":@(connected)} error:&error]){completion(error);return;}
    if(different&&connected) {
        NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.restart-to-change-networks", @"Restart to change networks");alert.informativeText=VIMLocalized(@"session.your-network-selection-is-saved-and-will-take-effect-the", @"Your network selection is saved and will take effect the next time this virtual Mac starts. Its current connection stays active until then.");
        [alert addButtonWithTitle:VIMLocalized(@"common.ok", @"OK")];VIMPresentAlert(alert,window,nil);completion(nil);
    } else [self setNetworkConnected:connected machine:machine completion:completion];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
}
- (void)toggleDeviceToolbar:(id)sender {
    NSString *key=[@"VIMExpandedToolbar-" stringByAppendingString:SessionKey(self.machine)];[NSUserDefaults.standardUserDefaults setBool:![self deviceToolbarExpanded] forKey:key];[self installWindowControls:self.task.running];
}
- (void)downloadApps:(id)sender {
    NSString *version=@"";
    for(NSDictionary *entry in [VIMInstallerCatalog currentCatalogWithError:nil].supportedInstallers)
        if([entry[@"Guest"] isEqual:self.machine.guest]){version=entry[@"Version"];break;}
    NSURLComponents *URL=[NSURLComponents componentsWithString:@"https://nfzerox.github.io/virtual-mac/intel/app/index.html"];
    URL.queryItems=@[[NSURLQueryItem queryItemWithName:@"os" value:version],
        [NSURLQueryItem queryItemWithName:@"vm" value:[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"]?:@""]];
    [NSWorkspace.sharedWorkspace openURL:URL.URL];
}
- (void)showCPUSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"CPU & Memory" window:self.window];}
- (void)showDiskSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"Hard Disk" window:self.window];}
+ (void)chooseOpticalMediaForMachine:(VIMMachine *)machine window:(NSWindow *)window {
    [self chooseImageForMachine:machine slot:NSNotFound window:window];
}
+ (void)chooseImageForMachine:(VIMMachine *)machine slot:(NSUInteger)slot window:(NSWindow *)window {
    NSArray *connected=[self connectedImagesForMachine:machine];
    if(connected.count>=VIMImageSlotCount){VIMPresentError(VIMSessionError(VIMLocalized(@"session.four-images-are-already-connected-disconnect-an-image-before-adding", @"Four images are already connected. Disconnect an image before adding another.")),window);return;}
    if(slot!=NSNotFound&&[self imageRecordForMachine:machine slot:slot]) {
        NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.disconnect-the-current-image-first", @"Disconnect the current image first");
        alert.informativeText=VIMLocalized(@"session.eject-the-image-in-the-virtual-mac-then-choose-disconnect", @"Eject the image in the virtual Mac, then choose Disconnect before connecting a different image.");
        [alert addButtonWithTitle:VIMLocalized(@"common.ok", @"OK")];VIMPresentAlert(alert,window,nil);return;
    }
    NSOpenPanel *panel=[NSOpenPanel openPanel];// QEMU reads these as raw 2048-byte CD/DVD sectors (ISO, CDR, Toast) or
    // through its read-only UDIF driver (DMG). The container is still
    // identified from its contents, not this extension, before connecting.
    panel.allowedContentTypes=@[[UTType typeWithFilenameExtension:@"iso"],[UTType typeWithFilenameExtension:@"cdr"],
        [UTType typeWithFilenameExtension:@"toast"],[UTType typeWithFilenameExtension:@"dmg"]];
    panel.allowsMultipleSelection=slot==NSNotFound;panel.prompt=@"Connect";
    panel.message=VIMLocalized(@"vimsession.choose-an-iso-cdr-toast-or-unencrypted-dmg-image", @"Choose an ISO, CDR, Toast, or unencrypted DMG image.");
    [panel beginSheetModalForWindow:window completionHandler:^(NSModalResponse response){
        if(response!=NSModalResponseOK)return;
        NSArray<NSURL *> *URLs=panel.URLs;
        if(URLs.count>VIMImageSlotCount-[self connectedImagesForMachine:machine].count) {
            VIMPresentError(VIMSessionError(VIMLocalized(@"session.there-aren-t-enough-empty-image-drives-for-this-selection", @"There aren’t enough empty image drives for this selection. Choose fewer images or disconnect an existing image first.")),window);return;
        }
        __block void (^next)(NSUInteger);
        next=^(NSUInteger index){
            if(index>=URLs.count){next=nil;return;}
            NSUInteger target=slot;
            if(target==NSNotFound)for(target=0;target<VIMImageSlotCount;target++)if(![self imageRecordForMachine:machine slot:target])break;
            [self insertImage:URLs[index].path slot:target machine:machine completion:^(NSError *error){
                if(error){next=nil;VIMPresentError(error,window);return;}next(index+1);
            }];
        };next(0);
    }];
}
+ (NSDictionary *)imageRecordForMachine:(VIMMachine *)machine slot:(NSUInteger)slot {
    if(slot>=VIMImageSlotCount)return nil;
    VIMSession *session=sessions[SessionKey(machine)];
    if(session.task.running) {
        NSDictionary *active=slot?session.additionalMedia[@(slot)]:
            (session.insertedMediaPath.length?@{@"Path":session.insertedMediaPath,@"Format":session.insertedMediaFormat?:@"raw"}:nil);
        if(active)return active;
        NSString *saved=VIMImageSlotPath(machine.editableConfiguration,slot);
        // Even if saving a disconnect failed, keep its saved selection visible
        // and removable. It is not a mounted guest medium and needs no eject.
        return saved.length?@{@"Path":saved,@"Connected":@NO}:nil;
    }
    NSString *path=VIMImageSlotPath(machine.editableConfiguration,slot);
    return path.length?@{@"Path":path}:nil;
}
+ (NSArray<NSDictionary *> *)connectedImagesForMachine:(VIMMachine *)machine {
    NSMutableArray *images=[NSMutableArray new];
    for(NSUInteger slot=0;slot<VIMImageSlotCount;slot++) {
        NSDictionary *record=[self imageRecordForMachine:machine slot:slot];
        if(record){NSMutableDictionary *entry=[record mutableCopy];entry[@"Slot"]=@(slot);[images addObject:entry];}
    }
    return images;
}
+ (NSString *)connectedOpticalMediaForMachine:(VIMMachine *)machine {
    return [self imageRecordForMachine:machine slot:0][@"Path"]?:@"";
}
+ (void)ejectOpticalMediaForMachine:(VIMMachine *)machine window:(NSWindow *)window {
    [self ejectImageForMachine:machine slot:0 window:window];
}
+ (void)ejectImageForMachine:(VIMMachine *)machine slot:(NSUInteger)slot window:(NSWindow *)window {
    [self insertImage:@"" slot:slot machine:machine completion:^(NSError *error){
        if(!error)return;
        VIMSession *session=sessions[SessionKey(machine)];
        if(!session.task.running||session.mediaChangePending){VIMPresentError(error,window);return;}
        NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.the-image-couldn-t-be-disconnected", @"The image couldn’t be disconnected");
        alert.informativeText=VIMLocalized(@"session.close-apps-using-the-image-and-eject-it-in-the", @"Close apps using the image and eject it in the virtual Mac’s Finder, then try again. If it still can’t be ejected, shut down the virtual Mac before disconnecting it. Forcing a mounted image to disconnect can leave macOS waiting for a disk that is no longer available.");
        [alert addButtonWithTitle:VIMLocalized(@"common.ok", @"OK")];
        VIMPresentAlert(alert,window,nil);
    }];
}
+ (void)setOpticalMedia:(NSString *)path machine:(VIMMachine *)machine window:(NSWindow *)window {
    [self insertOpticalMedia:path machine:machine completion:^(NSError *error){if(error)VIMPresentError(error,window);}];
}
+ (void)insertOpticalMedia:(NSString *)path machine:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    [self insertImage:path slot:0 machine:machine completion:completion];
}
+ (void)insertImage:(NSString *)path slot:(NSUInteger)slot machine:(VIMMachine *)machine completion:(void (^)(NSError *))completion {
    if(slot>=VIMImageSlotCount){completion(VIMSessionError(VIMLocalized(@"session.choose-an-available-image-drive", @"Choose an available image drive.")));return;}
    NSError *validation=nil;
    NSString *format=path.length?VIMOpticalImageFormat(path,&validation):nil;
    if(path.length&&!format){completion(validation);return;}
    VIMSession *session=sessions[SessionKey(machine)];
    void (^save)(NSError *)=^(NSError *failure){NSError *error=failure;if(!error)[machine saveSettings:VIMImageSlotSettings(machine.editableConfiguration,slot,path) error:&error];if(!error)[NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];completion(error);};
    void (^apply)(NSError *)=^(NSError *error){
        if(error){completion(error);return;}
        NSString *current=[self imageRecordForMachine:machine slot:slot][@"Path"];
        if(path.length&&current.length) {
            completion([current isEqual:path]?nil:VIMSessionError(VIMLocalized(@"session.disconnect-the-current-image-before-choosing-another", @"Disconnect the current image before choosing another.")));return;
        }
        if(!session.task.running){save(nil);return;}
        [session changeRemovableMedia:path format:format slot:slot completion:save];
    };
    if(!path.length){apply(nil);return;}
    NSString *root=VIMDevelopmentSourceRoot();
    NSString *tool=root.length?[NSDictionary dictionaryWithContentsOfFile:[root stringByAppendingPathComponent:@"Build/RuntimeLocation.plist"]][@"Directory"]:
        [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Runtime/bin"];
    if(!tool.length){completion(VIMSessionError(VIMLocalized(@"session.open-the-complete-virtual-intel-mac-app-to-connect-disk", @"Open the complete Virtual Intel Mac app to connect disk images.")));return;}
    VIMCheckOpticalImage(path,format,[tool stringByAppendingPathComponent:@"qemu-img"],apply);
}
- (void)ensureImageDevice:(NSUInteger)slot completion:(void (^)(NSError *))completion {
    if(!slot||[self.imageDevices containsObject:@(slot)]){completion(nil);return;}
    NSString *transport=[NSString stringWithFormat:@"image-usb-%lu",(unsigned long)slot];
    NSString *backend=[NSString stringWithFormat:@"image-backend-%lu",(unsigned long)slot];
    // QMP blockdev-add creates a media node, not an empty BlockBackend.
    // QEMU's fixed native drive_add command creates that removable backend;
    // no shell, user-supplied monitor text or filename is passed through HMP.
    NSString *add=[NSString stringWithFormat:@"drive_add 0 id=%@,if=none,media=disk,readonly=on",backend];
    [self.control execute:@"human-monitor-command" arguments:@{@"command-line":add} completion:^(id result,NSError *error){
        if(!error&&(![result isKindOfClass:NSString.class]||![[result stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] isEqual:@"OK"]))
            error=VIMSessionError(VIMLocalized(@"session.the-virtual-image-drive-could-not-be-created", @"The virtual image drive could not be created."));
        if(error){completion(error);return;}
        __block BOOL transportCreated=NO;
        void (^finish)(NSError *)=^(NSError *failure){
            if(!failure){[self.imageDevices addObject:@(slot)];completion(nil);return;}
            void (^releaseBackend)(void)=^{
                [self.control execute:@"human-monitor-command" arguments:@{@"command-line":[@"drive_del " stringByAppendingString:backend]} completion:^(id result,NSError *ignored){completion(failure);}];
            };
            if(transportCreated)[self.control execute:@"device_del" arguments:@{@"id":transport} completion:^(id result,NSError *ignored){releaseBackend();}];
            else releaseBackend();
        };
        __block void (^claimPort)(NSUInteger);
        claimPort=^(NSUInteger port){
          [self.control execute:@"device_add" arguments:@{@"driver":@"usb-bot",@"id":transport,@"bus":VIMImageUSBBus(self.machine.guest),@"port":@(port).stringValue} completion:^(id result,NSError *failure){
            // Explicit root ports avoid QEMU silently adding its USB1 hub on
            // the last free port. Only retry actual occupied-port errors.
            if(failure&&port<VIMImageUSBPort(self.machine.guest,VIMImageSlotCount-1)&&[failure.localizedDescription containsString:@"not found (in use?)"]){claimPort(port+1);return;}
            claimPort=nil;
            if(failure){finish(failure);return;}
            transportCreated=YES;
            [self.control execute:@"device_add" arguments:@{@"driver":@"scsi-hd",@"id":VIMImageSlotDevice(slot,@"raw"),
                @"bus":[transport stringByAppendingString:@".0"],@"drive":backend,
                @"removable":@YES,@"logical_block_size":@512,@"physical_block_size":@512} completion:^(id result,NSError *failure){
                if(failure){finish(failure);return;}
                // Hot-plugged usb-bot stays detached until its child is ready.
                [self.control execute:@"qom-set" arguments:@{@"path":[@"/machine/peripheral/" stringByAppendingString:transport],@"property":@"attached",@"value":@YES}
                    completion:^(id result,NSError *failure){finish(failure);}];
            }];
          }];
        };claimPort(VIMImageUSBPort(self.machine.guest,1));
    }];
}
- (void)changeRemovableMedia:(NSString *)path format:(NSString *)format slot:(NSUInteger)slot completion:(void (^)(NSError *))completion {
    if(self.mediaChangePending){completion(VIMSessionError(VIMLocalized(@"session.wait-for-the-current-disc-change-to-finish-then-try", @"Wait for the current disc change to finish, then try again.")));return;}
    self.mediaChangePending=YES;
    // The public/UI record may describe an unavailable saved choice. Only
    // actual live media can require a QMP eject or own a device to unplug.
    NSDictionary *previous=slot?self.additionalMedia[@(slot)]:
        (self.insertedMediaPath.length?@{@"Path":self.insertedMediaPath,@"Format":self.insertedMediaFormat?:@"raw"}:nil);
    NSString *oldPath=previous[@"Path"]?:@"",*oldFormat=previous[@"Format"];
    void (^record)(NSString *,NSString *)=^(NSString *file,NSString *kind){
        if(!slot){self.insertedMediaPath=file;self.insertedMediaFormat=kind;}
        else if(file.length)self.additionalMedia[@(slot)]=@{@"Path":file,@"Format":kind};
        else [self.additionalMedia removeObjectForKey:@(slot)];
    };
    void (^finish)(NSError *)=^(NSError *error){
        self.mediaChangePending=NO;
        if(error&&[error.localizedDescription.localizedLowercaseString containsString:@"locked"])
            error=[NSError errorWithDomain:@"VirtualIntelMac.Media" code:1 userInfo:@{NSLocalizedDescriptionKey:VIMLocalized(@"session.this-disc-is-in-use", @"This disc is in use"),
                NSLocalizedRecoverySuggestionErrorKey:VIMLocalized(@"session.in-the-virtual-mac-eject-the-disc-in-finder-then", @"In the virtual Mac, eject the disc in Finder, then try again. Close any apps using it first. Your image hasn’t been changed."),NSUnderlyingErrorKey:error}];
        if(error&&path.length)error=VIMFriendlyDiscImageError(path,error);
        completion(error);
    };
    void (^insert)(NSString *,NSString *,void (^)(NSError *))=^(NSString *file,NSString *kind,void (^done)(NSError *)){
        [self.control execute:@"blockdev-change-medium" arguments:@{@"id":VIMImageSlotDevice(slot,kind),@"filename":file,@"format":kind,@"read-only-mode":@"read-only"} completion:^(id result,NSError *error){done(error);}];
    };
    void (^disconnect)(void)=^{
        if(!slot||![self.imageDevices containsObject:@(slot)]){record(@"",nil);finish(nil);return;}
        [self.control execute:@"device_del" arguments:@{@"id":[NSString stringWithFormat:@"image-usb-%lu",(unsigned long)slot]} completion:^(id result,NSError *error){
            if(!error){[self.imageDevices removeObject:@(slot)];record(@"",nil);}finish(error);
        }];
    };
    if(!path.length) {
        if(!oldPath.length){disconnect();return;}
        [self.control execute:@"eject" arguments:@{@"id":VIMImageSlotDevice(slot,oldFormat)} completion:^(id result,NSError *error){
            if(error){finish(error);return;}disconnect();
        }];return;
    }
    if(oldPath.length){finish([oldPath isEqual:path]?nil:VIMSessionError(VIMLocalized(@"session.disconnect-this-drive-s-current-image-before-choosing-another", @"Disconnect this drive’s current image before choosing another.")));return;}
    [self ensureImageDevice:slot completion:^(NSError *failure){
        if(failure){finish(failure);return;}
        insert(path,format,^(NSError *error){if(!error)record(path,format);finish(error);});
    }];
}
- (void)chooseOpticalMedia:(id)sender {[VIMSession chooseOpticalMediaForMachine:self.machine window:self.window];}
- (void)ejectOpticalMedia:(NSMenuItem *)sender {[VIMSession ejectImageForMachine:self.machine slot:[sender.representedObject unsignedIntegerValue] window:self.window];}
- (void)showSoundSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"Sound" window:self.window];}
- (void)showMicrophoneSettings:(id)sender {[VIMMachineSettings requestMicrophoneAccessFromWindow:self.window];}
- (void)showSharingSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Sharing" category:@"File Sharing" window:self.window];}
- (void)showSSHSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Options" category:@"Remote Login" window:self.window];}
- (void)showKeyboardSettings:(id)sender {[VIMMachineSettings showForMachine:self.machine section:@"Hardware" category:@"Mouse & Keyboard" window:self.window];}
- (void)takeScreenshot:(id)sender {
    NSSavePanel *panel=[NSSavePanel savePanel];panel.allowedContentTypes=@[UTTypePNG];panel.nameFieldStringValue=[self.machine.name stringByAppendingString:@".png"];
    [panel beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response){
        if(response!=NSModalResponseOK)return;
        [self.displayView capturePNG:^(NSData *png){NSError *error=nil;if(!png)error=VIMSessionError(VIMLocalized(@"session.there-isn-t-a-guest-picture-to-save-yet-wake", @"There isn’t a guest picture to save yet. Wake this Mac or wait for its desktop, then try again."));else [png writeToURL:panel.URL options:NSDataWritingAtomic error:&error];if(error)VIMPresentError(error,self.window);}];
    }];
}
- (IBAction)configureMachine:(id)sender {[VIMMachineSettings showForMachine:self.machine window:self.window completion:nil];}
- (IBAction)showSnapshots:(id)sender {if(VIMSnapshotsEnabled())[VIMSnapshotWindow showForMachine:self.machine];}
- (IBAction)showInstallationGuide:(id)sender {
    NSAlert *alert=[NSAlert new];
    VIMSetInstallerAlertIcon(alert,self.machine.guest);
    NSString *os=VIMOperatingSystemName(self.machine.guest);
    alert.messageText=[NSString stringWithFormat:VIMLocalized(@"ui.installing.named", @"Installing %@"),os];
    NSDictionary *setup=[NSDictionary dictionaryWithContentsOfURL:[self.machine.URL URLByAppendingPathComponent:@"State/AutomaticSetup.plist"]];
    BOOL automatic=[setup[@"Enabled"] boolValue];
    NSString *instructions=automatic?VIMLocalized(@"session.your-virtual-mac-will-install-the-operating-system-and-create", @"Your virtual Mac will install the operating system and create your account automatically. You don’t need to erase the disk or choose Reinstall."):
        [@[@"tiger",@"leopard",@"snowleopard"] containsObject:self.machine.guest]?VIMLocalized(@"session.follow-the-installer-s-onscreen-instructions-and-select-macintosh-hd", @"Follow the installer’s onscreen instructions and select Macintosh HD as the destination."):
        [NSString stringWithFormat:VIMLocalized(@"session.in-utilities-choose-reinstall-then-select-macintosh-hd-as-the", @"In %@ Utilities, choose Reinstall %@, then select Macintosh HD as the destination. Don’t select the Base System; it contains the installer."),os,os];
    alert.informativeText=[instructions stringByAppendingString:VIMLocalized(@"session.your-mac-may-restart-several-times-graphics-support-is-installed", @"\n\nYour Mac may restart several times. Graphics support is installed automatically after setup. Keep this Mac running while setup finishes. Installation may take up to 2 hours.")];
    [alert beginSheetModalForWindow:self.window completionHandler:nil];
}
- (IBAction)showSessionDetails:(id)sender {
    NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.session-details", @"Session Details");
    VIMSetAppAlertIcon(alert);
    alert.informativeText=[NSString stringWithFormat:@"%@\n\n%@",self.status.stringValue,self.guestStatus.stringValue];
    [alert addButtonWithTitle:VIMLocalized(@"ui.done", @"Done")];[alert addButtonWithTitle:VIMLocalized(@"session.show-diagnostic-files", @"Show Diagnostic Files")];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result){if(result==NSAlertSecondButtonReturn)[self showGuestDiagnostics:self];}];
}
- (IBAction)startAgain:(id)sender {
    NSError *error=nil;if(![VIMSession openMachine:self.machine error:&error])VIMPresentError(error,self.window);
}
- (BOOL)windowShouldClose:(NSWindow *)sender {
    [self.displayView releaseInputCapture];
    [self.secondaryDisplayView releaseInputCapture];
    if(self.networkStarting){[self cleanUp];return YES;}
    if(!self.task.running)return YES;
    NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.close-this-mac-s-window", @"Close this Mac’s window?");
    VIMSetAppAlertIcon(alert);
    alert.informativeText=VIMLocalized(@"session.keep-it-running-in-the-background-or-shut-down-macos", @"Keep it running in the background, or shut down macOS. Save your work inside this Mac before shutting down. You can return to it from the library.");
    [alert addButtonWithTitle:VIMLocalized(@"session.keep-running", @"Keep Running")];[alert addButtonWithTitle:VIMLocalized(@"menu.shut-down", @"Shut Down")];[alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result){
        if(result==NSAlertFirstButtonReturn)[self.window orderOut:nil];
        else if(result==NSAlertSecondButtonReturn){self.closeAfterShutdown=YES;[self shutdown:self];}
    }];return NO;
}
- (IBAction)showGuestDiagnostics:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[self.machine.URL URLByAppendingPathComponent:@"State"]];
}
- (IBAction)checkGraphicsSetup:(id)sender {
    if(!self.task.running||self.preparing||self.preparationRequested||self.relaunchForGraphics)return;
    self.reconciledBoot=nil;[self refreshGuestStatus];
}
- (IBAction)finishGraphicsSetup:(id)sender {
    if(!self.task.running||self.preparing||self.preparationRequested||self.relaunchForGraphics)return;
    NSURL *journal=[self.machine.URL URLByAppendingPathComponent:@"State/GuestInstallation.plist"];
    BOOL repair=[NSFileManager.defaultManager fileExistsAtPath:journal.path];
    NSAlert *alert=[NSAlert new];alert.messageText=repair?VIMLocalized(@"session.repair-graphics-support", @"Repair graphics support?"):VIMLocalized(@"session.finish-graphics-setup", @"Finish graphics setup?");
    VIMSetInstallerAlertIcon(alert,self.machine.guest);
    alert.informativeText=repair?VIMLocalized(@"session.save-your-work-first-we-ll-check-the-previous-installation", @"Save your work first. We’ll check the previous installation, retain its recovery records, and prepare fresh graphics support for this macOS build. Keep this Mac running until repair finishes, then restart it. An unfinished or uncertain installation will not be replaced."):VIMLocalized(@"session.save-your-work-in-this-mac-first-virtual-intel-mac", @"Save your work in this Mac first. Virtual Intel Mac will prepare and install its graphics support. This can take several minutes. Keep this Mac running until setup finishes, then shut it down and open it again.");
    [alert addButtonWithTitle:repair?VIMLocalized(@"ui.repair", @"Repair"):VIMLocalized(@"session.finish-setup", @"Finish Setup")];[alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response){
        if(response!=NSAlertFirstButtonReturn||!self.task.running)return;
        if(repair) {
            NSError *failure=nil;
            if(![VIMSession repairMachine:self.machine error:&failure])VIMPresentError(failure,self.window);
            return;
        }
        NSError *error=nil;
        if(![VIMSession installMachine:self.machine error:&error]) {
            self.guestStatus.stringValue=error.localizedDescription;
            VIMPresentError(error,self.window);
        }
    }];
}
- (void)shutdown:(id)sender {
    if(!self.task.running||self.shutdownRequested||self.preparing)return;
    self.relaunchForGraphics=NO;
    self.forceResetRequested=NO;self.shutdownRequested=YES;self.shutdownButton.enabled=NO;[self.displayView releasePressedKeys];
    self.guestStatus.stringValue=VIMLocalized(@"session.asking-macos-to-shut-down", @"Asking macOS to shut down…");
    void (^request)(void)=^{[self.guestAgent connectWithCompletion:^(NSError *connectionError){
        if(!self.task.running)return;
        if(connectionError) {
            self.shutdownRequested=NO;self.shutdownButton.enabled=YES;
            // The agent can disappear before QMP reports guest shutdown. A
            // transport error is not proof that tools are missing, and a
            // modal alert here can outlive an otherwise successful shutdown.
            self.guestStatus.stringValue=VIMLocalized(@"session.the-shutdown-request-couldn-t-be-confirmed-this-mac-may", @"The shutdown request couldn’t be confirmed. This Mac may already be shutting down. If it stays on, choose Shut Down inside the virtual Mac, or use Force Stop.");
            self.guestStatus.toolTip=connectionError.localizedDescription;
            [self.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Shutdown connection: %@\n",connectionError.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
            return;
        }
        [self.guestAgent requestShutdownWithCompletion:^(NSError *error){
            if(!self.task.running)return;
            // Do not send a second shutdown or an ACPI sleep request after an
            // ambiguous agent disconnect. The task's exit is the completion.
            self.guestStatus.stringValue=error?VIMLocalized(@"session.shutdown-has-not-been-confirmed-wait-for-your-virtual-mac", @"Shutdown has not been confirmed. Wait for your virtual Mac to finish, or use Force Stop if it is unresponsive."):[NSString stringWithFormat:VIMLocalized(@"session.is-shutting-down", @"%@ is shutting down…"),VIMOperatingSystemName(self.machine.guest)];
        }];
    }];};
    if([self.lastRunState isEqual:@"paused"]||[self.lastRunState isEqual:@"suspended"]) {
        [self.control execute:[self.lastRunState isEqual:@"paused"]?@"cont":@"system_wakeup" arguments:@{} completion:^(id result,NSError *error){
            if(error){self.shutdownRequested=NO;self.shutdownButton.enabled=YES;VIMPresentError(error,self.window);return;}
            request();
        }];
    } else request();
}
- (void)forceStop:(id)sender {
    if(!self.task.running)return;
    void (^stop)(void)=^{
        if(!self.task.running)return;
        self.forceResetRequested=NO;self.relaunchForGraphics=NO;self.relaunchForGuestReboot=NO;self.shutdownRequested=YES;VIMForceTerminateTask(self.task);
    };
    if(VIMSkipsDevelopmentPowerConfirmation()){stop();return;}
    NSAlert *alert=[NSAlert new];alert.messageText=VIMLocalized(@"session.force-stop-this-mac", @"Force stop this Mac?");
    VIMSetAppAlertIcon(alert);
    alert.informativeText=VIMLocalized(@"session.unsaved-work-will-be-lost-try-shut-down-first", @"Unsaved work will be lost. Try Shut Down first.");
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];[alert addButtonWithTitle:VIMLocalized(@"session.force-stop-2", @"Force Stop")];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result){
        if(result==NSAlertSecondButtonReturn)stop();
    }];
}
// Movement is routed by its type, but QEMU sends a button press to whichever
// pointing device is current, which depends on the order the guest set them up.
// A click delivered to the tablet lands at the tablet's last position, so make
// the device that is moving the current one.
- (void)selectPointerDevice {
    if(!self.machine.preMetalGuest||!self.task.running)return;
    [self.control execute:@"query-mice" arguments:@{} completion:^(id result,NSError *error){
        if(error||![result isKindOfClass:NSArray.class]||!self.task.running)return;
        BOOL absolute=!self.displayView.relativeMouseMode;
        for(NSDictionary *mouse in result) {
            if([mouse[@"absolute"] boolValue]!=absolute)continue;
            NSString *command=[NSString stringWithFormat:@"mouse_set %d",[mouse[@"index"] intValue]];
            [self.control execute:@"human-monitor-command" arguments:@{@"command-line":command} completion:^(id ignored,NSError *unused){}];
            break;
        }
    }];
}
- (void)toggleRelativeMouse:(id)sender {
    if(!self.machine.preMetalGuest)return;
    self.displayView.relativeMouseMode=!self.displayView.relativeMouseMode;
}
- (void)cleanUp {
    self.previewSetupNotice=NO;
    [self dismissSetupNotice];
    void (^waitingCompletion)(NSError *)=self.pendingHostConnectionCompletion;
    self.pendingHostConnectionURL=nil;self.pendingHostConnectionCompletion=nil;
    if(waitingCompletion)waitingCompletion(VIMSessionError(VIMLocalized(@"session.the-virtual-mac-stopped-before-the-connection-could-open-start", @"The virtual Mac stopped before the connection could open. Start it and try again.")));
    [self.controlRetryTimer invalidate];self.controlRetryTimer=nil;
    self.bootPolicyPending=NO;self.bootPolicyCheckedBoot=nil;self.mojaveAppPolicyBoot=nil;
    self.networkStarting=NO;[self.networkClient stop];self.networkClient=nil;self.guestIPAddresses=nil;
    [self.usbClient stop];self.usbClient=nil;self.usbOperationPending=NO;self.usbAttached=nil;
    [NSNotificationCenter.defaultCenter removeObserver:self name:AVCaptureDeviceWasConnectedNotification object:nil];
    [NSNotificationCenter.defaultCenter removeObserver:self name:AVCaptureDeviceWasDisconnectedNotification object:nil];
    [self.cameraCapture stop];self.cameraCapture=nil;[self setCameraDriverState:NO];
    [self.smbService stop];self.smbService=nil;
    [self.sharedFolderServer stop];self.sharedFolderServer=nil;self.sharedFoldersMountedBoot=nil;
    self.sharedFoldersMountInFlight=NO;self.videoProvisionInFlight=NO;self.dropPending=NO;
    self.problemDialogsSuppressedBoot=nil;self.problemDialogsSuppressInFlight=NO;
    [self.suspendPollTimer invalidate];self.suspendPollTimer=nil;
    self.suspendPending=NO;self.suspendPollInFlight=NO;self.resumingSavedState=NO;
    [self.clipboard stop];self.clipboard=nil;self.clipboardPending=NO;self.clipboardConfiguredBoot=nil;
    [self.powerBridge stop];self.powerBridge=nil;self.powerConfiguredBoot=nil;self.powerRetryAfter=nil;
    [self.videoBridge stop];self.videoBridge=nil;self.videoConfiguredBoot=nil;
    self.sleepActivity=nil;
    self.displaySelectedBoot=nil;self.displaySelectionRetryAfter=nil;self.displayPolicyRestartRequired=NO;
    self.hostAssemblyDisplayBootstrap=NO;
    [self.handoffTimer invalidate];self.handoffTimer=nil;
    [self.guestTimer invalidate];self.guestTimer=nil;[self.guestAgent close];
    [self.statusTimer invalidate];self.statusTimer=nil;
    [self.resizeTimer invalidate];self.resizeTimer=nil;
    [self.secondaryResizeTimer invalidate];self.secondaryResizeTimer=nil;
    [self.performanceTimer invalidate];self.performanceTimer=nil;
    [self.performancePopover close];self.performancePopover=nil;
    self.displayView.inputHandler=nil;
    self.displayView.trackpadFrameHandler=nil;
    self.displayView.relativeMouseModeObserver=nil;
    self.secondaryDisplayView.inputHandler=nil;
    self.secondaryDisplayView.trackpadFrameHandler=nil;
    [self.displayConnection stop];[self.displayView discardFrameStorage];
    [self.secondaryDisplayConnection stop];self.secondaryDisplayConnection=nil;
    [self.secondaryDisplayView discardFrameStorage];self.secondaryDisplayView=nil;
    [self.secondaryWindow close];self.secondaryWindow=nil;
    [self.control close];[self.log closeFile];self.log=nil;
    if(self.runtimeDirectory) {
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"control"].fileSystemRepresentation);
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"guest-agent"].fileSystemRepresentation);
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"video"].fileSystemRepresentation);
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"recovery-agent"].fileSystemRepresentation);
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"camera"].fileSystemRepresentation);
        unlink([self.runtimeDirectory stringByAppendingPathComponent:@"camera-names"].fileSystemRepresentation);
        self.cameraSocketPath=nil;
        rmdir(self.runtimeDirectory.fileSystemRepresentation);
    }
    // Only called before launch or after NSTask reports termination.
    if(self.machineLock>=0){close(self.machineLock);self.machineLock=-1;}
    if(self.completionGuestReport&&!self.task.running) {
        NSError *error=nil;
        BOOL finished=self.machine.preMetalGuest?[self.machine retryInstallerCleanup:&error]:
            [self.machine finishInstallationWithGuestReport:self.completionGuestReport error:&error];
        self.guestStatus.stringValue=finished?VIMLocalized(@"session.installation-complete-installer-media-removed", @"Installation complete — installer media removed"):
            [NSString stringWithFormat:VIMLocalized(@"session.installer-cleanup-pending", @"Installer cleanup pending: %@"),error.localizedDescription];
        self.completionGuestReport=nil;
    }
    if(self.machine&&!self.task.running) {
        NSError *error=nil;
        if(![self.machine retryInstallerCleanup:&error])self.guestStatus.stringValue=error.localizedDescription;
        error=nil;
        if(![self.machine applyPendingChanges:&error])self.guestStatus.stringValue=error.localizedDescription;
        self.window.title=self.machine.name;
    }
}
- (void)windowDidResignKey:(NSNotification *)notification {
    if(notification.object==self.secondaryWindow)[self.secondaryDisplayView releasePressedKeys];
    else [self.displayView releasePressedKeys];
}
- (void)windowWillStartLiveResize:(NSNotification *)notification {
    self.inLiveResize=YES;
}
- (void)windowDidResize:(NSNotification *)notification {
    if(notification.object==self.secondaryWindow)[self scheduleSecondaryResize];
    else [self scheduleResize];
}
- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
    if(notification.object==self.secondaryWindow) {
        [self.secondaryDisplayView refreshColorSpace];
        [self scheduleSecondaryResize];
    } else {
        [self.displayView refreshColorSpace];
        [self scheduleResize];
    }
}
- (void)windowDidEndLiveResize:(NSNotification *)notification {
    self.inLiveResize=NO;
    if(notification.object==self.secondaryWindow)[self scheduleSecondaryResize];
    else [self scheduleResize];
}
+ (void)fullScreenMenuBarPreferenceChanged {
    for(VIMSession *session in sessions.allValues)
        [session applyFullScreenMenuBarPreference];
}
- (NSApplicationPresentationOptions)fullScreenPresentationOptionsFrom:(NSApplicationPresentationOptions)options {
    NSApplicationPresentationOptions base=options|NSApplicationPresentationFullScreen;
    if(!(base&(NSApplicationPresentationHideDock|NSApplicationPresentationAutoHideDock)))
        base|=NSApplicationPresentationAutoHideDock;
    if([NSUserDefaults.standardUserDefaults boolForKey:@"VIMHideMenuBarInFullScreen"]) {
        return (base&~(NSApplicationPresentationAutoHideMenuBar|NSApplicationPresentationAutoHideToolbar))
            |NSApplicationPresentationHideMenuBar;
    }
    return (base&~NSApplicationPresentationHideMenuBar)|NSApplicationPresentationAutoHideToolbar|NSApplicationPresentationAutoHideMenuBar;
}
- (void)applyFullScreenMenuBarPreference {
    BOOL fullScreen=(self.window.styleMask&NSWindowStyleMaskFullScreen)!=0;
    if(!fullScreen)return;
    BOOL hideMenuBar=[NSUserDefaults.standardUserDefaults boolForKey:@"VIMHideMenuBarInFullScreen"];
    if(hideMenuBar) {
        if(self.window.toolbar.visible){self.restoreToolbarAfterFullScreen=YES;self.window.toolbar.visible=NO;}
    } else if(self.restoreToolbarAfterFullScreen) {
        self.window.toolbar.visible=YES;self.restoreToolbarAfterFullScreen=NO;
    }
    if(self.window.isKeyWindow||self.window.isMainWindow) {
        @try { NSApp.presentationOptions=[self fullScreenPresentationOptionsFrom:NSApp.presentationOptions]; }
        @catch(NSException *ignored) {}
    }
}
- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    if([NSUserDefaults.standardUserDefaults boolForKey:@"VIMHideMenuBarInFullScreen"]&&self.window.toolbar.visible) {
        self.restoreToolbarAfterFullScreen=YES;self.window.toolbar.visible=NO;
    }
}
- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    [self applyFullScreenMenuBarPreference];
    // On macOS 26/27 external displays, AppKit can restore a pinned menu bar/
    // titlebar overlay right after the Space transition settles. Re-assert
    // presentation options on the next run-loop turn so the bars stay hidden.
    dispatch_async(dispatch_get_main_queue(),^{ [self applyFullScreenMenuBarPreference]; });
}
- (void)windowDidBecomeKey:(NSNotification *)notification {
    if(self.window.styleMask&NSWindowStyleMaskFullScreen)[self applyFullScreenMenuBarPreference];
}
- (void)windowDidExitFullScreen:(NSNotification *)notification {
    if(self.restoreToolbarAfterFullScreen) {
        self.window.toolbar.visible=YES;self.restoreToolbarAfterFullScreen=NO;
    }
}
- (NSApplicationPresentationOptions)window:(NSWindow *)window willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)options {
    return [self fullScreenPresentationOptionsFrom:options];
}
- (void)updateMultiDisplayPointerRects {
    if(!self.secondaryDisplayConnection||!self.secondaryDisplayView) {
        self.displayView.pointerNormalizedRect=CGRectMake(0,0,1,1);
        return;
    }
    NSSize s1=self.lastRequestedSize.width>0?self.lastRequestedSize:NSMakeSize(1280,800);
    NSSize s2=self.lastSecondaryRequestedSize.width>0?self.lastSecondaryRequestedSize:s1;
    double totalW=s1.width+s2.width;
    double maxH=MAX(s1.height,s2.height);
    if(totalW<=0||maxH<=0)return;
    self.displayView.pointerNormalizedRect=CGRectMake(0,0,s1.width/totalW,s1.height/maxH);
    self.secondaryDisplayView.pointerNormalizedRect=CGRectMake(s1.width/totalW,0,s2.width/totalW,s2.height/maxH);
}
- (void)scheduleResize {
    if(!self.resizeArmed||self.displaySizeLocked||self.displayModePending||self.hostAssemblyDisplayBootstrap)return;
    if(!VIMDisplayAutoResize(self.machine.editableConfiguration))return;
    [self.resizeTimer invalidate];
    NSTimeInterval delay=self.inLiveResize?0.35:0.08;
    __weak VIMSession *weakSelf=self;
    self.resizeTimer=[NSTimer scheduledTimerWithTimeInterval:delay repeats:NO block:^(NSTimer *timer){
        VIMSession *session=weakSelf;
        if(!session.task.running)return;
        BOOL retina=[session.displayMode isEqual:@"retina"];
        CGFloat factor=retina?2:(session.retinaEnabled?session.window.backingScaleFactor:1);
        NSSize pixels=VIMRequestedGuestPixelSizeWithin(session.displayView.bounds.size,factor,
            session.machine.preMetalGuest,retina,session.openGLLargeResizeReady,session.machine.guestDisplayMaxWidth);
        if(NSEqualSizes(pixels,session.lastRequestedSize))return;
        session.lastRequestedSize=pixels;
        [session updateMultiDisplayPointerRects];
        [session.displayConnection requestWidth:pixels.width height:pixels.height
            density:session.machine.preMetalGuest?(retina?2:1):0];
    }];
}
- (void)scheduleSecondaryResize {
    if(!self.secondaryDisplayConnection||!self.secondaryDisplayView||!self.resizeArmed)return;
    if(!VIMDisplayAutoResize(self.machine.editableConfiguration))return;
    [self.secondaryResizeTimer invalidate];
    NSTimeInterval delay=self.inLiveResize?0.35:0.08;
    __weak VIMSession *weakSelf=self;
    self.secondaryResizeTimer=[NSTimer scheduledTimerWithTimeInterval:delay repeats:NO block:^(NSTimer *timer){
        VIMSession *session=weakSelf;
        if(!session.task.running||!session.secondaryDisplayConnection)return;
        BOOL retina=[session.displayMode isEqual:@"retina"];
        CGFloat factor=retina?2:(session.retinaEnabled?session.secondaryWindow.backingScaleFactor:1);
        NSSize pixels=VIMRequestedGuestPixelSizeWithin(session.secondaryDisplayView.bounds.size,factor,
            NO,retina,YES,session.machine.guestDisplayMaxWidth);
        if(NSEqualSizes(pixels,session.lastSecondaryRequestedSize))return;
        session.lastSecondaryRequestedSize=pixels;
        [session updateMultiDisplayPointerRects];
        [session.secondaryDisplayConnection requestWidth:pixels.width height:pixels.height density:0];
    }];
}
- (IBAction)togglePerformanceHUD:(id)sender {
    if(!VIMPerformanceHUDEnabled())return;
    if(self.performancePopover.shown) {
        [self.performancePopover close];
        return;
    }
    if(!self.performancePopover) {
        NSViewController *vc=[NSViewController new];
        NSView *container=[[NSView alloc] initWithFrame:NSMakeRect(0,0,300,156)];
        NSTextField *title=[NSTextField labelWithString:VIMLocalized(@"session.performance-monitor", @"Performance Monitor")];
        title.font=[NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
        NSTextField *disp=[NSTextField wrappingLabelWithString:@"—"];
        disp.font=[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular];
        NSTextField *gpu=[NSTextField wrappingLabelWithString:@"—"];
        gpu.font=[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular];
        NSTextField *cpu=[NSTextField wrappingLabelWithString:@"—"];
        cpu.font=[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightRegular];
        self.perfDisplayLabel=disp;self.perfGPULabel=gpu;self.perfCPULabel=cpu;
        NSStackView *stack=[NSStackView stackViewWithViews:@[title,disp,gpu,cpu]];
        stack.orientation=NSUserInterfaceLayoutOrientationVertical;
        stack.alignment=NSLayoutAttributeLeading;
        stack.spacing=8;
        stack.edgeInsets=NSEdgeInsetsMake(12,14,12,14);
        stack.translatesAutoresizingMaskIntoConstraints=NO;
        [container addSubview:stack];
        [NSLayoutConstraint activateConstraints:@[
            [stack.leadingAnchor constraintEqualToAnchor:container.leadingAnchor],
            [stack.trailingAnchor constraintEqualToAnchor:container.trailingAnchor],
            [stack.topAnchor constraintEqualToAnchor:container.topAnchor],
            [stack.bottomAnchor constraintEqualToAnchor:container.bottomAnchor],
            [stack.widthAnchor constraintEqualToConstant:300]]];
        vc.view=container;
        NSPopover *popover=[NSPopover new];
        popover.contentViewController=vc;
        popover.behavior=NSPopoverBehaviorSemitransient;
        popover.animates=NO;
        popover.delegate=self;
        self.performancePopover=popover;
    }
    self.perfLastCPUNanos=0;self.perfLastSampleTime=0;
    [self refreshPerformanceHUD];
    [self.window orderFront:nil];
    NSView *anchor=self.displayView;
    NSRect rect=NSMakeRect(MAX(16,NSMaxX(anchor.bounds)-48),MAX(16,NSMaxY(anchor.bounds)-28),24,12);
    if([sender isKindOfClass:NSView.class]){anchor=sender;rect=anchor.bounds;}
    [self.performancePopover showRelativeToRect:rect ofView:anchor preferredEdge:NSRectEdgeMinY];
    [self.performanceTimer invalidate];
    __weak VIMSession *weakSelf=self;
    self.performanceTimer=[NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *timer){
        [weakSelf refreshPerformanceHUD];
    }];
}
- (void)popoverDidClose:(NSNotification *)notification {
    if(notification.object==self.performancePopover) {
        [self.performanceTimer invalidate];
        self.performanceTimer=nil;
    }
}
- (void)refreshPerformanceHUD {
    if(!self.perfDisplayLabel)return;
    NSDictionary *snap=[self.displayView livePerformanceSnapshot];
    NSUInteger fps=[snap[@"FPS"] unsignedIntegerValue];
    double p50=[snap[@"P50Ms"] doubleValue],p90=[snap[@"P90Ms"] doubleValue];
    NSUInteger pw=[snap[@"PixelWidth"] unsignedIntegerValue],ph=[snap[@"PixelHeight"] unsignedIntegerValue];
    double scale=[snap[@"BackingScale"] doubleValue];
    NSString *cs=snap[@"ColorSpace"]?:@"sRGB";
    NSString *pacing=fps>0?[NSString stringWithFormat:@" (p50 %.1f ms · p90 %.1f ms)",p50,p90]:@" (idle)";
    NSString *dispExtra=self.secondaryDisplayConnection?@" · Dual Monitor":@"";
    self.perfDisplayLabel.stringValue=[NSString stringWithFormat:@"Display: %lu FPS%@\n%lux%lu (%.0f×) · %@%@",
        (unsigned long)fps,pacing,(unsigned long)pw,(unsigned long)ph,scale,cs,dispExtra];
    NSString *gpuName=self.machine.preMetalGuest?@"Passthrough OpenGL":@"Apple Metal PVG";
    NSString *media=self.videoBridge?@"Media Engine Active":@"Media Engine Ready";
    BOOL isMojave=[self.machine.guest isEqual:@"mojave"];
    NSString *opencl=self.machine.preMetalGuest?@"OpenCL 1.2 (32/64-bit)":(isMojave?@"Metal + OpenCL 1.2 (32/64-bit)":@"Metal");
    self.perfGPULabel.stringValue=[NSString stringWithFormat:@"GPU: %@\n%@ · %@",gpuName,media,opencl];
    NSUInteger vcpus=MAX(1,[self.machine.configuration[@"CPUCount"] unsignedIntegerValue]);
    NSUInteger memMiB=[self.machine.configuration[@"MemoryMiB"] unsignedIntegerValue];
    NSString *cpuText=[NSString stringWithFormat:@"CPU: %lu vCPU · %.1f GB RAM",(unsigned long)vcpus,memMiB/1024.0];
    if(self.task.running&&self.task.processIdentifier>0) {
        struct proc_taskinfo info;
        if(proc_pidinfo(self.task.processIdentifier,PROC_PIDTASKINFO,0,&info,sizeof(info))==(int)sizeof(info)) {
            uint64_t totalNanos=info.pti_total_user+info.pti_total_system;
            CFTimeInterval now=CACurrentMediaTime();
            double cpuPct=0;
            if(self.perfLastSampleTime>0&&now>self.perfLastSampleTime&&totalNanos>=self.perfLastCPUNanos) {
                cpuPct=((double)(totalNanos-self.perfLastCPUNanos)/1e9)/(now-self.perfLastSampleTime)*100.0;
            }
            self.perfLastCPUNanos=totalNanos;self.perfLastSampleTime=now;
            double rssMB=(double)info.pti_resident_size/(1024.0*1024.0);
            cpuText=[NSString stringWithFormat:@"CPU: %lu vCPU · Host %.0f%% · RSS %.0f MB / %.1f GB",
                (unsigned long)vcpus,cpuPct,rssMB,memMiB/1024.0];
        }
    }
    self.perfCPULabel.stringValue=cpuText;
}
#pragma mark - Suspend & Instant Resume
- (IBAction)suspendMachine:(id)sender {
    if(!VIMSuspendResumeEnabled())return;
    if(!self.task.running||self.machine.preMetalGuest||self.suspendPending||self.preparing||self.shutdownRequested)return;
    self.suspendPending=YES;
    self.suspendPollInFlight=NO;
    self.status.stringValue=VIMLocalized(@"session.saving-state", @"Saving state…");
    self.guestStatus.stringValue=VIMLocalized(@"session.saving-state", @"Saving state…");
    [self.log writeData:[@"\n[Virtual Intel Mac] Suspend requested: stopping vCPUs and saving state...\n" dataUsingEncoding:NSUTF8StringEncoding]];
    NSURL *tmpURL=[self.machine.URL URLByAppendingPathComponent:@"State/saved-state.bin.tmp"];
    [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
    __weak VIMSession *weakSelf=self;
    [self.control execute:@"stop" arguments:@{} completion:^(id stopRes,NSError *stopErr){
        VIMSession *s=weakSelf;if(!s||!s.task.running)return;
        if(stopErr){
            [s.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Suspend stop failed: %@\n",stopErr.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
            s.suspendPending=NO;VIMPresentError(stopErr,s.window);return;
        }
        NSString *uri=[@"file:" stringByAppendingString:tmpURL.path];
        [s.control execute:@"migrate" arguments:@{@"uri":uri} completion:^(id migRes,NSError *migErr){
            VIMSession *s2=weakSelf;if(!s2||!s2.task.running)return;
            if(migErr) {
                [s2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Suspend migrate failed: %@\n",migErr.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
                s2.suspendPending=NO;
                [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
                [s2.control execute:@"cont" arguments:@{} completion:^(id r,NSError *e){}];
                VIMPresentError(migErr,s2.window);
                return;
            }
            [s2.suspendPollTimer invalidate];
            s2.suspendPollInFlight=NO;
            s2.suspendPollTimer=[NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer){
                VIMSession *ps=weakSelf;if(!ps||!ps.task.running){[timer invalidate];return;}
                if(ps.suspendPollInFlight)return;
                ps.suspendPollInFlight=YES;
                [ps.control execute:@"query-migrate" arguments:@{} completion:^(id res,NSError *qErr){
                    VIMSession *ps2=weakSelf;if(!ps2||!ps2.task.running)return;
                    ps2.suspendPollInFlight=NO;
                    if(qErr) {
                        [ps2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Suspend poll transient error: %@\n",qErr.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
                        return;
                    }
                    NSString *st=[res isKindOfClass:NSDictionary.class]?res[@"status"]:nil;
                    if([st isEqualToString:@"completed"]) {
                        [ps2.suspendPollTimer invalidate];ps2.suspendPollTimer=nil;
                        NSError *mvErr=nil;
                        [NSFileManager.defaultManager removeItemAtURL:ps2.machine.savedStateURL error:nil];
                        if([NSFileManager.defaultManager moveItemAtURL:tmpURL toURL:ps2.machine.savedStateURL error:&mvErr]) {
                            NSDictionary *cfg=ps2.machine.configuration;
                            NSDictionary *meta=@{
                                @"SavedAt":NSDate.date,
                                @"Guest":ps2.machine.guest?:@"",
                                @"CPUCount":cfg[@"CPUCount"]?:@4,
                                @"MemoryMiB":cfg[@"MemoryMiB"]?:@4096,
                                @"DisplayCount":@(VIMDisplayCount(cfg)),
                                @"TrackpadModel":VIMTrackpadModelForGuest(ps2.machine.guest)?:@""
                            };
                            [meta writeToURL:ps2.machine.savedStateMetadataURL atomically:YES];
                            [ps2.log writeData:[@"\n[Virtual Intel Mac] Suspend completed; quitting QEMU.\n" dataUsingEncoding:NSUTF8StringEncoding]];
                            [ps2.control execute:@"quit" arguments:@{} completion:^(id r,NSError *e){}];
                            [NSNotificationCenter.defaultCenter postNotificationName:@"VIMLibraryChanged" object:nil];
                        } else {
                            [ps2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Suspend finalize move failed: %@\n",mvErr.localizedDescription] dataUsingEncoding:NSUTF8StringEncoding]];
                            ps2.suspendPending=NO;
                            [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
                            [ps2.control execute:@"cont" arguments:@{} completion:^(id r,NSError *e){}];
                            VIMPresentError(mvErr,ps2.window);
                        }
                    } else if([st isEqualToString:@"failed"]||[st isEqualToString:@"cancelled"]) {
                        [ps2.suspendPollTimer invalidate];ps2.suspendPollTimer=nil;
                        ps2.suspendPending=NO;
                        [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
                        [ps2.control execute:@"cont" arguments:@{} completion:^(id r,NSError *e){}];
                        NSString *desc=[res isKindOfClass:NSDictionary.class]?res[@"error-desc"]:nil;
                        [ps2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Suspend failed: %@\n",desc?:st] dataUsingEncoding:NSUTF8StringEncoding]];
                        VIMPresentError(VIMSessionError(desc?:VIMLocalized(@"session.could-not-save-state", @"Could not save virtual Mac state.")),ps2.window);
                    }
                }];
            }];
        }];
    }];
}
- (void)hostDidWake:(NSNotification *)notification {
    [self scheduleGuestClockSync:@"host wake"];
}
/// Set the guest clock to host UTC through the guest agent (Apple's on 10.14
/// and later, ours over UART before): `date -u`, so the time zone is untouched
/// and no network is needed. The guest's network time service only slews small
/// offsets and would leave an hours-long gap after a host sleep.
- (void)scheduleGuestClockSync:(NSString *)reason {
    if(!self.task.running)return;
    NSString *runtime=self.runtimeDirectory;
    __weak VIMSession *weakSelf=self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(5*NSEC_PER_SEC)),dispatch_get_main_queue(),^{
        [weakSelf syncGuestClock:reason runtime:runtime attempt:0];
    });
}
- (void)syncGuestClock:(NSString *)reason runtime:(NSString *)runtime attempt:(NSInteger)attempt {
    if(!self.task.running||![self.runtimeDirectory isEqual:runtime]||!self.guestAgent)return;
    // date(1) sets whole seconds: send it as a second begins, naming that second.
    double now=NSDate.date.timeIntervalSince1970;
    __weak VIMSession *weakSelf=self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)((ceil(now)-now)*NSEC_PER_SEC)),dispatch_get_main_queue(),^{
        VIMSession *session=weakSelf;
        if(!session.task.running||![session.runtimeDirectory isEqual:runtime])return;
        time_t second=(time_t)llround(NSDate.date.timeIntervalSince1970);struct tm utc;gmtime_r(&second,&utc);
        char stamp[32];strftime(stamp,sizeof stamp,"%m%d%H%M%Y.%S",&utc);
        [session.guestAgent runExecutable:@"/bin/date" arguments:@[@"-u",@(stamp)] timeout:15 completion:^(NSDictionary *result,NSError *failure){
            VIMSession *s=weakSelf;
            if(!s||![s.runtimeDirectory isEqual:runtime])return;
            BOOL ok=!failure&&[result[@"exitcode"] isEqual:@0];
            [s.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Guest clock set to host time after %@: %@\n",reason,ok?@"done":(failure.localizedDescription?:@"date failed")] dataUsingEncoding:NSUTF8StringEncoding]];
            // The agent can take a while to answer after a wake or resume.
            if(!ok&&attempt<5)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(10*NSEC_PER_SEC)),dispatch_get_main_queue(),^{
                [weakSelf syncGuestClock:reason runtime:runtime attempt:attempt+1];
            });
        }];
    });
}
- (void)finishIncomingResume {
    __weak VIMSession *weakSelf=self;
    [self.suspendPollTimer invalidate];
    self.suspendPollInFlight=NO;
    [self.log writeData:[@"\n[Virtual Intel Mac] Resuming from saved state...\n" dataUsingEncoding:NSUTF8StringEncoding]];
    self.suspendPollTimer=[NSTimer scheduledTimerWithTimeInterval:0.2 repeats:YES block:^(NSTimer *timer){
        VIMSession *s=weakSelf;if(!s||!s.task.running){[timer invalidate];return;}
        if(s.suspendPollInFlight)return;
        s.suspendPollInFlight=YES;
        [s.control execute:@"query-status" arguments:@{} completion:^(id res,NSError *err){
            VIMSession *s2=weakSelf;if(!s2||!s2.task.running)return;
            s2.suspendPollInFlight=NO;
            if(err)return;
            NSString *st=[res isKindOfClass:NSDictionary.class]?res[@"status"]:nil;
            if([st isEqualToString:@"inmigrate"])return;
            [s2.suspendPollTimer invalidate];s2.suspendPollTimer=nil;
            s2.resumingSavedState=NO;
            [s2.machine discardSavedState:nil];
            [s2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Saved state loaded (status=%@); resuming vCPUs.\n",st?:@"unknown"] dataUsingEncoding:NSUTF8StringEncoding]];
            [s2.control execute:@"cont" arguments:@{} completion:^(id r,NSError *contErr){
                if(contErr)VIMPresentError(contErr,s2.window);
                else {
                    [s2 refreshRunState];
                    [s2 scheduleGuestClockSync:@"resume from saved state"];
                    s2.resizeArmed=YES;
                    s2.lastRequestedSize=NSZeroSize;
                    [s2 scheduleResize];
                }
            }];
        }];
    }];
}
- (IBAction)discardSavedState:(id)sender {
    if(self.task.running||!self.machine.hasSavedState)return;
    NSAlert *alert=[NSAlert new];
    alert.messageText=VIMLocalized(@"session.discard-saved-state-title", @"Discard saved state?");
    alert.informativeText=[NSString stringWithFormat:VIMLocalized(@"session.discard-saved-state-body", @"Unsaved work in “%@” will be lost and the virtual Mac will perform a full boot next time it starts."),self.machine.name];
    [alert addButtonWithTitle:VIMLocalized(@"session.discard-saved-state-button", @"Discard")];
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response==NSAlertFirstButtonReturn) {
            NSError *err=nil;
            if(![self.machine discardSavedState:&err])VIMPresentError(err,self.window);
        }
    });
}
#pragma mark - Drag-and-Drop & Zero-Config Shared Folders
- (void)handleDroppedHostFiles:(NSArray<NSURL *> *)urls atNormalizedPoint:(CGPoint)normalizedPoint {
    if(!VIMDragAndDropEnabled())return;
    if(!self.task.running||!self.guestAgent||!urls.count)return;
    double u=MAX(0.0,MIN(1.0,isfinite(normalizedPoint.x)?normalizedPoint.x:0.5));
    double v=MAX(0.0,MIN(1.0,isfinite(normalizedPoint.y)?normalizedPoint.y:0.5));
    NSString *tmpPath=[NSString stringWithFormat:@"/tmp/vim-drop-%@.tgz",NSUUID.UUID.UUIDString];
    NSURL *tmpURL=[NSURL fileURLWithPath:tmpPath];
    self.dropPending=YES;
    self.guestStatus.stringValue=[NSString stringWithFormat:VIMLocalized(@"session.copying-dropped-files", @"Copying %lu item(s) to virtual Mac…"),(unsigned long)urls.count];
    __weak VIMSession *weakSelf=self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        // Pack dropped items with ustar + COPYFILE_DISABLE=1 for universal 10.4-26 compatibility.
        NSMutableArray<NSString *> *tarArgs=[@[@"--no-xattrs",@"--format",@"ustar",@"-czf",tmpPath] mutableCopy];
        for(NSURL *itemURL in urls) {
            NSString *parent=itemURL.URLByDeletingLastPathComponent.path;
            NSString *name=itemURL.lastPathComponent;
            if(parent.length&&name.length){[tarArgs addObject:@"-C"];[tarArgs addObject:parent];[tarArgs addObject:name];}
        }
        NSTask *tar=[NSTask new];
        tar.executableURL=[NSURL fileURLWithPath:@"/usr/bin/tar"];
        tar.arguments=tarArgs;
        NSMutableDictionary *env=[NSProcessInfo.processInfo.environment mutableCopy];
        env[@"COPYFILE_DISABLE"]=@"1";
        tar.environment=env;
        NSError *tarErr=nil;
        BOOL packed=[tar launchAndReturnError:&tarErr];
        if(packed)[tar waitUntilExit];
        if(!packed||tar.terminationStatus!=0) {
            [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
            dispatch_async(dispatch_get_main_queue(),^{
                VIMSession *s=weakSelf;
                if(s){s.dropPending=NO;s.guestStatus.stringValue=VIMLocalized(@"session.drop-pack-failed", @"Could not prepare dropped files.");}
            });
            return;
        }
        dispatch_async(dispatch_get_main_queue(),^{
            VIMSession *s=weakSelf;
            if(!s){[NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];return;}
            [s executePreparedDropArchive:tmpURL urls:urls u:u v:v attemptsLeft:75];
        });
    });
}
- (void)executePreparedDropArchive:(NSURL *)tmpURL urls:(NSArray<NSURL *> *)urls u:(double)u v:(double)v attemptsLeft:(int)attemptsLeft {
    if(!self.task.running){
        [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
        self.dropPending=NO;
        return;
    }
    // Wait for any active serial guest-agent owner (status poll, clipboard,
    // video provisioning, or diagnostics) before using self.guestAgent.
    if(attemptsLeft>0&&(self.guestPending||self.preparing||self.bootPolicyPending||self.clipboardPending||self.videoProvisionInFlight||self.diagnosticPending)) {
        __weak VIMSession *weakSelf=self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(400*NSEC_PER_MSEC)),dispatch_get_main_queue(),^{
            VIMSession *s=weakSelf;
            if(!s){[NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];return;}
            [s executePreparedDropArchive:tmpURL urls:urls u:u v:v attemptsLeft:attemptsLeft-1];
        });
        return;
    }
    __weak VIMSession *weakSelf=self;
    VIMSession *s=self;
    NSURL *tools=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:
        s.machine.preMetalGuest?[@"Runtime/OpenGLGuests/" stringByAppendingString:s.machine.guest]:@"Runtime/GuestTools"];
    NSURL *dropHelper=[tools URLByAppendingPathComponent:@"guest-clipboard"];
    BOOL isTiger=[s.machine.guest isEqual:@"tiger"];
    BOOL isPreYosemite=[@[@"tiger",@"leopard",@"snowleopard",@"lion",@"mountainlion",@"mavericks"] containsObject:s.machine.guest];
    // Extract into a console-user-owned temporary staging directory,
    // then deliver a real native Aqua drag-and-drop at (u, v) using
    // guest-drop + hardware usb-tablet drag so files land in the exact
    // Finder folder, Desktop position, Dock icon, or app window under
    // the cursor across macOS 10.4-26. Fall back to Desktop only if
    // the drop point does not accept files. Stage the script as a file
    // so guest-exec sends a tiny command line (never overflowing 16550A
    // serial TTY buffers on OS X 10.5-10.11).
    NSString *launchDrop=isTiger
        ? @"'/Library/Application Support/Virtual Intel Mac/GuestTools/opengl-tiger-console' -- \"$HELPER\" --drop \"$U\" \"$V\" \"$@\""
        : (isPreYosemite
            ? @"FPID=$(/bin/ps -ax -o pid=,comm= | /usr/bin/awk '/Finder\\.app\\/Contents\\/MacOS\\/Finder$/{print $1; exit}'); "
               "if [ -n \"$FPID\" ]; then /bin/launchctl bsexec \"$FPID\" \"$HELPER\" --drop \"$U\" \"$V\" \"$@\"; "
               "else \"$HELPER\" --drop \"$U\" \"$V\" \"$@\"; fi"
            : @"/bin/launchctl asuser \"$UID_NUM\" \"$HELPER\" --drop \"$U\" \"$V\" \"$@\"");
    NSString *script=[NSString stringWithFormat:
        @"set +e\n"
         "dir=\"$1\"\n"
         "USER=$(/usr/bin/stat -f '%%Su' /dev/console 2>/dev/null || echo root)\n"
         "UID_NUM=$(/usr/bin/stat -f '%%u' /dev/console 2>/dev/null || echo 0)\n"
         "HOME_DIR=$(/usr/bin/dscl . -read \"/Users/$USER\" NFSHomeDirectory 2>/dev/null | /usr/bin/awk '{print $2}')\n"
         "[ -n \"$HOME_DIR\" ] && [ -d \"$HOME_DIR\" ] || HOME_DIR=\"/Users/$USER\"\n"
         "HELPER='/Library/Application Support/Virtual Intel Mac/guest-drop'\n"
         "if [ -f \"$dir/guest-drop\" ]; then\n"
         "  mkdir -p '/Library/Application Support/Virtual Intel Mac'\n"
         "  mv -f \"$dir/guest-drop\" \"$HELPER\" && chmod 0755 \"$HELPER\" && chown root:wheel \"$HELPER\" 2>/dev/null || true\n"
         "fi\n"
         "if [ -f \"$dir/opengl-tiger-console\" ]; then\n"
         "  mkdir -p '/Library/Application Support/Virtual Intel Mac/GuestTools'\n"
         "  mv -f \"$dir/opengl-tiger-console\" '/Library/Application Support/Virtual Intel Mac/GuestTools/opengl-tiger-console' && chmod 0755 '/Library/Application Support/Virtual Intel Mac/GuestTools/opengl-tiger-console' && chown root:wheel '/Library/Application Support/Virtual Intel Mac/GuestTools/opengl-tiger-console' 2>/dev/null || true\n"
         "fi\n"
         "STAGE=\"/private/tmp/vim-drop-$$\"\n"
         "mkdir -p \"$STAGE\"\n"
         "/usr/bin/tar -xzf \"$dir/drop.tgz\" -C \"$STAGE\" || exit 1\n"
         "rm -f \"$dir/drop.tgz\"\n"
         "chown -R \"$USER:staff\" \"$STAGE\" 2>/dev/null || true\n"
         "chmod 0700 \"$STAGE\" 2>/dev/null || true\n"
         "U='%.6f'; V='%.6f'\n"
         "DROP_OP=0\n"
         "if [ -x \"$HELPER\" ] && [ \"$UID_NUM\" -ge 501 ]; then\n"
         "  set -- \"$STAGE\"/*\n"
         "  if [ -e \"$1\" ]; then\n"
         "    OUTFILE=\"/private/tmp/vim-drop-out-$$\"\n"
         "    ( %@ ) >\"$OUTFILE\" 2>&1 &\n"
         "    HPID=$!\n"
         "    ( i=0; while [ \"$i\" -lt 12 ] && kill -0 \"$HPID\" 2>/dev/null; do /bin/sleep 1; i=$((i+1)); done; kill -9 \"$HPID\" 2>/dev/null || true ) </dev/null >/dev/null 2>&1 &\n"
         "    WPID=$!\n"
         "    wait \"$HPID\" 2>/dev/null || true\n"
         "    kill \"$WPID\" 2>/dev/null || true\n"
         "    OUT=$(/bin/cat \"$OUTFILE\" 2>/dev/null || true)\n"
         "    /bin/rm -f \"$OUTFILE\"\n"
         "    DROP_OP=$(printf '%%s\\n' \"$OUT\" | /usr/bin/awk -F= '/^VIM_DROP_OP=/{print $2; exit}')\n"
         "    [ -n \"$DROP_OP\" ] || DROP_OP=0\n"
         "  fi\n"
         "fi\n"
         "if [ \"$DROP_OP\" -gt 0 ] 2>/dev/null; then\n"
         "  echo \"VIM_TARGET_DROPPED=$DROP_OP\"\n"
         "  (/bin/sleep 90; /bin/rm -rf \"$STAGE\") </dev/null >/dev/null 2>&1 &\n"
         "  exit 0\n"
         "fi\n"
         "DEST=\"$HOME_DIR/Desktop\"\n"
         "mkdir -p \"$DEST\"\n"
         "/bin/cp -Rp \"$STAGE\"/. \"$DEST\"/ && chown -R \"$USER:staff\" \"$DEST\" 2>/dev/null || true\n"
         "/bin/rm -rf \"$STAGE\"\n"
         "echo \"VIM_DESKTOP_FALLBACK=1 ($OUT)\"\n",
        u, v, launchDrop];
    NSURL *scriptURL=[NSURL fileURLWithPath:[NSString stringWithFormat:@"/tmp/vim-drop-%@.sh",NSUUID.UUID.UUIDString]];
    if(![[script dataUsingEncoding:NSUTF8StringEncoding] writeToURL:scriptURL options:NSDataWritingAtomic error:nil]){
        [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
        s.dropPending=NO;
        return;
    }
    NSMutableDictionary<NSString *,NSURL *> *stageMap=[@{@"drop.tgz":tmpURL,@"drop.sh":scriptURL} mutableCopy];
    BOOL haveHelper=[NSFileManager.defaultManager isExecutableFileAtPath:dropHelper.path];
    if(haveHelper)stageMap[@"guest-drop"]=dropHelper;
    NSURL *tigerConsole=isTiger?[tools URLByAppendingPathComponent:@"opengl-tiger-console"]:nil;
    if(tigerConsole&&[NSFileManager.defaultManager isExecutableFileAtPath:tigerConsole.path])stageMap[@"opengl-tiger-console"]=tigerConsole;
    [s.guestAgent connectWithCompletion:^(NSError *connErr){
        VIMSession *sc=weakSelf;
        if(connErr||!sc||!sc.task.running){
            [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
            [NSFileManager.defaultManager removeItemAtURL:scriptURL error:nil];
            if(sc)sc.dropPending=NO;
            [sc.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Drag-and-drop connect failed: %@\n",connErr.localizedDescription?:@"stopped"] dataUsingEncoding:NSUTF8StringEncoding]];
            return;
        }
        [sc.guestAgent stageFiles:stageMap progress:nil completion:^(NSDictionary *receipt,NSError *stageErr){
            [NSFileManager.defaultManager removeItemAtURL:tmpURL error:nil];
            [NSFileManager.defaultManager removeItemAtURL:scriptURL error:nil];
            VIMSession *s2=weakSelf;
            if(stageErr||!s2||!s2.task.running||![receipt[@"Directory"] isKindOfClass:NSString.class]){
                if(s2)s2.dropPending=NO;
                [s2.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Drag-and-drop stage failed: %@\n",stageErr.localizedDescription?:@"no directory"] dataUsingEncoding:NSUTF8StringEncoding]];
                return;
            }
            NSString *stageDir=receipt[@"Directory"];
            NSString *stagedScript=[stageDir stringByAppendingPathComponent:@"drop.sh"];
                    // Synchronized hardware usb-tablet click-drag-release at (u, v)
                    // (zero guest TCC permissions needed on 10.14-26!).
                    int ix=(int)(u*32767.0), iy=(int)(v*32767.0);
                    int ix2=(int)(MIN(0.995,u+0.004)*32767.0), iy2=(int)(MIN(0.995,v+0.004)*32767.0);
                    if(ix2==ix)ix2=MAX(0,ix-120);
                    if(iy2==iy)iy2=MAX(0,iy-120);
                    int64_t initialDelayMs=1600;
                    void (^sendInput)(NSArray *)=^(NSArray *ev){
                        VIMSession *si=weakSelf;
                        if(si&&si.task.running&&si.displayView.inputHandler)si.displayView.inputHandler(ev);
                    };
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,initialDelayMs*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                        sendInput(@[@{@"type":@"abs",@"data":@{@"axis":@"x",@"value":@(ix)}},
                                    @{@"type":@"abs",@"data":@{@"axis":@"y",@"value":@(iy)}},
                                    @{@"type":@"btn",@"data":@{@"button":@"left",@"down":@YES}}]);
                    });
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(initialDelayMs+140)*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                        sendInput(@[@{@"type":@"abs",@"data":@{@"axis":@"x",@"value":@(ix2)}},
                                    @{@"type":@"abs",@"data":@{@"axis":@"y",@"value":@(iy2)}}]);
                    });
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(initialDelayMs+280)*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                        sendInput(@[@{@"type":@"abs",@"data":@{@"axis":@"x",@"value":@(ix)}},
                                    @{@"type":@"abs",@"data":@{@"axis":@"y",@"value":@(iy)}}]);
                    });
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(initialDelayMs+420)*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                        sendInput(@[@{@"type":@"btn",@"data":@{@"button":@"left",@"down":@NO}}]);
                    });
            [s2.guestAgent runExecutable:@"/bin/sh" arguments:@[stagedScript,stageDir] timeout:60 completion:^(NSDictionary *res,NSError *exErr){
                        VIMSession *s3=weakSelf;if(!s3)return;
                        s3.dropPending=NO;
                        NSString *outText=[[NSString alloc] initWithData:[res[@"stdout"] isKindOfClass:NSData.class]?res[@"stdout"]:NSData.data encoding:NSUTF8StringEncoding]?:@"";
                        NSString *errText=[[NSString alloc] initWithData:[res[@"stderr"] isKindOfClass:NSData.class]?res[@"stderr"]:NSData.data encoding:NSUTF8StringEncoding]?:@"";
                        if(!exErr&&[res[@"exitcode"] isEqual:@0]){
                            BOOL targeted=[outText containsString:@"VIM_TARGET_DROPPED="];
                            s3.guestStatus.stringValue=[NSString stringWithFormat:
                                targeted?VIMLocalized(@"session.dropped-files", @"Dropped %lu item(s)"):VIMLocalized(@"session.copied-dropped-files", @"Copied %lu item(s) to Desktop"),
                                (unsigned long)urls.count];
                            [s3.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Drag-and-drop delivered %lu item(s) at (%.3f, %.3f) mode=%@%@\n",
                                (unsigned long)urls.count,u,v,targeted?@"native-target":@"desktop-fallback",
                                targeted?@"":[NSString stringWithFormat:@" detail=%@",[outText stringByReplacingOccurrencesOfString:@"\n" withString:@" | "]]] dataUsingEncoding:NSUTF8StringEncoding]];
                        } else {
                            s3.guestStatus.stringValue=VIMLocalized(@"session.drop-copy-failed", @"Could not copy dropped files into guest.");
                            [s3.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Drag-and-drop failed (exit=%@ err=%@ out=%@ stderr=%@)\n",
                                res[@"exitcode"]?:@(-1),exErr.localizedDescription?:@"",outText,errText] dataUsingEncoding:NSUTF8StringEncoding]];
                        }
                    }];
                }];
            }];
}
+ (void)sharedFoldersChangedForMachine:(VIMMachine *)machine {
    VIMSession *session=sessions[SessionKey(machine)];
    if(!session||!session.task.running||!VIMSharedFoldersEnabled())return;
    NSArray<NSDictionary *> *folders=[machine.editableConfiguration[@"SharedFolders"] isKindOfClass:NSArray.class]?machine.editableConfiguration[@"SharedFolders"]:@[];
    if(folders.count) {
        if(!session.sharedFolderServer) {
            VIMSharedFolderServer *srv=[[VIMSharedFolderServer alloc] initWithFolders:folders];
            if([srv start:nil])session.sharedFolderServer=srv;
        } else {
            session.sharedFolderServer.folders=folders;
        }
        session.sharedFoldersMountedBoot=nil;
        [session mountSharedFoldersForBoot:session.videoConfiguredBoot?:@"live"];
    } else {
        [session.sharedFolderServer stop];
        session.sharedFolderServer=nil;
        session.sharedFoldersMountedBoot=nil;
    }
}
- (void)mountSharedFoldersForBoot:(NSString *)boot {
    if(!self.task.running||!self.guestAgent||!self.sharedFolderServer||self.sharedFolderServer.port==0)return;
    if([self.sharedFoldersMountedBoot isEqualToString:boot]||self.sharedFoldersMountInFlight)return;
    NSArray<NSDictionary *> *folders=self.sharedFolderServer.folders;
    if(!folders.count)return;
    self.sharedFoldersMountInFlight=YES;
    uint16_t port=self.sharedFolderServer.port;
    NSMutableString *script=[NSMutableString stringWithString:@"umask 022\nALL_OK=1\n"];
    for(NSDictionary *entry in folders) {
        NSString *name=entry[@"Name"];
        if(![name isKindOfClass:NSString.class]||!name.length)continue;
        BOOL ro=[entry[@"ReadOnly"] boolValue];
        NSString *safeName=[name stringByReplacingOccurrencesOfString:@"'" withString:@""];
        safeName=[safeName stringByReplacingOccurrencesOfString:@"/" withString:@"-"];
        NSString *encoded=[name stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLPathAllowedCharacterSet]?:name;
        NSString *url=[NSString stringWithFormat:@"http://10.0.2.2:%u/%@/",port,encoded];
        NSString *mp=[NSString stringWithFormat:@"/Volumes/%@",safeName];
        NSString *roOpt=ro?@"-o rdonly ":@"";
        [script appendFormat:
            @"if ! /sbin/mount | /usr/bin/grep -q 'on %@ '; then\n"
             "  /bin/mkdir -p '%@' && /bin/chmod 755 '%@' 2>/dev/null || true\n"
             "  /sbin/mount_webdav -S %@'%@' '%@' || /sbin/mount_webdav %@'%@' '%@' || ALL_OK=0\n"
             "fi\n", mp, mp, mp, roOpt, url, mp, roOpt, url, mp];
    }
    [script appendString:@"[ \"$ALL_OK\" = \"1\" ]\n"];
    __weak VIMSession *weakSelf=self;
    [self.guestAgent connectWithCompletion:^(NSError *connErr){
        VIMSession *connSession=weakSelf;
        if(!connSession||!connSession.task.running||connErr){
            if(connSession){
                connSession.sharedFoldersMountInFlight=NO;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_main_queue(),^{
                    VIMSession *r=weakSelf;if(r&&r.task.running)[r mountSharedFoldersForBoot:boot];
                });
            }
            return;
        }
        [connSession.guestAgent runExecutable:@"/bin/sh" arguments:@[@"-c",script] timeout:25 completion:^(NSDictionary *res,NSError *err){
            VIMSession *s=weakSelf;if(!s)return;
            s.sharedFoldersMountInFlight=NO;
            if(!err&&[res[@"exitcode"] isEqual:@0]) {
                s.sharedFoldersMountedBoot=boot;
                [s.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Mounted %lu shared folder(s) via WebDAV (port %u)\n",(unsigned long)folders.count,port] dataUsingEncoding:NSUTF8StringEncoding]];
            } else {
                NSString *se=res[@"stderr"]?[[NSString alloc] initWithData:res[@"stderr"] encoding:NSUTF8StringEncoding]:@"";
                [s.log writeData:[[NSString stringWithFormat:@"\n[Virtual Intel Mac] Shared folder mount retry pending (exit=%@ err=%@ stderr=%@)\n",res[@"exitcode"]?:@(-1),err.localizedDescription?:@"",se?:@""] dataUsingEncoding:NSUTF8StringEncoding]];
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_main_queue(),^{
                    VIMSession *r=weakSelf;if(r&&r.task.running&&![r.sharedFoldersMountedBoot isEqualToString:boot])[r mountSharedFoldersForBoot:boot];
                });
            }
        }];
    }];
}
@end
