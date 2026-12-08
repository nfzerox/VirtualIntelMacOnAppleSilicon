/* Headless OpenGL command accelerator for PVG coexistence. IOAccelerator is
 * the graphics-service base accepted by Mojave's system-graphics sandbox
 * rule. IOMatchCategory alone does not satisfy its superclass check.
 * No framebuffer, IOGLBundleName or Metal plug-in is published here: PVG
 * remains the display/Metal provider and supplies CGL's display device. */
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <sys/systm.h>
#include "../../vendor/source/VMsvga2/vminclude/vim_gl_headless.h"
#include "../../vendor/source/VMsvga2/AC/UCMethods.h"
#include "../../vendor/source/VMsvga2/vmutil/PhysicalSegment.h"

class PassthroughOpenGLTransport;
class PassthroughOpenGLTransportClient : public IOUserClient {
    OSDeclareDefaultStructors(PassthroughOpenGLTransportClient)
    static constexpr unsigned kMaxScatterSlots = 8;
    struct ScatterSlot {
        uint32_t token = 0;
        uint32_t count = 0;
        uint32_t bytes = 0;
        bool upload = false;
        IOMemoryDescriptor *memory = nullptr;
        VIMGLScatterMemorySegment *segments = nullptr;
    };
    PassthroughOpenGLTransport *provider_ = nullptr;
    task_t owner_ = nullptr;
    IOLock *lock_ = nullptr;
    unsigned slot_ = VIM_GL_HEADLESS_SLOTS;
    uint32_t token_ = 0;
    uint32_t capabilities_ = 0, scatter_serial_ = 0;
    ScatterSlot scatter_slots_[kMaxScatterSlots];
    addr64_t *page_cache_ = nullptr;
    uint32_t page_cache_cap_ = 0;
    void clearScatterSlot(ScatterSlot &s, bool free_segments);
    void clearAllScatters(bool free_segments);
    void closeEndpoint();
    static IOReturn transfer(OSObject *,void *,IOExternalMethodArguments *);
    static IOReturn exchange(OSObject *,void *,IOExternalMethodArguments *);
    static IOReturn scatter(OSObject *,void *,IOExternalMethodArguments *);
    IOReturn exchangeTrap(void *,void *,void *,void *,void *,void *);
    IOReturn scatterLocked(IOExternalMethodArguments *);
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;
    IOReturn clientClose() override;
    void free() override;
    IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP,UInt32 index) override;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,
                           OSObject *,void *) override;
};
class PassthroughOpenGLTransport : public IOAccelerator {
    OSDeclareDefaultStructors(PassthroughOpenGLTransport)
    IOMemoryMap *registers_ = nullptr, *mailbox_ = nullptr;
    IOLock *slots_lock_ = nullptr;
    uint64_t slots_ = 0;
public:
    bool start(IOService *provider) override {
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice,provider);
        if (!pci || !IOAccelerator::start(provider)) return false;
        pci->setMemoryEnable(true);
        registers_ = pci->mapDeviceMemoryWithIndex(0);
        mailbox_ = pci->mapDeviceMemoryWithIndex(1);
        slots_lock_ = IOLockAlloc();
        if (!registers_ || !mailbox_ || !slots_lock_ || registers_->getLength()<12 ||
            mailbox_->getLength()!=VIM_GL_HEADLESS_MAILBOX_BYTES) return false;
        volatile uint32_t *registers = reinterpret_cast<volatile uint32_t *>(registers_->getVirtualAddress());
        if (registers[0]!=VIM_GL_MAGIC || registers[1]!=VIM_GL_HEADLESS_VERSION) return false;
        registerService();return true;
    }
    void free() override {
        OSSafeReleaseNULL(registers_);OSSafeReleaseNULL(mailbox_);
        if (slots_lock_) IOLockFree(slots_lock_);
        IOAccelerator::free();
    }
    unsigned acquireSlot() {
        IOLockLock(slots_lock_);unsigned index=0;
        for (;index<VIM_GL_HEADLESS_SLOTS;++index) {
            if (!(slots_ & (1ULL<<index))) { slots_|=1ULL<<index;break; }
        }
        IOLockUnlock(slots_lock_);return index;
    }
    void releaseSlot(unsigned slot) {
        IOLockLock(slots_lock_);slots_&=~(1ULL<<slot);IOLockUnlock(slots_lock_);
    }
    VIMGLDevicePacket *packet(unsigned slot) {
        return reinterpret_cast<VIMGLDevicePacket *>(mailbox_->getVirtualAddress()+
            static_cast<uint64_t>(slot)*VIM_GL_HEADLESS_SLOT_BYTES);
    }
    void submit(unsigned slot) {
        OSSynchronizeIO();
        volatile uint32_t *doorbell=reinterpret_cast<volatile uint32_t *>(
            registers_->getVirtualAddress()+VIM_GL_HEADLESS_DOORBELL);
        *doorbell=slot;OSSynchronizeIO();
    }
    uint32_t ramCapabilities() const {
        if (registers_->getLength()<16) return 0;
        volatile uint32_t *value=reinterpret_cast<volatile uint32_t *>(
            registers_->getVirtualAddress()+VIM_GL_HEADLESS_CAPABILITIES_REGISTER);
        return *value & VIM_GL_HEADLESS_RAM_CAPABILITIES;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,OSDictionary *properties,
                          IOUserClient **output) override {
        if (!output || type!=2 || isInactive()) return kIOReturnUnsupported;
        auto client=new PassthroughOpenGLTransportClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task,security,type,properties) || !client->attach(this)) {
            client->release();return kIOReturnNoResources;
        }
        if (!client->start(this)) {
            client->detach(this);client->release();return kIOReturnNoResources;
        }
        *output=client;return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(PassthroughOpenGLTransport,IOAccelerator)
