// SPDX-License-Identifier: BSD-2-Clause

static unsigned plj110_event_map_count;
static constexpr unsigned kPLJ110EventMapLimit = 512;
static constexpr unsigned kPLJ110EventViewsPerObject = 64;

static bool
plj110_event_map_reserve()
{
	unsigned count = __atomic_load_n(&plj110_event_map_count, __ATOMIC_RELAXED);
	do {
		if (count >= kPLJ110EventMapLimit) return false;
	} while (!__atomic_compare_exchange_n(&plj110_event_map_count, &count, count + 1,
	    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	return true;
}

/* This owner has no task/client/reference back-pointer. The connection and
 * Mach-reference objects may retain it; neither is retained by the owner. */
class PLJ110EventViewOwner : public OSObject {
	OSDeclareDefaultStructors(PLJ110EventViewOwner);
	struct Record { PLJ110SharedEventCounter *event; IOMemoryMap *map; };
	Record views[kPLJ110EventViewsPerObject] = {};
	IOLock *lock = NULL;
	bool closed = false;
	static void drop(Record record);
public:
	static PLJ110EventViewOwner *make();
	IOReturn map(PLJ110SharedEventCounter *event, task_t task, uint64_t *va);
	void unmap(PLJ110SharedEventCounter *event);
	bool isClosed() const { return __atomic_load_n(&closed, __ATOMIC_ACQUIRE); }
	void close();
	void free() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PLJ110EventViewOwner, OSObject);

PLJ110EventViewOwner *
PLJ110EventViewOwner::make()
{
	auto *owner = OSTypeAlloc(PLJ110EventViewOwner);
	if (owner == NULL) return NULL;
	if (!owner->init() || (owner->lock = IOLockAlloc()) == NULL) {
		owner->release();
		return NULL;
	}
	return owner;
}

void
PLJ110EventViewOwner::drop(Record record)
{
	if (record.map != NULL) {
		record.map->release();
		__atomic_sub_fetch(&plj110_event_map_count, 1, __ATOMIC_RELAXED);
	}
	OSSafeReleaseNULL(record.event);
}

IOReturn
PLJ110EventViewOwner::map(PLJ110SharedEventCounter *event, task_t task, uint64_t *va)
{
	IOLockLock(lock);
	IOReturn result = kIOReturnNotOpen;
	Record *slot = NULL;
	if (!isClosed()) {
		result = kIOReturnNoResources;
		for (auto &entry : views) {
			if (entry.event == event) {
				*va = entry.map->getAddress();
				result = kIOReturnSuccess;
				break;
			}
			if (entry.event == NULL && slot == NULL) slot = &entry;
		}
		if (result != kIOReturnSuccess && slot != NULL && plj110_event_map_reserve()) {
			IOMemoryMap *mapping = event->mapReadOnly(task);
			if (mapping == NULL || mapping->getAddress() == 0) {
				OSSafeReleaseNULL(mapping);
				__atomic_sub_fetch(&plj110_event_map_count, 1, __ATOMIC_RELAXED);
				result = kIOReturnNoMemory;
			} else {
				event->retain();
				*slot = {event, mapping};
				*va = mapping->getAddress();
				result = kIOReturnSuccess;
			}
		}
	}
	IOLockUnlock(lock);
	return result;
}

void
PLJ110EventViewOwner::unmap(PLJ110SharedEventCounter *event)
{
	Record detached = {};
	IOLockLock(lock);
	for (auto &entry : views) {
		if (entry.event == event) {
			detached = entry;
			entry = {};
			break;
		}
	}
	IOLockUnlock(lock);
	drop(detached);
}

void
PLJ110EventViewOwner::close()
{
	Record detached[kPLJ110EventViewsPerObject];
	IOLockLock(lock);
	__atomic_store_n(&closed, true, __ATOMIC_RELEASE);
	memcpy(detached, views, sizeof(detached));
	bzero(views, sizeof(views));
	IOLockUnlock(lock);
	for (auto &entry : detached) drop(entry);
}

void
PLJ110EventViewOwner::free()
{
	if (lock != NULL) {
		close();
		IOLockFree(lock);
	}
	OSObject::free();
}

/* The registry owns one queue reference, removed only by the right's
 * destructor. Snapshot references allow cancel to run without this lock. */
static PLJ110SharedEventPending *plj110_event_queues[kPLJ110EventCounterLimit];

static bool
plj110_event_queue_register(PLJ110SharedEventPending *queue)
{
	bool added = false;
	IOLockLock(plj110_surface_lock);
	for (auto &slot : plj110_event_queues) if (slot == NULL) {
		queue->retain();
		slot = queue;
		added = true;
		break;
	}
	IOLockUnlock(plj110_surface_lock);
	return added;
}

static void
plj110_event_queue_unregister(PLJ110SharedEventPending *queue)
{
	bool removed = false;
	IOLockLock(plj110_surface_lock);
	for (auto &slot : plj110_event_queues) if (slot == queue) {
		slot = NULL;
		removed = true;
		break;
	}
	IOLockUnlock(plj110_surface_lock);
	if (removed) queue->release();
}

static void
plj110_event_cancel_listener(PLJ110EventListener *listener)
{
	IOLockLock(listener->sendLock);
	listener->canceled = true;
	IOLockUnlock(listener->sendLock);
	PLJ110SharedEventPending *snapshot[kPLJ110EventCounterLimit];
	unsigned n = 0;
	IOLockLock(plj110_surface_lock);
	for (auto *queue : plj110_event_queues) if (queue != NULL) {
		queue->retain();
		snapshot[n++] = queue;
	}
	IOLockUnlock(plj110_surface_lock);
	for (unsigned i = 0; i < n; ++i) {
		snapshot[i]->cancelListener(listener);
		snapshot[i]->release();
	}
}

/* Mach names identify this object, not the counter. Last-right cleanup
 * can detach its views even if the long-lived IOSurface connection stays open. */
class PLJ110EventRight : public OSObject {
	OSDeclareDefaultStructors(PLJ110EventRight);
	PLJ110SharedEventCounter *counter = NULL;
	PLJ110SharedEventPending *pending = NULL;
	PLJ110EventViewOwner *owners[kPLJ110EventViewsPerObject] = {};
	IOLock *lock = NULL;
public:
	static PLJ110EventRight *make();
	IOReturn attach(PLJ110EventViewOwner *owner, task_t task, uint64_t *va);
	PLJ110SharedEventCounter *event() const { return counter; }
	PLJ110SharedEventPending *queue() const { return pending; }
	void free() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PLJ110EventRight, OSObject);

PLJ110EventRight *
PLJ110EventRight::make()
{
	auto *right = OSTypeAlloc(PLJ110EventRight);
	if (right == NULL) return NULL;
	if (!right->init() || (right->lock = IOLockAlloc()) == NULL ||
	    (right->counter = PLJ110SharedEventCounter::make()) == NULL ||
	    (right->pending = PLJ110SharedEventPending::make(right->counter)) == NULL ||
	    !plj110_event_queue_register(right->pending)) {
		right->release();
		return NULL;
	}
	return right;
}

IOReturn
PLJ110EventRight::attach(PLJ110EventViewOwner *owner, task_t task, uint64_t *va)
{
	if (owner == NULL) return kIOReturnNoResources;
	if (owner->isClosed()) return kIOReturnNotOpen;
	PLJ110EventViewOwner *retired[kPLJ110EventViewsPerObject];
	unsigned retiredCount = 0;
	IOLockLock(lock);
	PLJ110EventViewOwner **slot = NULL;
	bool known = false;
	for (auto &entry : owners) {
		// close() permanently detaches a view owner. Drop its reference
		// outside the right lock so long-lived events do not exhaust slots.
		if (entry != NULL && entry->isClosed()) {
			retired[retiredCount++] = entry;
			entry = NULL;
		}
		if (entry == owner) known = true;
		if (entry == NULL && slot == NULL) slot = &entry;
	}
	const IOReturn result = (known || slot != NULL) ? owner->map(counter, task, va) : kIOReturnNoResources;
	if (!known && result == kIOReturnSuccess) {
		owner->retain();
		*slot = owner;
	}
	IOLockUnlock(lock);
	for (unsigned i = 0; i < retiredCount; ++i) retired[i]->release();
	return result;
}

void
PLJ110EventRight::free()
{
	if (pending != NULL) {
		plj110_event_queue_unregister(pending);
		pending->close();
		OSSafeReleaseNULL(pending);
	}
	/* Last reference: no attach can still be executing. Never hold a right
	 * lock while releasing an owner or touching the task map at teardown. */
	for (auto &owner : owners) {
		if (owner != NULL) {
			owner->unmap(counter);
			OSSafeReleaseNULL(owner);
		}
	}
	OSSafeReleaseNULL(counter);
	if (lock != NULL) IOLockFree(lock);
	OSObject::free();
}
