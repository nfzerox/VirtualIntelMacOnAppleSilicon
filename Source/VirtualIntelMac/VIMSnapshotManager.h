#import <Foundation/Foundation.h>
#import "VIMMachine.h"

NS_ASSUME_NONNULL_BEGIN

@interface VIMSnapshot : NSObject
@property (copy) NSString *identifier;
@property (copy) NSString *parentIdentifier;
@property (copy) NSString *name;
@property (copy) NSString *notes;
@property (strong) NSDate *createdAt;
@property (copy) NSString *tag;
@property (copy) NSString *nvramFile;
@property (assign) BOOL isCurrent;
@property (strong) NSMutableArray<VIMSnapshot *> *children;
@end

@interface VIMSnapshotManager : NSObject
+ (nullable NSURL *)defaultQemuImageURL;
+ (BOOL)hasActiveOperation;
+ (BOOL)isBusyForPackage:(NSURL *)package;
+ (NSArray<VIMSnapshot *> *)snapshotsForMachineURL:(NSURL *)package currentIdentifier:(NSString * _Nullable * _Nullable)currentIdentifier;
+ (NSArray<VIMSnapshot *> *)treeForMachineURL:(NSURL *)package currentIdentifier:(NSString * _Nullable * _Nullable)currentIdentifier;
+ (void)createSnapshotForMachine:(VIMMachine *)machine name:(NSString *)name notes:(NSString *)notes qemuImage:(NSURL *)qemuImage completion:(void (^)(VIMSnapshot * _Nullable snapshot, NSError * _Nullable error))completion;
+ (void)restoreSnapshot:(VIMSnapshot *)snapshot forMachine:(VIMMachine *)machine qemuImage:(NSURL *)qemuImage completion:(void (^)(NSError * _Nullable error))completion;
+ (void)deleteSnapshot:(VIMSnapshot *)snapshot forMachine:(VIMMachine *)machine qemuImage:(NSURL *)qemuImage completion:(void (^)(NSError * _Nullable error))completion;
+ (BOOL)updateSnapshotIdentifier:(NSString *)identifier name:(NSString *)name notes:(NSString *)notes forMachine:(VIMMachine *)machine error:(NSError **)error;
@end

NS_ASSUME_NONNULL_END
