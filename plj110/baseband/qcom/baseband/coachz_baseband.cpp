// SPDX-License-Identifier: BSD-2-Clause
// The cellular bridge: the IOKit side of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl and one
// AppleBasebandPCIInterface per channel, with the user-client classes the sandbox knows them by) over this SoC's modem. ABM and
// BBUpdater talk to these as to an MHI modem; the QMUX channels go to the modem's QMI services over QRTR (coachz_bb_qmux.h), the
// sahara channel is answered by a device end that reads and drops the firmware it is offered (coachz_bb_sahara.h), and the board
// methods are answered by coachz_bb_control.h. Started only with /chosen/coachz-baseband (tools/xnu_screen.py --baseband).
//
// Threads: the Wi-Fi thread owns QRTR (bsd/dev/coachz_wifi.c): it hands modem messages to coachz_baseband_qrtr and sends what
// coachz_baseband_poll gives it. User threads only queue. One lock covers the bridge state and the queues; user memory is copied
// outside it, and asynchronous reads complete on a thread call.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#ifdef COACHZ_NATIVE_DPMAIF
#include "../../../kernel/src/bsd/dev/plj110_modem_bridge.h"
#include "../../../kernel/src/bsd/dev/plj110_sms_receipt.h"
#endif

#include "coachz_bb_qmux.h"
#include "coachz_bb_sahara.h"
#include "coachz_bb_control.h"
#include "coachz_bb_channels.h"
#include "coachz_bb_data.h"
#include "coachz_bb_pdp.h"
#include "coachz_bb_esim.h"

#define BB_FRAME_MAX (64u * 1024u)       // one read or write: a QMUX frame, a SAHARA packet or a READ_DATA answer
// Frames waiting for ABM, per channel. At boot the 53 clients' registrations and indications arrive faster than ABM reads; with 64 the
// queue overflowed every boot (5 to 22 frames), a lost VOICE answer made CommCenter reset the baseband (ATCS_TIMEOUT) and lost UIM and
// NAS frames left the SIM and registration state stale until the SIM was reinserted. A dropped frame is a lost answer: keep room.
#define BB_QUEUE 1024u
#define BB_READS 8u                      // asynchronous reads waiting for a frame, per channel
#define BB_TX 64u                        // QMI messages waiting for the Wi-Fi thread
#define BB_SYNC_READ_SECONDS 30u

// Which SAHARA images the device end asks for. SBL1 (Qualcomm image id 0x15) is the first image a boot loader requests; the rest of
// a Mav16 boot (rpm, tz, apps, acdb, mba, qdsp6sw in the bbfw) follow once BBUpdater's log shows how it takes this one.
static const uint32_t bb_sahara_images[] = { 0x15 };

namespace {
struct bb_frame { uint32_t len; uint8_t *data; };
struct bb_read { OSAsyncReference64 reference; IOMemoryDescriptor *memory; uint32_t len; void *owner; };
struct bb_channel {
  bb_frame frames[BB_QUEUE];
  uint32_t head, count;
  bb_read reads[BB_READS];
  uint32_t reads_waiting;
  void *owner;
  uint64_t session;  // invalidates QMUX I/O prepared before close/reset, including same-owner reopen
  uint32_t opens, frames_in, frames_out, frames_dropped, bytes_in, bytes_out;
  uint32_t userclient_requests, method_seen;
};
struct bb_tx { uint32_t local_port, node, port, len; uint8_t *data; uint64_t generation; };
}

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static struct cbq_bridge bb_qmux;
static struct cbs_device bb_sahara;
static struct cbc_state bb_control;
static bb_channel bb_ch[CBH_PUBLISHED];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped;
static void (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);
static void (*bb_del_client)(uint32_t local_port);
static int bb_published;
static IOService *bb_helper_manager, *bb_helper_appender;
static uint32_t bb_private_seen[64], bb_private_count, bb_ctl_logged;
// Bounded bring-up diagnostics. Do not log user buffers, addresses or property values.
static uint32_t bb_match_queries, bb_match_accepted, bb_match_seen, bb_match_missed, bb_match_other;
static uint32_t bb_userclient_requests, bb_userclient_failures, bb_userclient_logs;
static uint32_t bb_board_last_selector, bb_board_badargs, bb_pci_control_seen;
static uint8_t bb_out[BB_FRAME_MAX];     // answers built under the lock
static struct cbp_client bb_pdp_clients[CBQ_MAX_CLIENTS];
static uint32_t bb_pdp_owners[CBQ_MAX_CLIENTS];
static struct cbd_setup bb_data;         // the data port setup ModemManager runs for IPA (coachz_bb_data.h)
static int bb_data_slot[2] = { -1, -1 }; // the bridge's own DPM and WDA clients
static uint32_t bb_endpoint_fixes, bb_activations;
static uint8_t bb_fix[2048];
static struct cbe bb_esim;
static int bb_esim_slot = -1;
static bb_tx bb_uim_held[BB_TX];
static uint32_t bb_uim_head, bb_uim_count;
static uint8_t bb_uim_cid[BB_TX];
static uint8_t *bb_esim_in, *bb_esim_resp;
#define BB_ESIM_BYTES (1024u * 1024u)

static uint32_t bb_now_ms(void)
{
  uint64_t ticks, ns;
  clock_get_uptime(&ticks);
  absolutetime_to_nanoseconds(ticks, &ns);
  return (uint32_t)(ns / 1000000u);
}

extern "C" {
int coachz_baseband_enabled(void);
void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t));
void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port);
void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port);
int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size);
void coachz_baseband_poll(void);
void coachz_baseband_report(unsigned second);
}

// ------------------------------------------------------------------ device tree
static OSData *bb_chosen(const char *path, const char *key)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return nullptr;
  OSData *value = OSDynamicCast(OSData, entry->getProperty(key));
  if (value) value->retain();
  entry->release();
  return value;
}

extern "C" int plj110_arg(const char *name, int def);
extern "C" int coachz_baseband_enabled(void)
{
  // PLJ110 local change (see plj110/baseband/README.md): enabled by boot-arg plj110_bb=1 instead of the ADT property /chosen/coachz-baseband.
  static int cached = -1;
  if (cached < 0) {
    OSData *value = bb_chosen("/chosen", "coachz-baseband");
    uint32_t on = 0;
    if (value && value->getLength() == 4) memcpy(&on, value->getBytesNoCopy(), 4);
    OSSafeReleaseNULL(value);
    cached = on != 0 || plj110_arg("plj110_bb", 0) != 0;
  }
  return cached;
}

// ------------------------------------------------------------------ queues (bb_lock held)
static void bb_complete(thread_call_param_t, thread_call_param_t);

static void bb_init(void)
{
  if (bb_lock) return;
  bb_lock = IOLockAlloc();
  bb_complete_call = thread_call_allocate(bb_complete, nullptr);
  cbq_init(&bb_qmux);
  bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
           bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
  // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
  const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
  cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);
  cbc_init(&bb_control);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
}

// Probe: QMI header fields of each message (service, type, message, transaction, length, QMI error), never TLV contents, so no APN,
// ICCID, APDU or address reaches the log. UIM, VINYL and WDS print every message; other services the first 6 of a kind, then each
// power of two. A budget keeps the log ring from filling; the periodic report says how many lines it held back.
#define BB_TRACE_KINDS 512u
#define BB_TRACE_BUDGET 6000u
static uint64_t bb_trace_key[BB_TRACE_KINDS];
static uint32_t bb_trace_count[BB_TRACE_KINDS], bb_trace_lines, bb_trace_held;
static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
  if (!service || n < 7u) return;   // CTL has its own SDU layout and its own lines
  const uint32_t type = sdu[0], txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3);
  const uint32_t error = type == 2u ? (cbd_sdu_ok(sdu, n) ? cbd_error(sdu, n) : 0xfffeu) : 0u;
  const uint64_t key = 1u + ((uint64_t)((uint32_t)dir[0] << 8 | (uint32_t)dir[4]) << 48 |(uint64_t)service << 40 | (uint64_t)type << 32 |
    (uint64_t)message << 16 | error);
  uint32_t count = 0;
  for (uint32_t i = 0, at = (uint32_t)(key * 0x9e3779b97f4a7c15ull >> 55) % BB_TRACE_KINDS; i < BB_TRACE_KINDS; i++, at = (at + 1) % BB_TRACE_KINDS) {
    if (bb_trace_key[at] != key && bb_trace_key[at]) continue;
    bb_trace_key[at] = key;
    count = ++bb_trace_count[at];
    break;
  }
  const bool always = service == CBE_SVC_UIM || service == CBE_SVC_VINYL || service == CBD_SVC_WDS;
  if (!always && count > 6u && (count & (count - 1u))) return;
  if (bb_trace_lines >= BB_TRACE_BUDGET) { bb_trace_held++; return; }
  bb_trace_lines++;
  printf("COACHZ qmi: %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x n %u t %u\n",
         dir, channel, service, cid, type, message, txn, n, error, count, bb_now_ms());
}
// A QMUX frame (I/F type 1, length, flags, service, client id, then the SDU).
static void bb_trace_frame(const char *dir, uint32_t channel, const uint8_t *frame, uint32_t len)
{
  if (len >= CBQ_HDR + 7u && frame[0] == 1u) bb_trace(dir, channel, frame[4], frame[5], frame + CBQ_HDR, len - CBQ_HDR);
}

static bool bb_push(uint32_t channel, const uint8_t *data, uint32_t len)
{
  if (channel == CBH_QMUX1 || channel == CBH_QMUX2) bb_trace_frame("to-host", channel == CBH_QMUX1 ? 1u : 2u, data, len);
  bb_channel *c = &bb_ch[channel];
  uint8_t *copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || c->count == BB_QUEUE) {
    if (copy) IOFreeData(copy, len);
    // Probe: which answer was lost (header fields only).
    if (c->frames_dropped < 32u)
      printf("COACHZ baseband: dropped frame for ABM on channel %u (%s, %u queued, %u bytes) svc 0x%x type %u msg 0x%x\n", channel,
             copy ? "queue full" : "no memory", c->count, len, len > 4 ? data[4] : 0u, len > CBQ_HDR ? data[CBQ_HDR] : 0u,
             len > CBQ_HDR + 4 ? (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) : 0u);
    c->frames_dropped++;
    return false;
  }
  memcpy(copy, data, len);
  c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy };
  c->frames_out++;
  c->bytes_out += len;
  IOLockWakeup(bb_lock, c, false);
  if (c->reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
  return true;
}

static bb_frame bb_pop(uint32_t channel)
{
  bb_channel *c = &bb_ch[channel];
  bb_frame f = { 0, nullptr };
  if (!c->count) return f;
  f = c->frames[c->head];
  c->head = (c->head + 1) % BB_QUEUE;
  c->count--;
  return f;
}

static void bb_flush(uint32_t channel)
{
  for (bb_frame f = bb_pop(channel); f.data; f = bb_pop(channel)) IOFreeData(f.data, f.len);
}

// A QMI message for the modem, sent by the Wi-Fi thread from coachz_baseband_poll.
static void bb_queue_tx(uint32_t local_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len)
{
  uint8_t *copy = len ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || bb_tx_count == BB_TX) {
    if (copy) IOFreeData(copy, len);
    bb_tx_dropped++;
    return;
  }
  memcpy(copy, data, len);
  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy,
    local_port >= CBQ_PORT_BASE && local_port - CBQ_PORT_BASE < CBQ_MAX_CLIENTS ? bb_qmux.client[local_port - CBQ_PORT_BASE].generation : 0 };
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used && bb_qmux.client[slot].channel == CBQ_INTERNAL)
    bb_trace("int-tx", 0, bb_qmux.client[slot].service, bb_qmux.client[slot].cid, data, len);
}

// BBUEUR13Loader pushes the SBL with SendImage on pbl, frees that transport, opens sahara and waits 40 s for the loaded SBL's HELLO there. So the
// HELLO goes out when sahara opens after a SendImage.
static bool bb_boot_image_sent;

static void bb_sahara_restart(void)
{
  struct cbs_out o;
  bb_flush(CBH_SAHARA);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  cbs_start(&bb_sahara, &o);
  for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
  printf("COACHZ baseband: sahara hello\n");
}

