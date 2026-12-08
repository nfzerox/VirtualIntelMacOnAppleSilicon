#import "VIMSnapshotWindow.h"
#import "VIMSnapshotManager.h"
#import "VIMSession.h"
#import "VIMAlerts.h"
#import "VIMLocalization.h"

static NSMutableDictionary<NSString *, VIMSnapshotWindow *> *VIMOpenSnapshotWindows(void) {
    static NSMutableDictionary<NSString *, VIMSnapshotWindow *> *map;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ map=[NSMutableDictionary dictionary]; });
    return map;
}

@interface VIMSnapshotWindow () <NSOutlineViewDataSource, NSOutlineViewDelegate, NSWindowDelegate>
@property (strong) VIMMachine *machine;
@property (strong) NSArray<VIMSnapshot *> *roots;
@property (strong) NSOutlineView *outline;
@property (strong) NSTextField *statusLabel;
@property (strong) NSProgressIndicator *spinner;
@property (strong) NSButton *takeButton;
@property (strong) NSButton *restoreButton;
@property (strong) NSButton *editButton;
@property (strong) NSButton *deleteButton;
@property (strong) NSDateFormatter *dateFormatter;
@property (assign) BOOL busy;
@end

@implementation VIMSnapshotWindow

+ (void)showForMachine:(VIMMachine *)machine {
    NSString *key=machine.URL.URLByResolvingSymlinksInPath.path;
    VIMSnapshotWindow *existing=VIMOpenSnapshotWindows()[key];
    if(existing) {
        existing.machine=machine;
        [existing reloadTree];
        [existing.window makeKeyAndOrderFront:nil];
        return;
    }
    VIMSnapshotWindow *controller=[[self alloc] initWithMachine:machine];
    VIMOpenSnapshotWindows()[key]=controller;
    [controller.window makeKeyAndOrderFront:nil];
}

- (instancetype)initWithMachine:(VIMMachine *)machine {
    NSWindow *window=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,580,420)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    if((self=[super initWithWindow:window])) {
        self.machine=machine;
        self.dateFormatter=[NSDateFormatter new];
        self.dateFormatter.dateStyle=NSDateFormatterMediumStyle;
        self.dateFormatter.timeStyle=NSDateFormatterShortStyle;
        window.releasedWhenClosed=NO;window.delegate=self;window.windowController=self;
        window.minSize=NSMakeSize(500,320);
        window.title=[NSString stringWithFormat:VIMLocalized(@"snapshots.window-title", @"“%@” Snapshots"),machine.name];
        window.tabbingMode=NSWindowTabbingModeDisallowed;

        NSView *content=window.contentView;
        self.outline=[NSOutlineView new];
        self.outline.headerView=nil;
        self.outline.rowHeight=44;
        self.outline.indentationPerLevel=18;
        self.outline.allowsEmptySelection=YES;
        self.outline.allowsMultipleSelection=NO;
        self.outline.usesAlternatingRowBackgroundColors=YES;
        self.outline.dataSource=self;
        self.outline.delegate=self;
        NSTableColumn *column=[[NSTableColumn alloc] initWithIdentifier:@"Snapshot"];
        column.resizingMask=NSTableColumnAutoresizingMask;
        [self.outline addTableColumn:column];
        self.outline.outlineTableColumn=column;

        NSScrollView *scroll=[NSScrollView new];
        scroll.borderType=NSBezelBorder;
        scroll.hasVerticalScroller=YES;
        scroll.autohidesScrollers=YES;
        scroll.documentView=self.outline;
        scroll.translatesAutoresizingMaskIntoConstraints=NO;

        self.spinner=[NSProgressIndicator new];
        self.spinner.style=NSProgressIndicatorStyleSpinning;
        self.spinner.controlSize=NSControlSizeSmall;
        self.spinner.displayedWhenStopped=NO;
        self.spinner.translatesAutoresizingMaskIntoConstraints=NO;

        self.statusLabel=[NSTextField wrappingLabelWithString:@""];
        self.statusLabel.font=[NSFont systemFontOfSize:12];
        self.statusLabel.textColor=NSColor.secondaryLabelColor;
        self.statusLabel.translatesAutoresizingMaskIntoConstraints=NO;

        self.takeButton=[NSButton buttonWithTitle:VIMLocalized(@"snapshots.take-snapshot", @"Take Snapshot…") target:self action:@selector(takeSnapshot:)];
        self.takeButton.keyEquivalent=@"\r";
        self.restoreButton=[NSButton buttonWithTitle:VIMLocalized(@"snapshots.restore", @"Restore") target:self action:@selector(restoreSelected:)];
        self.editButton=[NSButton buttonWithTitle:VIMLocalized(@"snapshots.edit", @"Edit…") target:self action:@selector(editSelected:)];
        self.deleteButton=[NSButton buttonWithTitle:VIMLocalized(@"snapshots.delete", @"Delete…") target:self action:@selector(deleteSelected:)];

        NSStackView *statusRow=[NSStackView stackViewWithViews:@[self.spinner,self.statusLabel]];
        statusRow.spacing=8;statusRow.alignment=NSLayoutAttributeCenterY;
        statusRow.translatesAutoresizingMaskIntoConstraints=NO;

        NSView *spacer=[NSView new];
        [spacer setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        NSStackView *buttons=[NSStackView stackViewWithViews:@[self.deleteButton,self.editButton,spacer,self.restoreButton,self.takeButton]];
        buttons.spacing=10;buttons.alignment=NSLayoutAttributeCenterY;
        buttons.translatesAutoresizingMaskIntoConstraints=NO;

        [content addSubview:scroll];
        [content addSubview:statusRow];
        [content addSubview:buttons];

        [NSLayoutConstraint activateConstraints:@[
            [scroll.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:20],
            [scroll.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-20],
            [scroll.topAnchor constraintEqualToAnchor:content.topAnchor constant:20],
            [scroll.bottomAnchor constraintEqualToAnchor:statusRow.topAnchor constant:-12],
            [statusRow.leadingAnchor constraintEqualToAnchor:scroll.leadingAnchor],
            [statusRow.trailingAnchor constraintEqualToAnchor:scroll.trailingAnchor],
            [statusRow.bottomAnchor constraintEqualToAnchor:buttons.topAnchor constant:-12],
            [buttons.leadingAnchor constraintEqualToAnchor:scroll.leadingAnchor],
            [buttons.trailingAnchor constraintEqualToAnchor:scroll.trailingAnchor],
            [buttons.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-18]
        ]];

        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(stateChanged:) name:@"VIMLibraryChanged" object:nil];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(stateChanged:) name:@"VIMSnapshotsChanged" object:nil];

        [self reloadTree];
        [window center];
    }
    return self;
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)windowWillClose:(NSNotification *)notification {
    [VIMOpenSnapshotWindows() removeObjectForKey:self.machine.URL.URLByResolvingSymlinksInPath.path];
}

