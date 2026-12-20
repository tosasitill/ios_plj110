// SPDX-License-Identifier: MIT
// Host regression for the real PLJ110CSFRenderQueue lifecycle helpers. The
// simulated IO acknowledges only values written to the request registers, so
// a missing STOP/START handshake still times out.
#include <cassert>
#include <cstdint>
#include <cstring>

#include "PLJ110CSFRenderQueue.h"

namespace {

struct FakeQueue {
	uint32_t words[1024];
	uint32_t doorbells;
	uint32_t oom_stuck; // streams blocked on an unacknowledged tiler OOM
	uint64_t now;
};
constexpr uint32_t kOom = 1u << 26;

static unsigned index(uint32_t address)
{
	assert(address < sizeof(FakeQueue::words));
	assert((address & 3) == 0);
	return address / 4;
}

static bool fake_read(void *cookie, uint32_t address, uint32_t *value)
{
	auto *queue = static_cast<FakeQueue *>(cookie);
	*value = queue->words[index(address)];
	return true;
}

static bool fake_write(void *cookie, uint32_t address, uint32_t value)
{
	auto *queue = static_cast<FakeQueue *>(cookie);
	queue->words[index(address)] = value;
	if (address == 0x20)
		queue->words[index(0x30)] = value;
	else if (address == 0x28)
		queue->words[index(0x38)] = value;
	else if (address == 0x08)
		queue->words[index(0x18)] = value;
	for (unsigned stream = 0; stream < PLJ110_CSF_MAX_STREAMS; stream++) {
		const uint32_t input = 0x100 + stream * 0x40;
		const uint32_t output = 0x200 + stream * 0x40;
		if (address != input)
			continue;
		// A stream waiting on TILER_OOM takes no request until the OOM bit
		// is acknowledged (REQ bit 26 == ACK bit 26), like the firmware.
		if ((queue->oom_stuck & (1u << stream)) &&
		    ((value ^ queue->words[index(output)]) & kOom))
			continue;
		queue->oom_stuck &= ~(1u << stream);
		queue->words[index(output)] = value;
	}
	return true;
}

static bool fake_clean(void *, uint32_t, uint32_t)
{
	return true;
}

static bool fake_healthy(void *)
{
	return true;
}

static bool fake_doorbell(void *cookie)
{
	static_cast<FakeQueue *>(cookie)->doorbells++;
	return true;
}

static uint64_t fake_now(void *cookie)
{
	return static_cast<FakeQueue *>(cookie)->now += 1000;
}

static void fake_yield(void *)
{
}

static PLJ110CSFGroupInterface interface()
{
	PLJ110CSFGroupInterface group{};
	group.group_index = 1;
	group.global_input = 0x00;
	group.global_output = 0x10;
	group.group_input = 0x20;
	group.group_output = 0x30;
	group.stream_count = PLJ110_CSF_MAX_STREAMS;
	for (unsigned stream = 0; stream < PLJ110_CSF_MAX_STREAMS; stream++) {
		group.streams[stream].input = 0x100 + stream * 0x40;
		group.streams[stream].output = 0x200 + stream * 0x40;
	}
	return group;
}

static PLJ110CSFQueueIO io(FakeQueue *queue)
{
	return PLJ110CSFQueueIO{
	    queue, fake_read, fake_write, fake_clean, fake_healthy,
	    fake_doorbell, fake_now, fake_yield,
	};
}

static PLJ110RenderGroup request()
{
	PLJ110RenderGroup group{};
	group.abi = PLJ110_RENDER_ABI;
	group.stream_count = PLJ110_CSF_MAX_STREAMS;
	group.compute_mask = 1;
	group.fragment_mask = 1;
	group.tiler_mask = 1;
	group.max_compute = 1;
	group.max_fragment = 1;
	group.max_tiler = 1;
	group.tiler_heap_bytes = 0x100000;
	return group;
}

static void bindings(PLJ110CSFStreamBinding out[PLJ110_CSF_MAX_STREAMS])
{
	for (unsigned stream = 0; stream < PLJ110_CSF_MAX_STREAMS; stream++) {
		out[stream] = PLJ110CSFStreamBinding{
		    0x400000 + stream * 0x2000, 0x10000000 + stream * 0x2000,
		    0x10004000 + stream * 0x2000, 4096,
		};
	}
}

} // namespace

