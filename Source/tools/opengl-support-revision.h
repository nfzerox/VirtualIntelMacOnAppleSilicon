#pragma once
#import <Foundation/Foundation.h>

/* Validate library upgrades per guest family. Unchanged guests should not
 * restage their support or restart when another family's engine changes. */
static inline unsigned VIMOpenGLSupportRevision(NSString *guest)
{
    // 14: Tiger's WindowServer answers glGetError and texture tests locally.
    // 15: Tiger presents each window move once, after the flush paints what it exposed.
    // 16: Wire Tiger WindowServer local GL_TEXTURE test/finish and idle drawable connection reuse.
    // 17/14/13: Pre-Mojave back-buffer glFlush skip, GL_TEXTURE_RECTANGLE_ARB /
    //   GL_TEXTURE_CUBE_MAP state queries, and share-group PBO sync (aa5899e3).
    if([guest isEqualToString:@"tiger"])return 17;
    if([guest isEqualToString:@"leopard"]||[guest isEqualToString:@"snowleopard"])return 14;
    return 13;
}
