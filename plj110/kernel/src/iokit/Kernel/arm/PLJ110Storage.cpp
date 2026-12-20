/*
 * PLJ110Storage.cpp -- APFS P0: IOKit storage publication for the PLJ110
 * extent root disk.
 *
 * The extent block layer (bsd/dev/plj110_ufs.c) presents the root
 * window as the BSD block device ufsroot0; that path is what the
 * kernel boots from (rd=ufsroot0, built-in HFS) and it is not touched
 * by this file.  PLJ110 historically had no IOStorageFamily and
 * therefore no IOMedia objects, which is the one structural blocker
 * for APFS: the APFS container scheme matches on IOMedia.
 *
 * This file publishes the same extent window as an IOBlockStorageDevice
 * so that the prelinked IOStorageFamily (a prelink root since P0, see
 * plj110/build/scripts/build-usb-prelink.py) can attach IOBlockStorageDriver
 * and generate an IOMedia for it.  Publication is gated by the boot
 * argument plj110_iomedia=1 (default off, decided in plj110_ufs_rootdev);
 * with the gate off this code never runs, registers nothing and
 * references no family symbols, so the HFS boot path is unchanged.
 *
 * Why the class below is not a C++ subclass of IOBlockStorageDevice:
 *
 *  - The kernel link is self-contained and XnuPrelink only ever binds
 *    kext -> kernel references (native_prelink.plan rebases addresses
 *    inside the selected kext segments).  A C++ subclass would leave
 *    the base class's metaclass, constructor and non-pure virtuals
 *    undefined at kernel link time; ld correctly refuses them.
 *  - Defining a same-named local base class is not an option either:
 *    OSMetaClass registration panics on a duplicate class name in the
 *    non-OSX configuration (libkern/c++/OSMetaClass.cpp), and the
 *    family's OSDynamicCast uses pointer-form metaCast against its
 *    own gMetaClass, which a local metaclass can never satisfy.
 *  - The family module in the 20H392 kernelcache is fully stripped
 *    (LC_SYMTAB with nsyms=0), so there is no link-time binding data
 *    to recover even in principle.
 *
 * The binding used here is therefore runtime and ABI-level, the same
 * level IOKit itself uses across kext boundaries:
 *
 *  - The class derives from IOService in C++ but declares the exact
 *    virtual table of IOBlockStorageDevice, in the family's order,
 *    taken from the vendored iOS-normalized header in IOKit/storage/
 *    next to this file (the four TARGET_OS_OSX-only virtuals are the
 *    macOS layout and are excluded there).  Every slot is implemented
 *    locally: the pure virtuals with the real extent behaviour, the
 *    family's own defaults with their stock semantics.
 *  - getMetaClass() returns the family's registered IOBlockStorageDevice
 *    metaclass, looked up by name (OSMetaClass::getMetaClassWithName)
 *    at publish time.  OSObject's constructor ignores its metaclass
 *    argument and identity in IOKit is exactly this virtual, so
 *    catalogue matching (name walk) and the driver's OSDynamicCast
 *    (pointer walk) both see a genuine IOBlockStorageDevice, while no
 *    class is ever registered by this file and no family symbol is
 *    referenced at link time.
 *
 * I/O goes through the C accessors in plj110_ufs.c, which share the
 * strategy path's transport mutex, ready/failed gating and write
 * contract.  Requests are executed synchronously through a bounce
 * buffer and completed inline (the IOStorage completion
 * helper is a family symbol;
 * its entire body is the forwarder open-coded below).  The block size
 * published to the family is 4096, the extent/physical granularity
 * (xu.bytes is 4096-aligned), not the BSD layer's 512-byte sector.
 */

#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSKext.h>

extern "C" {
int plj110_media_info(unsigned window, uint64_t *bytes, int *writable);
int plj110_media_read(unsigned window, uint64_t offset, void *data,
    size_t length);
int plj110_media_write(unsigned window, uint64_t offset, const void *data,
    size_t length);
int plj110_media_sync(unsigned window);
}