- (void)stateChanged:(NSNotification *)notification {
    [self reloadTree];
}

- (nullable VIMSnapshot *)selectedSnapshot {
    NSInteger row=self.outline.selectedRow;
    if(row<0)return nil;
    id item=[self.outline itemAtRow:row];
    return [item isKindOfClass:VIMSnapshot.class]?(VIMSnapshot *)item:nil;
}

- (void)reloadTree {
    NSString *selectedID=[self selectedSnapshot].identifier;
    self.roots=[VIMSnapshotManager treeForMachineURL:self.machine.URL currentIdentifier:NULL];
    [self.outline reloadData];
    [self.outline expandItem:nil expandChildren:YES];
    if(selectedID.length) {
        for(NSInteger row=0;row<self.outline.numberOfRows;row++) {
            VIMSnapshot *item=[self.outline itemAtRow:row];
            if([item.identifier isEqual:selectedID]) {
                [self.outline selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)row] byExtendingSelection:NO];
                break;
            }
        }
    }
    [self updateControls];
}

- (void)updateControls {
    BOOL running=[VIMSession isRunningMachine:self.machine];
    BOOL canMutate=!running && !self.busy && ![VIMSnapshotManager isBusyForPackage:self.machine.URL];
    VIMSnapshot *selected=[self selectedSnapshot];
    self.takeButton.enabled=canMutate;
    self.restoreButton.enabled=canMutate && selected!=nil;
    self.deleteButton.enabled=canMutate && selected!=nil;
    self.editButton.enabled=!self.busy && selected!=nil;
    if(self.busy) {
        [self.spinner startAnimation:nil];
    } else {
        [self.spinner stopAnimation:nil];
        if(running)self.statusLabel.stringValue=VIMLocalized(@"snapshots.shut-down-to-manage", @"Shut down this virtual Mac to take, restore, or delete snapshots.");
        else if(!self.roots.count)self.statusLabel.stringValue=VIMLocalized(@"snapshots.empty-hint", @"No snapshots yet. Take a snapshot to save the current disk and firmware state, or branch from any earlier snapshot.");
        else self.statusLabel.stringValue=VIMLocalized(@"snapshots.branch-hint", @"Restoring an earlier snapshot makes it the parent for new snapshots, letting you branch and compare states.");
    }
}

#pragma mark - NSOutlineViewDataSource & Delegate

- (NSInteger)outlineView:(NSOutlineView *)outlineView numberOfChildrenOfItem:(id)item {
    if(!item)return (NSInteger)self.roots.count;
    return (NSInteger)((VIMSnapshot *)item).children.count;
}