static void bb_private_note(uint32_t service, uint32_t message)
{
  const uint32_t key = service << 16 | (message & 0xffff);
  for (uint32_t i = 0; i < bb_private_count; i++)
    if (bb_private_seen[i] == key) return;
  if (bb_private_count < 64) bb_private_seen[bb_private_count++] = key;
  printf("COACHZ baseband: private QMI service 0x%x message 0x%x answered not supported\n", service, message);
}

// ------------------------------------------------------------------ data port setup (bb_lock held)
static void bb_data_step(void)
{
  uint8_t sdu[128];
  uint32_t service = 0;
  const uint32_t n = cbd_next(&bb_data, sdu, sizeof sdu, &service);
  if (!n) {
    printf("COACHZ baseband: data port: DPM open %s 0x%x; WDA set data format error 0x%x, link %d, uplink %d, downlink %d (asked %u), %d datagrams, %d bytes\n",
           bb_data.has_dpm ? "error" : "skipped, no service,", bb_data.dpm_error, bb_data.wda_error, (int)bb_data.llp, (int)bb_data.ul_dap,
           (int)bb_data.dl_dap, cbd_daps[bb_data.dap_index], (int)bb_data.dl_datagrams, (int)bb_data.dl_size);
    return;
  }
  int *slot = &bb_data_slot[service == CBD_SVC_DPM ? 0 : 1];
  if (*slot < 0) *slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, service);
  const struct cbq_server *server = cbq_server_find(&bb_qmux, service);
  if (*slot < 0 || !server) {
    printf("COACHZ baseband: data port: no client for service %u\n", service);
    bb_data.step = CBD_DONE;
    return;
  }
  bb_queue_tx(CBQ_PORT_BASE + (uint32_t)*slot, server->node, server->port, sdu, n);
}

static void bb_data_start(void)
{
#if defined(COACHZ_NATIVE_DPMAIF)
  // PLJ110 has no IPA endpoints or QMAP aggregation hardware. Do not manufacture
  // internal DPM/WDA IPA clients; keep host requests intact for the board's
  // native control adapter. CBD_IDLE is NOT successful data-port setup.
  static bool native_noted;
  if (!native_noted) {
    native_noted = true;
    printf("COACHZ baseband: native DPMAIF, internal IPA/QMAP setup disabled; WDS owns bearer readiness\n");
  }
  return;
#else
  if (bb_data.step != CBD_IDLE) return;
  bb_data.has_dpm = cbq_server_find(&bb_qmux, CBD_SVC_DPM) != nullptr;
  bb_data.has_wda = cbq_server_find(&bb_qmux, CBD_SVC_WDA) != nullptr;
  bb_data_step();
#endif
}

// WDS is still entirely owned by CommCenter. Observe only wire lifecycle facts, never credentials or addresses.
static void bb_pdp_note(uint32_t local_port, uint32_t cid, uint32_t channel, const uint8_t *sdu, uint32_t n)
{
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot >= CBQ_MAX_CLIENTS || !cbd_sdu_ok(sdu, n)) return;
  const uint32_t owner = 1u + cid + (channel << 8);
  if (bb_pdp_owners[slot] != owner) {
    bzero(&bb_pdp_clients[slot], sizeof bb_pdp_clients[slot]);
    bb_pdp_clients[slot].family = 4; // WDS default family, overridden by Set IP Family or Start Network
    bb_pdp_owners[slot] = owner;
  }
  cbp_client &c = bb_pdp_clients[slot];
  if (cbp_observe(&c, sdu, n))
    printf("COACHZ pdp: WDS type %u message 0x%x txn %u mux %u family %u active %u error %u address-fields %u\n",
      sdu[0], cbd_rd16(sdu + 3), cbd_rd16(sdu + 1), c.mux, c.family, c.active,
      sdu[0] == 2 ? cbd_error(sdu, n) : 0, c.settings);
  const bool start_failed = sdu[0] == 2 && cbd_rd16(sdu + 3) == CBP_START && cbd_error(sdu, n);
  if (start_failed || (sdu[0] == 4 && cbd_rd16(sdu + 3) == CBP_STATUS && !c.active)) {
    // libqmi WDS 0x20 responses and 0x22 indications use the same call-end TLVs.
    uint32_t reason_size = 0, verbose_size = 0;
    const uint8_t *reason = cbd_find(sdu, n, 0x10, &reason_size);
    const uint8_t *verbose = cbd_find(sdu, n, 0x11, &verbose_size);
    printf("COACHZ pdp: %s cid %u channel %u mux %u family %u reason-present %u reason %u verbose-present %u type %u code %d\n",
      start_failed ? "start failed" : "disconnected", cid, channel, c.mux, c.family, reason && reason_size == 2u,
      reason && reason_size == 2u ? cbd_rd16(reason) : 0u, verbose && verbose_size == 4u,
      verbose && verbose_size == 4u ? cbd_rd16(verbose) : 0u,
      verbose && verbose_size == 4u ? static_cast<int16_t>(cbd_rd16(verbose + 2)) : 0);
  }
}

static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu);

// A request for the modem, with the data port named as this modem has it.
static void bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service == CBD_SVC_WDS) bb_pdp_note(r.local_port, r.cid, r.channel, sdu, r.len);
  bb_sim_request(r, sdu);
  if (r.service == CBE_SVC_UIM && bb_esim.route_failed) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_INTERNAL, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  if (r.service == CBE_SVC_UIM && bb_esim_in && bb_esim_resp &&
      (bb_esim.freeze || (!bb_esim.slots.known && r.len >= 7 && cbd_rd16(sdu + 3) == CBE_UIM_GET_CARD_STATUS))) {
    uint8_t *copy = bb_uim_count < BB_TX ? static_cast<uint8_t *>(IOMallocData(r.len)) : nullptr;
    if (copy) {
      memcpy(copy, sdu, r.len);
      const uint32_t slot = (bb_uim_head + bb_uim_count++) % BB_TX;
      bb_uim_held[slot] = { r.local_port, r.node, r.port, r.len, copy, bb_qmux.client[r.local_port - CBQ_PORT_BASE].generation };
      bb_uim_cid[slot] = r.cid;
    } else {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_DEVICE_IN_USE, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    }
    return;
  }
#if defined(COACHZ_NATIVE_DPMAIF)
  // Preserve Apple's original logical endpoint; DPMAIF is not embedded IPA.
  bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
#else
  const struct cbd_fix f = cbd_endpoint_fix(r.service, sdu, r.len, bb_fix, sizeof bb_fix);
  if (!f.len) {
    bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
    return;
  }
  if (bb_endpoint_fixes++ < 8)
    printf("COACHZ baseband: data port: service %u message 0x%x endpoint %u/%u %s %u/%u\n", r.service, (uint32_t)(sdu[3] | sdu[4] << 8),
           f.before_type, f.before_interface, f.inserted ? "added as" : "now", CBD_EP_EMBEDDED, CBD_EP_INTERFACE);
  bb_queue_tx(r.local_port, r.node, r.port, bb_fix, f.len);
#endif
}

// eSIM control runs on the same QRTR owner as the other QMI traffic (bb_lock held).
// Only explicit VINYL commands may switch slots or send an APDU. Idle discovery reads slot status.
static void bb_esim_step(void)
{
  if (!bb_esim_in || !bb_esim_resp) return;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, CBE_SVC_UIM);
  if (!server) return;
  if (bb_esim_slot < 0) bb_esim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBE_SVC_UIM);
  if (bb_esim_slot < 0) return;
  const uint32_t now = bb_now_ms();
  while (!bb_esim.freeze && !bb_esim.route_failed && (bb_esim.slots.known || (bb_esim.step == CBE_S_IDLE && bb_esim.txn)) &&
         bb_uim_count && bb_tx_count < BB_TX) {
    bb_tx &held = bb_uim_held[bb_uim_head];
    const uint32_t index = held.local_port - CBQ_PORT_BASE;
    if (index < CBQ_MAX_CLIENTS && bb_qmux.client[index].used && bb_qmux.client[index].service == CBE_SVC_UIM &&
        bb_qmux.client[index].cid == bb_uim_cid[bb_uim_head] && bb_qmux.client[index].generation == held.generation) {
      bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = held;
    } else IOFreeData(held.data, held.len);
    bb_uim_head = (bb_uim_head + 1) % BB_TX; bb_uim_count--;
  }
  for (uint32_t i = 0; i < CBE_JOBS; i++) {
    struct cbe_job *j = &bb_esim.job[i];
    if (j->state && cbq_client_find(&bb_qmux, j->channel, CBE_SVC_VINYL, j->cid) < 0) {
      if ((int)i == bb_esim.active) cbe_finish(&bb_esim, 1, CBE_R_INACTIVE, 0, now);
      else j->state = CBE_J_FREE;
    }
  }
  if (bb_esim.session && bb_esim.active < 0 &&
      cbq_client_find(&bb_qmux, bb_esim.session_channel, CBE_SVC_VINYL, bb_esim.session_cid) < 0)
    cbe_session_release(&bb_esim, now, 2);
  cbe_tick(&bb_esim, now);
  if (bb_esim.req_len) {
    const uint32_t queued = bb_tx_count;
    bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_esim_slot, server->node, server->port, bb_esim.req, bb_esim.req_len);
    if (bb_tx_count != queued) bb_esim.req_len = 0;
  }
  for (uint32_t i = 0; i < 4 && bb_esim.done_pending; i++) {
    const struct cbe_job *done = &bb_esim.done;
    if (cbq_client_find(&bb_qmux, done->channel, CBE_SVC_VINYL, done->cid) < 0) {
      if (bb_esim.step == CBE_S_IDLE) bb_esim.done_pending = 0;
      break;
    }
    const uint32_t channel = done->channel ? CBH_QMUX2 : CBH_QMUX1;
    if (bb_ch[channel].count == BB_QUEUE) break;
    const uint32_t chunk = bb_esim.done_chunk, pending = bb_esim.done_pending, queued = bb_ch[channel].count;
    uint8_t qmux = 0;
    const uint32_t n = cbe_output(&bb_esim, &qmux, bb_out, sizeof bb_out);
    if (!n) break;
    bb_push(channel, bb_out, n);
    if (bb_ch[channel].count == queued) { bb_esim.done_chunk = chunk; bb_esim.done_pending = (uint8_t)pending; break; }
  }
  struct cbe_event event;
  while (cbe_take_event(&bb_esim, &event))
    printf("COACHZ baseband: esim event %u a%u b%u c%u d%u e%u\n", event.kind, event.a, event.b, event.c, event.d, event.e);
}