/* Window 0 = root extent window (plj110_iomedia=1), window 1 = APFS container
 * window (plj110_apfs=1).  The window is derived from the object identity, not
 * a data member: the class mirrors IOBlockStorageDevice's layout and must
 * not grow.  Slots are written once, before registerService. */
#define PLJ110_MEDIA_WINDOWS 2
class PLJ110BlockStorageDevice;
static PLJ110BlockStorageDevice *plj110_storage_devices[PLJ110_MEDIA_WINDOWS];

#define PLJ110_MEDIA_BLOCK_SIZE 4096ULL
#define PLJ110_MEDIA_BOUNCE_BYTES (1024ULL * 1024ULL)

static IOLock *plj110_media_bounce_lock;
static uint8_t *plj110_media_bounce;

/* The family's IOBlockStorageDevice metaclass, bound at publish time.
 * Also what getMetaClass() reports, so it must be set before any
 * instance is created. */
static const OSMetaClass *plj110_storage_family_meta;

class PLJ110BlockStorageDevice : public IOService
{
public:
	PLJ110BlockStorageDevice(const OSMetaClass *meta);
	virtual ~PLJ110BlockStorageDevice();
	virtual const OSMetaClass *getMetaClass() const APPLE_KEXT_OVERRIDE;

	/* Overrides from IORegistryEntry/IOService -- same slots, in the
	 * same order, as in IOBlockStorageDevice. */
	virtual bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual OSObject *getProperty(const OSSymbol *key) const
	    APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties)
	    APPLE_KEXT_OVERRIDE;

	/* IOBlockStorageDevice virtuals, in the family's declaration
	 * order (see the vendored header). */
	virtual IOReturn doEjectMedia(void);
	virtual IOReturn doFormatMedia(UInt64 byteCapacity);
	virtual UInt32 doGetFormatCapacities(UInt64 *capacities,
	    UInt32 capacitiesMaxCount) const;
	virtual IOReturn doSynchronizeCache(void);
	virtual char *getVendorString(void);
	virtual char *getProductString(void);
	virtual char *getRevisionString(void);
	virtual char *getAdditionalDeviceInfoString(void);
	virtual IOReturn reportBlockSize(UInt64 *blockSize);
	virtual IOReturn reportEjectability(bool *isEjectable);
	virtual IOReturn reportMaxValidBlock(UInt64 *maxBlock);
	virtual IOReturn reportMediaState(bool *mediaPresent,
	    bool *changedState = 0);
	virtual IOReturn reportRemovability(bool *isRemovable);
	virtual IOReturn reportWriteProtection(bool *isWriteProtected);
	virtual IOReturn getWriteCacheState(bool *enabled);
	virtual IOReturn setWriteCacheState(bool enabled);
	virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer,
	    UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
	    IOStorageCompletion *completion);
	virtual IOReturn requestIdle(void);
	virtual IOReturn doUnmap(IOBlockStorageDeviceExtent *extents,
	    UInt32 extentsCount, IOStorageUnmapOptions options = 0);
	virtual IOReturn doSetPriority(IOBlockStorageDeviceExtent *extents,
	    UInt32 extentsCount, IOStoragePriority priority);
	virtual IOReturn doSynchronize(UInt64 block, UInt64 nblks,
	    IOStorageSynchronizeOptions options = 0);
	virtual IOReturn doGetProvisionStatus(UInt64 block, UInt64 nblks,
	    UInt32 *extentsCount,
	    IOBlockStorageProvisionDeviceExtent *extents,
	    IOStorageGetProvisionStatusOptions options = 0);

	OSMetaClassDeclareReservedUsed(PLJ110BlockStorageDevice, 0);
	OSMetaClassDeclareReservedUsed(PLJ110BlockStorageDevice, 1);
	OSMetaClassDeclareReservedUsed(PLJ110BlockStorageDevice, 2);
	OSMetaClassDeclareReservedUsed(PLJ110BlockStorageDevice, 3);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 4);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 5);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 6);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 7);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 8);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 9);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 10);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 11);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 12);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 13);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 14);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 15);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 16);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 17);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 18);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 19);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 20);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 21);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 22);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 23);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 24);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 25);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 26);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 27);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 28);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 29);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 30);
	OSMetaClassDeclareReservedUnused(PLJ110BlockStorageDevice, 31);