- (id)outlineView:(NSOutlineView *)outlineView child:(NSInteger)index ofItem:(id)item {
    if(!item)return self.roots[(NSUInteger)index];
    return ((VIMSnapshot *)item).children[(NSUInteger)index];
}

- (BOOL)outlineView:(NSOutlineView *)outlineView isItemExpandable:(id)item {
    return ((VIMSnapshot *)item).children.count>0;
}

- (NSView *)outlineView:(NSOutlineView *)outlineView viewForTableColumn:(NSTableColumn *)tableColumn item:(id)item {
    VIMSnapshot *snap=(VIMSnapshot *)item;
    NSTableCellView *cell=[NSTableCellView new];
    NSImage *symbol=[NSImage imageWithSystemSymbolName:snap.isCurrent?@"checkmark.circle.fill":@"clock.arrow.circlepath" accessibilityDescription:nil];
    NSImageView *icon=[NSImageView imageViewWithImage:symbol];
    icon.contentTintColor=snap.isCurrent?NSColor.systemGreenColor:NSColor.secondaryLabelColor;
    [icon.widthAnchor constraintEqualToConstant:18].active=YES;
    [icon.heightAnchor constraintEqualToConstant:18].active=YES;

    NSTextField *title=[NSTextField labelWithString:snap.name];
    title.font=[NSFont systemFontOfSize:13 weight:snap.isCurrent?NSFontWeightSemibold:NSFontWeightMedium];
    title.lineBreakMode=NSLineBreakByTruncatingTail;

    NSString *dateText=[self.dateFormatter stringFromDate:snap.createdAt];
    NSString *detailText=snap.notes.length?[NSString stringWithFormat:@"%@ — %@",dateText,snap.notes]:dateText;
    NSTextField *subtitle=[NSTextField labelWithString:detailText];
    subtitle.font=[NSFont systemFontOfSize:11];
    subtitle.textColor=NSColor.secondaryLabelColor;
    subtitle.lineBreakMode=NSLineBreakByTruncatingTail;

    NSStackView *titleRow=nil;
    if(snap.isCurrent) {
        NSTextField *badge=[NSTextField labelWithString:VIMLocalized(@"snapshots.current-badge", @"Current")];
        badge.font=[NSFont systemFontOfSize:10 weight:NSFontWeightSemibold];
        badge.textColor=NSColor.systemGreenColor;
        [badge setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
        titleRow=[NSStackView stackViewWithViews:@[title,badge]];titleRow.spacing=6;titleRow.alignment=NSLayoutAttributeFirstBaseline;
    }
    NSStackView *textStack=[NSStackView stackViewWithViews:@[titleRow?:title,subtitle]];
    textStack.orientation=NSUserInterfaceLayoutOrientationVertical;textStack.alignment=NSLayoutAttributeLeading;textStack.spacing=2;

    NSStackView *row=[NSStackView stackViewWithViews:@[icon,textStack]];
    row.spacing=8;row.alignment=NSLayoutAttributeCenterY;row.translatesAutoresizingMaskIntoConstraints=NO;
    [cell addSubview:row];
    [NSLayoutConstraint activateConstraints:@[
        [row.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor constant:2],
        [row.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor constant:-8],
        [row.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor]
    ]];
    cell.textField=title;
    return cell;
}

- (void)outlineViewSelectionDidChange:(NSNotification *)notification {
    [self updateControls];
}

#pragma mark - Actions

- (void)presentSnapshotFormTitle:(NSString *)title confirmTitle:(NSString *)confirmTitle initialName:(NSString *)initialName initialNotes:(NSString *)initialNotes completion:(void (^)(NSString *name, NSString *notes))completion {
    NSAlert *alert=[NSAlert new];
    alert.messageText=title;
    [alert addButtonWithTitle:confirmTitle];
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];

    NSTextField *nameField=[[NSTextField alloc] initWithFrame:NSMakeRect(0,0,320,24)];
    nameField.stringValue=initialName?:@"";
    nameField.placeholderString=VIMLocalized(@"snapshots.name-placeholder", @"Snapshot name");
    NSTextField *notesField=[[NSTextField alloc] initWithFrame:NSMakeRect(0,0,320,24)];
    notesField.stringValue=initialNotes?:@"";
    notesField.placeholderString=VIMLocalized(@"snapshots.notes-placeholder", @"Optional notes");

    NSStackView *form=[NSStackView stackViewWithViews:@[
        [NSTextField labelWithString:VIMLocalized(@"settings.name", @"Name:")],nameField,
        [NSTextField labelWithString:VIMLocalized(@"snapshots.notes-label", @"Notes:")],notesField]];
    form.orientation=NSUserInterfaceLayoutOrientationVertical;form.alignment=NSLayoutAttributeLeading;form.spacing=6;
    form.frame=NSMakeRect(0,0,320,104);
    [nameField.widthAnchor constraintEqualToConstant:320].active=YES;
    [notesField.widthAnchor constraintEqualToConstant:320].active=YES;
    alert.accessoryView=form;

    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response!=NSAlertFirstButtonReturn)return;
        completion(nameField.stringValue,notesField.stringValue);
    });
}

