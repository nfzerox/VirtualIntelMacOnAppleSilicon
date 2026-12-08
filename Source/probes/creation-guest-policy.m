#import "../VirtualIntelMac/VIMGuestFamilies.h"
#include <assert.h>
int main(void) { @autoreleasepool {
    NSArray *guests=VIMSupportedGuests();
    assert(guests.count==18&&[guests.firstObject isEqual:@"tiger"]&&[guests.lastObject isEqual:@"tahoe"]);
    assert([guests containsObject:@"monterey"]);
    assert((guests.count+2)/3==6); // Three chronological columns.
    puts("PASS every supported guest, Tiger–Tahoe, is offered at creation");
    return 0;
} }