protected:
	/* Mirrors IOBlockStorageDevice's single instance variable, so
	 * the instance layout matches as well.  Nothing outside this
	 * class reads it (the family's own methods never run here). */
	struct ExpansionData { /* */ };
	ExpansionData *_expansionData;

private:
	IOReturn mediaInfo(UInt64 *bytes, bool *writable) const;
	/* Non-virtual: adds no vtable slot and no storage. */
	unsigned window(void) const
	{
		return (plj110_storage_devices[1] == this) ? 1 : 0;
	}
};

OSMetaClassDefineReservedUsed(PLJ110BlockStorageDevice, 0);
OSMetaClassDefineReservedUsed(PLJ110BlockStorageDevice, 1);
OSMetaClassDefineReservedUsed(PLJ110BlockStorageDevice, 2);
OSMetaClassDefineReservedUsed(PLJ110BlockStorageDevice, 3);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 4);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 5);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 6);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 7);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 8);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 9);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 10);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 11);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 12);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 13);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 14);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 15);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 16);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 17);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 18);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 19);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 20);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 21);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 22);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 23);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 24);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 25);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 26);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 27);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 28);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 29);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 30);
OSMetaClassDefineReservedUnused(PLJ110BlockStorageDevice, 31);

PLJ110BlockStorageDevice::PLJ110BlockStorageDevice(
    const OSMetaClass *meta)
	: IOService(meta), _expansionData(0)
{
}

PLJ110BlockStorageDevice::~PLJ110BlockStorageDevice()
{
}

const OSMetaClass *
PLJ110BlockStorageDevice::getMetaClass() const
{
	return plj110_storage_family_meta;
}

bool
PLJ110BlockStorageDevice::init(OSDictionary *properties)
{
	if (!IOService::init(properties))
		return false;
	/* Replicates IOBlockStorageDevice::init's one job: publish the
	 * device-type property the generic IOBlockStorageDriver
	 * personality matches on (IOPropertyMatch device-type=Generic). */
	setProperty(kIOBlockStorageDeviceTypeKey,
	    kIOBlockStorageDeviceTypeGeneric);
	return true;
}

OSObject *
PLJ110BlockStorageDevice::getProperty(const OSSymbol *key) const
{
	return IORegistryEntry::getProperty(key);
}

IOReturn
PLJ110BlockStorageDevice::setProperties(OSObject *properties)
{
	return IOService::setProperties(properties);
}