// Cache real identities per physical slot. A UIM client may address both cards;
// its client ID alone is NOT a subscription and cannot select this cache.
static uint8_t bb_iccid[2][CBD_ICCID_BYTES], bb_imsi[2][CBD_IMSI_BYTES];
static uint8_t bb_iccid_known[2], bb_imsi_known[2], bb_act_known, bb_act_channel, bb_act_cid;
// Read-only matching evidence: EF_AD supplies MNC width. Never print MSIN,
// whole IMSI/ICCID, or infer a carrier from the serving (possibly shared) PLMN.
static uint8_t bb_home_mnc_digits[2];
static const uint16_t BB_EF_AD = 0x6fadu;
static void bb_home_plmn_observe(unsigned sim)
{
  const unsigned width = bb_home_mnc_digits[sim];
  if (!bb_imsi_known[sim] || (width != 2 && width != 3)) return;
  char plmn[7] = {};
  for (unsigned i = 0; i < 3 + width; i++) {
    unsigned d = (i & 1) ? bb_imsi[sim][i / 2] & 15 : bb_imsi[sim][i / 2] >> 4;
    if (d > 9) return;
    plmn[i] = (char)('0' + d);
  }
  printf("PLJ110 CARRIER SIM%u: home PLMN %s from real EF_IMSI + EF_AD MNC width %u (subscriber digits omitted)\n", sim + 1, plmn, width);
}
static bool bb_dsds_read_ready;
static unsigned bb_sim_count(void)
{
#if COACHZ_NATIVE_DPMAIF
  return plj110_md_sim_count();
#else
  return 1;
#endif
}
static void bb_activation_indicate(void)
{
  if (!bb_act_known) return;
  uint8_t tlvs[CBD_ACTIVATION_DUAL_TLVS];
  uint32_t t;
  if (bb_sim_count() == 2)
    t = cbd_activation_dual_state(tlvs, sizeof tlvs,
      bb_iccid_known[0] ? bb_iccid[0] : nullptr, bb_imsi_known[0] ? bb_imsi[0] : nullptr,
      bb_iccid_known[1] ? bb_iccid[1] : nullptr, bb_imsi_known[1] ? bb_imsi[1] : nullptr, bb_dsds_read_ready);
  else
    t = cbd_activation_state(tlvs, sizeof tlvs, bb_iccid_known[0] ? bb_iccid[0] : nullptr, bb_imsi_known[0] ? bb_imsi[0] : nullptr);
  if (!t) return;
  const uint32_t n = cbq_private_indication(CBD_BSP_ACTIVATION_REGISTER, CBD_SVC_BSP, bb_act_cid, tlvs, t, bb_out, sizeof bb_out);
  if (n) bb_push(bb_act_channel, bb_out, n);
}
#if COACHZ_NATIVE_DPMAIF
// Called by PLJ110's QMI owner without bb_lock, only after the complete paired
// CPIN/ICCID snapshot. Raw EF order in; BSP uses reading-order BCD. NULL clears
// a card. Publish atomically so no intermediate reply can duplicate SIM1.
static void bb_dual_card_status(const uint8_t *first, const uint8_t *second)
{
  if (!bb_lock || bb_sim_count() != 2) return;
  uint8_t ids[2][CBD_ICCID_BYTES] = {};
  bool have[2] = {first != nullptr, second != nullptr};
  if (first) cbd_iccid_from_ef(first, CBD_ICCID_BYTES, ids[0]);
  if (second) cbd_iccid_from_ef(second, CBD_ICCID_BYTES, ids[1]);
  const bool ready = have[0] && have[1] && memcmp(ids[0], ids[1], CBD_ICCID_BYTES);
  IOLockLock(bb_lock);
  bool changed = bb_dsds_read_ready != ready;
  for (unsigned sim = 0; sim < 2; sim++) {
    if (bb_iccid_known[sim] != have[sim] || (have[sim] && memcmp(ids[sim], bb_iccid[sim], CBD_ICCID_BYTES))) {
      memcpy(bb_iccid[sim], ids[sim], CBD_ICCID_BYTES); bb_iccid_known[sim] = have[sim];
      bzero(bb_imsi[sim], CBD_IMSI_BYTES); bb_imsi_known[sim] = 0; changed = true;
      bb_home_mnc_digits[sim] = 0;
    }
  }
  bb_dsds_read_ready = ready;
  if (changed) {
    printf("PLJ110 DUALSIM: BSP DsdsAllowed %u; paired ICCID ready %u/%u (not DDS or network success)\n", ready, have[0], have[1]);
    bb_activation_indicate();
  }
  IOLockUnlock(bb_lock);
  bzero(ids, sizeof ids);
}
#endif

// Match client generation, transaction, session slot, file and full-file read.
// Never infer a SIM route from the order in which asynchronous replies arrive.
struct bb_sim_read { uint8_t used, channel, cid, sim; uint16_t txn, file; uint32_t local; uint64_t generation; };
static bb_sim_read bb_sim_reads[64];
static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_UIM) return;
  const uint32_t file = cbd_uim_read_file(sdu, r.len);
  if (file != CBD_EF_ICCID && file != CBD_EF_IMSI && file != BB_EF_AD) return;
  uint32_t size = 0;
  const uint8_t *session = cbd_find(sdu, r.len, 1, &size);
  if (!session || size != 2 || session[1] ||
      (session[0] != 0 && session[0] != 2 && session[0] != 6 && session[0] != 7)) return;
  const uint8_t sim = session[0] == 2 || session[0] == 7 ? 1 : 0;
  if (sim >= bb_sim_count()) return;
  const uint8_t *read = cbd_find(sdu, r.len, 3, &size);
  if (!read || size != 4 || cbd_rd16(read)) return; // no partial offset identities
  const uint32_t slot = r.local_port - CBQ_PORT_BASE;
  if (slot >= CBQ_MAX_CLIENTS) return;
  for (auto &q : bb_sim_reads) {
    const uint32_t old = q.local - CBQ_PORT_BASE;
    if (q.used && (old >= CBQ_MAX_CLIENTS || !bb_qmux.client[old].used || bb_qmux.client[old].generation != q.generation)) q.used = 0;
    if (q.used) continue;
    q = {1, r.channel, r.cid, sim, cbd_rd16(sdu + 1), (uint16_t)file, r.local_port, bb_qmux.client[slot].generation};
    return;
  }
  // Missing an observation is safer than reusing an in-flight identity owner.
}
static void bb_sim_answer(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service != CBD_SVC_UIM || n < 7u || sdu[0] != 2u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT) return;
  for (auto &q : bb_sim_reads) {
    if (!q.used || q.local != r.local_port || q.channel != r.channel || q.cid != r.cid || q.txn != cbd_rd16(sdu + 1)) continue;
    q.used = 0;
    const uint32_t slot = r.local_port - CBQ_PORT_BASE;
    if (slot >= CBQ_MAX_CLIENTS || q.generation != bb_qmux.client[slot].generation) return;
    uint8_t ef[16] = {}, value[CBD_ICCID_BYTES] = {};
    const uint32_t len = cbd_uim_read_content(sdu, n, ef, sizeof ef);
    if (q.file == BB_EF_AD) {
      const unsigned width = len >= 4 ? ef[3] & 15 : 0;
      bzero(ef, sizeof ef);
      bb_home_mnc_digits[q.sim] = width == 2 || width == 3 ? (uint8_t)width : 0;
      printf("PLJ110 CARRIER SIM%u: EF_AD result %u bytes %u MNC width %u (0 unknown)\n", q.sim + 1, cbd_error(sdu, n), len, bb_home_mnc_digits[q.sim]);
      bb_home_plmn_observe(q.sim);
      return;
    }
    const bool iccid = q.file == CBD_EF_ICCID;
    const bool valid = iccid ? cbd_iccid_from_ef(ef, len, value) : cbd_imsi_from_ef(ef, len, value);
    bzero(ef, sizeof ef);
    if (!valid) { bzero(value, sizeof value); return; }
    uint8_t *have = iccid ? bb_iccid[q.sim] : bb_imsi[q.sim], *known = iccid ? &bb_iccid_known[q.sim] : &bb_imsi_known[q.sim];
    const uint32_t size = iccid ? CBD_ICCID_BYTES : CBD_IMSI_BYTES;
    if (*known && !memcmp(value, have, size)) { bzero(value, sizeof value); return; }
    if (iccid) {
      // New card: never pair its ICCID with the previous card's IMSI.
      bzero(bb_imsi[q.sim], CBD_IMSI_BYTES); bb_imsi_known[q.sim] = 0;
      bb_home_mnc_digits[q.sim] = 0;
      bb_dsds_read_ready = false; // requires a fresh paired snapshot
    }
    memcpy(have, value, size); *known = 1; bzero(value, sizeof value);
    printf("COACHZ baseband: SIM%u %s read from the card, activation indication %s\n", q.sim + 1, iccid ? "ICCID" : "IMSI",
           bb_act_known ? "sent again with it" : "waits for registration");
    if (!iccid) bb_home_plmn_observe(q.sim);
    bb_activation_indicate();
    return;
  }
}

// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)
{
  const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8);
  if (r.service == CBE_SVC_VINYL) {
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push(channel, bb_out, n);
    return 1;
  }
  // Carrier bundle files (coachz_bb_data.h): accepted and dropped, each segment acknowledged with the next segment number.
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SEND_FILE) {
    struct cbd_file_segment f;
    if (!cbd_bsp_file_segment(sdu, r.len, &f)) return 0;
    uint8_t tlvs[8];
    const uint32_t t = cbd_bsp_file_answer(&f, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    if (f.segment + 1u == f.count) {
      // The file is complete: report it received as an Apple modem does (FileTransferStatus), or CommCenter times out after 22 s.
      uint8_t done[12];
      const uint32_t d = cbd_bsp_file_done(&f, done, sizeof done);
      const uint32_t m = cbq_private_indication(CBD_BSP_FILE_TRANSFER_STATUS, r.service, r.cid, done, d, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
      printf("COACHZ baseband: carrier file type %u taken (%u segments, last %u bytes), dropped, transfer status sent\n", f.type, f.count, f.bytes);
    }
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_CHIP_INFO) {
    uint8_t tlvs[12];
    const uint32_t t = cbd_bsp_chip_info(CBS_CHIP_ID, CBS_SERIAL, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SET_CONFIG) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    printf("COACHZ baseband: baseband config (SetConfig) taken\n");
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_ACTIVATION_REGISTER) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, 0, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    bb_act_known = 1; bb_act_channel = (uint8_t)channel; bb_act_cid = r.cid;
    bb_activation_indicate();
    if (bb_activations++ < 4)
      printf("COACHZ baseband: activation register answered, state activated, slot one ICCID %s, IMSI %s\n", bb_iccid_known[0] ? "included" : "not read yet",
             bb_imsi_known[0] ? "included" : "not read yet");
    return 1;
  }
  return 0;
}

// One write from ABM on a channel, after its bytes were copied in.
static void bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len)
{
  bb_channel *c = &bb_ch[channel];
  c->frames_in++;
  c->bytes_in += len;
  if (channel == CBH_SAHARA) {
    const enum cbs_state before = bb_sahara.state;
    for (uint32_t at = 0; at < len && bb_sahara.state != CBS_FAILED;) {
      struct cbs_out o;
      const uint32_t used = cbs_receive(&bb_sahara, data + at, len - at, &o);
      for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
      if (!used) break;
      at += used;
    }
    if (bb_sahara.state != before && bb_sahara.state == CBS_COMMAND)
      printf("COACHZ baseband: sahara command mode\n");
    if (bb_sahara.state != before && (bb_sahara.state == CBS_FINISHED || bb_sahara.state == CBS_FAILED || bb_sahara.state == CBS_WAIT_DONE))
      printf("COACHZ baseband: sahara %s, image %u of %u (id 0x%x), host mode %u status %u, last command %u, %u requests, %llu bytes\n",
             bb_sahara.state == CBS_FINISHED ? "finished" : bb_sahara.state == CBS_FAILED ? "failed" : "image read",
             bb_sahara.image_index + 1, bb_sahara.image_count, bb_sahara.images[bb_sahara.image_index], bb_sahara.host_mode,
             bb_sahara.host_status, bb_sahara.last_command, bb_sahara.requests, bb_sahara.bytes);
    return;
  }
  if (channel != CBH_QMUX1 && channel != CBH_QMUX2) return;   // counted above, nothing behind it yet
  const uint32_t qmux = channel == CBH_QMUX1 ? 0 : 1;
  bb_trace_frame("host", qmux + 1u, data, len);
  const struct cbq_result r = cbq_from_host(&bb_qmux, qmux, data, len, bb_out, sizeof bb_out);
  switch (r.kind) {
  case CBQ_TO_HOST:
    bb_push(channel, bb_out, r.len);
    // The first WDS client ABM takes: set the data port up as ModemManager does before its first bind.
    if (r.service == CBD_SVC_WDS && r.local_port && cbq_rd16(data + CBQ_HDR + 2) == CBQ_CTL_GET_CLIENT_ID) bb_data_start();
    if (bb_qmux.ctl_other != bb_ctl_logged) {
      bb_ctl_logged = bb_qmux.ctl_other;
      printf("COACHZ baseband: CTL message 0x%x accepted without action\n", (uint32_t)(data[CBQ_HDR + 2] | data[CBQ_HDR + 3] << 8));
    }
    break;
  case CBQ_TO_MODEM:
    // Apple's report configuration this modem's firmware does not know (coachz_bb_data.h): accepted here, not forwarded.
    if (cbd_vendor_reporting(r.service, data + CBQ_HDR, r.len)) {
      const uint32_t n = cbq_private_answer(data + CBQ_HDR, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      break;
    }
    bb_to_modem(r, data + CBQ_HDR);
    break;
  case CBQ_PRIVATE: {
    const uint8_t *sdu = data + CBQ_HDR;
    if (bb_private_answer(channel, r, sdu)) break;
    bb_private_note(r.service, (uint32_t)(sdu[3] | sdu[4] << 8));
    const uint32_t n = cbq_private_unsupported(sdu, r.service, r.cid, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    break;
  }
  case CBQ_DROP:
    break;
  }
}

// ------------------------------------------------------------------ asynchronous completions
// IOUserClient::sendAsyncResult64 is a protected static; this never-instantiated subclass only forwards to it.
class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
};

static void bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
  io_user_reference_t args[1] = { 0 };
  if (data && read->memory) {
    const uint32_t n = len < read->len ? len : read->len;
    args[0] = read->memory->writeBytes(0, data, n);
    if (len > read->len) result = kIOReturnOverrun;
  }
  if (read->memory) {
    read->memory->complete();
    read->memory->release();
    read->memory = nullptr;
  }
  CoachzBasebandAsync::send(read->reference, result, args, 1);
}