- (void)takeSnapshot:(id)sender {
    NSString *defaultName=[NSString stringWithFormat:VIMLocalized(@"snapshots.default-name", @"Snapshot %@"),[self.dateFormatter stringFromDate:[NSDate date]]];
    [self presentSnapshotFormTitle:VIMLocalized(@"snapshots.take-snapshot-title", @"Take Snapshot")
                      confirmTitle:VIMLocalized(@"snapshots.take", @"Take Snapshot")
                       initialName:defaultName initialNotes:@"" completion:^(NSString *name, NSString *notes) {
        NSURL *qemuImg=[VIMSnapshotManager defaultQemuImageURL];
        self.busy=YES;self.statusLabel.stringValue=VIMLocalized(@"snapshots.creating-status", @"Creating snapshot…");[self updateControls];
        [VIMSnapshotManager createSnapshotForMachine:self.machine name:name notes:notes qemuImage:qemuImg completion:^(VIMSnapshot *snapshot, NSError *error) {
            self.busy=NO;
            if(error)VIMPresentError(error,self.window);
            [self reloadTree];
        }];
    }];
}

- (void)restoreSelected:(id)sender {
    VIMSnapshot *snap=[self selectedSnapshot];if(!snap)return;
    NSAlert *alert=[NSAlert new];
    alert.messageText=[NSString stringWithFormat:VIMLocalized(@"snapshots.restore-confirm-title", @"Restore “%@”?"),snap.name];
    alert.informativeText=VIMLocalized(@"snapshots.restore-confirm-detail", @"Any changes made since your last snapshot will be discarded. Take a snapshot first if you want to keep the current state.");
    [alert addButtonWithTitle:VIMLocalized(@"snapshots.restore", @"Restore")];
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response!=NSAlertFirstButtonReturn)return;
        NSURL *qemuImg=[VIMSnapshotManager defaultQemuImageURL];
        self.busy=YES;self.statusLabel.stringValue=VIMLocalized(@"snapshots.restoring-status", @"Restoring snapshot…");[self updateControls];
        [VIMSnapshotManager restoreSnapshot:snap forMachine:self.machine qemuImage:qemuImg completion:^(NSError *error) {
            self.busy=NO;
            if(error)VIMPresentError(error,self.window);
            [self reloadTree];
        }];
    });
}

- (void)editSelected:(id)sender {
    VIMSnapshot *snap=[self selectedSnapshot];if(!snap)return;
    [self presentSnapshotFormTitle:VIMLocalized(@"snapshots.edit-title", @"Edit Snapshot")
                      confirmTitle:VIMLocalized(@"common.save", @"Save")
                       initialName:snap.name initialNotes:snap.notes completion:^(NSString *name, NSString *notes) {
        NSError *error=nil;
        if(![VIMSnapshotManager updateSnapshotIdentifier:snap.identifier name:name notes:notes forMachine:self.machine error:&error])
            VIMPresentError(error,self.window);
        [self reloadTree];
    }];
}

- (void)deleteSelected:(id)sender {
    VIMSnapshot *snap=[self selectedSnapshot];if(!snap)return;
    NSAlert *alert=[NSAlert new];
    alert.messageText=[NSString stringWithFormat:VIMLocalized(@"snapshots.delete-confirm-title", @"Delete snapshot “%@”?"),snap.name];
    alert.informativeText=VIMLocalized(@"snapshots.delete-confirm-detail", @"This snapshot will be permanently deleted. Child snapshots will be preserved and re-attached to its parent.");
    [alert addButtonWithTitle:VIMLocalized(@"common.cancel", @"Cancel")];
    [alert addButtonWithTitle:VIMLocalized(@"snapshots.delete-confirm-action", @"Delete")];
    VIMPresentAlert(alert,self.window,^(NSModalResponse response){
        if(response!=NSAlertSecondButtonReturn)return;
        NSURL *qemuImg=[VIMSnapshotManager defaultQemuImageURL];
        self.busy=YES;self.statusLabel.stringValue=VIMLocalized(@"snapshots.deleting-status", @"Deleting snapshot…");[self updateControls];
        [VIMSnapshotManager deleteSnapshot:snap forMachine:self.machine qemuImage:qemuImg completion:^(NSError *error) {
            self.busy=NO;
            if(error)VIMPresentError(error,self.window);
            [self reloadTree];
        }];
    });
}

@end
