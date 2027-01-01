// SPDX-License-Identifier: BSD-2-Clause-Patent
// OpenVmmPcie: the PCIe root bus of the OpenVMM guest.
//
// Three drivers in one kernel image: the interrupt controller of the hypervisor's GICv2m frame
// (OpenVmmGicMsi), the message-interrupt controller IOPCIFamily asks for MSI addresses
// (OpenVmmPcieMSI) and the host bridge that enumerates the bus (OpenVmmPcie). The IOPCIFamily
// classes they derive from live in the collection kext; the declarations come from the private
// copy of Apple's public IOPCIFamily headers in abi/, which build-openvmm-pcie.py checks against
// the collection (same vtable entries, signed with the same diversities).
//
// Addresses, as the Linux guest measured them (vmhold.py's PCIe flags): ECAM 0xCC000000..0xDC000000,
// root bus windows 0xDC000000..0xE0000000 and 0x80000000..0xC0000000, GICv2m frame 0xEFFE8000 with
// SPI 864..991; an MSI is a 32-bit write of the SPI number to 0xEFFE8040. The device tree nodes are
// /arm-io/gic-mbi and /arm-io/pcie (make_openvmm_adt.py --gic-msi --pcie).
#include <IOKit/pci/IOPCIPrivate.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <libkern/OSDebug.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
extern "C" uint64_t armcpu_spi_count(uint32_t intid);

// Where the start-up got to, for the serial log and the debugger.
volatile uint32_t openvmm_pcie_stage;
volatile uint32_t openvmm_pcie_spi_taken;

// What /arm-io/pcie names as its device-interrupt-parent.
static const uint32_t kGicMsiPhandle = 0x4d424946;
static const char kGicMsiName[] = "OpenVmmGicMsi";

// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */
// The interrupt controller of the GICv2m SPIs.

class OpenVmmGicMsi : public IOInterruptController {
    OSDeclareDefaultStructors(OpenVmmGicMsi)

    struct Line {
        OpenVmmGicMsi *owner;
        uint32_t intid;
        bool attached;
        IOInterruptVector *volatile vector;
    };
    uint32_t fBase = 0;
    uint32_t fCount = 0;
    Line *fLines = nullptr;