int main()
{
	FakeQueue queue{};
	PLJ110CSFQueueIO queue_io = io(&queue);
	PLJ110CSFRenderGroup group{};
	PLJ110CSFGroupInterface group_interface = interface();
	const PLJ110RenderGroup group_request = request();
	PLJ110CSFStreamBinding stream_bindings[PLJ110_CSF_MAX_STREAMS];
	bindings(stream_bindings);
	constexpr uint64_t epoch = 7;

	assert(plj110_csf_group_configure(&queue_io, &group, &group_interface, &group_request,
	    stream_bindings, 0x20000000, epoch) == kIOReturnSuccess);
	assert(group.touched && !group.started && !group.running && !group.suspended);
	assert(plj110_csf_group_quiet(&queue_io, &group, epoch));

	// A configured but never-started group is eligible for the quiet close
	// only while firmware state and fault bits remain clear.
	queue.words[index(group_interface.streams[0].output)] = 1;
	assert(!plj110_csf_group_quiet(&queue_io, &group, epoch));
	queue.words[index(group_interface.streams[0].output)] = 0;
	queue.words[index(group_interface.streams[1].input)] = 0x80000000u;
	assert(!plj110_csf_group_quiet(&queue_io, &group, epoch));
	queue.words[index(group_interface.streams[1].input)] = 0;
	assert(plj110_csf_group_quiet(&queue_io, &group, epoch));
	assert(!plj110_csf_group_quiet(&queue_io, &group, epoch + 1));

	// A group that actually started still traverses the complete STOP and
	// TERMINATE handshakes. Only a successful halt clears started.
	queue.doorbells = 0;
	assert(plj110_csf_group_start(&queue_io, &group, epoch, 1000000) == kIOReturnSuccess);
	assert(group.started && group.running && !group.suspended);
	assert(!plj110_csf_group_quiet(&queue_io, &group, epoch));
	assert(queue.doorbells != 0);
	queue.doorbells = 0;
	assert(plj110_csf_group_halt(&queue_io, &group, epoch, false, 1000000) == kIOReturnSuccess);
	assert(!group.started && !group.running && !group.touched && !group.streams_touched);
	assert(plj110_csf_group_quiet(&queue_io, &group, epoch));
	assert(queue.doorbells != 0);

	// SUSPEND preserves the fact that the group has started and must use the
	// normal resume/terminate teardown on close.
	assert(plj110_csf_group_configure(&queue_io, &group, &group_interface, &group_request,
	    stream_bindings, 0x20000000, epoch) == kIOReturnSuccess);
	assert(plj110_csf_group_start(&queue_io, &group, epoch, 1000000) == kIOReturnSuccess);
	assert(plj110_csf_group_halt(&queue_io, &group, epoch, true, 1000000) == kIOReturnSuccess);
	assert(group.started && group.suspended && !group.running);
	assert(plj110_csf_group_halt(&queue_io, &group, epoch, false, 1000000) == kIOReturnSuccess);
	assert(!group.started && !group.suspended && !group.running);

	// r2194: a stream blocked on a tiler OOM never acknowledges STOP, so the
	// plain halt times out; kbase acks the OOM, rings the doorbell and
	// terminates the CSG without per-stream STOP.
	const uint32_t out0 = group_interface.streams[0].output;
	group = PLJ110CSFRenderGroup{};
	queue = FakeQueue{};
	assert(plj110_csf_group_configure(&queue_io, &group, &group_interface, &group_request,
	    stream_bindings, 0x20000000, epoch) == kIOReturnSuccess);
	assert(plj110_csf_group_start(&queue_io, &group, epoch, 1000000) == kIOReturnSuccess);
	queue.words[index(out0)] ^= kOom;
	queue.oom_stuck = 1;
	assert(plj110_csf_group_halt(&queue_io, &group, epoch, false, 1000000) != kIOReturnSuccess);
	assert(group.uncertain);

	group = PLJ110CSFRenderGroup{};
	queue = FakeQueue{};
	assert(plj110_csf_group_configure(&queue_io, &group, &group_interface, &group_request,
	    stream_bindings, 0x20000000, epoch) == kIOReturnSuccess);
	assert(plj110_csf_group_start(&queue_io, &group, epoch, 1000000) == kIOReturnSuccess);
	queue.words[index(out0)] ^= kOom;
	queue.oom_stuck = 1;
	queue.doorbells = 0;
	assert(plj110_csf_group_terminate_oom(&queue_io, &group, epoch, 1, 1000000) == kIOReturnSuccess);
	assert(!queue.oom_stuck && queue.doorbells >= 2);
	assert(!((queue.words[index(group_interface.streams[0].input)] ^ queue.words[index(out0)]) & kOom));
	assert((queue.words[index(group_interface.group_output)] & 7) == 0);
	assert(!group.started && !group.running && !group.touched && !group.uncertain);
	return 0;
}
