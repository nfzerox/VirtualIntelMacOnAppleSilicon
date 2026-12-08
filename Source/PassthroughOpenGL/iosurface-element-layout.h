/* Native single-plane IOSurface formats carried by the import protocol.
 * No pixel conversion: host CGL retains the requested sampling semantics. */
#ifndef VIM_IOSURFACE_ELEMENT_LAYOUT_H
#define VIM_IOSURFACE_ELEMENT_LAYOUT_H
#include <OpenGL/gl.h>
static unsigned DGIOSurfaceElementBytes(unsigned internal)
{
    switch(internal){
    case GL_RGB:case GL_RGB8:case GL_RGBA:case GL_RGBA8:case 0x822c:return 4; /* GL_RG16 */
    case GL_LUMINANCE:case GL_LUMINANCE8:case 0x1903:case 0x8229:return 1; /* GL_RED / GL_R8 */
    case GL_LUMINANCE_ALPHA:case GL_LUMINANCE8_ALPHA8:case 0x8227:case 0x822b:case 0x822a:return 2; /* GL_RG / GL_RG8 / GL_R16 */
    case 0x881a:return 8; /* GL_RGBA16F_ARB, native RGhA */
    case 0x8814:return 16; /* GL_RGBA32F_ARB, native RGfA */
    default:return 0;
    }
}
static unsigned DGIOSurfacePixelFormat(unsigned bytes)
{
    switch(bytes){
    case 1:return 0x4c303038;case 2:return 0x32433038;
    case 8:return 0x52476841;case 16:return 0x52476641;
    default:return 0x42475241;
    }
}
static unsigned DGIOSurfaceGLFormat(unsigned bytes)
{ return bytes==1?GL_LUMINANCE:bytes==2?GL_LUMINANCE_ALPHA:bytes>4?GL_RGBA:GL_BGRA; }
static unsigned DGIOSurfaceInternalGLFormat(unsigned internal)
{
    if(internal==0x1903||internal==0x8229||internal==0x822a)return 0x1903; /* GL_RED */
    if(internal==0x8227||internal==0x822b||internal==0x822c)return 0x8227; /* GL_RG */
    return DGIOSurfaceGLFormat(DGIOSurfaceElementBytes(internal));
}
static unsigned DGIOSurfaceGLType(unsigned bytes)
{ return bytes<4?GL_UNSIGNED_BYTE:bytes==8?0x140b:bytes==16?GL_FLOAT:GL_UNSIGNED_INT_8_8_8_8_REV; }
static unsigned DGIOSurfaceInternalGLType(unsigned internal)
{
    if(internal==0x822a||internal==0x822c)return GL_UNSIGNED_SHORT; /* GL_R16 / GL_RG16 */
    return DGIOSurfaceGLType(DGIOSurfaceElementBytes(internal));
}
/* Snow's CGLIOSurface.h explicitly permits these native video bindings.
 * RGB_422 exposes raw Cr/Y/Cb channels; YCBCR_422 performs native conversion.
 * The same RGB internal format can therefore describe BGRA4 or packed4222.
 */
static int DGIOSurfacePacked422(unsigned internal,unsigned format,unsigned type)
{
    return (internal==GL_RGB||internal==GL_RGB8)&&
        (format==0x85b9||format==0x8a1f)&&(type==0x85ba||type==0x85bb);
}
static unsigned DGIOSurfaceTransferBytes(unsigned internal,unsigned format,unsigned type)
{
    if(DGIOSurfacePacked422(internal,format,type))return 2;
    unsigned bytes=DGIOSurfaceElementBytes(internal);
    return bytes&&format==DGIOSurfaceInternalGLFormat(internal)&&type==DGIOSurfaceInternalGLType(internal)?bytes:0;
}
static unsigned DGIOSurfaceTransferPixelFormat(unsigned internal,unsigned format,unsigned type)
{
    /* Both protocol hosts and guests are little-endian. Native explicit
     * format/type retain raw-vs-converted sampling independently of FourCC. */
    if(DGIOSurfacePacked422(internal,format,type))
        return type==0x85ba?0x32767579:0x79757673;
    if(internal==0x822a)return 0x4c303136; /* 'L016' */
    if(internal==0x822c)return 0x32433136; /* '2C16' */
    return DGIOSurfacePixelFormat(DGIOSurfaceElementBytes(internal));
}
#endif