OSDefineMetaClassAndStructors(PassthroughOpenGLTransportClient,IOUserClient)

bool PassthroughOpenGLTransportClient::initWithTask(task_t task,void *security,UInt32 type,
                                                   OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(task,security,type,properties)) return false;
    owner_=task;lock_=IOLockAlloc();return lock_!=nullptr;
}
bool PassthroughOpenGLTransportClient::start(IOService *service)
{
    provider_=OSDynamicCast(PassthroughOpenGLTransport,service);
    if (!provider_ || !IOUserClient::start(service)) { provider_=nullptr;return false; }
    provider_->retain();slot_=provider_->acquireSlot();
    return slot_<VIM_GL_HEADLESS_SLOTS;
}
void PassthroughOpenGLTransportClient::closeEndpoint()
{
    if (lock_) IOLockLock(lock_);
    if (provider_ && slot_<VIM_GL_HEADLESS_SLOTS) {
        if (token_) {
            VIMGLDevicePacket *p=provider_->packet(slot_);
            bzero(p,sizeof(*p));p->magic=VIM_GL_MAGIC;p->action=VIM_GL_HEADLESS_CLOSE;
            p->token=token_;p->result=-1;provider_->submit(slot_);token_=0;
        }
        // The synchronous close has drained accepted I/O before releasing pins.
        clearAllScatters(true);capabilities_=0;
        if (page_cache_) {
            IOFree(page_cache_,page_cache_cap_*sizeof(*page_cache_));
            page_cache_=nullptr;page_cache_cap_=0;
        }
        provider_->releaseSlot(slot_);slot_=VIM_GL_HEADLESS_SLOTS;
    }
    if (lock_) IOLockUnlock(lock_);
}
IOReturn PassthroughOpenGLTransportClient::clientClose()
{
    closeEndpoint();terminate();return kIOReturnSuccess;
}
void PassthroughOpenGLTransportClient::free()
{
    if (provider_ && slot_<VIM_GL_HEADLESS_SLOTS) closeEndpoint();
    clearAllScatters(true);
    if (page_cache_) {
        IOFree(page_cache_,page_cache_cap_*sizeof(*page_cache_));
        page_cache_=nullptr;page_cache_cap_=0;
    }
    OSSafeReleaseNULL(provider_);
    if (lock_) IOLockFree(lock_);
    IOUserClient::free();
}
IOExternalTrap *PassthroughOpenGLTransportClient::getTargetAndTrapForIndex(IOService **targetP,UInt32 index)
{
    static const IOExternalTrap trap={nullptr,reinterpret_cast<IOTrap>(&PassthroughOpenGLTransportClient::exchangeTrap)};
    if (!targetP || index!=VIM_GL_EXCHANGE_TRAP) return nullptr;
    *targetP=this;
    return const_cast<IOExternalTrap *>(&trap);
}
IOReturn PassthroughOpenGLTransportClient::exchangeTrap(void *input,void *input_size_arg,void *output,
    void *output_size_arg,void *reserved0,void *reserved1)
{
    size_t input_size=reinterpret_cast<uintptr_t>(input_size_arg);
    size_t output_size=reinterpret_cast<uintptr_t>(output_size_arg);
    user_addr_t input_address=reinterpret_cast<user_addr_t>(input);
    user_addr_t output_address=reinterpret_cast<user_addr_t>(output);
    if (!input || !output || reserved0 || reserved1 || input_size<sizeof(VIMGLExchange) ||
        input_size>VIM_GL_LARGE_EXCHANGE_LIMIT || !output_size || output_size>VIM_GL_EXCHANGE_LIMIT ||
        input_address+input_size<input_address || output_address+output_size<output_address || !lock_)
        return kIOReturnBadArgument;
    IOLockLock(lock_);IOReturn result=kIOReturnSuccess;
    VIMGLExchange request;
    if (!provider_ || slot_>=VIM_GL_HEADLESS_SLOTS || !token_) result=kIOReturnNotOpen;
    else if (current_task()!=owner_) result=kIOReturnNotPermitted;
    else if (input_size>((capabilities_&VIM_GL_RESULT_CAP_LARGE_EXCHANGE)?VIM_GL_LARGE_EXCHANGE_LIMIT:VIM_GL_EXCHANGE_LIMIT))
        result=kIOReturnBadArgument;
    else if (copyin(input_address,&request,sizeof(request))) result=kIOReturnVMError;
    else if (request.version!=1 || request.reserved || !request.send_bytes ||
             request.send_bytes!=input_size-sizeof(request) || request.receive_bytes!=output_size)
        result=kIOReturnBadArgument;
    else {
        VIMGLDevicePacket *p=provider_->packet(slot_);
        bzero(p,sizeof(*p));p->magic=VIM_GL_MAGIC;p->action=13;p->token=token_;
        p->bytes=request.send_bytes;p->reserved=request.receive_bytes;p->result=-1;
        if (copyin(input_address+sizeof(request),p+1,request.send_bytes)) result=kIOReturnVMError;
        else {
            provider_->submit(slot_);
            if (p->result!=static_cast<int32_t>(request.receive_bytes)) result=kIOReturnIOError;
            else if (copyout(p+1,output_address,request.receive_bytes)) result=kIOReturnVMError;
        }
    }
    IOLockUnlock(lock_);return result;
}
IOReturn PassthroughOpenGLTransportClient::transfer(OSObject *object,void *,IOExternalMethodArguments *args)
{
    auto self=static_cast<PassthroughOpenGLTransportClient *>(object);
    VIMGLTransfer request=*static_cast<const VIMGLTransfer *>(args->structureInput);
    if (request.action<1 || request.action>3 || request.bytes>VIM_GL_CHUNK ||
        (request.action==1 && (request.bytes || request.address)) ||
        (request.action!=1 && (!request.bytes || !request.address ||
                              request.address+request.bytes<request.address))) return kIOReturnBadArgument;
    IOLockLock(self->lock_);IOReturn result=kIOReturnSuccess;
    IOMemoryDescriptor *destination=nullptr;bool prepared=false;
    if (!self->provider_ || self->slot_>=VIM_GL_HEADLESS_SLOTS) result=kIOReturnNotOpen;
    else if (current_task()!=self->owner_) result=kIOReturnNotPermitted;
    else if (request.action==1 ? self->token_!=0 : self->token_==0) result=kIOReturnNotOpen;
    if (!result && request.action==3) {
        destination=IOMemoryDescriptor::withAddressRange(request.address,request.bytes,
            kIODirectionIn,self->owner_);
        if (!destination) result=kIOReturnNoMemory;
        else { result=destination->prepare();prepared=!result; }
    }
    if (!result) {
        VIMGLDevicePacket *p=self->provider_->packet(self->slot_);
        bzero(p,sizeof(*p));p->magic=VIM_GL_MAGIC;p->action=request.action;
        p->token=self->token_;p->bytes=request.bytes;p->result=-1;
        if (request.action==1) p->reserved=self->provider_->ramCapabilities();
        if (request.action==2 && copyin(request.address,p+1,request.bytes)) result=kIOReturnVMError;
        if (!result) {
            self->provider_->submit(self->slot_);
            if (p->result<0 || static_cast<uint32_t>(p->result)>request.bytes) result=kIOReturnIOError;
            else if (request.action==1 && (!p->token || p->result)) result=kIOReturnIOError;
            else if (request.action==3 && destination->writeBytes(0,p+1,p->result)!=
                     static_cast<unsigned>(p->result)) result=kIOReturnVMError;
            if (!result) {
                uint32_t caps=p->reserved;
                if (request.action==1) {
                    if (caps&VIM_GL_RESULT_CAP_EXCHANGE) caps|=VIM_GL_RESULT_CAP_EXCHANGE_TRAP;
                    self->token_=p->token;self->capabilities_=caps;
                }
                VIMGLResult response={p->result,request.action==1?caps:0};
                *static_cast<VIMGLResult *>(args->structureOutput)=response;
            }
        }
    }
    if (destination) { if (prepared) destination->complete();destination->release(); }
    IOLockUnlock(self->lock_);return result;
}
IOReturn PassthroughOpenGLTransportClient::exchange(OSObject *object,void *,IOExternalMethodArguments *args)
{
    auto self=static_cast<PassthroughOpenGLTransportClient *>(object);
    VIMGLExchange request=*static_cast<const VIMGLExchange *>(args->structureInput);
    if (request.version!=1 || request.reserved || !request.send_bytes || !request.receive_bytes ||
        request.send_bytes>VIM_GL_EXCHANGE_LIMIT || request.receive_bytes>VIM_GL_EXCHANGE_LIMIT ||
        args->structureInputSize!=sizeof(request)+request.send_bytes ||
        args->structureOutputSize!=request.receive_bytes) return kIOReturnBadArgument;
    IOLockLock(self->lock_);IOReturn result=kIOReturnSuccess;
    if (!self->provider_ || self->slot_>=VIM_GL_HEADLESS_SLOTS || !self->token_) result=kIOReturnNotOpen;
    else if (current_task()!=self->owner_) result=kIOReturnNotPermitted;
    else {
        VIMGLDevicePacket *p=self->provider_->packet(self->slot_);
        bzero(p,sizeof(*p));p->magic=VIM_GL_MAGIC;p->action=13;p->token=self->token_;
        p->bytes=request.send_bytes;p->reserved=request.receive_bytes;p->result=-1;
        memcpy(p+1,static_cast<const VIMGLExchange *>(args->structureInput)+1,request.send_bytes);
        self->provider_->submit(self->slot_);
        if (p->result!=static_cast<int32_t>(request.receive_bytes)) result=kIOReturnIOError;
        else memcpy(args->structureOutput,p+1,request.receive_bytes);
    }
    IOLockUnlock(self->lock_);return result;
}
IOReturn PassthroughOpenGLTransportClient::externalMethod(uint32_t selector,IOExternalMethodArguments *args,
    IOExternalMethodDispatch *,OSObject *,void *)
{
    static const IOExternalMethodDispatch transfers={transfer,0,sizeof(VIMGLTransfer),0,sizeof(VIMGLResult)};
    static const IOExternalMethodDispatch exchanges={exchange,0,kIOUCVariableStructureSize,0,kIOUCVariableStructureSize};
    static const IOExternalMethodDispatch scatters={scatter,0,kIOUCVariableStructureSize,0,sizeof(VIMGLScatterResult)};
    // This bounded endpoint uses MIG's copied in-band bytes only. Refuse
    // out-of-line descriptors before touching a possibly absent buffer.
    if (!args || !args->structureInput || !args->structureOutput ||
        args->structureInputDescriptor || args->structureOutputDescriptor) return kIOReturnBadArgument;
    if (selector==kIOVM2DDirectGLTransfer)
        return IOUserClient::externalMethod(selector,args,const_cast<IOExternalMethodDispatch *>(&transfers),this,nullptr);
    if (selector==kIOVM2DDirectGLExchange && args->structureInputSize>=sizeof(VIMGLExchange))
        return IOUserClient::externalMethod(selector,args,const_cast<IOExternalMethodDispatch *>(&exchanges),this,nullptr);
    if (selector==kIOVM2DDirectGLScatter && args->structureInputSize>=sizeof(VIMGLScatterRequest))
        return IOUserClient::externalMethod(selector,args,const_cast<IOExternalMethodDispatch *>(&scatters),this,nullptr);
    return kIOReturnUnsupported;
}