static void bb_complete(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    bb_read read;
    bb_frame frame = { 0, nullptr };
    bool found = false;
    IOLockLock(bb_lock);
    for (uint32_t c = 0; c < CBH_PUBLISHED && !found; c++) {
      bb_channel *ch = &bb_ch[c];
      if (!ch->reads_waiting || !ch->count) continue;
      read = ch->reads[0];
      memmove(&ch->reads[0], &ch->reads[1], (--ch->reads_waiting) * sizeof ch->reads[0]);
      frame = bb_pop(c);
      found = true;
    }
    IOLockUnlock(bb_lock);
    if (!found) return;
    // ACK-trace (bounded): prove a queued WMS EventReport indication was
    // actually drained by a host read (see bb_plj110_sms_event). Matches the
    // QMUX header (IF type 1, service 5) and an indication SDU for
    // message 1; header fields only, never payload.
    if (frame.data && frame.len >= CBQ_HDR + 7 && frame.data[0] == 1 && frame.data[4] == 5 &&
        frame.data[CBQ_HDR] == CBQ_QMI_INDICATION && cbq_rd16(frame.data + CBQ_HDR + 3) == 1) {
      static unsigned sms_read_traced;
      if (sms_read_traced < 4) {
        sms_read_traced++;
        printf("PLJ110 SMS: host read MT indication cid %u len %u; CommCenter consumption starts here\n",
               frame.data[5], frame.len);
      }
    }
    bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len);
    IOFreeData(frame.data, frame.len);
  }
}

// Close/reset must retire the old QMUX clients and their pending host I/O
// in one critical section. Waiting until the next CTL Sync leaves a window
// where the new owner can receive the previous session's queued responses.
static bool bb_is_qmux(uint32_t channel)
{
  return channel == CBH_QMUX1 || channel == CBH_QMUX2;
}

static void bb_retire_qmux_locked(uint32_t channel)
{
  if (!bb_is_qmux(channel)) return;
  const uint32_t qmux = channel == CBH_QMUX1 ? 0u : 1u;
  bb_ch[channel].session++;
  bb_flush(channel);
  if (bb_act_known && bb_act_channel == channel) bb_act_known = 0;
  for (unsigned i = 0; i < CBQ_MAX_CLIENTS; ++i) {
    const cbq_client &client = bb_qmux.client[i];
    if (!client.used || client.channel != qmux) continue;
    bb_pdp_owners[i] = 0;
    // As for CTL Sync, never release the port inline. The poll owner
    // drains DEL_CLIENT before a slot can be reused; private clients and
    // bridge-internal clients must not get a modem DEL_CLIENT.
    cbq_client_free(&bb_qmux, i);
  }
}

// Pending reads are detached under the lock; completion can re-enter.
static uint32_t bb_detach_reads_locked(uint32_t channel, void *owner, bb_read *ended)
{
  uint32_t n = 0;
  bb_channel *ch = &bb_ch[channel];
  for (uint32_t i = 0; i < ch->reads_waiting;) {
    if (!owner || ch->reads[i].owner == owner) {
      ended[n++] = ch->reads[i];
      memmove(&ch->reads[i], &ch->reads[i + 1], (--ch->reads_waiting - i) * sizeof ch->reads[0]);
    } else {
      i++;
    }
  }
  IOLockWakeup(bb_lock, ch, false);
  return n;
}

static void bb_abort_reads(uint32_t channel, void *owner, IOReturn result, bool closing = false)
{
  bb_read ended[BB_READS];
  IOLockLock(bb_lock);
  if (closing && bb_ch[channel].owner == owner) {
    bb_ch[channel].owner = nullptr;
    bb_retire_qmux_locked(channel);
  }
  const uint32_t n = bb_detach_reads_locked(channel, owner, ended);
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) bb_finish_read(&ended[i], result, nullptr, 0);
}

static bool bb_current_io_locked(uint32_t channel, void *owner, uint64_t session)
{
  const bb_channel &ch = bb_ch[channel];
  return !bb_is_qmux(channel) || (ch.owner == owner && ch.session == session);
}

static bool bb_begin_io(uint32_t channel, void *owner, uint64_t &session)
{
  if (!bb_is_qmux(channel)) return true;
  IOLockLock(bb_lock);
  session = bb_ch[channel].session;
  const bool current = bb_current_io_locked(channel, owner, session);
  IOLockUnlock(bb_lock);
  return current;
}

// ------------------------------------------------------------------ user memory
static uint8_t *bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
  if (!len || len > BB_FRAME_MAX) return nullptr;
  IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(len));
  bool ok = memory && copy && memory->prepare() == kIOReturnSuccess;
  if (ok) {
    ok = memory->readBytes(0, copy, len) == len;
    memory->complete();
  }
  OSSafeReleaseNULL(memory);
  if (!ok && copy) {
    IOFreeData(copy, len);
    copy = nullptr;
  }
  return copy;
}

static bool bb_async(IOExternalMethodArguments *args) { return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference; }

static void bb_reply(IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
  io_user_reference_t values[2] = { a, b };
  OSAsyncReference64 reference;
  memset(reference, 0, sizeof reference);
  memcpy(reference, args->asyncReference, sizeof(io_user_reference_t) *
         (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
  CoachzBasebandAsync::send(reference, result, values, count);
}

static bool bb_client_begin(const char *name, UInt32 type)
{
  __atomic_fetch_add(&bb_userclient_requests, 1u, __ATOMIC_RELAXED);
  const bool trace = __atomic_fetch_add(&bb_userclient_logs, 1u, __ATOMIC_RELAXED) < 32u;
  if (trace) printf("COACHZ baseband: user client %s type %u begin\n", name, type);
  return trace;
}

static IOReturn bb_client_end(const char *name, UInt32 type, bool trace, const char *stage, IOReturn result)
{
  if (result != kIOReturnSuccess) __atomic_fetch_add(&bb_userclient_failures, 1u, __ATOMIC_RELAXED);
  if (trace) printf("COACHZ baseband: user client %s type %u %s -> 0x%x\n", name, type, stage, result);
  return result;
}

// ------------------------------------------------------------------ AppleBasebandPCIInterface
class AppleBasebandPCIUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIUserClient)
  task_t fTask;
  uint32_t fChannel;
public:
  bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
  {
    fTask = task;
    return IOUserClient::initWithTask(task, security, type, properties);
  }
  void setChannel(uint32_t channel) { fChannel = channel; }
  IOReturn clientClose() override
  {
    closeChannel();
    terminate();
    return kIOReturnSuccess;
  }
  void closeChannel()
  {
    bb_abort_reads(fChannel, this, kIOReturnAborted, true);
  }
  IOReturn write(IOExternalMethodArguments *args);
  IOReturn read(IOExternalMethodArguments *args);
  IOReturn readRegister(IOExternalMethodArguments *args);
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient)

IOReturn AppleBasebandPCIUserClient::write(IOExternalMethodArguments *args)
{
  uint64_t session = 0;
  if (!bb_begin_io(fChannel, this, session)) return kIOReturnAborted;
  uint8_t *copy = nullptr;
  uint32_t len = 0;
  if (bb_async(args)) {
    if (args->scalarInputCount < 2) return kIOReturnBadArgument;
    len = (uint32_t)args->scalarInput[1];
    copy = bb_copy_in(fTask, args->scalarInput[0], len);
  } else if (args->structureInputDescriptor) {
    IOMemoryDescriptor *memory = args->structureInputDescriptor;
    len = (uint32_t)memory->getLength();
    copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    bool ok = copy && memory->prepare() == kIOReturnSuccess;
    if (ok) {
      ok = memory->readBytes(0, copy, len) == len;
      memory->complete();
    }
    if (!ok && copy) {
      IOFreeData(copy, len);
      copy = nullptr;
    }
  } else if (args->structureInput && args->structureInputSize) {
    len = args->structureInputSize;
    copy = len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    if (copy) memcpy(copy, args->structureInput, len);
  }
  if (!copy) return kIOReturnBadArgument;
  IOLockLock(bb_lock);
  const bool current = bb_current_io_locked(fChannel, this, session);
  if (current) bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  IOFreeData(copy, len);
  if (!current) return kIOReturnAborted;
  if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 1, len);
  return kIOReturnSuccess;
}

IOReturn AppleBasebandPCIUserClient::read(IOExternalMethodArguments *args)
{
  uint64_t session = 0;
  if (!bb_begin_io(fChannel, this, session)) return kIOReturnAborted;
  if (bb_async(args)) {
    if (args->scalarInputCount < 2 || !args->scalarInput[1]) return kIOReturnBadArgument;
    bb_read r;
    memset(&r, 0, sizeof r);
    memcpy(r.reference, args->asyncReference, sizeof(io_user_reference_t) *
           (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
    r.len = (uint32_t)args->scalarInput[1];
    r.owner = this;
    r.memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], r.len, kIODirectionIn, fTask);
    if (!r.memory || r.memory->prepare() != kIOReturnSuccess) {
      OSSafeReleaseNULL(r.memory);
      return kIOReturnVMError;
    }
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool current = bb_current_io_locked(fChannel, this, session);
    const bool queued = current && ch->reads_waiting < BB_READS;
    if (queued) ch->reads[ch->reads_waiting++] = r;
    if (queued && ch->count && bb_complete_call) thread_call_enter(bb_complete_call);
    IOLockUnlock(bb_lock);
    if (!queued) {
      r.memory->complete();
      r.memory->release();
      return current ? kIOReturnNoResources : kIOReturnAborted;
    }
    return kIOReturnSuccess;
  }
  // synchronous: the next frame, waiting up to BB_SYNC_READ_SECONDS
  uint64_t deadline = 0;
  clock_interval_to_deadline(BB_SYNC_READ_SECONDS, kSecondScale, &deadline);
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[fChannel];
  int waited = THREAD_AWAKENED;
  while (!ch->count && ch->owner == this && ch->session == session && waited == THREAD_AWAKENED)
    waited = IOLockSleepDeadline(bb_lock, ch, deadline, THREAD_INTERRUPTIBLE);
  const bool current = bb_current_io_locked(fChannel, this, session);
  bb_frame frame = current ? bb_pop(fChannel) : bb_frame{0, nullptr};
  IOLockUnlock(bb_lock);
  if (!frame.data) return waited == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
  IOReturn result = kIOReturnSuccess;
  if (args->structureOutputDescriptor) {
    IOMemoryDescriptor *memory = args->structureOutputDescriptor;
    const uint32_t room = (uint32_t)memory->getLength(), n = frame.len < room ? frame.len : room;
    if (memory->prepare() == kIOReturnSuccess) {
      memory->writeBytes(0, frame.data, n);
      memory->complete();
      args->structureOutputDescriptorSize = n;
    } else {
      result = kIOReturnVMError;
    }
    if (frame.len > room) result = kIOReturnOverrun;
  } else if (args->structureOutput) {
    const uint32_t n = frame.len < args->structureOutputSize ? frame.len : args->structureOutputSize;
    memcpy(args->structureOutput, frame.data, n);
    if (frame.len > args->structureOutputSize) result = kIOReturnOverrun;
    args->structureOutputSize = n;
  } else {
    result = kIOReturnBadArgument;
  }
  IOFreeData(frame.data, frame.len);
  return result;
}

// IOABPClass::readRegister: one scalar, the register, and a structure output of the size asked for.
IOReturn AppleBasebandPCIUserClient::readRegister(IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1) return kIOReturnBadArgument;
  const uint32_t reg = (uint32_t)args->scalarInput[0];   // pbl
  static uint32_t seen;
  if (reg < 32 && !(__atomic_fetch_or(&seen, 1u << reg, __ATOMIC_RELAXED) & (1u << reg)))
    printf("COACHZ baseband: %s register %u read, %u bytes\n", cbh_published[fChannel], reg,
           args->structureOutputDescriptor ? (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize);
  if (args->structureOutput && args->structureOutputSize) {
    cbs_read_register(reg, static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
    return kIOReturnSuccess;
  }
  if (IOMemoryDescriptor *memory = args->structureOutputDescriptor) {
    const uint32_t size = (uint32_t)memory->getLength();
    if (!size || size > BB_FRAME_MAX) return kIOReturnBadArgument;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(size));
    if (!data) return kIOReturnNoMemory;
    cbs_read_register(reg, data, size);
    IOReturn result = memory->prepare();
    if (result == kIOReturnSuccess) {
      memory->writeBytes(0, data, size);
      memory->complete();
      args->structureOutputDescriptorSize = size;
    }
    IOFreeData(data, size);
    return result;
  }
  return kIOReturnBadArgument;
}

