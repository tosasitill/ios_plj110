// PLJ110 baseband board adapter for the QcomBaseband iOS-side bridge (plj110/baseband/qcom, BSD-2, HoshinoYumeka / chiba233).
//
// The bridge expects a Qualcomm modem behind QRTR. Ours is a MediaTek MD that speaks AT over CCCI (plj110_modem*.inc), so this file is
// the "QRTR node" the bridge talks to: it announces QMI services, receives the QMI requests CommCenter/ABM make and answers them.
// Control plane: bounded asynchronous QMI -> real serial AT. Experimental
// DPMAIF is separate from IPA; WDS activation remains gated on proven routing.
//
// One kernel thread owns configure/poll/QRTR delivery, as the bridge requires.
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "../../../bsd/dev/plj110_modem_bridge.h"
#include "../../../bsd/dev/plj110_call_state.h" // C ABI state must live outside the owner namespace
#include <kern/sched_prim.h>
#include <mach/mach_types.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#define COACHZ_NATIVE_DPMAIF 1
// 24A446 boots the D93AP Mav24 (EUR20) flow: answer the chip id of Mav24-3.02.02 Info.plist there
// (BHI register 3, SAHARA execute 2, BSP chip info); the iOS 16 D22 path keeps the Mav17 value.
static uint32_t plj110bb_chip_id(void)
{
  static int cached = -1;
  if (cached < 0) {
    char rd[16] = {0}; int d93 = 1;
    PE_parse_boot_argn("plj110_bb_d93", &d93, sizeof d93);
    cached = PE_parse_boot_argn("rd", rd, sizeof rd) && !strcmp(rd, "plj110apfs") && d93 == 1;
  }
  return cached ? 0x002af0e1u : 0x009540e1u;
}
#define CBS_CHIP_ID plj110bb_chip_id()
#include "../../../../../baseband/qcom/baseband/coachz_baseband.cpp"
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
#include "PLJ110DPMAIF.inc"

extern "C" void delay_for_interval(uint32_t interval, uint32_t scale_factor);

namespace {
const uint32_t PLJ110BB_NODE = 1;
const uint32_t PLJ110BB_PORT_BASE = 0x2000;
struct plj110bb_service { uint32_t id; const char *name; };
const plj110bb_service plj110bb_services[] = {
  { 0x01, "WDS" }, { 0x02, "DMS" }, { 0x03, "NAS" }, { 0x0b, "UIM" }, { 0x1a, "WDA" }, { 0x2f, "DPM" },
  { 0x05, "WMS" }, { 0x09, "VOICE" }, { 0x0c, "PBM" }, { 0x21, "IMSA" },
  { 0x2a, "DSD" },
};
uint32_t plj110bb_logged;

const char *plj110bb_name(uint32_t port)
{
  for (const plj110bb_service &s : plj110bb_services)
    if (PLJ110BB_PORT_BASE + s.id == port) return s.name;
  if (port == PLJ110BB_PORT_BASE+6) return "PDS";
  return "?";
}

// QMI SDU on QRTR: flags, txn (2), message id (2), TLV length (2), TLVs. Answer: flags 2, same txn/id, result TLV.
void plj110bb_reply_error(uint32_t local_port, uint32_t port, const uint8_t *req, uint32_t len, uint16_t qmi_error)
{
  if (len < 7) return;
  uint8_t r[7 + 7];
  r[0] = 0x02;                    // response
  r[1] = req[1]; r[2] = req[2];   // transaction
  r[3] = req[3]; r[4] = req[4];   // message id
  r[5] = 7; r[6] = 0;             // TLV length
  r[7] = 0x02; r[8] = 4; r[9] = 0;                 // result TLV
  r[10] = 1; r[11] = 0;                            // QMI_RESULT_FAILURE
  r[12] = (uint8_t)qmi_error; r[13] = (uint8_t)(qmi_error >> 8);
  coachz_baseband_qrtr(local_port, PLJ110BB_NODE, port, r, sizeof r);
}

#include "PLJ110QMIAT.inc"

// Runs on the bridge thread (called from coachz_baseband_poll with the bridge lock released).
void plj110bb_modem_send(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length)
{
  const uint8_t *m = static_cast<const uint8_t *>(message);
  if (plj110bb_logged < 400) {
    plj110bb_logged++;
    if (length >= 7)
      printf("PLJ110 BB: QMI request to %s(0x%x) from port 0x%x: flags %u txn %u msg 0x%04x len %u tlvlen %u\n",
             plj110bb_name(port), port - PLJ110BB_PORT_BASE, local_port, m[0], m[1] | m[2] << 8, m[3] | m[4] << 8, length, m[5] | m[6] << 8);
    else
      printf("PLJ110 BB: short QMI message to node %u port 0x%x (%u bytes)\n", node, port, length);
  }
  plj110q_send(local_port, node, port, m, length);
}

// Single bridge owner. Never sample teardown itself: r94 generated 8,272
// releases in one short capture, burying the first fault in the USB log.
static uint64_t plj110bb_release_count;
void plj110bb_del_client(uint32_t local_port)
{
  plj110q_del(local_port);
  const uint64_t count = ++plj110bb_release_count;
  if (count <= 8 || !(count & (count - 1)))
    printf("PLJ110 BB: DEL_CLIENT port 0x%x total %llu\n", local_port, static_cast<unsigned long long>(count));
}

void plj110bb_thread(void *, wait_result_t)
{
  // Wait for IOKit's resource service (the bridge publishes under it).
  for (unsigned i = 0; i < 600 && !IOService::getResourceService(); i++) delay_for_interval(100, 1000 * NSEC_PER_USEC);
  coachz_baseband_configure(plj110bb_modem_send, plj110bb_del_client);
  plj110d_prepare();
  int gb = 0; PE_parse_boot_argn("plj110s", &gb, sizeof(gb));
  int gps = 1; /* default on, plj110_gps=0 opts out */ PE_parse_boot_argn("plj110_gps", &gps, sizeof(gps));
  plj110g_enabled = gps == 1; plj110_gps_init();
  if (plj110g_enabled) coachz_baseband_new_server(6, 1, PLJ110BB_NODE, PLJ110BB_PORT_BASE+6);
  for (const plj110bb_service &s : plj110bb_services)
    coachz_baseband_new_server(s.id, 1, PLJ110BB_NODE, PLJ110BB_PORT_BASE + s.id);
  printf("PLJ110 BB: bridge configured, %u QMI services announced on node %u\n", (unsigned)(sizeof plj110bb_services / sizeof plj110bb_services[0]), PLJ110BB_NODE);
  for (unsigned second = 0;; ) {
    for (unsigned i = 0; i < 1000; i++) {
      coachz_baseband_poll();
      plj110d_poll();
      plj110q_poll();
      plj110q_subscriptions();
      delay_for_interval(1, 1000 * NSEC_PER_USEC);
    }
    second++;
    if (second % 10 == 0) {
      coachz_baseband_report(second);
      plj110d_report(second);
      printf("PLJ110 BB: %u s: client releases %llu\n", second, static_cast<unsigned long long>(plj110bb_release_count));
    }
  }
}
}