void PassthroughOpenGLTransportClient::clearScatterSlot(ScatterSlot &s, bool free_segments)
{
    if (s.memory) { s.memory->complete();s.memory->release();s.memory=nullptr; }
    if (free_segments && s.segments) {
        IOFree(s.segments,VIM_GL_RAM_SCATTER_MAX_RANGES*sizeof(*s.segments));
        s.segments=nullptr;
    }
    s.count=s.bytes=s.token=0;s.upload=false;
}
void PassthroughOpenGLTransportClient::clearAllScatters(bool free_segments)
{
    for (unsigned i=0;i<kMaxScatterSlots;++i) clearScatterSlot(scatter_slots_[i],free_segments);
}
IOReturn PassthroughOpenGLTransportClient::scatter(OSObject *object,void *,IOExternalMethodArguments *args)
{
    auto self=static_cast<PassthroughOpenGLTransportClient *>(object);
    IOLockLock(self->lock_);
    IOReturn error=self->scatterLocked(args);
    IOLockUnlock(self->lock_);return error;
}
IOReturn PassthroughOpenGLTransportClient::scatterLocked(IOExternalMethodArguments *args)
{
    if (!provider_ || slot_>=VIM_GL_HEADLESS_SLOTS || !token_) return kIOReturnNotOpen;
    if (current_task()!=owner_) return kIOReturnNotPermitted;
    if (!(capabilities_&VIM_GL_RESULT_CAP_RAM_SCATTER)) return kIOReturnUnsupported;
    VIMGLScatterRequest request;
    memcpy(&request,args->structureInput,sizeof(request));
    const bool preparing=request.action==0 || request.action==4;
    if (request.action==3 || request.action>5) return kIOReturnUnsupported;
    if (args->structureInputSize!=sizeof(request)+(preparing?sizeof(VIMGLScatterRows):0) ||
        request.count>VIM_GL_RAM_SCATTER_MAX_ROWS || (!preparing && request.count)) return kIOReturnBadArgument;
    VIMGLScatterResult response={0,0};
    if (preparing) {
        ScatterSlot *slot=nullptr;
        for (unsigned i=0;i<kMaxScatterSlots;++i) {
            if (!scatter_slots_[i].memory) { slot=&scatter_slots_[i];break; }
        }
        if (!slot) return kIOReturnExclusiveAccess;
        if (request.action==4 && !(capabilities_&VIM_GL_RESULT_CAP_ROW_UPLOAD)) return kIOReturnUnsupported;
        if (!request.count || request.token || !request.bytes ||
            request.bytes>VIM_GL_SCATTER_MAX_BYTES) return kIOReturnBadArgument;
        VIMGLScatterRows rows;
        memcpy(&rows,static_cast<const char *>(args->structureInput)+sizeof(request),sizeof(rows));
        if (!rows.address || !rows.row_bytes || rows.reverse>1 || rows.stride<rows.row_bytes ||
            (uint64_t)rows.row_bytes*request.count!=request.bytes ||
            (request.count>1 && rows.stride>(UINT64_MAX-rows.row_bytes)/(request.count-1))) return kIOReturnBadArgument;
        uint64_t span=(request.count-1)*rows.stride+rows.row_bytes;
        if (span>VIM_GL_SCATTER_MAX_BYTES || rows.address>UINT64_MAX-span) return kIOReturnBadArgument;
        IOMemoryDescriptor *memory=IOMemoryDescriptor::withAddressRange(rows.address,span,
            request.action==4?kIODirectionOut:kIODirectionIn,owner_);
        if (!memory) return kIOReturnNoMemory;
        IOReturn error=memory->prepare();bool prepared=!error;
        if (!error && !slot->segments) {
            slot->segments=static_cast<VIMGLScatterMemorySegment *>(
                IOMalloc(VIM_GL_RAM_SCATTER_MAX_RANGES*sizeof(*slot->segments)));
            if (!slot->segments) error=kIOReturnNoMemory;
        }
        VIMGLScatterMemorySegment *segments=slot->segments;
        uint32_t count=0;
        if (!error && !rows.reverse && rows.stride==rows.row_bytes) {
            uint64_t position=0;
            while (position<span) {
                IOByteCount length=0;addr64_t address=VIMPhysicalSegment(memory,position,&length);
                if (length>span-position) length=span-position;
                if (!length || address>UINT64_MAX-length) { error=kIOReturnUnsupported;break; }
                if (count && segments[count-1].address+segments[count-1].bytes==address)
                    segments[count-1].bytes+=static_cast<uint32_t>(length);
                else if (count<VIM_GL_RAM_SCATTER_MAX_RANGES) {
                    segments[count].address=address;segments[count].bytes=static_cast<uint32_t>(length);
                    segments[count++].kind=1;
                } else { error=kIOReturnUnsupported;break; }
                position+=length;
            }
        } else if (!error) {
            uint64_t page_base_off=rows.address & 0xfffULL;
            uint32_t page_count=static_cast<uint32_t>((page_base_off+span+0xfffULL)>>12);
            if (page_count>page_cache_cap_) {
                addr64_t *nc=static_cast<addr64_t *>(IOMalloc(page_count*sizeof(*nc)));
                if (!nc) error=kIOReturnNoMemory;
                else {
                    if (page_cache_) IOFree(page_cache_,page_cache_cap_*sizeof(*page_cache_));
                    page_cache_=nc;page_cache_cap_=page_count;
                }
            }
            for (uint64_t pos=0;!error && pos<span;) {
                IOByteCount len=0;addr64_t phys=VIMPhysicalSegment(memory,pos,&len);
                if (!len || phys>UINT64_MAX-len) { error=kIOReturnUnsupported;break; }
                if (len>span-pos) len=span-pos;
                for (uint64_t done=0;done<len;) {
                    uint64_t cur=pos+done;
                    uint32_t pg=static_cast<uint32_t>((page_base_off+cur)>>12);
                    uint32_t in_pg=static_cast<uint32_t>((page_base_off+cur)&0xfffULL);
                    uint64_t step=4096ULL-in_pg;
                    if (step>len-done) step=len-done;
                    page_cache_[pg]=(phys+done)-in_pg;
                    done+=step;
                }
                pos+=len;
            }
            for (uint32_t row=0;!error && row<request.count;++row) {
                uint64_t position=(rows.reverse?request.count-1-row:row)*rows.stride;
                uint32_t remaining=rows.row_bytes;
                while (remaining) {
                    uint32_t pg=static_cast<uint32_t>((page_base_off+position)>>12);
                    uint32_t in_pg=static_cast<uint32_t>((page_base_off+position)&0xfffULL);
                    uint32_t chunk=4096u-in_pg;
                    if (chunk>remaining) chunk=remaining;
                    addr64_t address=page_cache_[pg]+in_pg;
                    if (count && segments[count-1].address+segments[count-1].bytes==address)
                        segments[count-1].bytes+=chunk;
                    else if (count<VIM_GL_RAM_SCATTER_MAX_RANGES) {
                        segments[count].address=address;segments[count].bytes=chunk;
                        segments[count++].kind=1;
                    } else { error=kIOReturnUnsupported;break; }
                    position+=chunk;remaining-=chunk;
                }
            }
        }
        if (error) {
            if (prepared) memory->complete();memory->release();
            return error;
        }
        slot->memory=memory;slot->count=count;
        slot->bytes=request.bytes;slot->upload=request.action==4;
        if (!++scatter_serial_) ++scatter_serial_;
        response.token=slot->token=scatter_serial_;
    } else {
        ScatterSlot *slot=nullptr;
        if (request.token) {
            for (unsigned i=0;i<kMaxScatterSlots;++i) {
                if (scatter_slots_[i].memory && scatter_slots_[i].token==request.token) {
                    slot=&scatter_slots_[i];break;
                }
            }
        }
        if (!slot || request.bytes!=(request.action==2?0:slot->bytes) ||
            (request.action==1 && slot->upload) || (request.action==5 && !slot->upload)) return kIOReturnBadArgument;
        if (request.action==2) clearScatterSlot(*slot,false);
        else {
            VIMGLDevicePacket *p=provider_->packet(slot_);
            bzero(p,sizeof(*p));p->magic=VIM_GL_MAGIC;p->action=slot->upload?10:8;
            p->token=token_;p->bytes=slot->bytes;p->reserved=slot->count;p->result=-1;
            // Only the immutable physical descriptor table uses the mailbox.
            // The complete owning-task allocation stays pinned until release.
            memcpy(p+1,slot->segments,slot->count*sizeof(*slot->segments));
            provider_->submit(slot_);
            if (p->result!=static_cast<int32_t>(slot->bytes)) return kIOReturnIOError;
            response.count=p->result;response.token=slot->token;
        }
    }
    memcpy(args->structureOutput,&response,sizeof(response));return kIOReturnSuccess;
}