// Selectors and shapes: coachz_bb_channels.h (libIOABP's IOConnectCall* sites).
IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  if (selector < 32 && !(__atomic_fetch_or(&bb_ch[fChannel].method_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
    printf("COACHZ baseband: channel %s selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu async %u\n",
           cbh_published[fChannel], selector, args->scalarInputCount, args->scalarOutputCount,
           static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
           static_cast<unsigned>(bb_async(args)));
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    return free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
  }
  case 1:     // close
    closeChannel();
    return kIOReturnSuccess;
  case 2:
    return write(args);
  case 3:
    return read(args);
  case 4:     // sendImage (BHI): the modem is already running; the image is accepted and dropped
    printf("COACHZ baseband: %s sendImage %llu bytes dropped\n", cbh_published[fChannel], args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
    return kIOReturnSuccess;
  case 5:
    return readRegister(args);
  case 6:     // abort channel: pending reads end
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 7:     // start channel
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 11:    // register time event: none is ever sent
    return kIOReturnSuccess;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\n", cbh_published[fChannel], selector);
    return kIOReturnUnsupported;
  }
}

class AppleBasebandPCIInterface : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIInterface)
  uint32_t fChannel;
public:
  bool setup(uint32_t channel)
  {
    fChannel = channel;
    return setProperty(CBH_PROTOCOL_KEY, cbh_published[channel]);
  }
  // IOABPClass::start_nl puts ABPInterfaceProtocol straight in the IOServiceMatching dictionary. IOKit does not compare a key it does not know: the
  // family's matchPropertyTable does, and without it every client gets whichever channel comes first.
  bool matchPropertyTable(OSDictionary *table, SInt32 *score) override
  {
    return IOService::matchPropertyTable(table, score) && matchProtocol(table);
  }
  bool matchPropertyTable(OSDictionary *table) override
  {
    return IOService::matchPropertyTable(table) && matchProtocol(table);
  }
  bool matchProtocol(OSDictionary *table) const
  {
    OSString *wanted = OSDynamicCast(OSString, table->getObject(CBH_PROTOCOL_KEY));
    const bool matches = !wanted || wanted->isEqualTo(cbh_published[fChannel]);
    __atomic_fetch_add(&bb_match_queries, 1u, __ATOMIC_RELAXED);
    if (matches) {
      __atomic_fetch_add(&bb_match_accepted, 1u, __ATOMIC_RELAXED);
      if (!(__atomic_fetch_or(&bb_match_seen, 1u << fChannel, __ATOMIC_RELAXED) & (1u << fChannel)))
        printf("COACHZ baseband: match %s accepted protocol-key %s\n", cbh_published[fChannel], wanted ? "string" : "absent-or-nonstring");
    } else {
      const int id = cbh_channel_id(wanted->getCStringNoCopy());
      if (id >= 0 && id < 32) {
        if (!(__atomic_fetch_or(&bb_match_missed, 1u << id, __ATOMIC_RELAXED) & (1u << id)))
          printf("COACHZ baseband: match requested %s rejected by %s (other channels may match)\n", wanted->getCStringNoCopy(), cbh_published[fChannel]);
      } else if (__atomic_fetch_add(&bb_match_other, 1u, __ATOMIC_RELAXED) < 8u) {
        printf("COACHZ baseband: match unknown protocol length %u rejected by %s\n", wanted->getLength(), cbh_published[fChannel]);
      }
    }
    return matches;
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override
  {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    __atomic_fetch_add(&bb_ch[fChannel].userclient_requests, 1u, __ATOMIC_RELAXED);
    const bool trace = bb_client_begin(cbh_published[fChannel], type);
    static uint32_t seen;
    if (!(__atomic_fetch_or(&seen, 1u << fChannel, __ATOMIC_RELAXED) & (1u << fChannel)))
      printf("COACHZ baseband: first user client on %s\n", cbh_published[fChannel]);
    AppleBasebandPCIUserClient *client = OSTypeAlloc(AppleBasebandPCIUserClient);
    if (!client) return bb_client_end(cbh_published[fChannel], type, trace, "alloc", kIOReturnNoMemory);
    client->setChannel(fChannel);
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
      client->release();
      return bb_client_end(cbh_published[fChannel], type, trace, "init/attach", kIOReturnError);
    }
    if (!client->start(this)) {
      client->detach(this);
      client->release();
      return bb_client_end(cbh_published[fChannel], type, trace, "start", kIOReturnError);
    }
    *out = client;
    return bb_client_end(cbh_published[fChannel], type, trace, "ready", kIOReturnSuccess);
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override
  {
    return newUserClient(task, security, type, nullptr, out);
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService)

// ------------------------------------------------------------------ AppleBasebandPCIControl
class AppleBasebandPCIControlUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient)
  OSAsyncReference64 fLogs;
  bool fLogsPending;
public:
  void endLogs()
  {
    if (!fLogsPending) return;
    fLogsPending = false;
    io_user_reference_t none[1] = { 0 };
    CoachzBasebandAsync::send(fLogs, kIOReturnAborted, none, 1);
  }
  IOReturn clientClose() override
  {
    endLogs();
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    if (selector < 32 && !(__atomic_fetch_or(&bb_pci_control_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ baseband: PCIControl selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu async %u\n",
             selector, args->scalarInputCount, args->scalarOutputCount,
             static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
             static_cast<unsigned>(bb_async(args)));
    switch (selector) {
    case 0:   // open
    case 3:   // logger tune
      return kIOReturnSuccess;
    case 1:   // close
      endLogs();
      return kIOReturnSuccess;
    case 2:   // read logs: there are none; the request waits until close
      if (!bb_async(args) || fLogsPending) return kIOReturnBadArgument;
      memset(fLogs, 0, sizeof fLogs);
      memcpy(fLogs, args->asyncReference, sizeof(io_user_reference_t) *
             (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
      fLogsPending = true;
      return kIOReturnSuccess;
    default:
      return kIOReturnUnsupported;
    }
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient)

template <class Client>
static IOReturn bb_open(IOService *service, task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  if (!out) return kIOReturnBadArgument;
  *out = nullptr;
  const char *name = service->getMetaClass()->getClassName();
  const bool trace = bb_client_begin(name, type);
  Client *client = OSTypeAlloc(Client);
  if (!client) return bb_client_end(name, type, trace, "alloc", kIOReturnNoMemory);
  if (!client->initWithTask(task, security, type, properties) || !client->attach(service)) {
    client->release();
    return bb_client_end(name, type, trace, "init/attach", kIOReturnError);
  }
  if (!client->start(service)) {
    client->detach(service);
    client->release();
    return bb_client_end(name, type, trace, "start", kIOReturnError);
  }
  *out = client;
  return bb_client_end(name, type, trace, "ready", kIOReturnSuccess);
}

class AppleBasebandPCIControl : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIControl)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    static uint32_t seen;
    if (!__atomic_exchange_n(&seen, 1, __ATOMIC_RELAXED)) printf("COACHZ baseband: first user client on AppleBasebandPCIControl\n");
    return bb_open<AppleBasebandPCIControlUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService)

// ------------------------------------------------------------------ AppleBaseband
class AppleBasebandUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    uint64_t out[4] = { 0 };
    uint32_t nout = args->scalarOutputCount < 4 ? args->scalarOutputCount : 4;
    const uint32_t room = args->scalarOutputCount;
    bb_read ended[CBQ_CHANNELS * BB_READS];
    uint32_t nended = 0;
    IOLockLock(bb_lock);
    const bool was_powered = bb_control.powered != 0;
    const int result = cbc_call(&bb_control, selector, args->scalarInput, args->scalarInputCount, out, &nout);
    bb_board_last_selector = selector;
    if (result == CBC_BAD_ARGUMENT) bb_board_badargs++;
    const uint32_t call = bb_control.calls;
    const uint64_t manager = bb_control.manager_state, baseband = bb_control.baseband_state;
    const uint32_t powered = bb_control.powered, resets = bb_control.resets;
    // Only these inputs are boolean pins or ABM state enums, not property payloads or identities.
    const bool state_input = selector == CBC_RESET_MODEM || selector == CBC_POWER || selector == CBC_MUX ||
                             selector == CBC_VBUS || selector == CBC_SET_MANAGER_STATE || selector == CBC_SET_BASEBAND_STATE;
    const uint64_t value = state_input && args->scalarInputCount ? args->scalarInput[0] : 0;
    // A reset or power-on goes back to before SendImage: nothing greets until the next one.
    if (!result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE || (selector == CBC_POWER && args->scalarInputCount && args->scalarInput[0]))) {
      bb_boot_image_sent = false;
      bb_flush(CBH_SAHARA);
    }
    // A repeated POWER(1) is not a new session. A rejected request is
    // not a reset. Do not touch the physical modem or synthesize replies.
    if (!result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE ||
                    (selector == CBC_POWER && !powered))) {
      bb_retire_qmux_locked(CBH_QMUX1);
      bb_retire_qmux_locked(CBH_QMUX2);
      nended = bb_detach_reads_locked(CBH_QMUX1, nullptr, ended);
      nended += bb_detach_reads_locked(CBH_QMUX2, nullptr, ended + nended);
    }
    IOLockUnlock(bb_lock);
    for (uint32_t i = 0; i < nended; ++i) bb_finish_read(&ended[i], kIOReturnAborted, nullptr, 0);
    // libBasebandManagerICE ResetDetect (24A446, handler 0x20ee06634) learns the reset-detect line only from these
    // kIOGeneralInterest messages on AppleBaseband (TelephonyBasebandRegisterForReset forwards them unchanged):
    // 0xe3ff8000 = reset asserted, 0xe3ff8001 = released. Without them the detection ABM arms after each bootup never
    // completes; the next bootup re-arms the same key, cancels the old one (0xe020e003) and ABM reports
    // "** baseband crash detected" and hard-resets, forever (plj110-20261215-225140 / -231034).
    const bool reset_pulse = !result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE);
    const bool power_off = !result && selector == CBC_POWER && was_powered && !powered;
    const bool power_on = !result && selector == CBC_POWER && !was_powered && powered;
    if (reset_pulse || power_off || power_on) {
      IOService *board = getProvider();
      if (board) {
        if (reset_pulse || power_off) board->messageClients(0xe3ff8000u);
        if (reset_pulse || power_on) board->messageClients(0xe3ff8001u);
      }
      static unsigned reset_line_traced;
      if (reset_line_traced < 32u) {
        reset_line_traced++;
        printf("COACHZ baseband: reset line %s via selector %u (board %s)\n",
               reset_pulse ? "pulse 0xe3ff8000+0xe3ff8001" : power_off ? "asserted 0xe3ff8000" : "released 0xe3ff8001",
               selector, board ? "messaged" : "missing");
      }
    }
    if (call <= 64u)
      printf("COACHZ baseband: board #%u selector %u scalar-in %u scalar-out %u/%u struct-in %llu struct-out %llu -> 0x%x state-input %u value %llu manager %llu baseband %llu power %u resets %u\n",
             call, selector, args->scalarInputCount, nout, room,
             static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
             result, static_cast<unsigned>(state_input), static_cast<unsigned long long>(value),
             static_cast<unsigned long long>(manager), static_cast<unsigned long long>(baseband), powered, resets);
    if (result == CBC_UNSUPPORTED) printf("COACHZ baseband: AppleBaseband selector %u unsupported\n", selector);
    for (uint32_t i = 0; i < nout; i++) args->scalarOutput[i] = out[i];
    args->scalarOutputCount = nout;
    return result;
  }
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

class AppleBaseband : public IOService {
  OSDeclareDefaultStructors(AppleBaseband)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleBasebandUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService)

#include "coachz_bb_pdp.cpp"

