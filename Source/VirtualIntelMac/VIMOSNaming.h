#import <Foundation/Foundation.h>
/// Desktop graphics architecture, deliberately independent of whether the
/// account/installer automation backend supports this guest version.
NS_INLINE BOOL VIMGuestUsesOpenGLDesktop(NSString *guest) {
    return [@[@"tiger",@"leopard",@"snowleopard",@"lion",@"mountainlion",@"mavericks",@"yosemite",@"elcapitan",@"sierra",@"highsierra"] containsObject:guest?:@""];
}
NS_INLINE BOOL VIMGuestSupportsTLSFix(NSString *guest) {
    // macOS 10.14 Mojave+ natively supports modern TLS 1.3/1.2 and modern roots (nscurl/curl/Safari 14).
    // Legacy guests 10.4-10.13 lack modern TLS 1.3/ciphers and/or ISRG Root X1 and auto-provision TLSFix.
    return [@[@"tiger",@"leopard",@"snowleopard",@"lion",@"mountainlion",@"mavericks",@"yosemite",@"elcapitan",@"sierra",@"highsierra"] containsObject:guest?:@""];
}
NS_INLINE BOOL VIMTLSFixEnabled(NSDictionary *configuration) {
    NSString *guest=configuration[@"Guest"];
    if(!VIMGuestSupportsTLSFix(guest))return NO;
    id value=configuration[@"TLSFixEnabled"];
    return value?[value boolValue]:YES;
}
NS_INLINE NSString *VIMOperatingSystemName(NSString *guest) {
    if([@[@"tiger",@"leopard",@"snowleopard",@"lion"] containsObject:guest?:@""])return @"Mac OS X";
    if([@[@"mountainlion",@"mavericks",@"yosemite",@"elcapitan"] containsObject:guest?:@""])return @"OS X";
    return @"macOS";
}
