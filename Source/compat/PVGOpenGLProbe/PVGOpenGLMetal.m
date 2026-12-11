#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <stdio.h>
#include "PVGGLSwizzle.h"
#include "../PVGTextureViewSwizzle.h"
#include "PVGBigSurTextureUsage.h"
extern id PVGNewGLDrawable(id device,SEL selector);

uint32_t MTLTextureSwizzleViewSwizzle(uint32_t base,uint32_t view) {
    return PVGGLComposeSwizzle(base,view);
}
// The four uint8 channels have the same x86_64 calling convention as a u32;
// both native helpers are a single register move (Catalina 502bb/502c3).
uint32_t MTLTextureSwizzleKeyToChannels(uint32_t key) {return key;}
uint32_t MTLTextureSwizzleChannelsToKey(uint32_t channels) {return channels;}

// Catalina Metal exports this NSString pointer; Mojave does not. Verified from
// Catalina's __data -> __cfstring -> __cstring, not inferred from its name.
NSString * const _MTLGLLabel = @"com.apple.metal.gl";

// Big Sur invalidation unregisters this notifier's context from IOSurface's
// user client. Catalina exports that operation, but not the wrapper. Keep the
// CF object's ownership untouched; its normal finalizer still destroys the
// notification port. A repeated removal has no matching registration to remove.
void IOSurfaceNotifierInvalidate(void *notifier) {
    static void (*nativeInvalidate)(void *);
    static int (*removeNotify)(void *);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *image = dlopen("/System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface", RTLD_NOW | RTLD_LOCAL);
        nativeInvalidate = dlsym(image, "IOSurfaceNotifierInvalidate");
        removeNotify = dlsym(image, "IOSurfaceClientRemoveSurfaceNotify");
    });
    if (!notifier) return;
    if (nativeInvalidate) nativeInvalidate(notifier);
    else if (removeNotify) (void)removeNotify(notifier);
    else { fprintf(stderr, "PVG GL: IOSurface notification removal unavailable\n"); abort(); }
}

static NSString *intelProfile(id self, SEL selector) {
    (void)self; (void)selector;
    return @"Intel (Apple PVG test profile)";
}

static IMP originalSampleCountSupport;
static BOOL supportsConservativeSampleCount(id self, SEL selector, NSUInteger count) {
    // Report a real capability limit, never rewrite an 8x allocation to 4x.
    // Research opt-in until GL's advertised pixel formats/limits are verified.
    return count <= 4 && ((BOOL (*)(id,SEL,NSUInteger))originalSampleCountSupport)
        (self,selector,count);
}

static BOOL noUnalignedVertexFetch(id self, SEL selector) {
    (void)self; (void)selector;
    // No such capability is advertised by the donor PVG device. Have GLD
    // choose its aligned path rather than claiming unsupported fetches.
    return NO;
}

static BOOL conservativeDepthStencilAccess(id self, SEL selector) {
    (void)self; (void)selector;
    // Exact Big Sur _MTLDepthStencilState default: all four access queries
    // return YES. PVG inherits these; actual tests/writes stay in GPU state.
    return YES;
}

static BOOL basicPrimitiveType(id self, SEL selector, NSUInteger type) {
    (void)self; (void)selector;
    // The five public Metal primitive types are supported by PVG. Do not
    // claim GLD's private fan/loop/adjacency types; GLD must lower those.
    return type <= MTLPrimitiveTypeTriangleStrip;
}

static void ignoreEncoderClearHint(id self, SEL selector) {
    (void)self; (void)selector;
    // Big Sur+ AppleMetalOpenGLRenderer (gldClearFramebufferData) invokes
    // setDepthCleared / setStencilCleared as optional driver hints on an active
    // render encoder; Catalina/Mojave MTLSerializerRenderCommandEncoder lacks
    // these selectors while the actual depth/stencil clear draw still runs.
}
static void defaultDepthStencilWriteMode(id self, SEL selector, BOOL disabled) {
    (void)self; (void)selector; (void)disabled;
    // Keep Catalina's general pipeline instead of specializing it for no
    // depth/stencil writes. GLD's separate GLRDepthStencilKey::copyDescriptor
    // sets depthWriteEnabled and both stencil write masks independently.
    // Those dynamic states still control writes. Depth/stencil rendering
    // tests are required before this research adapter becomes production.
}

static void researchPointCoordFlip(id self, SEL selector, BOOL enabled) {
    (void)self; (void)selector; (void)enabled;
    // The 11.x serializer does not expose this render-pass hint.
    // GLD also supplies Catalina's existing pointCoordLowerLeft pipeline
    // setting. opengl-point-coordinates verifies both origins and repeated
    // switching on Catalina PVG against native Intel GL. Mojave coverage is
    // still required; this is not a claim about every point-sprite mode.
}