// ------------------------------------------------------------------ the data plane's kernel services
// ABM's data::TransportService calls ApplePDPHelperInterface::getInstance()->enableMetadataTrailer() without a null check, and getInstance
// is null without an AppleIPAppender service to open. ApplePDPHelper picks its variant by which PDP manager is registered; this is the Mav
// one. Nothing is behind them until pdp_ip exists: every AppleIPAppender method (0 addFlow ... 20 registerFilterRuleCallBack, libApplePDPHelper)
// succeeds with zeroed outputs, and the first use of each selector is logged.
class AppleIPAppenderUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleIPAppenderUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    // Capture the first call shape for each helper operation, including the traffic gate.
    // Payloads can contain network identities. Record only sizes and counts.
    static uint32_t shapes_seen;
    if (selector < 32 && !(__atomic_fetch_or(&shapes_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ pdp: appender selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu descriptor-in %llu descriptor-out %llu\n",
        selector, args->scalarInputCount, args->scalarOutputCount,
        static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
        static_cast<unsigned long long>(args->structureInputDescriptor ? args->structureInputDescriptor->getLength() : 0),
        static_cast<unsigned long long>(args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : 0));
    if (selector == 16) {
      if (args->scalarInputCount != 2) return kIOReturnBadArgument;
      return bb_pdp_block(static_cast<uint32_t>(args->scalarInput[0]), static_cast<uint32_t>(args->scalarInput[1]));
    }
    static uint32_t seen;
    if (selector < 32 && !(__atomic_fetch_or(&seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ baseband: AppleIPAppender selector %u answered with zeros\n", selector);
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) args->scalarOutput[i] = 0;
    if (args->structureOutput && args->structureOutputSize) bzero(args->structureOutput, args->structureOutputSize);
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)

class AppleIPAppender : public IOService {
  OSDeclareDefaultStructors(AppleIPAppender)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleIPAppenderUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)

// libPCITransport's pci::event::PDPListener matches the base class, ApplePDPHelper the leaf and AppleBasebandPCIPDPManager.
class AppleBasebandPCIPDPManagerBase : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManagerBase)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManagerBase, IOService)

class AppleBasebandPCIPDPManager : public AppleBasebandPCIPDPManagerBase {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManager, AppleBasebandPCIPDPManagerBase)

class AppleBasebandPCIMAVPDPManager : public AppleBasebandPCIPDPManager {
  OSDeclareDefaultStructors(AppleBasebandPCIMAVPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIMAVPDPManager, AppleBasebandPCIPDPManager)

// ------------------------------------------------------------------ publication and the Wi-Fi thread's entry points
template <class Service>
static Service *bb_publish(IOService *provider, uint32_t channel = ~0u, IOOptionBits options = 0)
{
  Service *service = OSTypeAlloc(Service);
  bool ok = service && service->init();
  if (ok && channel != ~0u) {
    AppleBasebandPCIInterface *interface = OSDynamicCast(AppleBasebandPCIInterface, service);
    ok = interface && interface->setup(channel);
  }
  ok = ok && service->attach(provider);
  if (ok && !service->start(provider)) {
    service->detach(provider);
    ok = false;
  }
  if (!ok) {
    OSSafeReleaseNULL(service);
    return nullptr;
  }
  service->registerService(options);
  return service;
}

// PLJ110 local extension: ApplePDPHelper caches a failed first lookup as nullptr
// (20H392 getInstance/init), and its callers then lock a null this pointer.
// Publish the two helper services synchronously before launchd, independently
// of slow physical MD boot. This is not modem READY and announces no QMI server.
// Called by the board before its MD worker; configure is the serialized fallback.
extern "C" int coachz_baseband_prepare_helpers(void)
{
  if (!coachz_baseband_enabled()) return 0;
  IOService *provider = IOService::getResourceService();
  if (!provider || !bb_pdp_prepare_helper()) return -1;
  if (!bb_helper_manager)
    bb_helper_manager = bb_publish<AppleBasebandPCIMAVPDPManager>(provider, ~0u, kIOServiceSynchronous);
  if (!bb_helper_appender)
    bb_helper_appender = bb_publish<AppleIPAppender>(provider, ~0u, kIOServiceSynchronous);
  const unsigned made = (bb_helper_manager != nullptr) + (bb_helper_appender != nullptr);
  printf("COACHZ baseband: PDP helpers prepared %u/2 (no transport readiness implied)\n", made);
  return made == 2 ? 0 : -1;
}

// The modem's QRTR is up (GLINK started): publish the services ABM looks for. `send` and `del_client` run on the Wi-Fi thread only.
extern "C" void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t))
{
  if (!coachz_baseband_enabled() || bb_published) return;
  bb_init();
  bb_pdp_init();
  bb_send = send;
  bb_del_client = del_client;
  IOService *provider = IOService::getResourceService();
  int made = 0;
  made += provider && bb_publish<AppleBaseband>(provider);
  made += provider && bb_publish<AppleBasebandPCIControl>(provider);
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) made += provider && bb_publish<AppleBasebandPCIInterface>(provider, c);
  coachz_baseband_prepare_helpers();
  made += bb_helper_manager != nullptr;
  made += bb_helper_appender != nullptr;
  bb_published = 1;
  printf("COACHZ baseband: %d of %u services published (AppleBaseband, AppleBasebandPCIControl, %u channels, the PDP manager, AppleIPAppender)\n", made, 4u + CBH_PUBLISHED, CBH_PUBLISHED);
}

extern "C" void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port)
{
  if (!coachz_baseband_enabled()) return;
  bb_init();
  IOLockLock(bb_lock);
  cbq_server_new(&bb_qmux, service, version_instance, node, port);
  IOLockUnlock(bb_lock);
}

extern "C" void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port)
{
  if (!bb_lock) return;
  IOLockLock(bb_lock);
  cbq_server_del(&bb_qmux, service, node, port);
  if (service == CBD_SVC_WDS) bzero(bb_pdp_clients, sizeof bb_pdp_clients);
  IOLockUnlock(bb_lock);
}

// QRTR data for one of the bridge's client ports: 1 when the port is the bridge's.
extern "C" int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t, const void *body, uint32_t size)
{
  if (dst_port < CBQ_PORT_BASE || dst_port >= CBQ_PORT_BASE + CBQ_MAX_CLIENTS) return 0;
  if (!bb_lock) return 1;
  IOLockLock(bb_lock);
  const struct cbq_result r = cbq_from_modem(&bb_qmux, dst_port, src_node, static_cast<const uint8_t *>(body), size, bb_out, sizeof bb_out);
  if (r.kind == CBQ_TO_HOST && r.channel == CBQ_INTERNAL) {
    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
    if (bb_esim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_esim_slot) {
      cbe_answer(&bb_esim, static_cast<const uint8_t *>(body), size, bb_now_ms());
    } else if (cbd_answer(&bb_data, r.service, static_cast<const uint8_t *>(body), size)) bb_data_step();
  } else if (r.kind == CBQ_TO_HOST) {
    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);
    // A temporary eUICC card-status indication is not the restored logical SIM.
    const uint8_t *sdu = static_cast<const uint8_t *>(body);
    if (bb_esim.freeze && r.service == CBE_SVC_UIM && size >= 7 &&
        sdu[0] == CBQ_QMI_INDICATION && cbd_rd16(sdu + 3) == 0x32u) {
      IOLockUnlock(bb_lock);
      return 1;
    }
    const uint32_t fixed = cbe_card_status_fix(&bb_esim, r.service,
      static_cast<const uint8_t *>(body), size, bb_fix, sizeof bb_fix);
    if (fixed) {
      cbq_frame_header(bb_out, fixed, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_fix, fixed);
      bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + fixed);
    } else bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, r.len);
    bb_sim_answer(r, sdu, size);   // after the answer itself: bb_activation_indicate reuses bb_out
  }
  IOLockUnlock(bb_lock);
  return 1;
}

