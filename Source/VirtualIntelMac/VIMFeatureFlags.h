#import <Foundation/Foundation.h>

// Runtime gates for experimental features. Every gate is off unless its
// user-defaults key is set to YES. With a gate off the feature must leave no
// UI behind and the app must behave as 2.2.1 did; settings it stored while it
// was on are left in place but ignored, so turning it back on restores them.
//
//   defaults write com.mac.virtualintelmac VIMEnableSnapshots -bool YES

#define VIM_FEATURE_FLAG(name, key) \
    static inline BOOL name(void) {return [NSUserDefaults.standardUserDefaults boolForKey:key];}

VIM_FEATURE_FLAG(VIMSuspendResumeEnabled, @"VIMEnableSuspendResume")
VIM_FEATURE_FLAG(VIMSnapshotsEnabled, @"VIMEnableSnapshots")
VIM_FEATURE_FLAG(VIMSharedFoldersEnabled, @"VIMEnableSharedFolders")
VIM_FEATURE_FLAG(VIMDragAndDropEnabled, @"VIMEnableDragAndDrop")
VIM_FEATURE_FLAG(VIMPerformanceHUDEnabled, @"VIMEnablePerformanceHUD")
VIM_FEATURE_FLAG(VIMMultipleDisplaysEnabled, @"VIMEnableMultipleDisplays")
VIM_FEATURE_FLAG(VIMMultipleLibrariesEnabled, @"VIMEnableMultipleLibraries")

#undef VIM_FEATURE_FLAG