IOReturn
PLJ110BlockStorageDevice::mediaInfo(UInt64 *bytes, bool *writable) const
{
	uint64_t b = 0;
	int w = 0;

	if (plj110_media_info(window(), &b, &w) != 0)
		return kIOReturnNotAttached;
	if (bytes)
		*bytes = b;
	if (writable)
		*writable = (w != 0);
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::doEjectMedia(void)
{
	/* The media is the root window file inside userdata; it cannot
	 * be ejected.  Stock answer for fixed internal media. */
	return kIOReturnUnsupported;
}

IOReturn
PLJ110BlockStorageDevice::doFormatMedia(UInt64 byteCapacity)
{
	(void)byteCapacity;
	return kIOReturnUnsupported;
}

UInt32
PLJ110BlockStorageDevice::doGetFormatCapacities(UInt64 *capacities,
    UInt32 capacitiesMaxCount) const
{
	UInt64 bytes = 0;

	if (mediaInfo(&bytes, NULL) != kIOReturnSuccess)
		return 0;
	if (capacities && capacitiesMaxCount > 0)
		capacities[0] = bytes;
	return 1;
}

IOReturn
PLJ110BlockStorageDevice::doSynchronizeCache(void)
{
	return (plj110_media_sync(window()) == 0) ? kIOReturnSuccess :
	    kIOReturnIOError;
}

char *
PLJ110BlockStorageDevice::getVendorString(void)
{
	return (char *)"PLJ110";
}

char *
PLJ110BlockStorageDevice::getProductString(void)
{
	/* Cosmetic (ioreg / IOMedia properties): the "device" is a file
	 * window over the userdata partition, not a physical drive. */
	return (char *)(window() ? "APFS Container Window" :
	    "Extent Root Window");
}

char *
PLJ110BlockStorageDevice::getRevisionString(void)
{
	return (char *)"1.0";
}

char *
PLJ110BlockStorageDevice::getAdditionalDeviceInfoString(void)
{
	return (char *)"ufsroot0 extent window";
}

IOReturn
PLJ110BlockStorageDevice::reportBlockSize(UInt64 *blockSize)
{
	/* Task contract and physical truth: publish the 4096-byte extent
	 * granularity, not the BSD layer's 512-byte logical sector. */
	*blockSize = PLJ110_MEDIA_BLOCK_SIZE;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::reportEjectability(bool *isEjectable)
{
	*isEjectable = false;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::reportMaxValidBlock(UInt64 *maxBlock)
{
	UInt64 bytes = 0;
	IOReturn status = mediaInfo(&bytes, NULL);

	if (status != kIOReturnSuccess)
		return status;
	if (bytes < PLJ110_MEDIA_BLOCK_SIZE)
		return kIOReturnNotAttached;
	*maxBlock = bytes / PLJ110_MEDIA_BLOCK_SIZE - 1;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::reportMediaState(bool *mediaPresent,
    bool *changedState)
{
	/* Present exactly while the extent root is live (the same
	 * ready && !failed condition the BSD bopen uses).  The window
	 * never appears or disappears at runtime, so no change events. */
	*mediaPresent = (mediaInfo(NULL, NULL) == kIOReturnSuccess);
	if (changedState)
		*changedState = false;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::reportRemovability(bool *isRemovable)
{
	*isRemovable = false;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::reportWriteProtection(bool *isWriteProtected)
{
	bool writable = false;
	IOReturn status = mediaInfo(NULL, &writable);

	if (status != kIOReturnSuccess)
		return status;
	/* Mirrors the BSD write contract (boot-arg ufsrw + ADT contract
	 * + protected extents), as captured by xu.writable. */
	*isWriteProtected = !writable;
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::getWriteCacheState(bool *enabled)
{
	(void)enabled;
	/* The extent transport has no device write cache to report;
	 * this is the base class's stock answer. */
	return kIOReturnUnsupported;
}

IOReturn
PLJ110BlockStorageDevice::setWriteCacheState(bool enabled)
{
	(void)enabled;
	return kIOReturnUnsupported;
}

/* MCQ fast path (plj110_ufs_mcq.inc). The segment layout matches
 * struct plj110u_segment {uint64_t pa; uint32_t bytes;} (16 bytes). */
extern "C" {
struct plj110_media_segment { uint64_t pa; uint32_t bytes; };
int plj110_media_mcq_active(void);
int plj110_media_async(unsigned window, uint64_t offset, uint64_t length,
    int writing, const struct plj110_media_segment *segs, unsigned nseg,
    void (*done)(void *, int, uint64_t), void *ctx);
}
static_assert(sizeof(struct plj110_media_segment) == 16, "segment ABI");

/* The IOStorage completion helper, open-coded: it is a family
 * symbol and its
 * entire body is this forwarder. */
static void
plj110_storage_complete(IOStorageCompletion *completion, IOReturn status,
    UInt64 actualByteCount)
{
	if (completion && completion->action)
		completion->action(completion->target, completion->parameter,
		    status, actualByteCount);
}

struct plj110_async_io {
	IOMemoryDescriptor *buffer;
	IOStorageCompletion completion;
	struct plj110_media_segment *segs;
	unsigned cap;
};

static void
plj110_async_io_free(struct plj110_async_io *io)
{
	io->buffer->complete();
	io->buffer->release();
	IOFree(io->segs, io->cap * sizeof(io->segs[0]));
	IOFree(io, sizeof(*io));
}

static void
plj110_async_done(void *context, int error, uint64_t bytes)
{
	struct plj110_async_io *io = (struct plj110_async_io *)context;
	IOStorageCompletion completion = io->completion;
	plj110_async_io_free(io);
	plj110_storage_complete(&completion,
	    error ? kIOReturnIOError : kIOReturnSuccess, bytes);
}

/* Queue the whole request on the MCQ transport: the descriptor's prepared
 * physical pages are the DMA targets, completion arrives from the UFS
 * completion worker. false = nothing queued, take the synchronous path. */
static bool
plj110_async_submit(unsigned window, IOMemoryDescriptor *buffer,
    UInt64 offset, UInt64 total, bool reading, IOStorageCompletion *completion,
    IOReturn *failed)
{
	*failed = kIOReturnSuccess;
	if (!completion || !plj110_media_mcq_active() || total > (1ULL << 31))
		return false;
	struct plj110_async_io *io = (struct plj110_async_io *)IOMalloc(sizeof(*io));
	if (!io)
		return false;
	io->cap = (unsigned)(total / PAGE_SIZE) + 2;
	io->segs = (struct plj110_media_segment *)IOMalloc(io->cap * sizeof(io->segs[0]));
	if (!io->segs) {
		IOFree(io, sizeof(*io));
		return false;
	}
	if (buffer->prepare() != kIOReturnSuccess) {
		IOFree(io->segs, io->cap * sizeof(io->segs[0]));
		IOFree(io, sizeof(*io));
		return false;
	}
	buffer->retain();
	io->buffer = buffer;
	io->completion = *completion;
	unsigned n = 0;
	bool ok = true;
	for (UInt64 at = 0; at < total && ok;) {
		IOByteCount len = 0;
		addr64_t pa = buffer->getPhysicalSegment((IOByteCount)at, &len,
		    kIOMemoryMapperNone);
		if (!pa || !len) {
			ok = false;
			break;
		}
		if (len > total - at)
			len = (IOByteCount)(total - at);
		while (len && ok) {
			UInt64 piece = len > (1ULL << 30) ? (1ULL << 30) : len;
			if (n && io->segs[n - 1].pa + io->segs[n - 1].bytes == pa &&
			    io->segs[n - 1].bytes + piece <= (1ULL << 30)) {
				io->segs[n - 1].bytes += (uint32_t)piece;
			} else if (n < io->cap) {
				io->segs[n].pa = pa;
				io->segs[n].bytes = (uint32_t)piece;
				n++;
			} else {
				ok = false;
			}
			pa += piece;
			len -= (IOByteCount)piece;
			at += piece;
		}
	}
	int error = ok ? plj110_media_async(window, offset, total, reading ? 0 : 1,
	    io->segs, n, plj110_async_done, io) : EAGAIN;
	if (error == 0)
		return true;
	plj110_async_io_free(io);
	if (error == EAGAIN)
		return false;
	*failed = kIOReturnIOError;
	return true;
}

IOReturn
PLJ110BlockStorageDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer,
    UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
    IOStorageCompletion *completion)
{
	(void)attributes;	/* adjustedOffset is consumed by
				 * IOBlockStorageDriver before the device
				 * is called; blocks arrive in device
				 * block units. */
	UInt64 offset = block * PLJ110_MEDIA_BLOCK_SIZE;
	UInt64 total = nblks * PLJ110_MEDIA_BLOCK_SIZE;
	UInt64 done = 0;
	IOReturn status = kIOReturnSuccess;
	/* The descriptor carries the direction: kIODirectionIn is a
	 * device read (data flows into the buffer). */
	bool reading = (buffer->getDirection() == kIODirectionIn);
	uint8_t *bounce = NULL;
	bool own_bounce = false;

	if (total > 0) {
		IOReturn failed;
		if (plj110_async_submit(window(), buffer, offset, total, reading,
		    completion, &failed)) {
			if (failed != kIOReturnSuccess)
				plj110_storage_complete(completion, failed, 0);
			return kIOReturnSuccess;
		}
	}

	if (total > 0) {
		if (plj110_media_bounce_lock && plj110_media_bounce) {
			IOLockLock(plj110_media_bounce_lock);
			bounce = plj110_media_bounce;
		} else {
			bounce = (uint8_t *)IOMalloc((size_t)PLJ110_MEDIA_BOUNCE_BYTES);
			own_bounce = (bounce != NULL);
		}
	}
	if (total > 0 && bounce == NULL)
		status = kIOReturnNoMemory;

	while (status == kIOReturnSuccess && done < total) {
		UInt64 chunk = total - done;
		if (chunk > PLJ110_MEDIA_BOUNCE_BYTES)
			chunk = PLJ110_MEDIA_BOUNCE_BYTES;
		if (reading) {
			if (plj110_media_read(window(), offset + done, bounce,
			    (size_t)chunk) != 0) {
				status = kIOReturnIOError;
				break;
			}
			if (buffer->writeBytes(done, bounce,
			    (size_t)chunk) != chunk) {
				status = kIOReturnIOError;
				break;
			}
		} else {
			if (buffer->readBytes(done, bounce,
			    (size_t)chunk) != chunk) {
				status = kIOReturnIOError;
				break;
			}
			if (plj110_media_write(window(), offset + done, bounce,
			    (size_t)chunk) != 0) {
				status = kIOReturnIOError;
				break;
			}
		}
		done += chunk;
	}

	if (bounce) {
		if (own_bounce)
			IOFree(bounce, (size_t)PLJ110_MEDIA_BOUNCE_BYTES);
		else
			IOLockUnlock(plj110_media_bounce_lock);
	}
	plj110_storage_complete(completion, status, done);
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::requestIdle(void)
{
	return kIOReturnSuccess;
}

IOReturn
PLJ110BlockStorageDevice::doUnmap(IOBlockStorageDeviceExtent *extents,
    UInt32 extentsCount, IOStorageUnmapOptions options)
{
	(void)extents;
	(void)extentsCount;
	(void)options;
	/* The window is fully backed by the userdata file; there is no
	 * deallocation to offer.  Stock base-class answer. */
	return kIOReturnUnsupported;
}

IOReturn
PLJ110BlockStorageDevice::doSetPriority(
    IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
    IOStoragePriority priority)
{
	(void)extents;
	(void)extentsCount;
	(void)priority;
	return kIOReturnUnsupported;
}

IOReturn
PLJ110BlockStorageDevice::doSynchronize(UInt64 block, UInt64 nblks,
    IOStorageSynchronizeOptions options)
{
	(void)block;
	(void)nblks;
	(void)options;
	/* The extent transport has a single flush for the whole window
	 * (plj110u_sync_image), matching the BSD DKIOCSYNCHRONIZECACHE path. */
	return doSynchronizeCache();
}

IOReturn
PLJ110BlockStorageDevice::doGetProvisionStatus(UInt64 block,
    UInt64 nblks, UInt32 *extentsCount,
    IOBlockStorageProvisionDeviceExtent *extents,
    IOStorageGetProvisionStatusOptions options)
{
	(void)block;
	(void)nblks;
	(void)extents;
	(void)options;
	if (extentsCount)
		*extentsCount = 0;
	return kIOReturnUnsupported;
}

/* The family's IOBlockStorageDevice metaclass, looked up by name;
 * NULL while IOStorageFamily has not been loaded. */
static const OSMetaClass *
plj110_storage_family_meta_by_name(void)
{
	const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
	const OSMetaClass *family = name ?
	    OSMetaClass::getMetaClassWithName(name) : NULL;
	if (name)
		name->release();
	return family;
}

static bool plj110_storage_published[PLJ110_MEDIA_WINDOWS];

extern "C" void plj110_storage_publish_window(unsigned window);

extern "C" void
plj110_storage_publish(void)
{
	plj110_storage_publish_window(0);
}

extern "C" void
plj110_storage_publish_window(unsigned window)
{
	uint64_t bytes = 0;
	int writable = 0;
	const char *name = window ? "PLJ110APFSContainer" : "PLJ110ExtentRoot";

	if (window >= PLJ110_MEDIA_WINDOWS || plj110_storage_published[window])
		return;
	plj110_storage_published[window] = true;

	if (plj110_media_info(window, &bytes, &writable) != 0 || bytes == 0) {
		IOLog("PLJ110 IOMEDIA: extent media not ready; not publishing\n");
		return;
	}

	/* Bind to the family's registered metaclass by name.  If the
	 * family is not in this kernel image, publish nothing: the BSD
	 * root is already up and must not be disturbed. */
	const OSMetaClass *family = plj110_storage_family_meta_by_name();
	if (!family) {
		/* The prelinked family's OSKext object is created during
		 * InitIOKit (KLDBootstrap::readPrelinkedExtensions), but
		 * creating the object does not load it, and in this port
		 * nothing ever requests the load: every IOStorageFamily
		 * personality matches on an IOMedia/IOBlockStorageDevice
		 * provider, no such nub exists before this publish (the
		 * root storage is a BSD extent device, not an IOKit nub),
		 * and checking for the metaclass first would wait forever
		 * -- the check-then-publish order deadlocks.  Stock
		 * systems break the cycle with a real storage controller
		 * nub; here the load must be requested explicitly.
		 * allowDefer=false keeps the request in-kernel: a
		 * prelinked kext loads synchronously, and a missing OSKext
		 * object fails at once instead of deferring to a kextd
		 * request that is never answered.  The log line separates
		 * the two failure modes on the next boot: object absent =
		 * the prelink creation path never ran; object present but
		 * metaclass still missing after a successful load = the
		 * family's own structors did not register it. */
		OSKext *kext = OSKext::lookupKextWithIdentifier(
		    "com.apple.iokit.IOStorageFamily");  // must release
		OSReturn loadResult = OSKext::loadKextWithIdentifier(
		    "com.apple.iokit.IOStorageFamily", false);
		IOLog("PLJ110 IOMEDIA: IOStorageFamily kext object %s; "
		    "explicit load result 0x%x\n",
		    kext ? "present" : "absent", (unsigned)loadResult);
		if (kext)
			kext->release();
		family = plj110_storage_family_meta_by_name();
	}
	if (!family) {
		IOLog("PLJ110 IOMEDIA: IOBlockStorageDevice metaclass not "
		    "registered (IOStorageFamily absent?); not publishing\n");
		return;
	}
	plj110_storage_family_meta = family;

	if (window == 1) {
		/* Same reasoning as the family load above: request the
		 * prelinked APFS closure in-kernel before the nub exists, so
		 * the container scheme's class is registered when the IOMedia
		 * matches, instead of a deferred kextd request that never
		 * returns.  The closure's interface registrations are declined
		 * by the prelink rebinding (plj110_prelink_kpi.c). */
		OSReturn apfsResult = OSKext::loadKextWithIdentifier(
		    "com.apple.filesystems.apfs", false);
		/* Publish regardless: the log line is the diagnostic, and the
		 * root path does not depend on this window. */
		IOLog("PLJ110 IOMEDIA: apfs explicit load result 0x%x\n",
		    (unsigned)apfsResult);
	}

	if (!plj110_media_bounce_lock)
		plj110_media_bounce_lock = IOLockAlloc();
	if (!plj110_media_bounce)
		plj110_media_bounce = (uint8_t *)IOMalloc((size_t)PLJ110_MEDIA_BOUNCE_BYTES);

	PLJ110BlockStorageDevice *device =
	    new PLJ110BlockStorageDevice(family);
	/* Window identity must be visible before init/start/IO. */
	if (device)
		plj110_storage_devices[window] = device;
	IOService *root = IOService::getServiceRoot();
	if (!device || !root || !device->init(0) || !device->attach(root) ||
	    !device->start(root)) {
		if (device) {
			if (device->getProvider() == root)
				device->detach(root);
			device->release();
		}
		plj110_storage_devices[window] = NULL;
		IOLog("PLJ110 IOMEDIA: publish failed (%s)\n", name);
		return;
	}
	device->setName(name);
	device->setProperty("plj110-extent-media", true);
	device->setProperty("plj110-media-window", (unsigned long long)window, 32);
	device->registerService(kIOServiceSynchronous);
	/* The device object is intentionally never released: it lives
	 * for the life of the kernel, like the BSD device it mirrors. */
	IOLog("PLJ110 IOMEDIA: published IOBlockStorageDevice %s "
	    "bytes=%llu writable=%d; IOBlockStorageDriver/IOMedia "
	    "should attach above it\n",
	    name, (unsigned long long)bytes, writable);
}