#ifdef COACHZ_NATIVE_DPMAIF
// A DDS query is a host read, not a modem mutation. A QRTR port match
// is not a queue receipt. Pin both the original allocation and QMUX session.
struct bb_dds_owner { uint64_t generation,session; uint8_t channel,cid; };
enum bb_dds_receipt { BB_DDS_STALE, BB_DDS_RETRY, BB_DDS_QUEUED };
static bool bb_dds_target_locked(unsigned slot,uint32_t node,uint32_t port,bb_dds_owner &out)
{
  if (slot>=CBQ_MAX_CLIENTS) return false;
  const cbq_client &c=bb_qmux.client[slot];
  const cbq_server *srv=cbq_server_find(&bb_qmux,0x2a);
  if (!c.used || c.release_pending || c.private_service || c.service!=0x2a ||
      c.channel>=CBQ_CHANNELS || !c.generation || !srv || srv->node!=node || srv->port!=port) return false;
  const bb_channel &ch=bb_ch[c.channel==0 ? CBH_QMUX1 : CBH_QMUX2];
  out={c.generation,ch.session,c.channel,c.cid};
  return true;
}
static bool bb_dds_capture(unsigned slot,uint32_t node,uint32_t port,bb_dds_owner &out)
{
  if (!bb_lock) return false;
  IOLockLock(bb_lock);
  const bool live=bb_dds_target_locked(slot,node,port,out);
  IOLockUnlock(bb_lock);
  return live;
}
// The response buffer is allocated outside bb_lock. Transfer ownership
// exactly once, at enqueue; wakeup is not a second commit point.
static bb_dds_receipt bb_dds_enqueue(unsigned slot,uint32_t node,uint32_t port,const bb_dds_owner &original,
                                     const uint8_t *sdu,unsigned size,uint64_t deadline)
{
  if (!bb_lock || !sdu || (size!=14 && size!=21) || sdu[0]!=CBQ_QMI_RESPONSE ||
      cbq_rd16(sdu+3)!=0x4f || cbq_rd16(sdu+5)!=size-7 ||
      sdu[7]!=2 || cbq_rd16(sdu+8)!=4) return BB_DDS_STALE;
  const unsigned room=CBQ_HDR+size;
  uint8_t *owned=static_cast<uint8_t *>(IOMallocData(room));
  bb_dds_receipt status=BB_DDS_STALE;
  IOLockLock(bb_lock);
  bb_dds_owner current={};
  if (bb_dds_target_locked(slot,node,port,current) && current.generation==original.generation &&
      current.session==original.session && current.channel==original.channel && current.cid==original.cid) {
    bb_channel &ch=bb_ch[current.channel==0 ? CBH_QMUX1 : CBH_QMUX2];
    uint64_t ticks,ns; clock_get_uptime(&ticks); absolutetime_to_nanoseconds(ticks,&ns);
    if (!owned || ch.count>=BB_QUEUE || (!cbq_rd16(sdu+10) && ns/1000000>=deadline)) {
      status=BB_DDS_RETRY;
    } else {
      const cbq_result r=cbq_from_modem(&bb_qmux,CBQ_PORT_BASE+slot,node,sdu,size,owned,room);
      if (r.kind==CBQ_TO_HOST && r.service==0x2a && r.channel==current.channel && r.len==room) {
        ch.frames[(ch.head+ch.count++)%BB_QUEUE]={room,owned};
        ch.frames_out++; ch.bytes_out+=room;
        status=BB_DDS_QUEUED;
        bb_trace_frame("to-host",current.channel+1,owned,room);
        IOLockWakeup(bb_lock,&ch,false);
        if (ch.reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
      }
    }
  }
  IOLockUnlock(bb_lock);
  if (owned && status!=BB_DDS_QUEUED) IOFreeData(owned,room);
  return status;
}
// NAS03/45's original actual QMUX allocation, not plj110q's differently based epoch.
static uint64_t bb_plj110_nas_registration_identity(uint32_t dst_port,uint32_t src_node)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return 0;
  uint64_t generation=0;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];const cbq_server *srv=cbq_server_find(&bb_qmux,3);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==3&&c.channel<2&&srv&&srv->node==src_node)
    generation=c.generation;
  IOLockUnlock(bb_lock);return generation;
}
// Only retained terminal NAS03/45 replies. Allocate outside this mutex;
// success transfers owned and is a queue receipt, NOT network registration.
static bool bb_plj110_nas_registration_result(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                                         const uint8_t *sdu,uint32_t size,uint8_t *owned,uint32_t room,
                                         uint64_t deadline_ms=0)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||!generation||!sdu||!owned||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
     size!=14||room!=CBQ_HDR+size||sdu[0]!=CBQ_QMI_RESPONSE||
     (cbq_rd16(sdu+3)!=3&&cbq_rd16(sdu+3)!=0x45)||
     cbq_rd16(sdu+5)!=7||sdu[7]!=2||cbq_rd16(sdu+8)!=4||cbq_rd16(sdu+10)>1||
     (!!cbq_rd16(sdu+10))!=(!!cbq_rd16(sdu+12)))return false;
  bool admitted=false;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==3&&c.channel<2&&c.generation==generation){
    const cbq_result r=cbq_from_modem(&bb_qmux,dst_port,src_node,sdu,size,owned,room);
    if(r.kind==CBQ_TO_HOST&&r.service==3&&r.len==room){
      bb_channel *ch=&bb_ch[r.channel==0?CBH_QMUX1:CBH_QMUX2];
      if(ch->count<BB_QUEUE){
        // A pre-lock clock check cannot authorize a late Bind45 success.
        // Check at transfer, under this mutex. Terminal errors/replays have
        // no new guard and retain their first result until actual receipt.
        if(deadline_ms){
          uint64_t ticks,ns;clock_get_uptime(&ticks);absolutetime_to_nanoseconds(ticks,&ns);
          if(cbq_rd16(sdu+3)!=0x45||cbq_rd16(sdu+12)||ns/1000000>=deadline_ms){IOLockUnlock(bb_lock);return false;}
        }
        ch->frames[(ch->head+ch->count++)%BB_QUEUE]={r.len,owned};ch->frames_out++;ch->bytes_out+=r.len;
        IOLockWakeup(bb_lock,ch,false);
        if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
        admitted=true;
      }else ch->frames_dropped++;
    }
  }
  IOLockUnlock(bb_lock);return admitted;
}
// WMS34 / IMSA20 are snapshot queries. Bind their terminal response to
// the original public QMUX allocation, not just a reusable QRTR port.
static uint64_t bb_plj110_read_identity(uint32_t dst_port,uint32_t src_node,unsigned service)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||(service!=5&&service!=0x21)||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return 0;
  uint64_t generation=0;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];const cbq_server *srv=cbq_server_find(&bb_qmux,service);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==service&&c.channel<2&&srv&&srv->node==src_node)
    generation=c.generation;
  IOLockUnlock(bb_lock);return generation;
}
// Only a successful queue transfer consumes owned. Reject a success that
// expired while allocating or waiting for bb_lock; errors can drain later.
static bool bb_plj110_read_result(uint32_t dst_port,uint32_t src_node,unsigned service,uint64_t generation,
                              const uint8_t *sdu,uint32_t size,uint8_t *owned,uint32_t room,uint64_t deadline_ms)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||!generation||!owned||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
     room!=CBQ_HDR+size||room>BB_FRAME_MAX||!plj110sr_read_response(service,sdu,size))return false;
  bool admitted=false;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];const cbq_server *srv=cbq_server_find(&bb_qmux,service);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==service&&c.channel<2&&
     c.generation==generation&&srv&&srv->node==src_node){
    const cbq_result r=cbq_from_modem(&bb_qmux,dst_port,src_node,sdu,size,owned,room);
    if(r.kind==CBQ_TO_HOST&&r.service==service&&r.channel==c.channel&&r.len==room){
      bb_channel *ch=&bb_ch[r.channel==0?CBH_QMUX1:CBH_QMUX2];
      if(ch->count<BB_QUEUE){
        if(!plj110sr_u16(sdu+10)){
          uint64_t ticks,ns;clock_get_uptime(&ticks);absolutetime_to_nanoseconds(ticks,&ns);
          if(!deadline_ms||ns/1000000>=deadline_ms){IOLockUnlock(bb_lock);return false;}
        }
        ch->frames[(ch->head+ch->count++)%BB_QUEUE]={r.len,owned};ch->frames_out++;ch->bytes_out+=r.len;
        IOLockWakeup(bb_lock,ch,false);
        if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
        admitted=true;
      }else ch->frames_dropped++;
    }
  }
  IOLockUnlock(bb_lock);return admitted;
}
// Capture the actual QMUX allocation separately from the QMI owner's local
// generation (the two counters do not have the same origin). A WMS37 result
// may outlive its physical ACK token, but never its original client.
static uint64_t bb_plj110_sms_ack_identity(uint32_t dst_port,uint32_t src_node)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return 0;
  uint64_t generation=0;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];
  const cbq_server *srv=cbq_server_find(&bb_qmux,5);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==5&&c.channel<2&&srv&&srv->node==src_node)
    generation=c.generation;
  IOLockUnlock(bb_lock);return generation;
}
// Only the terminal WMS37 response: caller preallocates outside the bridge
// lock; successful admission transfers owned. Queue/OOM loss must retain the
// original transaction/result, not resend the already committed MD ACK.
static bool bb_plj110_sms_ack_result(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                                const uint8_t *sdu,uint32_t size,uint8_t *owned,uint32_t room)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||!generation||!sdu||!owned||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
     size!=14||room!=CBQ_HDR+size||sdu[0]!=CBQ_QMI_RESPONSE||cbq_rd16(sdu+3)!=0x37||
     cbq_rd16(sdu+5)!=7||sdu[7]!=2||cbq_rd16(sdu+8)!=4||cbq_rd16(sdu+10)>1||
     (!!cbq_rd16(sdu+10))!=(!!cbq_rd16(sdu+12)))return false;
  bool admitted=false;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==5&&c.channel<2&&c.generation==generation){
    const cbq_result r=cbq_from_modem(&bb_qmux,dst_port,src_node,sdu,size,owned,room);
    if(r.kind==CBQ_TO_HOST&&r.service==5&&r.len==room){
      bb_channel *ch=&bb_ch[r.channel==0?CBH_QMUX1:CBH_QMUX2];
      if(ch->count<BB_QUEUE){
        ch->frames[(ch->head+ch->count++)%BB_QUEUE]={r.len,owned};ch->frames_out++;ch->bytes_out+=r.len;
        IOLockWakeup(bb_lock,ch,false);
        if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
        admitted=true;
      }else ch->frames_dropped++;
    }
  }
  IOLockUnlock(bb_lock);return admitted;
}
// For RawSend20 and WMS storage, retain the terminal response and identity
// until queue admission. No MD replay, delivery, or persistence implication.
static __attribute__((unused)) bool bb_plj110_sms_terminal_result(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                                const uint8_t *sdu,uint32_t size,uint8_t *owned,uint32_t room)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||!generation||!owned||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
     room!=CBQ_HDR+size||room>BB_FRAME_MAX||
     !(plj110sr_storage_response(sdu,size)||plj110sr_send_response(sdu,size)))return false;
  bool admitted=false;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];
  const cbq_server *srv=cbq_server_find(&bb_qmux,5);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==5&&c.channel<2&&
     c.generation==generation&&srv&&srv->node==src_node){
    const cbq_result r=cbq_from_modem(&bb_qmux,dst_port,src_node,sdu,size,owned,room);
    if(r.kind==CBQ_TO_HOST&&r.service==5&&r.len==room){
      bb_channel *ch=&bb_ch[r.channel==0?CBH_QMUX1:CBH_QMUX2];
      if(ch->count<BB_QUEUE){
        ch->frames[(ch->head+ch->count++)%BB_QUEUE]={r.len,owned};ch->frames_out++;ch->bytes_out+=r.len;
        IOLockWakeup(bb_lock,ch,false);
        if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
        admitted=true;
      }else ch->frames_dropped++;
    }
  }
  IOLockUnlock(bb_lock);return admitted;
}
// CALL replies/events use the actual QMUX allocation, not the separately
// based QMI-owner generation. Check it again under bb_lock at transfer.
static uint64_t bb_plj110_call_identity(uint32_t dst_port,uint32_t src_node)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return 0;
  uint64_t generation=0;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];const cbq_server *srv=cbq_server_find(&bb_qmux,9);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==9&&c.channel<2&&srv&&srv->node==src_node)
    generation=c.generation;
  IOLockUnlock(bb_lock);return generation;
}
#ifdef COACHZ_NATIVE_DPMAIF
// Called only by the MD allocator/writer with plj110_mi_lock already held.
// Keep the actual allocation check AND commit under this lock so a user
// QMUX release cannot slip between a getter and local END selection.
extern "C" int coachz_baseband_call_guard(const struct plj110_mipc_call_owner *owner,
                                         plj110_mipc_call_owner_cb callback,void *context)
{
  if(!owner||!callback||!bb_lock||!owner->generation||!owner->deadline_ms||
     owner->local_port<CBQ_PORT_BASE||owner->local_port-CBQ_PORT_BASE>=CBQ_MAX_CLIENTS)return 0;
  int committed=0;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[owner->local_port-CBQ_PORT_BASE];
  const cbq_server *srv=cbq_server_find(&bb_qmux,9);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==9&&c.channel<2&&
     c.generation==owner->generation&&srv&&srv->node==owner->node){
    uint64_t ticks,ns;clock_get_uptime(&ticks);absolutetime_to_nanoseconds(ticks,&ns);
    if(ns/1000000<owner->deadline_ms)committed=callback(context);
  }
  IOLockUnlock(bb_lock);return committed;
}
#endif
// Only retained terminal03/20/21/22 and exact14B Bind44 replies. No MD callback or allocation
// under this mutex; admission transfers owned, failure transfers nothing.
static bool bb_plj110_call_result(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                             const uint8_t *sdu,uint32_t size,uint8_t *owned,uint32_t room,
                             uint64_t deadline_ms)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  if(!bb_lock||!generation||!sdu||!owned||dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
     (size!=14&&size!=18)||room!=CBQ_HDR+size||sdu[0]!=CBQ_QMI_RESPONSE||
     cbq_rd16(sdu+5)!=size-7||sdu[7]!=2||cbq_rd16(sdu+8)!=4||cbq_rd16(sdu+10)>1||
     (!!cbq_rd16(sdu+10))!=(!!cbq_rd16(sdu+12)))return false;
  const unsigned id=cbq_rd16(sdu+3);
  if(id!=3&&id!=0x20&&id!=0x21&&id!=0x22&&id!=0x31&&id!=0x44)return false;
  if(size==18&&(id!=0x20||cbq_rd16(sdu+10)||sdu[14]!=0x10||cbq_rd16(sdu+15)!=1||!sdu[17]))return false;
  if(size==14&&id==0x20&&!cbq_rd16(sdu+10))return false; // success requires the real call ID
  bool admitted=false;IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];const cbq_server *srv=cbq_server_find(&bb_qmux,9);
  if(c.used&&!c.release_pending&&!c.private_service&&c.service==9&&c.channel<2&&
     c.generation==generation&&srv&&srv->node==src_node){
    bb_channel *ch=&bb_ch[c.channel==0?CBH_QMUX1:CBH_QMUX2];
    if(ch->count<BB_QUEUE){
      uint64_t ticks,ns;clock_get_uptime(&ticks);absolutetime_to_nanoseconds(ticks,&ns);
      // A success must not cross its owned host admission guard while
      // sleeping on bb_lock. Terminal errors retain their first result.
      if(!cbq_rd16(sdu+10)&&(!deadline_ms||ns/1000000>=deadline_ms)){
        IOLockUnlock(bb_lock);return false;
      }
      cbq_frame_header(owned,size,c.service,c.cid);memcpy(owned+CBQ_HDR,sdu,size);
      ch->frames[(ch->head+ch->count++)%BB_QUEUE]={room,owned};ch->frames_out++;ch->bytes_out+=room;
      IOLockWakeup(bb_lock,ch,false);
      if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
      admitted=true;
    }else ch->frames_dropped++;
  }
  IOLockUnlock(bb_lock);return admitted;
}
// CALL bootstrap publishes Result03 followed by up to eight retained54;
// a live subscription publishes up to eight ordered54. Both are one batch.
// Port recognition is NOT a queue receipt. Buffers are
// allocated by the single QMI owner before acquiring MD->bb mutexes; failure
// transfers none of them and cannot grant a subscription or emit half a batch.
struct bb_plj110_call_frame { const uint8_t *sdu; uint32_t size; uint8_t *owned; };
// kind: 0 handover54 batch, 1 registration Result03+54 batch, 2 CallList46.
static bool bb_plj110_call_publication(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                                   bb_plj110_call_frame *frames,uint32_t count,unsigned kind,uint64_t deadline_ms)
{
  const uint32_t slot=dst_port-CBQ_PORT_BASE;
  const uint32_t limit=kind==1?9u:kind==2?1u:8u;
  if(!bb_lock||!generation||!frames||!count||count>limit||(kind==1&&!deadline_ms)||
     dst_port<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return false;
  for(uint32_t i=0;i<count;i++){
    const bb_plj110_call_frame &f=frames[i];
    if(!f.sdu||!f.owned||cbq_rd16(f.sdu+5)!=f.size-7)return false;
    if(kind==2){
      // CallList46 indication: one 7-byte ordinary-voice item, optional END
      // reason tag14. Shape mirrors plj110cw_calllist; the host owner supplies a
      // proven technology and fences subscription/readiness before this batch.
      if(f.size!=18&&f.size!=25)return false;
      if(f.sdu[0]!=CBQ_QMI_INDICATION||cbq_rd16(f.sdu+1)||cbq_rd16(f.sdu+3)!=0x2e||
         f.sdu[7]!=1||cbq_rd16(f.sdu+8)!=8||f.sdu[10]!=1)return false;
      if(!f.sdu[11]||f.sdu[13]||f.sdu[16]||f.sdu[17]||f.sdu[15]>7)return false;
      const unsigned st=f.sdu[12];
      if(st!=1&&st!=2&&st!=3&&st!=5&&st!=9)return false;
      if(f.sdu[14]!=1&&f.sdu[14]!=2)return false;
      if(f.size==25&&(st!=9||f.sdu[18]!=0x14||cbq_rd16(f.sdu+19)!=4||f.sdu[21]!=1||
         f.sdu[22]!=f.sdu[11]||!cbq_rd16(f.sdu+23)))return false;
    }else{
      const bool result=kind==1&&!i;
      if(f.size!=(result?14u:11u))return false;
      if(result){
        if(f.size!=14||f.sdu[0]!=CBQ_QMI_RESPONSE||cbq_rd16(f.sdu+3)!=3||
           f.sdu[7]!=2||cbq_rd16(f.sdu+8)!=4||cbd_rd32(f.sdu+10))return false;
      }else if(f.size!=11||f.sdu[0]!=CBQ_QMI_INDICATION||cbq_rd16(f.sdu+1)||
                cbq_rd16(f.sdu+3)!=0x54||f.sdu[7]!=1||cbq_rd16(f.sdu+8)!=1||
                f.sdu[10]<1||f.sdu[10]>4)return false;
    }
  }
  IOLockLock(bb_lock);
  // The sleepable bridge lock itself can cross the host deadline. Compare
  // the full 64-bit monotonic clock at the actual queue mutation boundary,
  // not bb_now_ms's diagnostic 32-bit clock or an earlier getter.
  uint64_t ticks,ns;clock_get_uptime(&ticks);absolutetime_to_nanoseconds(ticks,&ns);
  const cbq_client &c=bb_qmux.client[slot];bool admitted=false;
  if((kind!=1||ns/1000000<deadline_ms)&&c.used&&!c.release_pending&&!c.private_service&&
     c.service==9&&c.channel<2&&c.generation==generation){
    bb_channel *ch=&bb_ch[c.channel==0?CBH_QMUX1:CBH_QMUX2];
    if(count<=BB_QUEUE-ch->count){
      const cbq_server *srv=cbq_server_find(&bb_qmux,c.service);
      if(srv&&srv->node==src_node){
        // Header/copy only, no allocator or MD call inside this callback.
        for(uint32_t i=0;i<count;i++){
          bb_plj110_call_frame &f=frames[i];const uint32_t len=CBQ_HDR+f.size;
          cbq_frame_header(f.owned,f.size,c.service,c.cid);
          memcpy(f.owned+CBQ_HDR,f.sdu,f.size);
          ch->frames[(ch->head+ch->count++)%BB_QUEUE]={len,f.owned};
          ch->frames_out++;ch->bytes_out+=len;
        }
        IOLockWakeup(bb_lock,ch,false);
        if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
        admitted=true;
      }
    }
  }
  IOLockUnlock(bb_lock);return admitted;
}
static bool bb_plj110_call_registration(uint32_t dst_port,uint32_t src_node,uint64_t generation,
                                    bb_plj110_call_frame *frames,uint32_t count,uint64_t deadline_ms){
  return bb_plj110_call_publication(dst_port,src_node,generation,frames,count,1,deadline_ms);
}
static bool bb_plj110_call_handover(uint32_t dst_port,uint32_t src_node,uint64_t generation,bb_plj110_call_frame *frames,uint32_t count){
  // An event has no invented host request timeout. Readiness, generation,
  // subscription and native poison are fenced by the trusted MD callback.
  return bb_plj110_call_publication(dst_port,src_node,generation,frames,count,0,0);
}
static bool bb_plj110_call_calllist(uint32_t dst_port,uint32_t src_node,uint64_t generation,bb_plj110_call_frame *frames,uint32_t count){
  // CallList46 is an unsolicited indication with no host request timeout.
  // The trusted MD callback fences subscription, technology provenance and
  // the announcement boundary before this batch; this is queue admission only.
  return bb_plj110_call_publication(dst_port,src_node,generation,frames,count,2,0);
}
// Unlike coachz_baseband_qrtr's "port recognized" result, this is an actual
// host-queue admission receipt. An PLJ110 SMS must keep its PDU on queue/OOM loss;
// admission is still NOT the host's WMS ACK or durable Messages storage.
// The trusted SMS callback holds the MD mutex before this bridge mutex.
// Allocate owned outside both; success transfers it, failure keeps it with
// the caller. Unlike ordinary bb_push this path never allocates under MD.
static bool bb_plj110_sms_event(uint32_t dst_port, uint32_t src_node, const uint8_t *sdu, uint32_t size,
                           uint8_t *owned, uint32_t room)
{
  const uint32_t slot = dst_port - CBQ_PORT_BASE;
  if (!bb_lock || !owned || room != CBQ_HDR + size || room > BB_FRAME_MAX ||
      dst_port < CBQ_PORT_BASE || slot >= CBQ_MAX_CLIENTS || size < 7 ||
      sdu[0] != CBQ_QMI_INDICATION || cbq_rd16(sdu + 3) != 1 || cbq_rd16(sdu + 5) != size - 7) return false;
  IOLockLock(bb_lock);
  const cbq_client &c = bb_qmux.client[slot];
  bool admitted = false;
  if (c.used && !c.release_pending && c.service == 5 && c.channel < 2) {
    const cbq_result r = cbq_from_modem(&bb_qmux, dst_port, src_node, sdu, size, owned, room);
    if (r.kind == CBQ_TO_HOST && r.service == 5 && r.len == room) {
      bb_channel *ch = &bb_ch[r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2];
      if (ch->count < BB_QUEUE) {
        ch->frames[(ch->head + ch->count++) % BB_QUEUE] = { r.len, owned };
        ch->frames_out++;
        ch->bytes_out += r.len;
        IOLockWakeup(bb_lock, ch, false);
        if (ch->reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
        admitted = true;
        // ACK-trace (bounded): the 2026-11-28 A round proved admission is
        // not consumption -- admitted MT indications drew no WMS37 and no
        // host reaction. Record the exact queue coordinates so the next
        // round can split "never read" from "read and dropped inside
        // CommCenter" (pairs with the bb_complete read trace and the 30 s
        // queue depth on the PLJ110Messages ACK-wait line). Header fields only;
        // the PDU is never logged.
        static unsigned sms_event_traced;
        if (sms_event_traced < 4) {
          sms_event_traced++;
          printf("PLJ110 SMS: MT indication queued slot %u cid %u channel %u depth %u reads-waiting %u len %u; admission only, not host consumption\n",
                 slot, r.cid, r.channel + 1, ch->count, ch->reads_waiting, size);
        }
      } else ch->frames_dropped++;
    }
  }
  IOLockUnlock(bb_lock);
  return admitted;
}
// Queue depth of the channel a WMS client's indications land on, for the
// ACK-wait timeout line: depth > 0 long after admission means the host
// never drained the frame; 0 means it was read and the loss is inside
// CommCenter. -1 when the port has no live WMS client.
static int bb_plj110_sms_event_depth(uint32_t dst_port)
{
  const uint32_t slot = dst_port - CBQ_PORT_BASE;
  if (!bb_lock || dst_port < CBQ_PORT_BASE || slot >= CBQ_MAX_CLIENTS) return -1;
  IOLockLock(bb_lock);
  const cbq_client &c = bb_qmux.client[slot];
  int depth = -1;
  if (c.used && !c.release_pending && c.service == 5 && c.channel < 2)
    depth = (int)bb_ch[c.channel == 0 ? CBH_QMUX1 : CBH_QMUX2].count;
  IOLockUnlock(bb_lock);
  return depth;
}
#endif

// On the Wi-Fi thread: QMI requests for the modem, then DEL_CLIENT for released clients.
extern "C" void coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return;
  bb_tx batch[16];
  uint32_t n = 0, released[16], r = 0, port;
  IOLockLock(bb_lock);
  bb_esim_step();
  while (bb_tx_count && n < 16) {
    bb_tx &queued = bb_txq[bb_tx_head];
    const uint32_t slot = queued.local_port - CBQ_PORT_BASE;
    if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used &&
        bb_qmux.client[slot].generation == queued.generation) batch[n++] = queued;
    else IOFreeData(queued.data, queued.len);
    bb_tx_head = (bb_tx_head + 1) % BB_TX;
    bb_tx_count--;
  }
  while (r < 16 && (port = cbq_next_release(&bb_qmux))) released[r++] = port;
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) {
    bb_send(batch[i].local_port, batch[i].node, batch[i].port, batch[i].data, batch[i].len);
    IOFreeData(batch[i].data, batch[i].len);
  }
  for (uint32_t i = 0; i < r; i++)
    if (bb_del_client) bb_del_client(released[i]);
  IOLockLock(bb_lock);
  for (uint32_t i = 0; i < r; i++) {
    const uint32_t slot = released[i] - CBQ_PORT_BASE;
    if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].release_pending == 2)
      bb_qmux.client[slot].release_pending = 0;
  }
  IOLockUnlock(bb_lock);
  bb_pdp_poll();
}