static void defaultSampleCoverageInvert(id self,SEL selector,BOOL invert) {
    (void)self;(void)selector;
    if(invert){fprintf(stderr,"PVG GL: Mojave inverted sample coverage not implemented\n");abort();}
}
static void defaultSampleCoverage(id self,SEL selector,float coverage) {
    (void)self;(void)selector;
    if(coverage!=1.0f){fprintf(stderr,"PVG GL: Mojave partial sample coverage not implemented\n");abort();}
}
static char logicOperationKey;
static void disabledLogicOperation(id self,SEL selector,BOOL enabled) {
    (void)self;(void)selector;
    if(enabled){fprintf(stderr,"PVG GL: Mojave logic operations not implemented\n");abort();}
}
static void requireDisabledGLFeature(id self,SEL selector,BOOL enabled) {
    (void)self;
    if(enabled){fprintf(stderr,"PVG GL: unsupported Mojave pipeline feature %s\n",sel_getName(selector));abort();}
}
static void storeDisabledLogicOperation(id self,SEL selector,NSUInteger value) {
    (void)selector;
    // The absent enable setter rejects YES, so this state cannot affect pixels.
    objc_setAssociatedObject(self,&logicOperationKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static IMP originalPipeline;
static IMP originalSimplePipeline;
static IMP originalQueue;
static IMP originalTextureViewInit;
static IMP originalTextureCreate;
static IMP originalResourceDiagnostic;
static id traceDepthResource(id self,SEL selector,id device,id remote,NSUInteger options,void *args,unsigned size) {
    BOOL trace=NO;
    if(args&&size>=0x9c&&[NSStringFromClass([self class]) isEqualToString:@"AppleParavirtTexture"]) {
        uint16_t format=0;memcpy(&format,(uint8_t *)args+0x7e,2);
        trace=format==260;
    }
    id result=((id(*)(id,SEL,id,id,NSUInteger,void *,unsigned))originalResourceDiagnostic)
        (self,selector,device,remote,options,args,size);
    if(trace) {
        fprintf(stderr,"PVG GL depth resource result=%p options=%lx size=%x bytes=",result,(unsigned long)options,size);
        for(unsigned i=0;i<size;i++)fprintf(stderr,"%02x",((unsigned char *)args)[i]);
        fputc('\n',stderr);
    }
    return result;
}
static id traceTextureCreate(id self,SEL selector,MTLTextureDescriptor *descriptor) {
    fprintf(stderr,"PVG GL texture: format=%lu type=%lu size=%lux%lux%lu samples=%lu storage=%lu usage=0x%lx optimized=%d\n",
        (unsigned long)descriptor.pixelFormat,(unsigned long)descriptor.textureType,
        (unsigned long)descriptor.width,(unsigned long)descriptor.height,(unsigned long)descriptor.depth,
        (unsigned long)descriptor.sampleCount,(unsigned long)descriptor.storageMode,(unsigned long)descriptor.usage,descriptor.allowGPUOptimizedContents);
    return ((id(*)(id,SEL,id))originalTextureCreate)(self,selector,descriptor);
}
static char textureViewSwizzleKey;
static void installSwizzleSerialization(id device) {
    id serializer=((id(*)(id,SEL))objc_msgSend)(device,sel_registerName("serializer"));
    if(!pvgInstallTextureSwizzleTransport([serializer class]))abort();
}
static unsigned textureViewSwizzle(id self,SEL selector) {
    (void)selector;
    NSNumber *value=objc_getAssociatedObject(self,&textureViewSwizzleKey);
    return value?value.unsignedIntValue:0x05040302;
}
static id initIdentityTextureView(id self,SEL selector,id parent,NSUInteger format,
                                 NSUInteger type,NSRange levels,NSRange slices,uint32_t swizzle) {
    (void)selector;
    for(unsigned i=0;i<4;i++)if(((swizzle>>(8*i))&255)>5) {
        fprintf(stderr,"PVG GL: invalid texture-view swizzle 0x%x\n",swizzle);abort();
    }
    if(swizzle!=0x05040302&&!pvgTextureSwizzleTransportInstalled()) {
        fprintf(stderr,"PVG GL: texture-view swizzle transport unavailable 0x%x\n",swizzle);abort();
    }
    // Catalina's superclass stores the supplied key (not a composition with
    // the parent's key). Our scoped serializer adapter carries the key to the
    // host as well; merely retaining this property would produce wrong pixels.
    SEL old=sel_registerName("initWithTexture:pixelFormat:textureType:levels:slices:");
    id result=((id(*)(id,SEL,id,NSUInteger,NSUInteger,NSRange,NSRange))originalTextureViewInit)
        (self,old,parent,format,type,levels,slices);
    if(result)objc_setAssociatedObject(result,&textureViewSwizzleKey,@(swizzle),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return result;
}
static char openGLQueueKey;
static NSUInteger zeroSamplerValue(id self,SEL selector) {(void)self;(void)selector;return 0;}
static void requireInvalidSamplerFormat(id self,SEL selector,NSUInteger value) {
    (void)self;
    if(value!=MTLPixelFormatInvalid){fprintf(stderr,"PVG GL: unsupported %s=%lu\n",sel_getName(selector),(unsigned long)value);abort();}
}
static void requireZeroBorderComponent(id self,SEL selector,uint32_t value) {
    (void)self;
    if(value){fprintf(stderr,"PVG GL: unsupported %s=0x%x\n",sel_getName(selector),value);abort();}
}
static void requireSupportedRasterSamples(MTLRenderPassDescriptor *self,SEL selector,NSUInteger count) {
    // SDK: this default is used only for attachment-less rendering. With
    // attachments, Mojave already derives the sample count from the textures.
    BOOL attached=NO;
    for(unsigned i=0;i<8;i++)if(self.colorAttachments[i].texture)attached=YES;
    attached|=self.depthAttachment.texture!=nil||self.stencilAttachment.texture!=nil;
    if(!attached&&count!=1){fprintf(stderr,"PVG GL: unsupported attachment-less %s=%lu\n",sel_getName(selector),(unsigned long)count);abort();}
}
static char openGLModeKey;
static char ditherKey;
static void setDither(id self,SEL selector,BOOL value) {
    (void)selector;objc_setAssociatedObject(self,&ditherKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL isDither(id self,SEL selector) {
    (void)selector;return [objc_getAssociatedObject(self,&ditherKey) boolValue];
}
static void setOpenGLMode(id self,SEL selector,BOOL value) {
    (void)selector;objc_setAssociatedObject(self,&openGLModeKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL openGLMode(id self,SEL selector) {
    (void)selector;return [objc_getAssociatedObject(self,&openGLModeKey) boolValue];
}
// Big Sur's renderer marks the compute pipelines it builds for OpenCL kernels (cl2Metal). Catalina's
// descriptor has no such flag, and its compiler already built the kernel from OpenCL source: keep the
// value for anyone who reads it back, and let the pipeline build as usual.
static char openCLModeKey;
static void setOpenCLMode(id self,SEL selector,BOOL value) {
    (void)selector;objc_setAssociatedObject(self,&openCLModeKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL openCLMode(id self,SEL selector) {
    (void)selector;return [objc_getAssociatedObject(self,&openCLModeKey) boolValue];
}
// Catalina's compute reflection has no plugin return data; the renderer reads it for each OpenCL kernel.
static id noComputePluginData(id self,SEL selector) {(void)self;(void)selector;return nil;}
// Monterey and later Metal has native OpenGL-mode accessors, so the adapter's
// own ones above are never added, and the native bit reaches a paravirtual
// plugin whose device answers supportsOpenGL NO: it then refuses the render
// pass ("Cannot support OpenGL on this device"). Exactly then, record the bit
// as adapter state and report it off, as Catalina's plugin never saw it; the
// adapter lowers GL semantics itself. Otherwise the native accessors run.
typedef struct {Class cls; IMP set,get;} NativeOpenGLMode;
static NativeOpenGLMode nativeOpenGLModes[2];
static BOOL deviceRefusesOpenGLMode(void) {
    static BOOL refuses;static dispatch_once_t once;
    dispatch_once(&once,^{
        SEL supports=sel_registerName("supportsOpenGL");
        for(id device in [MTLCopyAllDevices() autorelease])
            if([NSStringFromClass([device class]) hasPrefix:@"AppleParavirt"]&&[device respondsToSelector:supports])
                refuses|=!((BOOL(*)(id,SEL))objc_msgSend)(device,supports);
    });
    return refuses;
}
static const NativeOpenGLMode *nativeOpenGLMode(id self) {
    for(Class cls=object_getClass(self);cls;cls=class_getSuperclass(cls))
        for(unsigned i=0;i<2;i++)if(nativeOpenGLModes[i].cls==cls)return &nativeOpenGLModes[i];
    abort();
}
static void setGatedOpenGLMode(id self,SEL selector,BOOL value) {
    if(deviceRefusesOpenGLMode())setOpenGLMode(self,selector,value);
    else ((void(*)(id,SEL,BOOL))nativeOpenGLMode(self)->set)(self,selector,value);
}
static BOOL gatedOpenGLMode(id self,SEL selector) {
    return deviceRefusesOpenGLMode()?NO:((BOOL(*)(id,SEL))nativeOpenGLMode(self)->get)(self,selector);
}
static void installOpenGLMode(Class cls,unsigned slot) {
    SEL set=sel_registerName("setOpenGLModeEnabled:"),get=sel_registerName("openGLModeEnabled");
    if(class_addMethod(cls,set,(IMP)setOpenGLMode,"v@:c")){class_addMethod(cls,get,(IMP)openGLMode,"c@:");return;}
    Method setter=class_getInstanceMethod(cls,set),getter=class_getInstanceMethod(cls,get);
    if(!setter||!getter)return;
    nativeOpenGLModes[slot]=(NativeOpenGLMode){cls,method_getImplementation(setter),method_getImplementation(getter)};
    class_replaceMethod(cls,set,(IMP)setGatedOpenGLMode,method_getTypeEncoding(setter));
    class_replaceMethod(cls,get,(IMP)gatedOpenGLMode,method_getTypeEncoding(getter));
}
// Likewise for the pass's default raster sample count: the native setter
// stores the renderer's value and the paravirtual encoder then refuses the
// pass (a nil encoder, which the renderer calls through). Releases without
// the native setter never stored it, so do the same, after the same check.
static IMP nativeRasterSamples;
static void gatedRasterSamples(MTLRenderPassDescriptor *self,SEL selector,NSUInteger count) {
    if(deviceRefusesOpenGLMode())requireSupportedRasterSamples(self,selector,count);
    else ((void(*)(id,SEL,NSUInteger))nativeRasterSamples)(self,selector,count);
}
static void installRasterSamples(Class cls) {
    SEL set=sel_registerName("setDefaultRasterSampleCount:");
    if(class_addMethod(cls,set,(IMP)requireSupportedRasterSamples,"v@:Q"))return;
    Method setter=class_getInstanceMethod(cls,set);
    if(!setter)return;
    nativeRasterSamples=method_getImplementation(setter);
    class_replaceMethod(cls,set,(IMP)gatedRasterSamples,method_getTypeEncoding(setter));
}
// The renderer also sets sample positions on multisampled passes, and the
// paravirtual encoder refuses any pass carrying them (nil encoder). They are
// the device's own default pattern, so dropping exactly those changes no
// sample; any other pattern still reaches the native setter.
static IMP nativeSamplePositions;
static BOOL deviceDefaultSamplePositions(const MTLSamplePosition *positions,NSUInteger count) {
    if(!positions||!count||count>16)return NO;
    for(id<MTLDevice> device in [MTLCopyAllDevices() autorelease]) {
        if(![NSStringFromClass([device class]) hasPrefix:@"AppleParavirt"])continue;
        MTLSamplePosition defaults[16];
        [device getDefaultSamplePositions:defaults count:count];
        for(NSUInteger i=0;i<count;i++)
            if(defaults[i].x!=positions[i].x||defaults[i].y!=positions[i].y)return NO;
        return YES;
    }
    return NO;
}
static void gatedSamplePositions(id self,SEL selector,const MTLSamplePosition *positions,NSUInteger count) {
    if(deviceRefusesOpenGLMode()&&deviceDefaultSamplePositions(positions,count))return;
    ((void(*)(id,SEL,const MTLSamplePosition *,NSUInteger))nativeSamplePositions)(self,selector,positions,count);
}
static void installSamplePositions(Class cls) {
    SEL set=sel_registerName("setSamplePositions:count:");
    Method setter=class_getInstanceMethod(cls,set);
    if(!setter)return;
    nativeSamplePositions=method_getImplementation(setter);
    class_replaceMethod(cls,set,(IMP)gatedSamplePositions,method_getTypeEncoding(setter));
}
static char writeSwizzleKey;
typedef struct {Class cls; IMP copy;} DescriptorCopy;
static DescriptorCopy descriptorCopies[3];
static id copyDescriptorState(id self,SEL selector,NSZone *zone) {
    IMP original=NULL;
    for(Class cls=object_getClass(self);cls&&!original;cls=class_getSuperclass(cls))
        for(unsigned i=0;i<3;i++)if(descriptorCopies[i].cls==cls)original=descriptorCopies[i].copy;
    if(!original)abort();
    id result=((id(*)(id,SEL,NSZone *))original)(self,selector,zone);
    if(result&&result!=self) {
        const void *keys[]={&openGLModeKey,&ditherKey,&writeSwizzleKey,&openGLQueueKey,&logicOperationKey};
        for(unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);i++) {
            id value=objc_getAssociatedObject(self,keys[i]);
            if(value)objc_setAssociatedObject(result,keys[i],value,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
    return result;
}
static void preserveDescriptorCopies(void) {
    const char *names[]={"MTLRenderPassDescriptorInternal","MTLRenderPipelineDescriptorInternal",
        "MTLTextureDescriptorInternal"};
    SEL selector=@selector(copyWithZone:);
    for(unsigned i=0;i<3;i++) {
        Class cls=objc_getClass(names[i]);Method method=class_getInstanceMethod(cls,selector);
        if(!method)continue;
        descriptorCopies[i]=(DescriptorCopy){cls,method_getImplementation(method)};
        class_replaceMethod(cls,selector,(IMP)copyDescriptorState,method_getTypeEncoding(method));
    }
}
static void setWriteSwizzle(id self,SEL selector,BOOL value) {
    (void)selector;objc_setAssociatedObject(self,&writeSwizzleKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL writeSwizzle(id self,SEL selector) {
    (void)selector;return [objc_getAssociatedObject(self,&writeSwizzleKey) boolValue];
}
static unsigned identitySwizzle(id self,SEL selector) {
    (void)self;(void)selector;return 0x05040302; // Catalina descriptor default, RGBA
}
static void requireIdentitySwizzle(id self,SEL selector,unsigned value) {
    (void)self;(void)selector;
    if(value!=0x05040302){fprintf(stderr,"PVG GL: unimplemented Mojave swizzle 0x%x\n",value);abort();}
}
static void setOpenGLQueue(id self,SEL selector,BOOL value) {
    (void)selector;objc_setAssociatedObject(self,&openGLQueueKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static BOOL isOpenGLQueue(id self,SEL selector) {
    (void)selector;return [objc_getAssociatedObject(self,&openGLQueueKey) boolValue];
}
static id createGLQueue(id self,SEL selector,id descriptor) {
    BOOL flag=((BOOL(*)(id,SEL))objc_msgSend)(descriptor,sel_registerName("isOpenGLQueue"));
    id queue=((id(*)(id,SEL,id))originalQueue)(self,selector,descriptor);
    if(queue)setOpenGLQueue(queue,NULL,flag);
    return queue;
}
static IMP originalGLIR;
static char vertexMetadataKey, fragmentMetadataKey, functionMetadataKey;

// Mojave has no native GLIR library-data class. Keep unspecialized IR in an
// ordinary object and lower a variant into a real, native Metal library. GLD
// owns the variant cache; this runs at shader creation, never at draw/submit.
@interface PVGGLIRFunction : NSObject {
    NSData *_ir;
    id<MTLDevice> _device;
    NSUInteger _type;
}
- (id)initWithIR:(const void *)ir device:(id)device type:(NSUInteger)type;
- (NSUInteger)functionType;
- (id)newFunctionWithPluginData:(NSData *)inputs bitcodeType:(unsigned char)kind;
@end

@implementation PVGGLIRFunction
- (id)initWithIR:(const void *)ir device:(id)device type:(NSUInteger)type {
    if (!(self=[super init])) return nil;
    uint32_t length=0;
    if(ir) memcpy(&length,ir,sizeof(length));
    if(!ir||!length||length>64*1024*1024){[self release];return nil;}
    // Catalina MTLLibraryDataWithGLIR::parseBitCodeHeader consumes the
    // uint32 length prefix; bitcodeData passed to the compiler excludes it.
    _ir=[[NSData alloc] initWithBytes:(const uint8_t *)ir+4 length:length];
    _device=[device retain];_type=type;return self;
}
- (void)dealloc {[_ir release];[_device release];[super dealloc];}
- (NSUInteger)functionType {return _type;}
- (id)newFunctionWithPluginData:(NSData *)inputs bitcodeType:(unsigned char)kind {
    if(kind!=1||![inputs isKindOfClass:[NSData class]])return nil;
    // Serialize frontend calls just as the metadata-only Catalina bridge does.
    @synchronized([MTLRenderPipelineDescriptor class]) {
        static void *(*contextCreate)(void), *(*compilerCreate)(void);
        static void (*contextDispose)(void *),(*moduleDispose)(void *),(*compilerDelete)(void *);
        static void *(*generate)(void *,const void *,size_t,void *,size_t,void **,size_t *);
        static int (*build)(void *,const void *,size_t,unsigned,void *,const void **,size_t *,const void **,size_t *,const void **,size_t *,const char **);
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            void *llvm=dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/libLLVM.dylib",RTLD_NOW|RTLD_LOCAL);
            void *frontend=llvm?dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin3902.dylib",RTLD_NOW|RTLD_LOCAL):NULL;
            void *compiler=frontend?dlopen("/System/Library/Extensions/AppleParavirtGPUMetal.bundle/Contents/Resources/libAppleParavirtCompilerPlugin.dylib",RTLD_NOW|RTLD_LOCAL):NULL;
            if(!compiler){fprintf(stderr,"PVG GL lowering load: %s\n",dlerror());return;}
            contextCreate=dlsym(llvm,"LLVMContextCreate");contextDispose=dlsym(llvm,"LLVMContextDispose");moduleDispose=dlsym(llvm,"LLVMDisposeModule");
            generate=dlsym(frontend,"oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData");
            void (*initialize)(void)=dlsym(frontend,"oglCodeGenServiceInitialize");
            if(initialize)initialize();else generate=NULL;
            compilerCreate=dlsym(compiler,"MTLCompilerCreate");compilerDelete=dlsym(compiler,"MTLCompilerDelete");build=dlsym(compiler,"MTLCompilerBuildRequestWithOptions");
        });
        if(!contextCreate||!contextDispose||!moduleDispose||!generate||!compilerCreate||!compilerDelete||!build)return nil;
        void *context=contextCreate(),*metadata=NULL;size_t metadataLength=0;
        void *module=generate(context,_ir.bytes,_ir.length,(void *)inputs.bytes,inputs.length,&metadata,&metadataLength);
        NSData *returnData=metadata&&metadataLength?[NSData dataWithBytes:metadata length:metadataLength]:nil;
        free(metadata);
        void *compiler=module?compilerCreate():NULL;
        const void *libraryBytes=NULL,*reflection=NULL,*diagnostics=NULL;
        size_t libraryLength=0,reflectionLength=0,diagnosticsLength=0;
        const char *message=NULL;
        int status=compiler?build(compiler,NULL,0,0,module,&libraryBytes,&libraryLength,&reflection,&reflectionLength,&diagnostics,&diagnosticsLength,&message):-1;
        id function=nil;
        if(status==0&&libraryBytes&&libraryLength){
            if(getenv("PVG_GL_DUMP_IR"))
                [[NSData dataWithBytes:libraryBytes length:libraryLength] writeToFile:
                    [NSString stringWithFormat:@"/tmp/pvg-gl-lowered-%lu.metallib",(unsigned long)_type] atomically:YES];
            dispatch_data_t data=dispatch_data_create(libraryBytes,libraryLength,NULL,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            NSError *error=nil;id<MTLLibrary> library=[_device newLibraryWithData:data error:&error];
            dispatch_release(data);
            if(library)function=[library newFunctionWithName:@"__main"];
            if(!function)fprintf(stderr,"PVG GL lowered library: %s names=%s\n",error.description.UTF8String,library.functionNames.description.UTF8String);
            if(function)objc_setAssociatedObject(function,&functionMetadataKey,returnData?:(id)[NSNull null],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            [library release];
        } else fprintf(stderr,"PVG GL lowering failed: %d %s\n",status,message?:"no result");
        if(compiler)compilerDelete(compiler);
        // The bridge consumes its deserialized copy, not this frontend module.
        if(module)moduleDispose(module);contextDispose(context);
        return function;
    }
}
@end

static id mojaveCoreIRFunction(id self,SEL selector,const void *ir,id inputs,NSUInteger type) {
    (void)selector;(void)inputs;
    return [[PVGGLIRFunction alloc] initWithIR:ir device:self type:type];
}

// Research bridge: Catalina's compiler produces the pipeline, but its old XPC
// reply omits GLD's plugin-return data. Ask the matching Apple frontend for that
// data, once per immutable specialized function. This duplicates frontend work
// on a cache miss; it is not the intended final compiler transport.
static NSData *pluginMetadata(id function) {
    if (!function) return nil;
    id lowered=objc_getAssociatedObject(function,&functionMetadataKey);
    if(lowered)return lowered==[NSNull null]?nil:lowered;
    SEL kind = sel_registerName("bitcodeType");
    if (![function respondsToSelector:kind] ||
        ((unsigned char (*)(id, SEL))objc_msgSend)(function, kind) != 1) return nil;
    @synchronized([MTLRenderPipelineDescriptor class]) {
        id cached = objc_getAssociatedObject(function, &functionMetadataKey);
        if (cached) return cached == [NSNull null] ? nil : cached;
        static void *(*contextCreate)(void);
        static void (*contextDispose)(void *), (*moduleDispose)(void *);
        static void *(*generate)(void *, const void *, size_t, void *, size_t, void **, size_t *);
        static char *(*printModule)(void *);
        static void (*disposeMessage)(char *);
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            void *llvm = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/libLLVM.dylib", RTLD_NOW | RTLD_LOCAL);
            void *plugin = llvm ? dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin3902.dylib", RTLD_NOW | RTLD_LOCAL) : NULL;
            if (!plugin) { fprintf(stderr, "PVG GL metadata load: %s\n", dlerror()); return; }
            contextCreate = dlsym(llvm, "LLVMContextCreate");
            contextDispose = dlsym(llvm, "LLVMContextDispose");
            moduleDispose = dlsym(llvm, "LLVMDisposeModule");
            printModule = dlsym(llvm, "LLVMPrintModuleToString");
            disposeMessage = dlsym(llvm, "LLVMDisposeMessage");
            generate = dlsym(plugin, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData");
            void (*initialize)(void) = dlsym(plugin, "oglCodeGenServiceInitialize");
            if (initialize) initialize(); else generate = NULL;
        });
        if (!contextCreate || !contextDispose || !moduleDispose || !generate) {
            fprintf(stderr, "PVG GL metadata API unavailable\n"); abort();
        }
        // Catalina exposes bitcodeData (copies the library's byte range),
        // whereas the newer driver reference uses bitcodeDataInternal.
        SEL bitcode = sel_registerName("bitcodeDataInternal");
        if (![function respondsToSelector:bitcode]) bitcode = sel_registerName("bitcodeData");
        NSData *ir = ((id (*)(id, SEL))objc_msgSend)(function, bitcode);
        NSData *inputs = ((id (*)(id, SEL))objc_msgSend)(function, sel_registerName("pluginData"));
        if (![ir isKindOfClass:[NSData class]] || ![inputs isKindOfClass:[NSData class]]) {
            fprintf(stderr, "PVG GL specialized function missing compiler inputs\n"); abort();
        }
        void *context = contextCreate(), *bytes = NULL;
        size_t length = 0;
        void *module = generate(context, ir.bytes, ir.length, (void *)inputs.bytes, inputs.length, &bytes, &length);
        if (module && getenv("PVG_GL_DUMP_IR") && printModule && disposeMessage) {
            char *text = printModule(module);
            NSString *path = [NSString stringWithFormat:@"/tmp/pvg-gl-%lu.ll", (unsigned long)[function functionType]];
            [[NSString stringWithUTF8String:text] writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:NULL];
            disposeMessage(text);
        }
        NSData *data = bytes && length ? [NSData dataWithBytes:bytes length:length] : nil;
        free(bytes);
        if (module) moduleDispose(module);
        contextDispose(context);
        if (!module) { fprintf(stderr, "PVG GL metadata compilation failed\n"); abort(); }
        objc_setAssociatedObject(function, &functionMetadataKey, data ?: (id)[NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if(getenv("PVG_GL_TRACE_COMPILER"))
            fprintf(stderr, "PVG GL metadata: %lu bytes\n", (unsigned long)data.length);
        return data;
    }
}

static id vertexMetadata(id self, SEL selector) {
    return objc_getAssociatedObject(self, &vertexMetadataKey);
}
static id fragmentMetadata(id self, SEL selector) {
    return objc_getAssociatedObject(self, &fragmentMetadataKey);
}
static id coreIRFunction(id self, SEL selector, const void *ir, id inputs, NSUInteger type) {
    id function = ((id (*)(id, SEL, const void *, id, NSUInteger))originalGLIR)
        (self, selector, ir, inputs, type);
    // Big Sur's CoreIR entry names the generated entry __main; Catalina's
    // otherwise equivalent GLIR constructor uses #main. Resolve the named
    // Objective-C ivar, never a build-specific object offset.
    Ivar name = class_getInstanceVariable([function class], "_name");
    if (name && [object_getIvar(function, name) isEqual:@"#main"]) {
        id previous = object_getIvar(function, name);
        object_setIvar(function, name, [@"__main" retain]);
        [previous release];
    }
    return function;
}

static id tracePipeline(id self, SEL selector, id descriptor, NSUInteger options,
                        id *reflection, NSError **error) {
    NSError *local = nil;
    id result = ((id (*)(id, SEL, id, NSUInteger, id *, NSError **))originalPipeline)
        (self, selector, descriptor, options, reflection, error ?: &local);
    if (!result) fprintf(stderr, "PVG GL pipeline error: %s\n",
        [[(error ? *error : local) description] UTF8String]);
    if (result && reflection && *reflection) {
        // A native Big Sur control already returns this metadata. Do not run
        // the legacy bridge (or load a second frontend) in that configuration.
        Method native = class_getInstanceMethod([*reflection class], sel_registerName("fragmentPluginReturnData"));
        if (native && method_getImplementation(native) != (IMP)fragmentMetadata) return result;
        class_addMethod([*reflection class], sel_registerName("vertexPluginReturnData"), (IMP)vertexMetadata, "@@:");
        class_addMethod([*reflection class], sel_registerName("fragmentPluginReturnData"), (IMP)fragmentMetadata, "@@:");
        objc_setAssociatedObject(*reflection, &vertexMetadataKey,
            pluginMetadata([descriptor vertexFunction]), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(*reflection, &fragmentMetadataKey,
            pluginMetadata([descriptor fragmentFunction]), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        // Inspect generated AIR without submitting the known-failing draw.
        if (getenv("PVG_GL_DUMP_IR_ONLY")) _Exit(0);
    }
    return result;
}

static id traceSimplePipeline(id self, SEL selector, id descriptor, NSError **error) {
    NSError *local=nil;
    id result=((id (*)(id,SEL,id,NSError **))originalSimplePipeline)(self,selector,descriptor,error?:&local);
    if(!result) fprintf(stderr,"PVG GL builtin pipeline error: %s\n",[[(error?*error:local) description] UTF8String]);
    return result;
}

// GLDQueueRec::handleDstBuffer (fill, buffer copy and texture-to-buffer copy into a GL/CL buffer) adds a completion
// block that copies the GPU result into the buffer's host copy, holding the GLDBufferRec by a raw pointer. A unified-
// memory GPU never gets here (the host copy is the Metal buffer's contents). On PVG it does, and OpenCL can release the
// buffer before the command buffer completes (Geekbench 5's Histogram Equalization, Catalina to Sonoma): the block then
// copies into freed memory and the process dies. Hold a reference on the buffer from when the block is added until it
// has run, through GLDObject's own retain and release (vtable slots 2 and 3).
// The block is the same in Big Sur's renderer (Catalina's donor) and Sequoia's: the GLDBufferRec at +0x28, its data
// record at +0x18 of that, the host pointer first in it. Matched by its code, and only in AppleMetalOpenGLRenderer.
struct PVGBlock {void *isa; int flags, reserved; void (*invoke)(void *, id); void *descriptor; id buffer; void **object;};
static const unsigned char handleDstBufferInvoke[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x7f, 0x20,
    0x48, 0x8b, 0x43, 0x28, 0x48, 0x8b, 0x40, 0x18, 0x4c, 0x8b, 0x73, 0x30, 0x4c, 0x03, 0x30};
static IMP originalAddCompleted;
static BOOL isHandleDstBufferBlock(void *block) {
    void *invoke = ((struct PVGBlock *)block)->invoke;
    static void *known;
    void *seen = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (seen) return invoke == seen;
    Dl_info info;
    if (!invoke || !dladdr(invoke, &info) || !info.dli_fname || !strstr(info.dli_fname, "/AppleMetalOpenGLRenderer")) return NO;
    if (memcmp(invoke, handleDstBufferInvoke, sizeof handleDstBufferInvoke)) return NO;
    __atomic_store_n(&known, invoke, __ATOMIC_RELAXED);
    return YES;
}
static void gldObjectCall(void **object, unsigned slot) {((void (*)(void *))((void **)*object)[slot])(object);}
static void guardedAddCompleted(id self, SEL selector, void (^handler)(id)) {
    void **object = handler && isHandleDstBufferBlock((__bridge void *)handler) ? ((struct PVGBlock *)(__bridge void *)handler)->object : NULL;
    if (object) {
        void (^original)(id) = [handler copy];
        gldObjectCall(object, 2); // retain
        void (^held)(id) = ^(id commandBuffer) {
            void **data = *(void ***)((char *)object + 0x18);
            if (data && *data) original(commandBuffer);
            gldObjectCall(object, 3); // release
        };
        ((void (*)(id, SEL, id))originalAddCompleted)(self, selector, held);
        [original release];
        return;
    }
    ((void (*)(id, SEL, id))originalAddCompleted)(self, selector, handler);
}
static void installCompletedHandlerGuard(void) {
    Class commandBuffer = objc_getClass("_MTLCommandBuffer");
    Method method = commandBuffer ? class_getInstanceMethod(commandBuffer, @selector(addCompletedHandler:)) : NULL;
    if (method && !originalAddCompleted) {
        originalAddCompleted = method_getImplementation(method);
        method_setImplementation(method, (IMP)guardedAddCompleted);
    }
}


// Big Sur to Sonoma: unaligned no-copy buffers. AppleParavirtBuffer has no field for a pointer's offset into its
// first page, and the command serializer (Metal's MTLSerializer on Big Sur and Monterey, the driver's PGSerializer on
// Ventura and Sonoma) sends the host only (resource, offset) pairs. So for an unaligned pointer
// -newBufferWithBytesNoCopy: fails or, on Big Sur and Monterey, returns a buffer the GPU addresses from the start of
// the page: GPU writes land early and GPU reads miss CPU writes. AppleMetalOpenGLRenderer wraps OpenCL's malloc'd host
// memory this way, and when the wrap fails it keeps a second Metal buffer and copies every result back on the CPU.
// Sequoia's driver wires trunc_page(pointer) for offset + length, keeps the offset in the buffer, and adds it to the
// buffer offsets it encodes. Do the same here: wrap the whole pages (these releases also want a whole number of
// them) as a PVGOffsetBuffer, an AppleParavirtBuffer that reports the caller's pointer and length, and add its
// offset in every serializer method that takes a buffer.
static Class pvgOffsetBufferClass;
static ptrdiff_t pvgOffsetIvarOffset, pvgLengthIvarOffset;
static IMP pvgOriginalNoCopy;
NS_INLINE NSUInteger pvgBufferOffset(id buffer) {
    return buffer && object_getClass(buffer) == pvgOffsetBufferClass ? *(NSUInteger *)((char *)buffer + pvgOffsetIvarOffset) : 0;
}
static void *pvgOffsetBufferContents(id self, SEL selector) {
    struct objc_super superclass = {self, class_getSuperclass(pvgOffsetBufferClass)};
    return (char *)((void *(*)(struct objc_super *, SEL))objc_msgSendSuper)(&superclass, selector) + pvgBufferOffset(self);
}
static NSUInteger pvgOffsetBufferLength(id self, SEL selector) {
    return *(NSUInteger *)((char *)self + pvgLengthIvarOffset);
}
static id pvgNoCopy(id self, SEL selector, void *pointer, NSUInteger length, NSUInteger options, void (^deallocator)(void *, NSUInteger)) {
    NSUInteger offset = (uintptr_t)pointer & PAGE_MASK;
    if (!offset) {
        // Aligned pointers wrap as before, unless the length ends inside a page whose successor is unmapped.
        id buffer = ((id (*)(id, SEL, void *, NSUInteger, NSUInteger, id))pvgOriginalNoCopy)(self, selector, pointer, length, options, deallocator);
        if (buffer || !(length & PAGE_MASK)) return buffer;
    }
    if (!pvgOffsetBufferClass || !pointer || !length) return nil; // the renderer falls back to a copy
    void (^release)(void *, NSUInteger) = deallocator ? [[^(void *bytes, NSUInteger size) { deallocator(pointer, length); } copy] autorelease] : nil;
    id buffer = ((id (*)(id, SEL, id, NSUInteger, NSUInteger, void *, id))objc_msgSend)([pvgOffsetBufferClass alloc],
        @selector(initWithDevice:withLength:withOptions:withPointer:withDeallocator:), self, round_page(offset + length), options, (char *)pointer - offset, release);
    if (buffer) {
        *(NSUInteger *)((char *)buffer + pvgOffsetIvarOffset) = offset;
        *(NSUInteger *)((char *)buffer + pvgLengthIvarOffset) = length;
    }
    return buffer;
}

#define PVG_ORIGINAL(name) static IMP pvgOriginal_##name
// Some serializer methods forward to a variant that is also hooked (-copyFromTexture:...toBuffer:... calls the
// ...options: form); only the outermost hook on a thread adds the offset.
static __thread unsigned pvgNesting;
#define PVG_ADJUST(offset, buffer) do { if (!pvgNesting) (offset) += pvgBufferOffset(buffer); } while (0)
#define PVG_CALL(name, type, ...) ({ pvgNesting++; __auto_type pvgResult = ((type)pvgOriginal_##name)(self, selector, __VA_ARGS__); pvgNesting--; pvgResult; })
#define PVG_CALL_VOID(name, type, ...) do { pvgNesting++; ((type)pvgOriginal_##name)(self, selector, __VA_ARGS__); pvgNesting--; } while (0)
PVG_ORIGINAL(setBuffers);
static void pvgSetBuffers(id self, SEL selector, const id *buffers, const NSUInteger *offsets, NSRange range, uint32_t command, id *array, uint32_t rangeMax) {
    typedef void (*F)(id, SEL, const id *, const NSUInteger *, NSRange, uint32_t, id *, uint32_t);
    NSUInteger adjusted[64]; BOOL any = NO;
    if (buffers && range.length <= 64 && !pvgNesting)
        for (NSUInteger i = 0; i < range.length; i++) {
            NSUInteger offset = pvgBufferOffset(buffers[i]);
            adjusted[i] = (offsets ? offsets[i] : 0) + offset; any |= offset != 0;
        }
    PVG_CALL_VOID(setBuffers, F, buffers, any ? adjusted : offsets, range, command, array, rangeMax);
}
// Ventura and Sonoma: the same serializer, moved into the driver as PGSerializer, passes a bindings record.
PVG_ORIGINAL(setBuffersBindings);
static void pvgSetBuffersBindings(id self, SEL selector, const id *buffers, const NSUInteger *offsets, NSRange range, uint32_t command, void *bindings) {
    typedef void (*F)(id, SEL, const id *, const NSUInteger *, NSRange, uint32_t, void *);
    NSUInteger adjusted[64]; BOOL any = NO;
    if (buffers && range.length <= 64 && !pvgNesting)
        for (NSUInteger i = 0; i < range.length; i++) {
            NSUInteger offset = pvgBufferOffset(buffers[i]);
            adjusted[i] = (offsets ? offsets[i] : 0) + offset; any |= offset != 0;
        }
    PVG_CALL_VOID(setBuffersBindings, F, buffers, any ? adjusted : offsets, range, command, bindings);
}
// The serializer keeps the bound buffers in these arrays (first in PGSerializer's bindings records); -set...BufferOffset:atIndex: doesn't pass the buffer.
static ptrdiff_t pvgComputeBuffersIvar = -1, pvgVertexBuffersIvar = -1, pvgFragmentBuffersIvar = -1;
NS_INLINE NSUInteger pvgBoundBufferOffset(id encoder, ptrdiff_t ivar, NSUInteger index) {
    return ivar >= 0 && index < 31 ? pvgBufferOffset(((id *)((char *)encoder + ivar))[index]) : 0;
}
PVG_ORIGINAL(computeBufferOffset);
static void pvgComputeBufferOffset(id self, SEL selector, NSUInteger offset, NSUInteger index) {
    if (!pvgNesting) offset += pvgBoundBufferOffset(self, pvgComputeBuffersIvar, index);
    PVG_CALL_VOID(computeBufferOffset, void (*)(id, SEL, NSUInteger, NSUInteger), offset, index);
}
PVG_ORIGINAL(vertexBufferOffset);
static void pvgVertexBufferOffset(id self, SEL selector, NSUInteger offset, NSUInteger index) {
    if (!pvgNesting) offset += pvgBoundBufferOffset(self, pvgVertexBuffersIvar, index);
    PVG_CALL_VOID(vertexBufferOffset, void (*)(id, SEL, NSUInteger, NSUInteger), offset, index);
}
PVG_ORIGINAL(fragmentBufferOffset);
static void pvgFragmentBufferOffset(id self, SEL selector, NSUInteger offset, NSUInteger index) {
    if (!pvgNesting) offset += pvgBoundBufferOffset(self, pvgFragmentBuffersIvar, index);
    PVG_CALL_VOID(fragmentBufferOffset, void (*)(id, SEL, NSUInteger, NSUInteger), offset, index);
}
PVG_ORIGINAL(copyBufferToTexture);
static void pvgCopyBufferToTexture(id self, SEL selector, id buffer, NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage, MTLSize size, id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(copyBufferToTexture, void (*)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger, MTLSize, id, NSUInteger, NSUInteger, MTLOrigin), buffer, offset, bytesPerRow, bytesPerImage, size, texture, slice, level, origin);
}
PVG_ORIGINAL(copyBufferToTextureOptions);
static void pvgCopyBufferToTextureOptions(id self, SEL selector, id buffer, NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage, MTLSize size, id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin, NSUInteger options) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(copyBufferToTextureOptions, void (*)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger, MTLSize, id, NSUInteger, NSUInteger, MTLOrigin, NSUInteger), buffer, offset, bytesPerRow, bytesPerImage, size, texture, slice, level, origin, options);
}
PVG_ORIGINAL(copyTextureToBuffer);
static void pvgCopyTextureToBuffer(id self, SEL selector, id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin, MTLSize size, id buffer, NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(copyTextureToBuffer, void (*)(id, SEL, id, NSUInteger, NSUInteger, MTLOrigin, MTLSize, id, NSUInteger, NSUInteger, NSUInteger), texture, slice, level, origin, size, buffer, offset, bytesPerRow, bytesPerImage);
}
PVG_ORIGINAL(copyTextureToBufferOptions);
static void pvgCopyTextureToBufferOptions(id self, SEL selector, id texture, NSUInteger slice, NSUInteger level, MTLOrigin origin, MTLSize size, id buffer, NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage, NSUInteger options) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(copyTextureToBufferOptions, void (*)(id, SEL, id, NSUInteger, NSUInteger, MTLOrigin, MTLSize, id, NSUInteger, NSUInteger, NSUInteger, NSUInteger), texture, slice, level, origin, size, buffer, offset, bytesPerRow, bytesPerImage, options);
}
PVG_ORIGINAL(copyBufferToBuffer);
static void pvgCopyBufferToBuffer(id self, SEL selector, id source, NSUInteger sourceOffset, id destination, NSUInteger destinationOffset, NSUInteger size) {
    PVG_ADJUST(sourceOffset, source);
    PVG_ADJUST(destinationOffset, destination);
    PVG_CALL_VOID(copyBufferToBuffer, void (*)(id, SEL, id, NSUInteger, id, NSUInteger, NSUInteger), source, sourceOffset, destination, destinationOffset, size);
}
PVG_ORIGINAL(fillBuffer);
static void pvgFillBuffer(id self, SEL selector, id buffer, NSRange range, uint8_t value) {
    PVG_ADJUST(range.location, buffer);
    PVG_CALL_VOID(fillBuffer, void (*)(id, SEL, id, NSRange, uint8_t), buffer, range, value);
}
PVG_ORIGINAL(fillPattern);
static void pvgFillPattern(id self, SEL selector, id buffer, NSRange range, uint32_t pattern) {
    PVG_ADJUST(range.location, buffer);
    PVG_CALL_VOID(fillPattern, void (*)(id, SEL, id, NSRange, uint32_t), buffer, range, pattern);
}
PVG_ORIGINAL(resolveCounters);
static void pvgResolveCounters(id self, SEL selector, id heap, NSRange range, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(resolveCounters, void (*)(id, SEL, id, NSRange, id, NSUInteger), heap, range, buffer, offset);
}
PVG_ORIGINAL(dispatchIndirect);
static void pvgDispatchIndirect(id self, SEL selector, id buffer, NSUInteger offset, MTLSize threads) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(dispatchIndirect, void (*)(id, SEL, id, NSUInteger, MTLSize), buffer, offset, threads);
}
PVG_ORIGINAL(stageInIndirect);
static void pvgStageInIndirect(id self, SEL selector, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(stageInIndirect, void (*)(id, SEL, id, NSUInteger), buffer, offset);
}
PVG_ORIGINAL(computeExecuteIndirect);
static void pvgComputeExecuteIndirect(id self, SEL selector, id commands, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(computeExecuteIndirect, void (*)(id, SEL, id, id, NSUInteger), commands, buffer, offset);
}
PVG_ORIGINAL(renderExecuteIndirect);
static void pvgRenderExecuteIndirect(id self, SEL selector, id commands, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(renderExecuteIndirect, void (*)(id, SEL, id, id, NSUInteger), commands, buffer, offset);
}
PVG_ORIGINAL(drawIndirect);
static void pvgDrawIndirect(id self, SEL selector, NSUInteger type, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(drawIndirect, void (*)(id, SEL, NSUInteger, id, NSUInteger), type, buffer, offset);
}
PVG_ORIGINAL(drawIndexed);
static void pvgDrawIndexed(id self, SEL selector, NSUInteger type, NSUInteger count, NSUInteger indexType, id buffer, NSUInteger offset) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(drawIndexed, void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger), type, count, indexType, buffer, offset);
}
PVG_ORIGINAL(drawIndexedInstanced);
static void pvgDrawIndexedInstanced(id self, SEL selector, NSUInteger type, NSUInteger count, NSUInteger indexType, id buffer, NSUInteger offset, NSUInteger instances) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(drawIndexedInstanced, void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger), type, count, indexType, buffer, offset, instances);
}
PVG_ORIGINAL(drawIndexedBase);
static void pvgDrawIndexedBase(id self, SEL selector, NSUInteger type, NSUInteger count, NSUInteger indexType, id buffer, NSUInteger offset, NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(drawIndexedBase, void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger, NSInteger, NSUInteger), type, count, indexType, buffer, offset, instances, baseVertex, baseInstance);
}
PVG_ORIGINAL(drawIndexedIndirect);
static void pvgDrawIndexedIndirect(id self, SEL selector, NSUInteger type, NSUInteger indexType, id indices, NSUInteger indexOffset, id indirect, NSUInteger indirectOffset) {
    PVG_ADJUST(indexOffset, indices);
    PVG_ADJUST(indirectOffset, indirect);
    PVG_CALL_VOID(drawIndexedIndirect, void (*)(id, SEL, NSUInteger, NSUInteger, id, NSUInteger, id, NSUInteger), type, indexType, indices, indexOffset, indirect, indirectOffset);
}
PVG_ORIGINAL(drawPatchesIndirect);
static void pvgDrawPatchesIndirect(id self, SEL selector, NSUInteger points, id patches, NSUInteger patchOffset, id indirect, NSUInteger indirectOffset) {
    PVG_ADJUST(patchOffset, patches);
    PVG_ADJUST(indirectOffset, indirect);
    PVG_CALL_VOID(drawPatchesIndirect, void (*)(id, SEL, NSUInteger, id, NSUInteger, id, NSUInteger), points, patches, patchOffset, indirect, indirectOffset);
}
PVG_ORIGINAL(drawPatches);
static void pvgDrawPatches(id self, SEL selector, NSUInteger points, NSUInteger start, NSUInteger count, id patches, NSUInteger patchOffset, NSUInteger instances, NSUInteger baseInstance) {
    PVG_ADJUST(patchOffset, patches);
    PVG_CALL_VOID(drawPatches, void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger), points, start, count, patches, patchOffset, instances, baseInstance);
}
PVG_ORIGINAL(drawIndexedPatchesIndirect);
static void pvgDrawIndexedPatchesIndirect(id self, SEL selector, NSUInteger points, id patches, NSUInteger patchOffset, id controls, NSUInteger controlOffset, id indirect, NSUInteger indirectOffset) {
    PVG_ADJUST(patchOffset, patches);
    PVG_ADJUST(controlOffset, controls);
    PVG_ADJUST(indirectOffset, indirect);
    PVG_CALL_VOID(drawIndexedPatchesIndirect, void (*)(id, SEL, NSUInteger, id, NSUInteger, id, NSUInteger, id, NSUInteger), points, patches, patchOffset, controls, controlOffset, indirect, indirectOffset);
}
PVG_ORIGINAL(drawIndexedPatches);
static void pvgDrawIndexedPatches(id self, SEL selector, NSUInteger points, NSUInteger start, NSUInteger count, id patches, NSUInteger patchOffset, id controls, NSUInteger controlOffset, NSUInteger instances, NSUInteger baseInstance) {
    PVG_ADJUST(patchOffset, patches);
    PVG_ADJUST(controlOffset, controls);
    PVG_CALL_VOID(drawIndexedPatches, void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger), points, start, count, patches, patchOffset, controls, controlOffset, instances, baseInstance);
}
PVG_ORIGINAL(tessellationFactors);
static void pvgTessellationFactors(id self, SEL selector, id buffer, NSUInteger offset, NSUInteger stride) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(tessellationFactors, void (*)(id, SEL, id, NSUInteger, NSUInteger), buffer, offset, stride);
}
PVG_ORIGINAL(argumentBuffer);
static void pvgArgumentBuffer(id self, SEL selector, id buffer, NSUInteger offset, uint32_t encoder, id allocator) {
    PVG_ADJUST(offset, buffer);
    PVG_CALL_VOID(argumentBuffer, void (*)(id, SEL, id, NSUInteger, uint32_t, id), buffer, offset, encoder, allocator);
}
PVG_ORIGINAL(argumentBuffers);
static void pvgArgumentBuffers(id self, SEL selector, const id *buffers, const NSUInteger *offsets, NSRange range, uint32_t encoder, id allocator) {
    typedef void (*F)(id, SEL, const id *, const NSUInteger *, NSRange, uint32_t, id);
    NSUInteger adjusted[64]; BOOL any = NO;
    if (buffers && range.length <= 64 && !pvgNesting)
        for (NSUInteger i = 0; i < range.length; i++) {
            NSUInteger offset = pvgBufferOffset(buffers[i]);
            adjusted[i] = (offsets ? offsets[i] : 0) + offset; any |= offset != 0;
        }
    PVG_CALL_VOID(argumentBuffers, F, buffers, any ? adjusted : offsets, range, encoder, allocator);
}
PVG_ORIGINAL(textureWithBuffer);
static uint32_t pvgTextureWithBuffer(id self, SEL selector, id buffer, id descriptor, NSUInteger offset, NSUInteger bytesPerRow, id allocator) {
    PVG_ADJUST(offset, buffer);
    return PVG_CALL(textureWithBuffer, uint32_t (*)(id, SEL, id, id, NSUInteger, NSUInteger, id), buffer, descriptor, offset, bytesPerRow, allocator);
}
PVG_ORIGINAL(tiledTextureWithBuffer);
static uint32_t pvgTiledTextureWithBuffer(id self, SEL selector, id buffer, id descriptor, NSUInteger offset, NSUInteger bytesPerRow, id allocator) {
    PVG_ADJUST(offset, buffer);
    return PVG_CALL(tiledTextureWithBuffer, uint32_t (*)(id, SEL, id, id, NSUInteger, NSUInteger, id), buffer, descriptor, offset, bytesPerRow, allocator);
}

// A texture over an offset buffer starts at offset + the buffer's offset in its first page. The host asserts (and the
// VM stops) when that is not a multiple of the linear texture alignment, so fail those as Metal does, with nil.
static id pvgOffsetBufferTexture(id self, SEL selector, MTLTextureDescriptor *descriptor, NSUInteger offset, NSUInteger bytesPerRow) {
    NSUInteger total = offset + pvgBufferOffset(self);
    NSUInteger alignment = [[self device] minimumLinearTextureAlignmentForPixelFormat:descriptor.pixelFormat];
    if (alignment && total % alignment) return nil;
    struct objc_super superclass = {self, class_getSuperclass(pvgOffsetBufferClass)};
    pvgNesting++;
    id texture = ((id (*)(struct objc_super *, SEL, id, NSUInteger, NSUInteger))objc_msgSendSuper)(&superclass, selector, descriptor, total, bytesPerRow);
    pvgNesting--;
    return texture;
}

static BOOL pvgHookMethod(const char *className, SEL selector, IMP replacement, IMP *original) {
    Class cls = objc_getClass(className);
    Method method = cls ? class_getInstanceMethod(cls, selector) : NULL;
    if (!method) return NO;
    *original = method_setImplementation(method, replacement);
    return YES;
}
#define PVG_HOOK(cls, sel, name, function) pvgHookMethod(cls, @selector(sel), (IMP)function, &pvgOriginal_##name)

static ptrdiff_t pvgBufferArrayIvarByName(Class cls, const char *name);
static ptrdiff_t pvgBufferArrayIvar(const char *className, const char *name, size_t donorSize, ptrdiff_t donorOffset) {
    // Catalina runs Big Sur's MetalSerializer from our payload, and its ivar names cannot be read there (looking one
    // up crashes in strcmp). Its layout is Big Sur's: use the offsets measured on Big Sur when the class sizes match.
    Dl_info image;
    Class cls = objc_getClass(className);
    if (cls && dladdr((__bridge void *)cls, &image) && image.dli_fname && strstr(image.dli_fname, "/MetalSerializer"))
        return NSProcessInfo.processInfo.operatingSystemVersion.majorVersion < 11 ?
            (class_getInstanceSize(cls) == donorSize ? donorOffset : -1) : pvgBufferArrayIvarByName(cls, name);
    return cls ? pvgBufferArrayIvarByName(cls, name) : -1;
}

static ptrdiff_t pvgBufferArrayIvarByName(Class cls, const char *name) {
    static const char *const layouts[] = {"[31@\"<MTLSerializerBuffer>\"]",
        "{PGSerializerBindings=\"_buffers\"[31{PGPtr<id<PGSerializerBuffer>>=\"_obj\"@\"<PGSerializerBuffer>\"}]"};
    Ivar ivar = class_getInstanceVariable(cls, name);
    const char *type = ivar ? ivar_getTypeEncoding(ivar) : NULL;
    for (unsigned i = 0; type && i < sizeof layouts / sizeof *layouts; i++)
        if (!strncmp(type, layouts[i], strlen(layouts[i]))) return ivar_getOffset(ivar);
    return -1;
}

static void pvgInstallOffsetBuffers(Class deviceClass) {
    if (pvgOriginalNoCopy || NSProcessInfo.processInfo.operatingSystemVersion.majorVersion >= 15) return;
    Method noCopy = class_getInstanceMethod(deviceClass, @selector(newBufferWithBytesNoCopy:length:options:deallocator:));
    Class bufferClass = objc_getClass("AppleParavirtBuffer");
    if (!noCopy || !bufferClass || !class_getInstanceMethod(bufferClass, @selector(initWithDevice:withLength:withOptions:withPointer:withDeallocator:))) return;
    // Big Sur and Monterey use Metal's MTLSerializer encoders; Ventura and Sonoma the driver's PGSerializer ones.
    BOOL pg = objc_getClass("PGSerializerCommandEncoder") != Nil;
    const char *encoder = pg ? "PGSerializerCommandEncoder" : "MTLSerializerCommandEncoder";
    const char *blit = pg ? "PGSerializerBlitCommandEncoder" : "MTLSerializerBlitCommandEncoder";
    const char *compute = pg ? "PGSerializerComputeCommandEncoder" : "MTLSerializerComputeCommandEncoder";
    const char *render = pg ? "PGSerializerRenderCommandEncoder" : "MTLSerializerRenderCommandEncoder";
    const char *serializer = pg ? "PGSerializer" : "MTLSerializer";
    pvgComputeBuffersIvar = pvgBufferArrayIvar(compute, pg ? "_bindings" : "buffers", 0x610, 0x88);
    pvgVertexBuffersIvar = pvgBufferArrayIvar(render, pg ? "_vertexBindings" : "vertexBuffers", 0xbc0, 0x620);
    pvgFragmentBuffersIvar = pvgBufferArrayIvar(render, pg ? "_fragmentBindings" : "fragmentBuffers", 0xbc0, 0xa8);
    // Without these an offset buffer would be addressed wrongly; refuse unaligned wraps instead.
    BOOL required = pvgComputeBuffersIvar >= 0 && pvgVertexBuffersIvar >= 0 && pvgFragmentBuffersIvar >= 0
        && (pg ? PVG_HOOK(encoder, setBuffers:offsets:withRange:withCommand:bindings:, setBuffersBindings, pvgSetBuffersBindings)
               : PVG_HOOK(encoder, setBuffers:offsets:withRange:withCommand:array:rangeMax:, setBuffers, pvgSetBuffers))
        && PVG_HOOK(blit, copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:, copyBufferToTexture, pvgCopyBufferToTexture)
        && PVG_HOOK(blit, copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:, copyTextureToBuffer, pvgCopyTextureToBuffer)
        && PVG_HOOK(blit, copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:, copyBufferToBuffer, pvgCopyBufferToBuffer)
        && PVG_HOOK(blit, fillBuffer:range:value:, fillBuffer, pvgFillBuffer);
    pvgOriginalNoCopy = method_setImplementation(noCopy, (IMP)pvgNoCopy);
    if (!required) return;
    PVG_HOOK(blit, fillBuffer:range:pattern4:, fillPattern, pvgFillPattern);
    PVG_HOOK(blit, copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:, copyBufferToTextureOptions, pvgCopyBufferToTextureOptions);
    PVG_HOOK(blit, copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:, copyTextureToBufferOptions, pvgCopyTextureToBufferOptions);
    PVG_HOOK(blit, resolveCounters:inRange:destinationBuffer:destinationOffset:, resolveCounters, pvgResolveCounters);
    PVG_HOOK(compute, setBufferOffset:atIndex:, computeBufferOffset, pvgComputeBufferOffset);
    PVG_HOOK(render, setVertexBufferOffset:atIndex:, vertexBufferOffset, pvgVertexBufferOffset);
    PVG_HOOK(render, setFragmentBufferOffset:atIndex:, fragmentBufferOffset, pvgFragmentBufferOffset);
    PVG_HOOK(compute, dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:, dispatchIndirect, pvgDispatchIndirect);
    PVG_HOOK(compute, setStageInRegionWithIndirectBuffer:indirectBufferOffset:, stageInIndirect, pvgStageInIndirect);
    PVG_HOOK(compute, executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:, computeExecuteIndirect, pvgComputeExecuteIndirect);
    PVG_HOOK(render, executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:, renderExecuteIndirect, pvgRenderExecuteIndirect);
    PVG_HOOK(render, drawPrimitives:indirectBuffer:indirectBufferOffset:, drawIndirect, pvgDrawIndirect);
    PVG_HOOK(render, drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:, drawIndexed, pvgDrawIndexed);
    PVG_HOOK(render, drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:, drawIndexedInstanced, pvgDrawIndexedInstanced);
    PVG_HOOK(render, drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:, drawIndexedBase, pvgDrawIndexedBase);
    PVG_HOOK(render, drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:, drawIndexedIndirect, pvgDrawIndexedIndirect);
    PVG_HOOK(render, drawPatches:patchIndexBuffer:patchIndexBufferOffset:indirectBuffer:indirectBufferOffset:, drawPatchesIndirect, pvgDrawPatchesIndirect);
    PVG_HOOK(render, drawPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:instanceCount:baseInstance:, drawPatches, pvgDrawPatches);
    PVG_HOOK(render, drawIndexedPatches:patchIndexBuffer:patchIndexBufferOffset:controlPointIndexBuffer:controlPointIndexBufferOffset:indirectBuffer:indirectBufferOffset:, drawIndexedPatchesIndirect, pvgDrawIndexedPatchesIndirect);
    PVG_HOOK(render, drawIndexedPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:controlPointIndexBuffer:controlPointIndexBufferOffset:instanceCount:baseInstance:, drawIndexedPatches, pvgDrawIndexedPatches);
    PVG_HOOK(render, setTessellationFactorBuffer:offset:instanceStride:, tessellationFactors, pvgTessellationFactors);
    PVG_HOOK(serializer, argumentEncoderSetArgumentBuffer:offset:encoderRef:allocator:, argumentBuffer, pvgArgumentBuffer);
    PVG_HOOK(serializer, argumentEncoderSetBuffers:offsets:withRange:encoderRef:allocator:, argumentBuffers, pvgArgumentBuffers);
    PVG_HOOK(serializer, newTextureWithBuffer:descriptor:offset:bytesPerRow:allocator:, textureWithBuffer, pvgTextureWithBuffer);
    PVG_HOOK(serializer, newTiledTextureWithBuffer:descriptor:offset:bytesPerRow:allocator:, tiledTextureWithBuffer, pvgTiledTextureWithBuffer);
    Class offsetClass = objc_allocateClassPair(bufferClass, "PVGOffsetBuffer", 0);
    if (!offsetClass || !class_addIvar(offsetClass, "_pvgOffset", sizeof(NSUInteger), 3, @encode(NSUInteger))
        || !class_addIvar(offsetClass, "_pvgLength", sizeof(NSUInteger), 3, @encode(NSUInteger))) return;
    class_addMethod(offsetClass, @selector(contents), (IMP)pvgOffsetBufferContents, "^v16@0:8");
    class_addMethod(offsetClass, @selector(length), (IMP)pvgOffsetBufferLength, "Q16@0:8");
    class_addMethod(offsetClass, @selector(newTextureWithDescriptor:offset:bytesPerRow:), (IMP)pvgOffsetBufferTexture, "@40@0:8@16Q24Q32");
    if (class_getInstanceMethod(bufferClass, sel_registerName("newTiledTextureWithDescriptor:offset:bytesPerRow:")))
        class_addMethod(offsetClass, sel_registerName("newTiledTextureWithDescriptor:offset:bytesPerRow:"), (IMP)pvgOffsetBufferTexture, "@40@0:8@16Q24Q32");
    objc_registerClassPair(offsetClass);
    pvgOffsetIvarOffset = ivar_getOffset(class_getInstanceVariable(offsetClass, "_pvgOffset"));
    pvgLengthIvarOffset = ivar_getOffset(class_getInstanceVariable(offsetClass, "_pvgLength"));
    pvgOffsetBufferClass = offsetClass;
}
// Big Sur's renderer builds OpenCL kernels with -fapplecl-* options, which it passes through
// -[MTLCompileOptionsInternal setAdditionalCompilerArguments:]. Catalina's Metal compiler rejects them
// (clBuildProgram fails with -11); they only select Big Sur's OpenCL extensions, so drop them on Catalina.
static IMP originalSetCompilerArguments;
static void setCompilerArgumentsWithoutAppleCL(id self, SEL selector, NSString *arguments) {
    NSMutableArray *kept = [NSMutableArray array];
    for (NSString *token in [arguments componentsSeparatedByString:@" "])
        if (token.length && ![token hasPrefix:@"-fapplecl-"]) [kept addObject:token];
    ((void (*)(id, SEL, NSString *))originalSetCompilerArguments)(self, selector, arguments ? [kept componentsJoinedByString:@" "] : nil);
}

// Big Sur's renderer uploads 2vuy (UYVY) CoreVideo frames, such as the camera's decoded Motion-JPEG,
// as MTLPixelFormatYCBCR8_422_1P_REV (562), a format Big Sur added. Catalina's Metal asserts on it in
// -[MTLTextureDescriptorInternal setPixelFormat:] and Photo Booth aborts, though the paravirtual device
// hands the texture to the host, whose Metal supports it (Big Sur guests use the same path). On Catalina,
// pass the check with BGRG422, the public format with the same byte order, then store 562 in the
// descriptor's pixelFormat (MTLTextureDescriptorPrivate, after textureType) for the host.
enum { PVGYCbCr422Rev = 562 };
static IMP originalSetPixelFormat;
static ptrdiff_t pvgPixelFormatOffset = -1;
static void setPixelFormatWithYCbCr422Rev(id self, SEL selector, NSUInteger format) {
    if (format != PVGYCbCr422Rev || pvgPixelFormatOffset < 0) {
        ((void (*)(id, SEL, NSUInteger))originalSetPixelFormat)(self, selector, format);
        return;
    }
    ((void (*)(id, SEL, NSUInteger))originalSetPixelFormat)(self, selector, MTLPixelFormatBGRG422);
    NSUInteger *stored = (NSUInteger *)((char *)self + pvgPixelFormatOffset);
    if (*stored == MTLPixelFormatBGRG422) *stored = format;
}
static void installCatalinaYCbCr422Rev(void) {
    static const char layout[] = "{MTLTextureDescriptorPrivate=\"textureType\"Q\"pixelFormat\"Q";
    Class cls = objc_getClass("MTLTextureDescriptorInternal");
    Ivar storage = cls ? class_getInstanceVariable(cls, "_private") : NULL;
    const char *type = storage ? ivar_getTypeEncoding(storage) : NULL;
    Method setter = cls ? class_getInstanceMethod(cls, @selector(setPixelFormat:)) : NULL;
    if (!setter || !type || originalSetPixelFormat ||
        strncmp(type, layout, sizeof layout - 1) != 0) return;
    pvgPixelFormatOffset = ivar_getOffset(storage) + (ptrdiff_t)sizeof(uint64_t);
    originalSetPixelFormat = method_setImplementation(setter, (IMP)setPixelFormatWithYCbCr422Rev);
}

__attribute__((constructor)) static void enablePVGProfile(void) {
    // Enable the donor renderer's compatibility profile only for PVG devices.
    // The Big Sur x86 renderer chooses desktop profiles by vendorName, then
    // refines individual capabilities with Metal feature queries. Our current
    // physical host is Intel. Do not advertise Apple-silicon GPU families.
    if (getenv("PVG_GL_DISABLE_COMPAT")) return;
    @autoreleasepool {
        // This adapter is loaded as part of the GL driver, not injected into
        // applications. Normal Finder/LaunchServices launches must not need
        // a shell environment flag. Leave non-PVG devices untouched.
        NSArray *devices=[MTLCopyAllDevices() autorelease];
        BOOL hasPVG=NO;
        for(id device in devices)
            if([NSStringFromClass([device class]) isEqualToString:@"AppleParavirtDevice"])hasPVG=YES;
        if(!hasPVG)return;
        // Keep the devices for the life of the process, as on real hardware. Metal's device cleanup
        // queue can otherwise run after OpenCL released the last reference (Geekbench 5 on Big Sur).
        static NSArray *pinnedDevices; pinnedDevices=[devices retain];
        for(id device in devices)
            if([NSStringFromClass([device class]) isEqualToString:@"AppleParavirtDevice"])pvgInstallOffsetBuffers([device class]);
        pvgInstallBigSurTextureUsage();
        installCompletedHandlerGuard();
        NSOperatingSystemVersion os=NSProcessInfo.processInfo.operatingSystemVersion;
        Method compilerArguments=class_getInstanceMethod(object_getClass([[MTLCompileOptions new] autorelease]),sel_registerName("setAdditionalCompilerArguments:"));
        if(os.majorVersion==10&&os.minorVersion==15&&compilerArguments&&!originalSetCompilerArguments)
            originalSetCompilerArguments=method_setImplementation(compilerArguments,(IMP)setCompilerArgumentsWithoutAppleCL);
        if(os.majorVersion==10&&os.minorVersion==15)installCatalinaYCbCr422Rev();
        // Catalina stores this descriptor flag and copies it into the queue;
        // the donor PVG implementation has no uses of the flag. Preserve its
        // observable state on Mojave rather than discarding the setter.
        Class queueDescriptor=objc_getClass("MTLCommandQueueDescriptorInternal");
        if(getenv("PVG_GL_TRACE_RESOURCES")&&!originalResourceDiagnostic) {
            Class resource=objc_getClass("MTLIOAccelResource");
            SEL init=sel_registerName("initWithDevice:remoteStorageResource:options:args:argsSize:");
            Method method=class_getInstanceMethod(resource,init);
            if(method) {
                originalResourceDiagnostic=method_getImplementation(method);
                class_replaceMethod(resource,init,(IMP)traceDepthResource,method_getTypeEncoding(method));
            }
        }
        class_addMethod(objc_getClass("MTLIOAccelDevice"),sel_registerName("newGLDrawable"),(IMP)PVGNewGLDrawable,"@@:");
        BOOL openGLQueue=class_addMethod(queueDescriptor,sel_registerName("setIsOpenGLQueue:"),(IMP)setOpenGLQueue,"v@:c");
        if(openGLQueue)class_addMethod(queueDescriptor,sel_registerName("isOpenGLQueue"),(IMP)isOpenGLQueue,"c@:");
        Class computeDescriptor=objc_getClass("MTLComputePipelineDescriptorInternal");
        if(computeDescriptor&&class_addMethod(computeDescriptor,sel_registerName("setOpenCLModeEnabled:"),(IMP)setOpenCLMode,"v@:c"))
            class_addMethod(computeDescriptor,sel_registerName("openCLModeEnabled"),(IMP)openCLMode,"c@:");
        Class computeReflection=objc_getClass("MTLComputePipelineReflectionInternal");
        if(computeReflection)class_addMethod(computeReflection,sel_registerName("pluginReturnData"),(IMP)noComputePluginData,"@@:");
        Class descriptor = objc_getClass("MTLRenderPipelineDescriptorInternal");
        // Research only: Catalina's PVG pipeline serializer does not transmit
        // the native OpenGL-mode bit (private flags bit7). Lowering is handled
        // explicitly above. Full descriptor copy/cache semantics remain to be
        // validated before this adapter is suitable for global activation.
        installOpenGLMode(descriptor,0);
        Class passDescriptor=objc_getClass("MTLRenderPassDescriptorInternal");
        installRasterSamples(passDescriptor);
        installSamplePositions(passDescriptor);
        // Live inspection of donor writeDescriptor confirms its PVG wire
        // format omits dither (also on Catalina, which has native accessors).
        // Preserve observable descriptor state; do not claim hardware dithering.
        if(class_addMethod(passDescriptor,sel_registerName("setDitherEnabled:"),(IMP)setDither,"v@:c"))
            class_addMethod(passDescriptor,sel_registerName("isDitherEnabled"),(IMP)isDither,"c@:");
        for(NSString *name in @[@"MTLRenderPassColorAttachmentDescriptorInternal",@"MTLRenderPassDepthAttachmentDescriptorInternal",@"MTLRenderPassStencilAttachmentDescriptorInternal"])
            class_addMethod(objc_getClass(name.UTF8String),sel_registerName("setYInvert:"),(IMP)requireDisabledGLFeature,"v@:c");
        installOpenGLMode(passDescriptor,1);
        for(NSString *setter in @[@"setPointCoordLowerLeft:",@"setPointSizeOutputVS:",@"setTwoSideEnabled:",@"setNeedsCustomBorderColorSamplers:"])
            class_addMethod(descriptor,sel_registerName(setter.UTF8String),(IMP)requireDisabledGLFeature,"v@:c");
        // Absent-only, default-state bring-up. Reject nondefault coverage;
        // dropping those values would silently break real MSAA semantics.
        class_addMethod(descriptor,sel_registerName("setSampleCoverageInvert:"),(IMP)defaultSampleCoverageInvert,"v@:c");
        class_addMethod(descriptor,sel_registerName("setSampleCoverage:"),(IMP)defaultSampleCoverage,"v@:f");
        if(class_addMethod(descriptor,sel_registerName("setLogicOperationEnabled:"),(IMP)disabledLogicOperation,"v@:c"))
            class_addMethod(descriptor,sel_registerName("setLogicOperation:"),(IMP)storeDisabledLogicOperation,"v@:Q");
        Class textureDescriptor=objc_getClass("MTLTextureDescriptorInternal");
        Class textureBase=objc_getClass("MTLIOAccelTexture");
        SEL oldView=sel_registerName("initWithTexture:pixelFormat:textureType:levels:slices:");
        Method oldViewMethod=class_getInstanceMethod(textureBase,oldView);
        if(oldViewMethod) {
            originalTextureViewInit=method_getImplementation(oldViewMethod);
            class_addMethod(textureBase,sel_registerName("initWithTexture:pixelFormat:textureType:levels:slices:swizzle:"),
                (IMP)initIdentityTextureView,"@@:@QQ{_NSRange=QQ}{_NSRange=QQ}I");
        }
        Class samplerDescriptor=objc_getClass("MTLSamplerDescriptorInternal");
        if(class_addMethod(samplerDescriptor,sel_registerName("setForceSeamsOnCubemapFiltering:"),(IMP)requireDisabledGLFeature,"v@:c"))
            class_addMethod(samplerDescriptor,sel_registerName("forceSeamsOnCubemapFiltering"),(IMP)noUnalignedVertexFetch,"c@:");
        if(class_addMethod(samplerDescriptor,sel_registerName("setPixelFormat:"),(IMP)requireInvalidSamplerFormat,"v@:Q"))
            class_addMethod(samplerDescriptor,sel_registerName("pixelFormat"),(IMP)zeroSamplerValue,"Q@:");
        for(unsigned component=0;component<4;component++) {
            NSString *name=[NSString stringWithFormat:@"setCustomBorderColorValue_%u:",component];
            if(class_addMethod(samplerDescriptor,sel_registerName(name.UTF8String),(IMP)requireZeroBorderComponent,"v@:I")) {
                name=[NSString stringWithFormat:@"customBorderColorValue_%u",component];
                class_addMethod(samplerDescriptor,sel_registerName(name.UTF8String),(IMP)zeroSamplerValue,"I@:");
            }
        }
        // With identity channel mapping, enabling write swizzles changes no
        // pixel values. Retain the flag, but reject nonidentity keys until the
        // older texture-view/serializer path can carry them correctly.
        class_addMethod(textureDescriptor,sel_registerName("setWriteSwizzleEnabled:"),(IMP)setWriteSwizzle,"v@:c");
        class_addMethod(textureDescriptor,sel_registerName("writeSwizzleEnabled"),(IMP)writeSwizzle,"c@:");
        class_addMethod(textureDescriptor,sel_registerName("swizzleKey"),(IMP)identitySwizzle,"I@:");
        class_addMethod(textureDescriptor,sel_registerName("setSwizzleKey:"),(IMP)requireIdentitySwizzle,"v@:I");
        class_addMethod(descriptor, sel_registerName("setDepthStencilWriteDisabled:"),
            (IMP)defaultDepthStencilWriteMode, "v@:c");
        class_addMethod(objc_getClass("MTLRenderPassDescriptorInternal"),
            sel_registerName("setPointCoordYFlipEnabled:"), (IMP)researchPointCoordFlip, "v@:c");
        if(openGLQueue)preserveDescriptorCopies(); // Mojave-only absent API path
        for (id device in devices) {
            if (![NSStringFromClass([device class]) isEqualToString:@"AppleParavirtDevice"])
                continue;
            installSwizzleSerialization(device);
            for (NSString *encoderClassName in @[@"MTLSerializerRenderCommandEncoder", @"AppleParavirtRenderCommandEncoder"]) {
                Class encoderClass = objc_getClass(encoderClassName.UTF8String);
                if (!encoderClass) continue;
                class_addMethod(encoderClass, sel_registerName("setDepthCleared"), (IMP)ignoreEncoderClearHint, "v@:");
                class_addMethod(encoderClass, sel_registerName("setStencilCleared"), (IMP)ignoreEncoderClearHint, "v@:");
            }
            if(getenv("PVG_GL_TRACE_TEXTURES")&&!originalTextureCreate) {
                SEL create=sel_registerName("newTextureWithDescriptor:");
                Method method=class_getInstanceMethod([device class],create);
                if(method) {
                    originalTextureCreate=method_getImplementation(method);
                    class_replaceMethod([device class],create,(IMP)traceTextureCreate,method_getTypeEncoding(method));
                }
            }
            class_addMethod(objc_getClass("AppleParavirtTexture"),sel_registerName("swizzleKey"),(IMP)textureViewSwizzle,"I@:");
            if(openGLQueue&&!originalQueue) {
                SEL create=sel_registerName("newCommandQueueWithDescriptor:");
                Method method=class_getInstanceMethod([device class],create);
                if(method) {
                    originalQueue=method_getImplementation(method);
                    class_addMethod(objc_getClass("AppleParavirtCommandQueue"),sel_registerName("isOpenGLQueue"),(IMP)isOpenGLQueue,"c@:");
                    class_replaceMethod([device class],create,(IMP)createGLQueue,method_getTypeEncoding(method));
                }
            }
            for (NSString *access in @[@"readsDepth", @"writesDepth", @"readsStencil", @"writesStencil"])
                class_addMethod(objc_getClass("AppleParavirtDepthStencilState"),
                    sel_registerName(access.UTF8String), (IMP)conservativeDepthStencilAccess, "c@:");
            // Big Sur's write-only test calls IOAccelResourceTestEvent(res,1);
            // Catalina's isComplete calls the same API with 0 (all accesses).
            // Reuse the older, stronger test without touching private ivars.
            // This can conservatively delay reuse while readers are active,
            // but must never report a pending writer as completed.
            for (NSString *name in @[@"AppleParavirtTexture", @"AppleParavirtBuffer"]) {
                Class resource = objc_getClass(name.UTF8String);
                Method complete = class_getInstanceMethod(resource, sel_registerName("isComplete"));
                if (complete) class_addMethod(resource, sel_registerName("isWriteComplete"),
                    method_getImplementation(complete), method_getTypeEncoding(complete));
            }
            SEL selector = sel_registerName("vendorName");
            if(getenv("PVG_GL_MAX_SAMPLES_4")&&!originalSampleCountSupport) {
                SEL samples=sel_registerName("supportsTextureSampleCount:");
                Method support=class_getInstanceMethod([device class],samples);
                if(support) {
                    originalSampleCountSupport=method_getImplementation(support);
                    class_replaceMethod([device class],samples,
                        (IMP)supportsConservativeSampleCount,method_getTypeEncoding(support));
                }
            }
            Method method = class_getInstanceMethod([device class], selector);
            if (method) class_replaceMethod([device class], selector,
                (IMP)intelProfile, method_getTypeEncoding(method));
            class_addMethod([device class], sel_registerName("supportsUnalignedVertexFetch"),
                (IMP)noUnalignedVertexFetch, "c@:");
            // Mojave lacks the later format capability query. Do not claim
            // 32-bit-per-channel MSAA before that format has been validated;
            // ordinary RGBA8 MSAA is independent and remains enabled.
            class_addMethod([device class], sel_registerName("supports32bpcMSAATextures"),
                (IMP)noUnalignedVertexFetch, "c@:");
            // Complete the donor initialization query set on older Metal.
            // Only absent methods get conservative answers; native capability
            // results remain intact. These optional features need a separate
            // format/semantics matrix before advertising support on Mojave.
            for (NSString *query in @[@"supportsTexture2DMultisampleArray",
                @"supportsBlackOrWhiteSamplerBorderColors", @"supportsCustomBorderColor",
                @"supportsSamplerAddressModeClampToHalfBorder", @"supportsMirrorClampToEdgeSamplerMode",
                @"supportsQueryTextureLOD", @"supportsForceSeamsOnCubemaps", @"supportsArgumentBuffersTier2",
                @"hasUnifiedMemory"])
                class_addMethod([device class],sel_registerName(query.UTF8String),(IMP)noUnalignedVertexFetch,"c@:");
            class_addMethod([device class], sel_registerName("supportsPrimitiveType:"),
                (IMP)basicPrimitiveType, "c@:Q");
            // Big Sur's GLCoreIR entry uses bitcode type 1; Catalina's GLIR
            // implementation builds the same type-1 function metadata. Big
            // Sur's separate legacy GLIR entry can instead select type 3.
            // Verified by disassembling both framework implementations.
            Method glIR = class_getInstanceMethod([device class],
                sel_registerName("newFunctionWithGLIR:inputsDescription:functionType:"));
            if (glIR) {
                originalGLIR = method_getImplementation(glIR);
                class_addMethod([device class],
                    sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:"),
                    (IMP)coreIRFunction, method_getTypeEncoding(glIR));
            } else if (([NSProcessInfo processInfo].operatingSystemVersion.majorVersion == 10 &&
                        [NSProcessInfo processInfo].operatingSystemVersion.minorVersion == 14) ||
                       getenv("PVG_GL_TEST_MOJAVE_LOWERING")) {
                // Normal Mojave launches need the GLIR lowering bridge too.
                // This loop is restricted to AppleParavirtDevice; Catalina's
                // existing GLIR implementation continues through the branch
                // above. No native-frontend experimental hooks are enabled.
                class_addMethod([device class],sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:"),
                    (IMP)mojaveCoreIRFunction,"@@:^v@Q");
            }
            SEL pipeline = sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:");
            Method pipelineMethod = class_getInstanceMethod([device class], pipeline);
            if (pipelineMethod && !originalPipeline) {
                originalPipeline = method_getImplementation(pipelineMethod);
                class_replaceMethod([device class], pipeline, (IMP)tracePipeline,
                    method_getTypeEncoding(pipelineMethod));
            }
            SEL simple=sel_registerName("newRenderPipelineStateWithDescriptor:error:");
            Method simpleMethod=class_getInstanceMethod([device class],simple);
            if(simpleMethod&&!originalSimplePipeline) {
                originalSimplePipeline=method_getImplementation(simpleMethod);
                class_replaceMethod([device class],simple,(IMP)traceSimplePipeline,method_getTypeEncoding(simpleMethod));
            }
        }
    }
}
