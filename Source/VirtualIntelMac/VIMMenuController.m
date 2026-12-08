#import "VIMLocalization.h"
#import "VIMMenuController.h"
#import "VIMFeatureFlags.h"
#import "VIMLibraryViewController.h"
#import "VIMMachine.h"
#import "VIMSession.h"
#import "AppDelegate.h"
#import "VIMSymbolImages.h"
#import "VIMToolbarAppearance.h"

@interface VIMMenuController ()
@property VIMLibraryViewController *library;
@property NSMenu *fileMenu;
@property NSMenu *viewMenu;
@property NSMenuItem *editItem;
@property NSMenu *hostEditMenu;
@property NSMenu *guestEditMenu;
@property NSMenuItem *actionsItem;
@property NSMenuItem *devicesItem;
@property BOOL guestContext;
@end
@implementation VIMMenuController
- (instancetype)initWithLibrary:(VIMLibraryViewController *)library {
    if((self=[super init])) {
        self.library=library;
        NSMenu *main=NSApp.mainMenu;
        NSMenuItem *legacy=VIMMenuItem(main, @"vim.mac");if(legacy)[main removeItem:legacy];
        self.fileMenu=VIMMenuItem(main, @"vim.file").submenu;
        self.fileMenu.autoenablesItems=YES;
        // Do not inherit the document-template menu's Print/Recent sections.
        self.fileMenu.minimumWidth=0;
        self.editItem=VIMMenuItem(main, @"vim.edit");self.hostEditMenu=self.editItem.submenu;
        self.guestEditMenu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"menu.edit", @"Edit")];
        NSArray *editTitles=@[VIMLocalized(@"menu.undo", @"Undo"),VIMLocalized(@"menu.cut", @"Cut"),VIMLocalized(@"menu.copy", @"Copy"),VIMLocalized(@"menu.paste", @"Paste"),VIMLocalized(@"menu.select-all", @"Select All")],*editActions=@[@"undo:",@"cut:",@"copy:",@"paste:",@"selectAll:"],*editKeys=@[@"z",@"x",@"c",@"v",@"a"];
        for(NSUInteger i=0;i<editTitles.count;i++){if(i==1)[self.guestEditMenu addItem:NSMenuItem.separatorItem];[self.guestEditMenu addItemWithTitle:editTitles[i] action:NSSelectorFromString(editActions[i]) keyEquivalent:editKeys[i]];}
        self.guestEditMenu.delegate=self;self.hostEditMenu.delegate=self;
        NSMenuItem *view=VIMMenuItem(main, @"vim.view");
        if(!view){view=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"library.view", @"View") action:nil keyEquivalent:@""];[main insertItem:view atIndex:MIN(3,main.numberOfItems)];}
        view.identifier=@"vim.view";self.viewMenu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"library.view", @"View")];view.submenu=self.viewMenu;
        self.fileMenu.delegate=self;self.viewMenu.delegate=self;
        self.actionsItem=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"menu.actions", @"Actions") action:nil keyEquivalent:@""];self.actionsItem.submenu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"menu.actions", @"Actions")];self.actionsItem.submenu.delegate=self;
        self.devicesItem=[[NSMenuItem alloc] initWithTitle:VIMLocalized(@"menu.devices", @"Devices") action:nil keyEquivalent:@""];self.devicesItem.submenu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"menu.devices", @"Devices")];self.devicesItem.submenu.delegate=self;
        self.actionsItem.identifier=@"vim.actions";self.devicesItem.identifier=@"vim.devices";
        NSInteger index=[main indexOfItem:view]+1;[main insertItem:self.actionsItem atIndex:index];[main insertItem:self.devicesItem atIndex:index+1];
        NSMenu *windows=NSApp.windowsMenu?:VIMMenuItem(main, @"vim.window").submenu;
        if(windows){[windows addItem:NSMenuItem.separatorItem];[windows addItemWithTitle:VIMLocalized(@"menu.library", @"Library") action:@selector(showLibrary:) keyEquivalent:@""].target=NSApp.delegate;}
        for(NSString *name in @[NSWindowDidBecomeKeyNotification,NSWindowDidResignKeyNotification,NSWindowWillCloseNotification,@"VIMLibraryChanged"])
            [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(contextChanged:) name:name object:nil];
        [self refresh];
    }return self;
}
- (void)dealloc {[NSNotificationCenter.defaultCenter removeObserver:self];}
- (NSWindow *)activeWindow {
    NSWindow *window=NSApp.keyWindow;while(window.isSheet)window=window.sheetParent;
    // A real key panel (About, Help search, etc.) is not a guest context. Only
    // use the main window when menu tracking temporarily leaves no key window.
    // Rebuilding remains deferred out of tracking in contextChanged: below.
    return window?:NSApp.mainWindow;
}
- (VIMSession *)session {id controller=self.activeWindow.windowController;return [controller isKindOfClass:VIMSession.class]?controller:nil;}
- (void)contextChanged:(NSNotification *)note {
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(refresh) object:nil];
    // Menu tracking runs a nested run loop. A main-queue block can run inside
    // it and replace the very submenu AppKit is laying out. Wait for normal UI
    // dispatch before rebuilding any menu hierarchy.
    [self performSelector:@selector(refresh) withObject:nil afterDelay:0 inModes:@[NSDefaultRunLoopMode]];
}
- (NSMenuItem *)add:(NSString *)title action:(SEL)action key:(NSString *)key to:(NSMenu *)menu target:(id)target {
    NSMenuItem *item=[menu addItemWithTitle:title action:action keyEquivalent:key];item.target=target;return item;
}
- (void)refresh {
    VIMSession *session=self.session;BOOL guest=session!=nil;self.guestContext=guest;
    NSMenu *edit=guest?self.guestEditMenu:self.hostEditMenu;
    if(self.editItem.submenu!=edit)self.editItem.submenu=edit;
    // Keep the menu bar stable across library, creation and guest windows.
    // A non-guest context has no retained session targets or actionable items.
    self.actionsItem.hidden=self.devicesItem.hidden=NO;
    [self buildGuestMenus:session];
    [self.fileMenu removeAllItems];
    if(!guest) {
        [self add:VIMLocalized(@"menu.new-virtual-intel-mac", @"New Virtual Intel Mac…") action:@selector(newMac:) key:@"n" to:self.fileMenu target:NSApp.delegate];
        [self add:VIMLocalized(@"menu.open-virtual-intel-mac", @"Open Virtual Intel Mac…") action:@selector(openExistingMac:) key:@"o" to:self.fileMenu target:self.library];
        VIMMachine *selected=self.library.selectedMachine;
        if(selected&&self.activeWindow==self.library.view.window) {
            [self.fileMenu addItem:NSMenuItem.separatorItem];
            NSMenuItem *remove=[self add:[NSString stringWithFormat:VIMLocalized(@"library.remove.named", @"Remove “%@”"),selected.name] action:@selector(removeSelectedMachine:) key:@"" to:self.fileMenu target:self.library];remove.enabled=![VIMSession isRunningMachine:selected];
        }
        [self.fileMenu addItem:NSMenuItem.separatorItem];
    }
    [self add:VIMLocalized(@"menu.close-window", @"Close Window") action:@selector(performClose:) key:@"w" to:self.fileMenu target:nil];
    [self.viewMenu removeAllItems];
    if(guest) {
        NSMenuItem *full=[self add:(self.activeWindow.styleMask&NSWindowStyleMaskFullScreen)?VIMLocalized(@"menu.exit-full-screen", @"Exit Full Screen"):VIMLocalized(@"menu.enter-full-screen", @"Enter Full Screen") action:@selector(toggleFullScreen:) key:@"f" to:self.viewMenu target:self.activeWindow];full.keyEquivalentModifierMask=NSEventModifierFlagControl|NSEventModifierFlagCommand;
        NSMenuItem *hideMenuBar=[self add:VIMLocalized(@"menu.hide-menu-bar-in-full-screen", @"Hide Menu Bar in Full Screen") action:@selector(toggleHideMenuBarInFullScreen:) key:@"" to:self.viewMenu target:self];
        hideMenuBar.state=[NSUserDefaults.standardUserDefaults boolForKey:@"VIMHideMenuBarInFullScreen"]?NSControlStateValueOn:NSControlStateValueOff;
        [self.viewMenu addItem:NSMenuItem.separatorItem];
        NSMenuItem *retina=[self.viewMenu addItemWithTitle:session.supportsRetinaDisplay?VIMLocalized(@"ui.retina-resolution", @"Retina Resolution"):VIMLocalized(@"ui.resolution", @"Resolution") action:nil keyEquivalent:@""];retina.identifier=@"vim.resolution";retina.submenu=[NSMenu new];
        for(NSUInteger i=0;i<3;i++) {
            if(i==1&&!session.supportsRetinaDisplay)continue;
            NSMenuItem *item=[self add:@[VIMLocalized(@"settings.more-space", @"More Space"),VIMLocalized(@"settings.best-for-retina-display", @"Best for Retina display"),VIMLocalized(@"ui.scaled", @"Scaled")][i] action:@selector(changeRetinaMode:) key:@"" to:retina.submenu target:session];item.tag=i;item.state=[session.displayMode isEqual:@[@"space",@"retina",@"scaled"][i]]?NSControlStateValueOn:NSControlStateValueOff;
        }
        NSMenuItem *filter=[self.viewMenu addItemWithTitle:VIMLocalized(@"menu.scaling-filter", @"Scaling Filter") action:nil keyEquivalent:@""];filter.submenu=[NSMenu new];
        for(NSString *value in @[@"nearest",@"linear"]) {
            NSMenuItem *item=[self add:[value isEqual:@"nearest"]?VIMLocalized(@"settings.nearest-neighbor", @"Nearest Neighbor"):VIMLocalized(@"ui.linear", @"Linear") action:@selector(changeDisplayScalingFilter:) key:@"" to:filter.submenu target:session];
            item.representedObject=value;item.state=[session.displayScalingFilter isEqual:value]?NSControlStateValueOn:NSControlStateValueOff;
        }
        [self.viewMenu addItem:NSMenuItem.separatorItem];
        if(VIMPerformanceHUDEnabled()) {
            NSMenuItem *perf=[self add:VIMLocalized(@"menu.performance-monitor", @"Performance Monitor") action:@selector(togglePerformanceHUD:) key:@"p" to:self.viewMenu target:session];
            perf.keyEquivalentModifierMask=NSEventModifierFlagOption|NSEventModifierFlagCommand;
        }
        [self add:VIMLocalized(@"menu.take-screenshot", @"Take Screenshot…") action:@selector(takeScreenshot:) key:@"" to:self.viewMenu target:session];
    } else {
        for(NSUInteger i=0;i<2;i++){NSMenuItem *item=[self add:i?VIMLocalized(@"menu.compact-view", @"Compact View"):VIMLocalized(@"menu.expanded-view", @"Expanded View") action:@selector(setDensity:) key:@"" to:self.viewMenu target:self];item.tag=i;item.state=self.library.compact==(i==1)?NSControlStateValueOn:NSControlStateValueOff;}
        [self.viewMenu addItem:NSMenuItem.separatorItem];
        NSMenuItem *arrange=[self.viewMenu addItemWithTitle:VIMLocalized(@"menu.arrange-by", @"Arrange By") action:nil keyEquivalent:@""];arrange.submenu=[[NSMenu alloc] initWithTitle:VIMLocalized(@"menu.arrange-by", @"Arrange By")];
        NSArray *names=@[@"Name",@"Type",@"macOS Release",@"Date Last Opened",@"Date Created",@"Size",@"Tags",@"None"];
        NSArray *keys=@[@"1",@"2",@"7",@"3",@"4",@"5",@"6",@"0"];
        for(NSUInteger i=0;i<names.count;i++) {
            if(i==names.count-1)[arrange.submenu addItem:NSMenuItem.separatorItem];
            NSMenuItem *item=[self add:VIMLocalizedLabel(names[i]) action:@selector(arrange:) key:keys[i] to:arrange.submenu target:self];
            item.keyEquivalentModifierMask=NSEventModifierFlagControl|NSEventModifierFlagCommand;item.representedObject=names[i];item.state=[self.library.arrangement isEqual:names[i]]?NSControlStateValueOn:NSControlStateValueOff;
        }
    }
    [self.viewMenu addItem:NSMenuItem.separatorItem];
    NSMenuItem *compact=[self add:VIMLocalized(@"vimmenucontroller.compact-toolbar", @"Compact Toolbar") action:@selector(toggleCompactToolbar:) key:@"" to:self.viewMenu target:self];
    compact.state=VIMCompactToolbarEnabled()?NSControlStateValueOn:NSControlStateValueOff;
    NSMenuItem *toolbar=[self add:self.activeWindow.toolbar.visible?VIMLocalized(@"menu.hide-toolbar", @"Hide Toolbar"):VIMLocalized(@"menu.show-toolbar", @"Show Toolbar") action:@selector(toggleToolbarShown:) key:@"t" to:self.viewMenu target:self];
    toolbar.keyEquivalentModifierMask=NSEventModifierFlagOption|NSEventModifierFlagCommand;
}
- (void)toggleHideMenuBarInFullScreen:(id)sender {
    NSUserDefaults *defaults=NSUserDefaults.standardUserDefaults;
    [defaults setBool:![defaults boolForKey:@"VIMHideMenuBarInFullScreen"] forKey:@"VIMHideMenuBarInFullScreen"];
    [VIMSession fullScreenMenuBarPreferenceChanged];
    [NSNotificationCenter.defaultCenter postNotificationName:@"VIMFullScreenMenuBarPreferenceChanged" object:nil];
    [self refresh];
}
- (void)toggleCompactToolbar:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:!VIMCompactToolbarEnabled() forKey:@"VIMCompactToolbar"];
    for(NSWindow *window in NSApp.windows)if(VIMUsesUnifiedToolbar(window)) {
        // AppKit caches custom/group view metrics when inserting toolbar items.
        // Recreate them in the new style rather than retaining clipped frames.
        NSToolbar *toolbar=window.toolbar;
        NSArray *identifiers=[toolbar.items valueForKey:@"itemIdentifier"];
        while(toolbar.items.count)[toolbar removeItemAtIndex:toolbar.items.count-1];
        VIMApplyToolbarAppearance(window);
        for(NSUInteger i=0;i<identifiers.count;i++)[toolbar insertItemWithItemIdentifier:identifiers[i] atIndex:i];
        [window.contentView.superview layoutSubtreeIfNeeded];
    }
    [self contextChanged:nil];
}
- (void)toggleToolbarShown:(id)sender {
    [self.activeWindow toggleToolbarShown:sender];[self refresh];
}
- (void)buildGuestMenus:(VIMSession *)session {
    NSMenu *actions=self.actionsItem.submenu,*devices=self.devicesItem.submenu;[actions removeAllItems];[devices removeAllItems];
    actions.autoenablesItems=devices.autoenablesItems=session!=nil;
    NSArray *titles=@[VIMLocalized(@"library.start", @"Start"),VIMLocalized(@"menu.suspend", @"Suspend"),VIMLocalized(@"menu.discard-saved-state", @"Discard Saved State…"),VIMLocalized(@"menu.shut-down", @"Shut Down"),VIMLocalized(@"menu.stop", @"Stop…"),VIMLocalized(@"menu.reset", @"Reset…")],*selectors=@[@"startAgain:",@"suspendMachine:",@"discardSavedState:",@"shutdown:",@"forceStop:",@"resetMachine:"];
    NSArray *symbols=@[@"power",@"pause.circle",@"trash",@"power.circle",@"stop.fill",@"arrow.counterclockwise"];
    BOOL suspendResume=VIMSuspendResumeEnabled();
    for(NSUInteger i=0;i<titles.count;i++) {
        if(!suspendResume&&[@[@"suspendMachine:",@"discardSavedState:"] containsObject:selectors[i]])continue;
        if([@[@"suspendMachine:",@"shutdown:",@"forceStop:"] containsObject:selectors[i]])[actions addItem:NSMenuItem.separatorItem];
        NSMenuItem *item=[self add:titles[i] action:NSSelectorFromString(selectors[i]) key:@"" to:actions target:session];item.image=VIMSystemSymbolImage(symbols[i],titles[i]);item.enabled=session!=nil;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
        if(@available(macOS 27.0,*))item.preferredImageVisibility=NSMenuItemImageVisibilityVisible;
#endif
    }
    [actions addItem:NSMenuItem.separatorItem];
    NSMenuItem *apps=[self add:VIMLocalized(@"menu.download-apps", @"Download Apps…") action:@selector(downloadApps:) key:@"" to:actions target:session];
    apps.image=VIMAppsSymbolImage();apps.enabled=session!=nil;
    [actions addItem:NSMenuItem.separatorItem];
    NSMenuItem *snapshots=nil;
    if(VIMSnapshotsEnabled()) {
        snapshots=[self add:VIMLocalized(@"menu.snapshots", @"Snapshots…") action:@selector(showSnapshots:) key:@"" to:actions target:session];
        snapshots.image=[NSImage imageWithSystemSymbolName:@"clock.arrow.circlepath" accessibilityDescription:nil];snapshots.enabled=session!=nil;
    }
    NSMenuItem *configure=[self add:VIMLocalized(@"library.configure", @"Configure…") action:@selector(configureMachine:) key:@"" to:actions target:session];configure.image=[NSImage imageWithSystemSymbolName:@"gearshape" accessibilityDescription:nil];configure.enabled=session!=nil;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if(@available(macOS 27.0,*)){configure.preferredImageVisibility=NSMenuItemImageVisibilityVisible;snapshots.preferredImageVisibility=NSMenuItemImageVisibilityVisible;apps.preferredImageVisibility=NSMenuItemImageVisibilityVisible;}
#endif
    for(NSString *name in @[@"Network",@"Sound Output",@"Microphone",@"Camera",@"CD/DVD",@"USB",@"Sharing",@"Keyboard"]) {
        NSMenuItem *item=[devices addItemWithTitle:VIMLocalizedLabel(name) action:nil keyEquivalent:@""];
        if(!session) {
            item.enabled=NO;item.submenu=[NSMenu new];item.submenu.autoenablesItems=NO;
            NSMenuItem *placeholder=[item.submenu addItemWithTitle:VIMLocalized(@"menu.no-virtual-mac-selected", @"No Virtual Mac Selected") action:nil keyEquivalent:@""];placeholder.enabled=NO;
            continue;
        }
        if(![name isEqual:@"Sharing"]){item.submenu=[session deviceMenuForKind:name];continue;}
        item.submenu=[NSMenu new];[self add:VIMLocalized(@"menu.file-sharing", @"File Sharing…") action:@selector(showSharingSettings:) key:@"" to:item.submenu target:session];[self add:VIMLocalized(@"menu.remote-login", @"Remote Login…") action:@selector(showSSHSettings:) key:@"" to:item.submenu target:session];
    }
}
- (void)menuNeedsUpdate:(NSMenu *)menu {
    // Context changes rebuild the menus before tracking. Replacing every menu
    // while AppKit sizes a tracked submenu leaves stale blank section space.
    VIMSession *session=self.session;
    for(NSMenuItem *item in menu.itemArray)if(session&&item.target==session)
        item.enabled=[session validateMenuItem:item];
}
- (void)menuWillOpen:(NSMenu *)menu {[self.session releaseGuestKeys];}
- (void)setDensity:(NSMenuItem *)sender {[self.library setDensityFromMenu:sender];[self contextChanged:nil];}
- (void)arrange:(NSMenuItem *)sender {[self.library arrangeFromMenu:sender];[self contextChanged:nil];}
- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if(item.action==@selector(toggleCompactToolbar:)){item.state=VIMCompactToolbarEnabled()?NSControlStateValueOn:NSControlStateValueOff;return YES;}
    if(item.action==@selector(toggleToolbarShown:)){item.title=self.activeWindow.toolbar.visible?VIMLocalized(@"menu.hide-toolbar", @"Hide Toolbar"):VIMLocalized(@"menu.show-toolbar", @"Show Toolbar");return self.activeWindow.toolbar!=nil;}
    if(item.action==@selector(setDensity:)||item.action==@selector(arrange:))return self.activeWindow==self.library.view.window;
    return YES;
}
@end
