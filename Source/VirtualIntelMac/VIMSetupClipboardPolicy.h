#pragma once
#import <Foundation/Foundation.h>

// A freshly installed OpenGL-era guest (10.4-10.13) stays in the setup
// coordinator for its first desktop boot until the one-time desktop services
// (File Sharing, screen saver preferences) finish, which can take minutes.
// Shared folders and the video bridge already provision during those waits;
// clipboard sharing must too, or it is silently missing until setup completes.
// Returns the console UID and boot identity that authorize the GUI helper, or
// NO when this outcome is not an installed guest's signed-in desktop.
static inline BOOL VIMSetupOutcomeClipboardIdentity(NSDictionary *outcome,NSString *installState,
                                                    NSNumber *__autoreleasing *uid,NSString *__autoreleasing *boot) {
    if(![installState isEqual:@"installed"])return NO;
    if(![@[@"desktop-services-wait",@"file-sharing-busy"] containsObject:outcome[@"Phase"]?:@""])return NO;
    NSDictionary *report=[outcome[@"Report"] isKindOfClass:NSDictionary.class]?outcome[@"Report"]:nil;
    id console=report[@"ConsoleUID"],session=report[@"BootSessionUUID"];
    if(![report[@"DesktopRunning"] isEqual:@YES]||![console isKindOfClass:NSNumber.class]||[console unsignedIntValue]<501||
       ![session isKindOfClass:NSString.class]||![session length])return NO;
    if(uid)*uid=console;
    if(boot)*boot=session;
    return YES;
}