extern "C" void coachz_baseband_report(unsigned second)
{
  if (!bb_lock || !bb_published) return;
  bb_pdp_report(second);
  IOLockLock(bb_lock);
  uint32_t clients = 0, servers = 0;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) clients += bb_qmux.client[i].used;
  for (uint32_t i = 0; i < CBQ_MAX_SERVERS; i++) servers += bb_qmux.server[i].present;
  printf("COACHZ baseband: %u s: %u QMI services, %u clients, dropped %u/%u; sahara state %u, %u executes, %u requests; board calls %u (%u unsupported); data port step %u, %u endpoints named, %u activations\n",
         second, servers, clients, bb_qmux.dropped, bb_tx_dropped, bb_sahara.state, bb_sahara.executes, bb_sahara.requests, bb_control.calls, bb_control.unsupported,
         bb_data.step, bb_endpoint_fixes, bb_activations);
  printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget\n", second, bb_trace_lines, bb_trace_held);
  printf("COACHZ baseband: handshake %u s: protocol queries %u accepted %u; user clients %u failed %u; board last %u badargs %u manager %llu baseband %llu power %u resets %u; PCIControl methods 0x%x\n",
         second, __atomic_load_n(&bb_match_queries, __ATOMIC_RELAXED), __atomic_load_n(&bb_match_accepted, __ATOMIC_RELAXED),
         __atomic_load_n(&bb_userclient_requests, __ATOMIC_RELAXED), __atomic_load_n(&bb_userclient_failures, __ATOMIC_RELAXED),
         bb_board_last_selector, bb_board_badargs, static_cast<unsigned long long>(bb_control.manager_state),
         static_cast<unsigned long long>(bb_control.baseband_state), bb_control.powered, bb_control.resets,
         __atomic_load_n(&bb_pci_control_seen, __ATOMIC_RELAXED));
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
    const bb_channel *ch = &bb_ch[c];
    const uint32_t requested = __atomic_load_n(&ch->userclient_requests, __ATOMIC_RELAXED);
    if (ch->opens || requested)
      printf("COACHZ baseband: %s: user clients %u methods 0x%x opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\n",
             cbh_published[c], requested, __atomic_load_n(&ch->method_seen, __ATOMIC_RELAXED), ch->opens,
             ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
             ch->reads_waiting);
  }
  IOLockUnlock(bb_lock);
}