    Line *line(IOInterruptVectorNumber number);
    static void dispatch(void *context);

public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn handleInterrupt(void *refCon, IOService *nub, int source) override;
    bool vectorCanBeShared(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    int getVectorType(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    void initVector(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    void disableVectorHard(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    void enableVector(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    uint32_t base() const { return fBase; }
    uint32_t count() const { return fCount; }
};

OSDefineMetaClassAndStructors(OpenVmmGicMsi, IOInterruptController)

bool OpenVmmGicMsi::start(IOService *provider)
{
    if (!IOInterruptController::start(provider)) {
        return false;
    }
    // mbi-ranges: the first SPI and how many there are.
    uint32_t base = 864, count = 128;
    OSData *ranges = OSDynamicCast(OSData, provider->getProperty("mbi-ranges"));
    if (ranges == nullptr || ranges->getLength() != sizeof(uint32_t[2])) {
        IOLog("OpenVmmGicMsi: %s has no mbi-ranges, assuming %u+%u\n", provider->getName(), base, count);
    } else {
        const uint32_t *pair = static_cast<const uint32_t *>(ranges->getBytesNoCopy());
        base = pair[0];
        count = pair[1];
    }
    OSArray *memory = provider->getDeviceMemory();
    if (base < 32 || count == 0 || base + count > 1020 || memory == nullptr || memory->getCount() == 0) {
        IOLog("OpenVmmGicMsi: bad frame or mbi-ranges %u+%u\n", base, count);
        return false;
    }
    fBase = base;
    fCount = count;
    fLines = IONewZero(Line, count);
    // The MSI controller hands registerInterrupt and enableInterrupt to this controller, whose
    // IOInterruptController code takes the vector by the nub's specifier: an INTID.
    vectors = IONewZero(IOInterruptVector, base + count);
    if (fLines == nullptr || vectors == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < base + count; i++) {
        vectors[i].interruptLock = IOLockAlloc();
        if (vectors[i].interruptLock == nullptr) {
            return false;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        fLines[i].owner = this;
        fLines[i].intid = base + i;
    }
    // The frame is memory index 0 of this service (the nub's reg).
    setDeviceMemory(memory);
    const OSSymbol *name = OSSymbol::withCString(kGicMsiName);
    IOReturn result = getPlatform()->registerInterruptController(const_cast<OSSymbol *>(name), this);
    if (result != kIOReturnSuccess) {
        IOLog("OpenVmmGicMsi: registerInterruptController: 0x%x\n", result);
        name->release();
        return false;
    }
    setProperty("InterruptControllerName", const_cast<OSSymbol *>(name));
    name->release();
    setProperty("AAPL,phandle", const_cast<uint32_t *>(&kGicMsiPhandle), sizeof(kGicMsiPhandle));
    IOLog("OpenVmmGicMsi: INTID %u..%u\n", fBase, fBase + fCount - 1);
    registerService();
    return true;
}

void OpenVmmGicMsi::free()
{
    // Attached lines keep pointers to fLines, so a controller that attached one is never freed.
    if (fLines != nullptr) {
        IODelete(fLines, Line, fCount);
        fLines = nullptr;
    }
    if (vectors != nullptr) {
        for (uint32_t i = 0; i < fBase + fCount; i++) {
            if (vectors[i].interruptLock != nullptr) {
                IOLockFree(vectors[i].interruptLock);
            }
        }
        IODelete(vectors, IOInterruptVector, fBase + fCount);
        vectors = nullptr;
    }
    IOInterruptController::free();
}

OpenVmmGicMsi::Line *OpenVmmGicMsi::line(IOInterruptVectorNumber number)
{
    if (number < 0 || static_cast<uint32_t>(number) < fBase || static_cast<uint32_t>(number) - fBase >= fCount) {
        return nullptr;
    }
    return &fLines[static_cast<uint32_t>(number) - fBase];
}

// One vector of the MSI controller, run from ArmCpu's SPI handler before its EOI.
void OpenVmmGicMsi::dispatch(void *context)
{
    Line *line = static_cast<Line *>(context);
    IOInterruptVector *vector = line->vector;
    if (vector == nullptr) {
        armcpu_spi_mask(line->intid, true);
        return;
    }
    vector->interruptActive = 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!vector->interruptDisabledSoft) {
        vector->handler(vector->target, vector->refCon, vector->nub, vector->source);
    } else {
        // Soft disabled: mask the line until enableInterrupt, which sees interruptDisabledHard and calls enableVector.
        vector->interruptDisabledHard = 1;
        armcpu_spi_mask(line->intid, true);
    }
    vector->interruptActive = 0;
}

IOReturn OpenVmmGicMsi::handleInterrupt(void *, IOService *, int)
{
    return kIOReturnSuccess;   // ArmCpu dispatches each line itself
}

bool OpenVmmGicMsi::vectorCanBeShared(IOInterruptVectorNumber, IOInterruptVector *)
{
    return false;
}

int OpenVmmGicMsi::getVectorType(IOInterruptVectorNumber, IOInterruptVector *)
{
    return kIOInterruptTypeEdge;
}

void OpenVmmGicMsi::initVector(IOInterruptVectorNumber number, IOInterruptVector *vector)
{
    Line *entry = line(number);
    if (entry == nullptr) {
        IOLog("OpenVmmGicMsi: vector %d is not an MSI SPI\n", static_cast<int>(number));
        return;
    }
    entry->vector = vector;
    if (!entry->attached) {
        IOReturn result = armcpu_spi_attach(entry->intid, true, &OpenVmmGicMsi::dispatch, entry, nullptr, nullptr);
        if (result != kIOReturnSuccess) {
            IOLog("OpenVmmGicMsi: attach INTID %u: 0x%x\n", entry->intid, result);
            return;
        }
        entry->attached = true;
        openvmm_pcie_spi_taken = entry->intid;
    }
    // armcpu_spi_attach enables the line; a vector starts hard disabled until enableVector.
    armcpu_spi_mask(entry->intid, true);
}

void OpenVmmGicMsi::disableVectorHard(IOInterruptVectorNumber number, IOInterruptVector *)
{
    Line *entry = line(number);
    if (entry != nullptr && entry->attached) {
        armcpu_spi_mask(entry->intid, true);
    }
}

void OpenVmmGicMsi::enableVector(IOInterruptVectorNumber number, IOInterruptVector *)
{
    Line *entry = line(number);
    if (entry != nullptr && entry->attached) {
        armcpu_spi_mask(entry->intid, false);
    }
}

// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */
// The message-interrupt controller IOPCIFamily binds a device's MSI-X table to.

class OpenVmmPcieMSI : public IOPCIMessagedInterruptController {
    OSDeclareDefaultStructors(OpenVmmPcieMSI)

    IOInterruptController *fParent = nullptr;
    IOPhysicalAddress fDoorbell = 0;
    uint32_t fBase = 0;
    uint32_t fCount = 0;

public:
    static OpenVmmPcieMSI *withFrame(IOInterruptController *parent, IOPhysicalAddress frame);
    bool initController(IOInterruptController *parent, IOPhysicalAddress frame);
    void free() override;
    void initVector(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    void enableVector(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    void disableVectorHard(IOInterruptVectorNumber number, IOInterruptVector *vector) override;
    IOReturn handleInterrupt(void *refCon, IOService *nub, int source) override;
    IOPhysicalAddress doorbell() const { return fDoorbell; }
    uint32_t base() const { return fBase; }
    uint32_t count() const { return fCount; }
};

OSDefineMetaClassAndStructors(OpenVmmPcieMSI, IOPCIMessagedInterruptController)

OpenVmmPcieMSI *OpenVmmPcieMSI::withFrame(IOInterruptController *parent, IOPhysicalAddress frame)
{
    OpenVmmPcieMSI *me = OSTypeAlloc(OpenVmmPcieMSI);
    if (me == nullptr) {
        return nullptr;
    }
    if (!me->initController(parent, frame)) {
        me->release();
        return nullptr;
    }
    return me;
}

bool OpenVmmPcieMSI::initController(IOInterruptController *parent, IOPhysicalAddress frame)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(frame, 0x1000);
    IOMemoryMap *map = memory ? memory->map(kIOMapInhibitCache | kIOMapAnywhere) : nullptr;
    if (map == nullptr) {
        IOLog("OpenVmmPcieMSI: cannot map the MSI frame at 0x%llx\n", frame);
        if (memory != nullptr) {
            memory->release();
        }
        return false;
    }
    volatile uint8_t *regs = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    uint32_t typer = OSReadLittleInt32(regs, 8);
    map->release();
    memory->release();
    // GICv2m MSI_TYPER: bit 31 is set by OpenVMM for the bridge's check; base and count are 13-bit fields.
    if ((typer & 0x80000000) == 0 || parent == nullptr) {
        IOLog("OpenVmmPcieMSI: MSI_TYPER 0x%x\n", typer);
        return false;
    }
    uint32_t count = typer & 0x1fff;
    uint32_t base = (typer >> 16) & 0x1fff;
    if (count == 0 || base < 32 || base + count > 1020) {
        IOLog("OpenVmmPcieMSI: bad MSI frame %u+%u\n", base, count);
        return false;
    }
    if (!IOPCIMessagedInterruptController::init(count, base, 0)) {
        return false;
    }
    fParent = parent;
    fBase = base;
    fCount = count;
    fDoorbell = frame + 0x40;   // SETSPI_NS
    return true;
}

void OpenVmmPcieMSI::free()
{
    IOPCIMessagedInterruptController::free();
}

// The vectors are the parent controller's SPIs: base + the local number.
void OpenVmmPcieMSI::initVector(IOInterruptVectorNumber number, IOInterruptVector *vector)
{
    fParent->initVector(fBase + number, vector);
}

void OpenVmmPcieMSI::enableVector(IOInterruptVectorNumber number, IOInterruptVector *vector)
{
    fParent->enableVector(fBase + number, vector);
}

void OpenVmmPcieMSI::disableVectorHard(IOInterruptVectorNumber number, IOInterruptVector *vector)
{
    fParent->disableVectorHard(fBase + number, vector);
}

IOReturn OpenVmmPcieMSI::handleInterrupt(void *, IOService *, int)
{
    // The parent controller runs the vector's handler itself; nothing comes here.
    IOLog("OpenVmmPcieMSI: unexpected handleInterrupt\n");
    return kIOReturnSuccess;
}

// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */
// The host bridge: ECAM config space and the root bus windows.

class OpenVmmPcie : public IOPCIHostBridge {
    OSDeclareDefaultStructors(OpenVmmPcie)

    static const unsigned kMaxBuses = 256;

    IOPhysicalAddress fEcamBase = 0;
    unsigned fEcamBuses = 0;
    IOLock *fMapLock = nullptr;
    IOMemoryMap *fBusPage[kMaxBuses] = {};
    OpenVmmPcieMSI *fMsi = nullptr;

    volatile uint8_t *functionPage(IOPCIAddressSpace space);

public:
    bool setMsiController(OpenVmmPcieMSI *msi);
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    bool configure(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
    IODeviceMemory *ioDeviceMemory( void ) override;
    IOPCIAddressSpace getBridgeSpace( void ) override;
    UInt32 configRead32( IOPCIAddressSpace space, UInt8 offset ) override;
    void configWrite32( IOPCIAddressSpace space, UInt8 offset, UInt32 data ) override;
    UInt16 configRead16( IOPCIAddressSpace space, UInt8 offset ) override;
    void configWrite16( IOPCIAddressSpace space, UInt8 offset, UInt16 data ) override;
    UInt8 configRead8( IOPCIAddressSpace space, UInt8 offset ) override;
    void configWrite8( IOPCIAddressSpace space, UInt8 offset, UInt8 data ) override;
};

OSDefineMetaClassAndStructors(OpenVmmPcie, IOPCIHostBridge)

bool OpenVmmPcie::setMsiController(OpenVmmPcieMSI *msi)
{
    if (fMsi != nullptr || msi == nullptr) {
        return false;
    }
    msi->retain();
    fMsi = msi;
    return true;
}

IOService *OpenVmmPcie::probe(IOService *provider, SInt32 *score)
{
    // IOPCIHostBridge::probe makes the bridge's data object.
    if (IOPCIHostBridge::probe(provider, score) == nullptr) {
        return nullptr;
    }
    // reg of /arm-io/pcie is the ECAM: one 4 KiB page per bus. Only the pages read are mapped.
    IODeviceMemory *ecam = provider->getDeviceMemoryWithIndex(0);
    if (ecam == nullptr || ecam->getLength() < (kMaxBuses << 20) || (ecam->getPhysicalAddress() & 0xfffff) != 0 ||
        (fMapLock = IOLockAlloc()) == nullptr) {
        IOLog("OpenVmmPcie: %s has no 256 MiB ECAM at a 1 MiB boundary\n", provider->getName());
        if (ecam != nullptr) {
            ecam->release();
        }
        return nullptr;
    }
    fEcamBase = ecam->getPhysicalAddress();
    fEcamBuses = kMaxBuses;
    ecam->release();
    return this;
}

// The 4 KiB page of a bus, mapped the first time a function on it is reached.
volatile uint8_t *OpenVmmPcie::functionPage(IOPCIAddressSpace space)
{
    if (space.s.space != 0 || space.s.busNum >= fEcamBuses) {   // 0 is configuration space
        return nullptr;
    }
    uint32_t bus = space.s.busNum;
    IOMemoryMap *map = fBusPage[bus];
    if (map == nullptr) {
        IOLockLock(fMapLock);
        map = fBusPage[bus];
        if (map == nullptr) {
            IODeviceMemory *page = IODeviceMemory::withRange(fEcamBase + (static_cast<IOPhysicalAddress>(bus) << 20), 0x1000);
            map = page ? page->map(kIOMapInhibitCache | kIOMapAnywhere) : nullptr;
            if (page != nullptr) {
                page->release();
            }
            if (map == nullptr) {
                IOLog("OpenVmmPcie: cannot map the config page of bus %u\n", bus);
            }
            fBusPage[bus] = map;
        }
        IOLockUnlock(fMapLock);
    }
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
}

static size_t functionOffset(IOPCIAddressSpace space, UInt8 offset)
{
    return (static_cast<size_t>(space.s.deviceNum) << 15) | (static_cast<size_t>(space.s.functionNum) << 12) |
           (((static_cast<size_t>(space.es.registerNumExtended) << 8) | offset) & 0xfff);
}

UInt32 OpenVmmPcie::configRead32( IOPCIAddressSpace space, UInt8 offset )
{
    volatile uint8_t *page = (offset & 3) ? nullptr : functionPage(space);
    return page ? OSReadLittleInt32(page, functionOffset(space, offset)) : 0xffffffff;
}

void OpenVmmPcie::configWrite32( IOPCIAddressSpace space, UInt8 offset, UInt32 data )
{
    volatile uint8_t *page = (offset & 3) ? nullptr : functionPage(space);
    if (page != nullptr) {
        OSWriteLittleInt32(page, functionOffset(space, offset), data);
    }
}

UInt16 OpenVmmPcie::configRead16( IOPCIAddressSpace space, UInt8 offset )
{
    volatile uint8_t *page = (offset & 1) ? nullptr : functionPage(space);
    return page ? OSReadLittleInt16(page, functionOffset(space, offset)) : 0xffff;
}

void OpenVmmPcie::configWrite16( IOPCIAddressSpace space, UInt8 offset, UInt16 data )
{
    volatile uint8_t *page = (offset & 1) ? nullptr : functionPage(space);
    if (page != nullptr) {
        OSWriteLittleInt16(page, functionOffset(space, offset), data);
    }
}

UInt8 OpenVmmPcie::configRead8( IOPCIAddressSpace space, UInt8 offset )
{
    volatile uint8_t *page = functionPage(space);
    return page ? page[functionOffset(space, offset)] : 0xff;
}

void OpenVmmPcie::configWrite8( IOPCIAddressSpace space, UInt8 offset, UInt8 data )
{
    volatile uint8_t *page = functionPage(space);
    if (page != nullptr) {
        page[functionOffset(space, offset)] = data;
    }
}

IOPCIAddressSpace OpenVmmPcie::getBridgeSpace( void )
{
    IOPCIAddressSpace space;
    space.bits = 0;
    return space;   // bus 0, device 0, function 0
}

IODeviceMemory *OpenVmmPcie::ioDeviceMemory( void )
{
    return nullptr;   // no I/O port window; memory BARs are guest physical addresses as they are
}

bool OpenVmmPcie::configure(IOService * provider)
{
    // ranges: <flags, PCI address, parent address, size>, 28 bytes each, little endian (the contract
    // Apple's own host bridges use). The windows are where IOPCIFamily may place BARs.
    OSData *ranges = OSDynamicCast(OSData, provider->getProperty("ranges"));
    OSData *addressCells = OSDynamicCast(OSData, provider->getProperty("#address-cells"));
    OSData *sizeCells = OSDynamicCast(OSData, provider->getProperty("#size-cells"));
    if (ranges == nullptr || addressCells == nullptr || sizeCells == nullptr || ranges->getLength() % 28 != 0 ||
        addressCells->getLength() != 4 || sizeCells->getLength() != 4) {
        IOLog("OpenVmmPcie: %s lacks ranges or cells\n", provider->getName());
        return false;
    }
    const uint32_t cells[] = {*static_cast<const uint32_t *>(addressCells->getBytesNoCopy()),
                              *static_cast<const uint32_t *>(sizeCells->getBytesNoCopy())};
    if (cells[0] != 3 || cells[1] != 2) {
        IOLog("OpenVmmPcie: cells %u/%u\n", cells[0], cells[1]);
        return false;
    }
    const uint8_t *bytes = static_cast<const uint8_t *>(ranges->getBytesNoCopy());
    unsigned entries = ranges->getLength() / 28;
    for (unsigned i = 0; i < entries; i++) {
        uint64_t pci = 0, parent = 0, size = 0;
        memcpy(&pci, bytes + i * 28 + 4, 8);
        memcpy(&parent, bytes + i * 28 + 12, 8);
        memcpy(&size, bytes + i * 28 + 20, 8);
        IOLog("OpenVmmPcie: window %u pci 0x%llx..0x%llx parent 0x%llx\n", i, pci, pci + size - 1, parent);
        if (size == 0 || !addBridgeMemoryRange(pci, size, true)) {
            IOLog("OpenVmmPcie: window %u refused\n", i);
            return false;
        }
    }
    return IOPCIHostBridge::configure(provider);
}

IOReturn OpenVmmPcie::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
                                           void *param2, void *param3, void *param4)
{
    // The family compares the symbol it was handed with the ones it made from these two names.
    if (functionName->isEqualTo("GetMessagedInterruptController") && fMsi != nullptr) {
        *static_cast<IOPCIMessagedInterruptController **>(param2) = fMsi;
        return kIOReturnSuccess;
    }
    if (functionName->isEqualTo("GetMessagedInterruptAddress") && fMsi != nullptr) {
        // param3 is the vector (an SPI number), param4 the message: address low, address high, data.
        uintptr_t vector = reinterpret_cast<uintptr_t>(param3);
        if (vector < fMsi->base() || vector >= fMsi->base() + fMsi->count()) {
            return kIOReturnUnsupported;
        }
        uint32_t *message = static_cast<uint32_t *>(param4);
        message[0] = static_cast<uint32_t>(fMsi->doorbell());
        message[1] = static_cast<uint32_t>(fMsi->doorbell() >> 32);
        message[2] = static_cast<uint32_t>(vector);
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

bool OpenVmmPcie::start(IOService *provider)
{
    if (fMsi == nullptr || !IOPCIHostBridge::start(provider)) {
        return false;
    }
    IOPCIAddressSpace root = getBridgeSpace();
    IOLog("OpenVmmPcie: ECAM 0x%llx, bus 0 device 0 is %04x:%04x, MSI doorbell 0x%llx, SPI %u..%u\n", fEcamBase,
          configRead16(root, kIOPCIConfigVendorID), configRead16(root, kIOPCIConfigDeviceID), fMsi->doorbell(),
          fMsi->base(), fMsi->base() + fMsi->count() - 1);
    return true;
}

void OpenVmmPcie::stop(IOService *provider)
{
    IOPCIHostBridge::stop(provider);
}

void OpenVmmPcie::free()
{
    if (fMsi != nullptr) {
        fMsi->release();
        fMsi = nullptr;
    }
    for (unsigned bus = 0; bus < kMaxBuses; bus++) {
        if (fBusPage[bus] != nullptr) {
            fBusPage[bus]->release();
            fBusPage[bus] = nullptr;
        }
    }
    if (fMapLock != nullptr) {
        IOLockFree(fMapLock);
        fMapLock = nullptr;
    }
    IOPCIHostBridge::free();
}

// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */
// Start-up: package/SourceStorage.cpp calls both. The classes once IOPCIFamily is loaded, with the
// storage classes; the bus once the platform expert exists.

extern void native_openvmm_pcie_static_init(void) __asm__("__GLOBAL__sub_I_OpenVmmPcie.cpp");

static IOService *childNamed(IOService *parent, const char *name)
{
    OSIterator *iterator = parent->getChildIterator(gIOServicePlane);
    IOService *found = nullptr;
    if (iterator == nullptr) {
        return nullptr;
    }
    OSObject *object;
    while ((object = iterator->getNextObject()) != nullptr) {
        IOService *service = OSDynamicCast(IOService, object);
        if (service != nullptr && strcmp(service->getName(), name) == 0) {
            found = service;
            service->retain();
            break;
        }
    }
    iterator->release();
    return found;
}

// Every PCI function below the bridge in the service plane, for the serial log.
static void logFunctions(IOService *root, unsigned &seen)
{
    OSIterator *iterator = root->getChildIterator(gIOServicePlane);
    if (iterator == nullptr) {
        return;
    }
    OSObject *object;
    while ((object = iterator->getNextObject()) != nullptr) {
        IOService *service = OSDynamicCast(IOService, object);
        if (service == nullptr) {
            continue;
        }
        IOPCIDevice *device = OSDynamicCast(IOPCIDevice, service);
        if (device != nullptr) {
            IOLog("OpenVmmPcie: %02x:%02x.%x %04x:%04x class %06x rev %02x, driver %s\n", device->getBusNumber(),
                  device->getDeviceNumber(), device->getFunctionNumber(), device->configRead16(kIOPCIConfigVendorID),
                  device->configRead16(kIOPCIConfigDeviceID), device->configRead32(kIOPCIConfigRevisionID) >> 8,
                  device->configRead8(kIOPCIConfigRevisionID),
                  service->getClient() ? service->getClient()->getName() : "none");
            seen++;
        }
        logFunctions(service, seen);
    }
    iterator->release();
}

static void openvmmPcieReport(void *context, wait_result_t);

// openvmm-pcie=0 leaves the bus alone.
static bool openvmmPcieEnabled()
{
    uint32_t enabled = 1;
    return PE_parse_boot_argn("openvmm-pcie", &enabled, sizeof(enabled)) ? enabled != 0 : true;
}

extern "C" void native_openvmm_pcie_register(void);

void native_openvmm_pcie_register(void)
{
    if (openvmm_pcie_stage != 0 || !openvmmPcieEnabled()) {
        return;
    }
    openvmm_pcie_stage = 1;
    // The classes this driver derives from are the collection's; make sure the family's code is loaded.
    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOPCIFamily");
    const OSSymbol *name = OSSymbol::withCString("IOPCIHostBridge");
    const OSMetaClass *family = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name != nullptr) {
        name->release();
    }
    if (family == nullptr) {
        IOLog("OpenVmmPcie: IOPCIFamily load failed %x\n", status);
        openvmm_pcie_stage = 0x100;
        return;
    }
    // Our classes' static constructors (the archive carries them as a late object).
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle == nullptr) {
        openvmm_pcie_stage = 0x200;
        return;
    }
    native_openvmm_pcie_static_init();
    kern_return_t meta = OSMetaClass::postModLoad(handle);
    if (meta != KERN_SUCCESS) {
        IOLog("OpenVmmPcie: postModLoad %x\n", meta);
        openvmm_pcie_stage = 0x300;
        return;
    }
    openvmm_pcie_stage = 2;
}

extern "C" void native_openvmm_pcie_start(IOService *platform);

void native_openvmm_pcie_start(IOService *platform)
{
    if (openvmm_pcie_stage != 2 || platform == nullptr) {
        return;
    }
    openvmm_pcie_stage = 3;
    IOService *mbi = childNamed(platform, "gic-mbi");
    IOService *pcie = childNamed(platform, "pcie");
    if (mbi == nullptr || pcie == nullptr) {
        IOLog("OpenVmmPcie: no %s node\n", mbi == nullptr ? "gic-mbi" : "pcie");
        openvmm_pcie_stage = 0x400;
        OSSafeReleaseNULL(mbi);
        OSSafeReleaseNULL(pcie);
        return;
    }
    openvmm_pcie_stage = 4;
    OpenVmmGicMsi *gic = OSTypeAlloc(OpenVmmGicMsi);
    const char *step = (gic == nullptr || !gic->init()) ? "init" : !gic->attach(mbi) ? "attach" : !gic->start(mbi) ? "start" : nullptr;
    if (step != nullptr) {
        IOLog("OpenVmmGicMsi: %s failed\n", step);
        openvmm_pcie_stage = 0x500;
        OSSafeReleaseNULL(gic);
        OSSafeReleaseNULL(mbi);
        OSSafeReleaseNULL(pcie);
        return;
    }
    openvmm_pcie_stage = 5;
    // The frame is reg of the gic-mbi node.
    IOPhysicalAddress frame = 0xEFFE8000;
    IODeviceMemory *frameMemory = mbi->getDeviceMemoryWithIndex(0);
    if (frameMemory != nullptr && frameMemory->getLength() == 0x1000) {
        frame = frameMemory->getPhysicalAddress();
    }
    OSSafeReleaseNULL(frameMemory);
    OpenVmmPcieMSI *msi = OpenVmmPcieMSI::withFrame(gic, frame);
    openvmm_pcie_stage = 6;
    OpenVmmPcie *bridge = OSTypeAlloc(OpenVmmPcie);
    SInt32 score = 0;
    const char *bridgeStep = nullptr;
    if (msi == nullptr) {
        bridgeStep = "msi";
    } else if (bridge == nullptr) {
        bridgeStep = "alloc";
    } else if (!bridge->setMsiController(msi)) {
        bridgeStep = "msi";
    } else if (!bridge->init(nullptr)) {
        bridgeStep = "init";
    } else if (bridge->probe(pcie, &score) != bridge) {
        bridgeStep = "probe";
    } else if (!bridge->attach(pcie)) {
        bridgeStep = "attach";
    } else if (!bridge->start(pcie)) {
        bridgeStep = "start";
    }
    if (bridgeStep != nullptr) {
        IOLog("OpenVmmPcie: %s failed\n", bridgeStep);
        openvmm_pcie_stage = 0x700;
        OSSafeReleaseNULL(bridge);
        OSSafeReleaseNULL(msi);
        OSSafeReleaseNULL(mbi);
        OSSafeReleaseNULL(pcie);
        return;
    }
    bridge->registerService();
    openvmm_pcie_stage = 8;
    // Report what the bus holds once IOPCIFamily has enumerated it; the caller must not wait for that.
    thread_t thread = nullptr;
    if (kernel_thread_start(openvmmPcieReport, bridge, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        bridge->release();
    }
    OSSafeReleaseNULL(msi);
    OSSafeReleaseNULL(mbi);
    OSSafeReleaseNULL(pcie);
}

// Runs with the bridge retained by the caller.
static void openvmmPcieReport(void *context, wait_result_t)
{
    IOService *bridge = static_cast<IOService *>(context);
    unsigned seen = 0;
    for (unsigned round = 0; round < 10 && seen < 2; round++) {
        IOSleep(500);
        seen = 0;
        logFunctions(bridge, seen);
    }
    IOLog("OpenVmmPcie: %u functions, SPI %u interrupts %llu, stage %u\n", seen, openvmm_pcie_spi_taken,
          openvmm_pcie_spi_taken ? armcpu_spi_count(openvmm_pcie_spi_taken) : 0, openvmm_pcie_stage);
    bridge->release();
    openvmm_pcie_stage = 9;
}
