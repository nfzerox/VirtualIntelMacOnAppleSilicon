#ifndef VIM_OPENGL_SUPPORT_REVISION_H
#define VIM_OPENGL_SUPPORT_REVISION_H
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
    // 15 (Leopard): ship PR #65's GLEngine, renderer memory in bytes (4051c8cb).
    // 14 (Lion): rectangle texture levels above 0 answer 0 (c6f6c966).
    // 18: all shipped OpenGL guests advertise their available render-only flush entry points.
    if([guest isEqualToString:@"tiger"])return 18;
    if([guest isEqualToString:@"leopard"])return 18;
    if([guest isEqualToString:@"snowleopard"])return 18;
    if([guest isEqualToString:@"lion"])return 18;
    if([guest isEqualToString:@"mountainlion"])return 18;
    if([guest isEqualToString:@"mavericks"])return 18;
    if([guest isEqualToString:@"yosemite"])return 18;
    if([guest isEqualToString:@"elcapitan"])return 18;
    if([guest isEqualToString:@"sierra"])return 18;
    if([guest isEqualToString:@"highsierra"])return 18;
    if([guest isEqualToString:@"mojave"])return 18;
    return 18;
}
#endif