// Called from the MD worker between let-MD-go and HS1, before the bridge
// thread exists (single owner): vendor ccci_hif_state_notification starts
// DPMAIF at BOOT_WAITING_FOR_HS1. The bridge poll then finds it ready.
extern "C" void plj110_dpmaif_boot_start(void)
{
  if (!coachz_baseband_enabled()) return;
  plj110d_prepare();
  if (plj110d.mode == 2 && !plj110d.hw_attempted && !plj110d.failed) {
    plj110d.hw_attempted = true;
    printf("PLJ110 DPMAIF: starting at BOOT_WAITING_FOR_HS1 (vendor order)\n");
    (void)plj110d_hw_init();
  }
}

extern "C" void plj110_baseband_start(void)
{
  static int started;
  if (started || !coachz_baseband_enabled()) return;
  started = 1;
  thread_t t;
  if (kernel_thread_start(plj110bb_thread, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
}

// Native UFS root initialization calls this before launchd and before starting
// the slow MD worker. Only the PDP helper services/lock are prepared; the QMI
// transport, interfaces and polling thread still start after physical HS2.
extern "C" void plj110_baseband_prepare(void)
{
  if (!coachz_baseband_enabled()) return;
  // Public compatibility metadata only; never print modem identities or NV.
  OSData *class_data = bb_chosen("/baseband", "class");
  OSData *compatible = bb_chosen("/baseband", "compatible");
  OSData *chipset = bb_chosen("/product", "baseband-chipset");
  uint32_t bb_class = ~0u;
  if (class_data && class_data->getLength() == sizeof bb_class)
    memcpy(&bb_class, class_data->getBytesNoCopy(), sizeof bb_class);
  const bool n41 = compatible && compatible->getLength() == sizeof "baseband,n41" &&
                   !memcmp(compatible->getBytesNoCopy(), "baseband,n41", sizeof "baseband,n41");
  const bool mav17 = chipset && chipset->getLength() == sizeof "mav17" &&
                     !memcmp(chipset->getBytesNoCopy(), "mav17", sizeof "mav17");
  printf("PLJ110 BB: discovery metadata class %u compatible-n41 %u chipset-mav17 %u (no physical transport readiness implied)\n",
         bb_class, static_cast<unsigned>(n41), static_cast<unsigned>(mav17));
  OSSafeReleaseNULL(class_data);
  OSSafeReleaseNULL(compatible);
  OSSafeReleaseNULL(chipset);
  const int result = coachz_baseband_prepare_helpers();
  printf("PLJ110 BB: pre-launchd PDP helper preparation result %d; transport waits for MD HS2\n", result);
}
