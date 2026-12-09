#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN
/// Bounded, redacted host/app records. Never includes disks, NVRAM or screenshots.
@interface VIMDiagnostics : NSObject
+ (void)exportFromWindow:(nullable NSWindow *)window;
/// Same bounded exporter for the development harness. Call off the main thread.
/// Replacing an existing destination requires caller confirmation first.
+ (BOOL)writeArchiveToURL:(NSURL *)destination library:(NSURL *)library error:(NSError **)error;
/// Exports the given VM packages; nil exports the `library` folder's.
+ (BOOL)writeArchiveToURL:(NSURL *)destination library:(NSURL *)library machines:(nullable NSArray<NSURL *> *)machines
                    error:(NSError **)error;
/// Every VM package the library window lists, wherever it is stored.
+ (NSArray<NSURL *> *)knownMachineURLs;
@end
NS_ASSUME_NONNULL_END
