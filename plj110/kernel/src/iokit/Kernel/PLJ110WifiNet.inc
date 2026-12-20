/*
 * PLJ110 Wi-Fi, iOS side (track A of docs/network/wifi-plan.md), included by
 * PLJ110NetworkStack.cpp.
 *
 * The network half is ported from UniXNU-sheng package/WifiNet.cpp
 * (https://github.com/UniXNU/UniXNU-sheng, 516a780473a2ac59c8b438e132bb60204dda9e22,
 * SPDX-License-Identifier: BSD-2-Clause-Patent): the Ethernet interface en0 the
 * system routes through, the registry entries by which wifid and configd find a
 * wireless interface, and the Apple80211 requests (SIOCGA80211/SIOCSA80211 on
 * en0) wifid uses to scan, join and read state. Request numbers and layouts are
 * theirs; on iOS 16.7.16 every request is logged ("PLJ110 WIFI REQ") so differences
 * show in the first run.
 *
 * Below it sits a station interface shaped like Ath12kWifi include/nw_abi.h
 * (same repository family, same licence). Until the MT6653 radio exists
 * (track B) the only backend is a FAKE radio: two synthetic networks, a join
 * that succeeds without moving a frame. It is off unless plj110_wifi_fake=1.
 *
 * Nothing here touches a device register.
 */
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mbuf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_private.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <netinet/in.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include "../../bsd/dev/plj110_conn_power.h"
#include "plj110_awdl_data.h"

/* the header declares it without C linkage; the symbol is the C one */
extern "C" int plj110_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define PLJ110_SIOCSA80211 0x802869c8UL   /* _IOW('i', 200, struct apple80211req) */
#define PLJ110_SIOCGA80211 0xc02869c9UL   /* _IOWR('i', 201, struct apple80211req) */

/* rev252cm6 WPA2 stage 2 state (file scope: written by the join + kCipherKey, used by the radio thread's 4-way
 * handshake and the TXD builder). Armed by plj110_join_rsn (AKM suite) and kCipherKey (PSK PMK / the 1X PMK after
 * EAP success); plj110_radio_leave/plj110_radio_join clear it. */
static bool plj110_ptk_ready, plj110_gtk_ready, plj110_kck_ok, plj110_ext_ptk;
static uint8_t plj110_kck[16], plj110_kek[16], plj110_tk[16], plj110_gtk[32];
static unsigned plj110_gtk_len;
static uint8_t plj110_gtk_keyid, plj110_akm_suite;
static uint8_t plj110_anonce[32], plj110_snonce[32];
static uint8_t plj110_m1[1600];
static unsigned plj110_m1_len;

namespace plj110wifi { namespace {

void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log(const char *fmt, ...) {
  char line[200]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  IOLog("PLJ110 WIFI: %s\n", line);
}

/* ======================= station interface (nw_abi.h shape) ======================= */
struct bss_info {
  uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32];
  uint32_t freq_mhz; int8_t signal_dbm; uint16_t caps, beacon_int; uint32_t age_ms;
  uint16_t ie_len; uint8_t ie[384];
};
enum { STA_OFF, STA_IDLE, STA_SCANNING, STA_AUTH, STA_ASSOC, STA_KEYS, STA_UP };
enum { RES_OK = 0, RES_NOT_FOUND = 1, RES_TIMEOUT = 2, RES_REJECTED = 3, RES_BAD_KEY = 4, RES_UNSUPPORTED = 5, RES_FAILED = 6 };
struct sta_status { uint32_t state; int32_t result; uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; };
struct sta_events {
  void (*scan_done)(void);
  void (*connect_done)(int result);
  void (*link_lost)(int reason);
  void (*rx)(const uint8_t *eth, size_t len);
};
struct sta_stats { uint32_t stage, scans, joins, tx_frames, tx_bytes; int last_err; };

/* ---- fake radio: two synthetic networks, events from thread calls ---- */
namespace fake {
IOLock *lock;
const sta_events *events;
sta_status status;
sta_stats stats;
bss_info bss[2];
unsigned bss_count;
thread_call_t scanCall, joinCall;
int joinResult;
/* real MT6653 backend (plj110_wifi_real=1): the radio thread in stage 6 fills rbss and calls scan_done */
bool realWanted, realUp;
volatile bool scanReq;
volatile bool joinReq;
volatile bool leaveReq;
volatile bool whKick;   /* rev252cm6: kCipherKey set the PMK while an M1 was stored; radio thread starts the 4WH */
/* rev252cm2 WPA2 stage 1: RSN association + EAPOL passthrough. joinRsn = the RSN element iOS put in its associate
 * request (else built from the AP's), pmk = PSK PMK from the associate request or the 802.1X PMK eapolclient sets
 * through APPLE80211_IOC_CIPHER_KEY (cipher 6). Keys are not derived / installed yet (stage 2: 4-way handshake). */
uint8_t joinRsn[64];
uint8_t joinRsnLen;
bool joinSecure;
uint8_t pmk[32];
bool pmkSet;     /* rev252cm2: sta_disconnect while associated -> radio thread tears the link down */
bss_info joinTarget;
bss_info rbss[32];
unsigned rcount;
/* rev252cm data path: if_output -> sta_tx queues Ethernet frames here, the radio thread (sole owner of the WFDMA
 * rings) converts and sends them. One slot stays empty: head == tail means empty. */
enum : unsigned { TXQ_N = 64, TXQ_MAX = 1600 };
uint8_t txq[TXQ_N][TXQ_MAX];
uint16_t txq_len[TXQ_N];
unsigned txq_head, txq_tail;
uint32_t txq_drop;
/* AWDL data plane: awdl0 Ethernet/IPv6 frames queue here; the radio
 * thread drains them only inside an ROC window (or plj110_awdl_tx_now=1
 * probe), because sending on the station channel would be wrong air.
 * Frames older than 2 s at drain time expire instead of going out
 * stale (ND/mDNS retransmit above us). One slot stays empty. */
enum : unsigned { AWDL_TXQ_N = 32, AWDL_TXQ_MAX = 1498 };
uint8_t awdl_txq[AWDL_TXQ_N][AWDL_TXQ_MAX];
uint16_t awdl_txq_len[AWDL_TXQ_N];
uint64_t awdl_txq_at[AWDL_TXQ_N];
unsigned awdl_txq_head, awdl_txq_tail;
uint32_t awdl_txq_drop;

unsigned ie_put(uint8_t *p, unsigned at, uint8_t id, const uint8_t *v, uint8_t n) {
  p[at] = id; p[at + 1] = n; memcpy(p + at + 2, v, n); return at + 2u + n;
}
void make(bss_info &b, const char *ssid, uint8_t last, uint32_t mhz, int8_t dbm, bool rsn) {
  memset(&b, 0, sizeof b);
  static const uint8_t base[6] = { 0x02, 0x58, 0x39, 0xfa, 0x4e, 0x00 };
  memcpy(b.bssid, base, 6); b.bssid[5] = last;
  b.ssid_len = (uint8_t)strlen(ssid); memcpy(b.ssid, ssid, b.ssid_len);
  b.freq_mhz = mhz; b.signal_dbm = dbm; b.beacon_int = 100; b.age_ms = 0;
  b.caps = 0x0001 | 0x0400 | (rsn ? 0x0010 : 0);           /* ESS, short slot, privacy */
  static const uint8_t rates[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
  static const uint8_t country[6] = { 'C', 'N', ' ', 0x01, 0x0d, 0x14 };
  static const uint8_t rsnie[20] = { 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
                                     0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };   /* CCMP / CCMP / PSK */
  uint8_t ch = mhz >= 4900 ? (uint8_t)((mhz - 5000) / 5) : (uint8_t)((mhz - 2407) / 5);
  unsigned at = 0;
  at = ie_put(b.ie, at, 0, b.ssid, b.ssid_len);
  at = ie_put(b.ie, at, 1, rates, sizeof rates);
  at = ie_put(b.ie, at, 3, &ch, 1);
  at = ie_put(b.ie, at, 7, country, sizeof country);
  if (rsn) at = ie_put(b.ie, at, 48, rsnie, sizeof rsnie);
  b.ie_len = (uint16_t)at;
}
void after(thread_call_t call, unsigned ms);
unsigned scanWaitRounds;
void scan_fired(thread_call_param_t, thread_call_param_t) {
  if (realWanted && !realUp && scanWaitRounds < 30) {   /* radio still coming up (~23 s): keep the scan queued for it */
    scanWaitRounds++; after(scanCall, 2000); return; }
  if (realWanted && realUp) return;   /* the radio thread owns completion and posts scan_done itself */
  scanWaitRounds = 0;
  IOLockLock(lock);
  if (status.state == STA_SCANNING) status.state = STA_IDLE;
  bss_count = realWanted ? 0 : 2; stats.scans++;
  const sta_events *ev = events;
  IOLockUnlock(lock);
  log("fake radio: scan done, %u networks", realWanted ? 0u : 2u);
  if (ev && ev->scan_done) ev->scan_done();
}
void join_fired(thread_call_param_t, thread_call_param_t) {
  IOLockLock(lock);
  int r = joinResult;
  if (r == RES_OK) status.state = STA_UP; else status.state = STA_IDLE;
  status.result = r; stats.joins++;
  const sta_events *ev = events;
  IOLockUnlock(lock);
  log("fake radio: join finished %d", r);
  if (ev && ev->connect_done) ev->connect_done(r);
}
void after(thread_call_t call, unsigned ms) {
  uint64_t at; clock_interval_to_deadline(ms, kMillisecondScale, &at); thread_call_enter_delayed(call, at);
}
}  // namespace fake

int sta_start(const uint8_t mac[6]) {
  using namespace fake;
  lock = IOLockAlloc();
  scanCall = thread_call_allocate(scan_fired, nullptr);
  joinCall = thread_call_allocate(join_fired, nullptr);
  if (!lock || !scanCall || !joinCall) return -1;
  memset(&status, 0, sizeof status); memcpy(status.mac, mac, 6); status.state = STA_IDLE;
  realWanted = plj110_arg("plj110_wifi_real", 0) == 1;
  make(bss[0], "PLJ110-FAKE-OPEN", 1, 2437, -48, false);
  make(bss[1], "PLJ110-FAKE-WPA2", 2, 5180, -61, true);
  bss_count = 0; stats.stage = 1;
  return 0;
}
void sta_set_events(const sta_events *ev) { IOLockLock(fake::lock); fake::events = ev; IOLockUnlock(fake::lock); }
int sta_scan(const uint8_t *, size_t) {
  using namespace fake;
  IOLockLock(lock);
  if (status.state == STA_IDLE) status.state = STA_SCANNING;
  bool up = realUp;
  if (up || realWanted) { scanReq = true; scanWaitRounds = 0; IOLockWakeup(lock, (event_t)&scanReq, false); }
  IOLockUnlock(lock);
  if (!up) after(scanCall, 800);     /* fake radio completes here; the real one re-arms until it is up, then serves scanReq */
  return 0;
}
int sta_bss_count(void) {
  IOLockLock(fake::lock); int n = (int)(fake::realUp ? fake::rcount : fake::bss_count); IOLockUnlock(fake::lock); return n;
}
int sta_bss_get(int i, bss_info *out) {
  using namespace fake;
  int r = -1;
  IOLockLock(lock);
  if (realUp) { if (i >= 0 && (unsigned)i < rcount) { memcpy(out, &rbss[i], sizeof *out); r = 0; } }
  else if (i >= 0 && (unsigned)i < bss_count) { memcpy(out, &bss[i], sizeof *out); r = 0; }
  IOLockUnlock(lock);
  return r;
}
int sta_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen) {
  using namespace fake;
  int found = -1;
  IOLockLock(lock);
  if (realWanted) {
    int ti = -1;
    for (unsigned i = 0; i < rcount; i++)
      if ((bssid && !memcmp(bssid, rbss[i].bssid, 6)) ||
          (len && len == rbss[i].ssid_len && !memcmp(ssid, rbss[i].ssid, len))) { ti = (int)i; break; }
    if (ti < 0) {
      joinResult = RES_NOT_FOUND; status.state = STA_AUTH; IOLockUnlock(lock);
      log("real radio: join target not found");
      after(joinCall, 50);
      return 0;
    }
    joinSecure = false;
    if (rbss[ti].caps & 0x0010) {              /* Privacy bit: RSN (WPA2) only; WEP / WPA1 refused */
      bool apRsn = false;
      for (unsigned q = 0; q + 2 <= rbss[ti].ie_len; q += 2u + rbss[ti].ie[q + 1])
        if (rbss[ti].ie[q] == 48) { apRsn = true; break; }
      if (!apRsn) {
        joinResult = RES_UNSUPPORTED; status.state = STA_AUTH; IOLockUnlock(lock);
        log("real radio: '%.*s' is encrypted without RSN (WEP/WPA1); not supported",
            rbss[ti].ssid_len, (const char *)rbss[ti].ssid);
        after(joinCall, 50);
        return 0;
      }
      joinSecure = true;
    }
    memcpy(&joinTarget, &rbss[ti], sizeof joinTarget);
    memcpy(status.bssid, rbss[ti].bssid, 6); status.ssid_len = rbss[ti].ssid_len;
    memcpy(status.ssid, rbss[ti].ssid, 32); status.freq_mhz = rbss[ti].freq_mhz;
    status.signal_dbm = rbss[ti].signal_dbm; status.state = STA_AUTH;
    joinReq = true; IOLockWakeup(lock, (event_t)&scanReq, false);
    IOLockUnlock(lock);
    log("real radio: join '%.*s' requested (%s, iOS RSN element %u B, PMK %s)", rbss[ti].ssid_len,
        (const char *)rbss[ti].ssid, joinSecure ? "RSN" : "open", joinRsnLen, pmkSet ? "given" : "not yet");
    return 0;
  }
  for (unsigned i = 0; i < 2; i++)
    if ((bssid && !memcmp(bssid, bss[i].bssid, 6)) || (len == bss[i].ssid_len && !memcmp(ssid, bss[i].ssid, len))) { found = (int)i; break; }
  if (found < 0) joinResult = RES_NOT_FOUND;
  else if ((bss[found].caps & 0x0010) && (!pass || plen < 8)) joinResult = RES_BAD_KEY;
  else {
    joinResult = RES_OK;
    memcpy(status.bssid, bss[found].bssid, 6); status.ssid_len = bss[found].ssid_len; memcpy(status.ssid, bss[found].ssid, 32);
    status.freq_mhz = bss[found].freq_mhz; status.signal_dbm = bss[found].signal_dbm;
  }
  status.state = STA_AUTH;
  IOLockUnlock(lock);
  log("fake radio: join requested: network %d, key length %u", found, (unsigned)plen);
  after(joinCall, 300);
  return 0;
}
void sta_disconnect(void) {
  using namespace fake;
  IOLockLock(lock);
  if (realUp && status.state == STA_UP) { leaveReq = true; IOLockWakeup(lock, (event_t)&scanReq, false); }
  if (status.state > STA_IDLE) status.state = STA_IDLE;
  txq_head = txq_tail = 0;
  IOLockUnlock(lock);
}
int sta_tx(const uint8_t *frame, size_t len) {
  using namespace fake;
  int r = 0;
  IOLockLock(lock);
  if (realUp) {                 /* real radio: queue for the radio thread while associated, else drop */
    unsigned next = (txq_head + 1) % TXQ_N;
    if (status.state != STA_UP || len < 14 || len > TXQ_MAX || next == txq_tail) { txq_drop++; r = -1; }
    else {
      memcpy(txq[txq_head], frame, len); txq_len[txq_head] = (uint16_t)len; txq_head = next;
      IOLockWakeup(lock, (event_t)&scanReq, false);
    }
  }
  if (!r) { stats.tx_frames++; stats.tx_bytes += (uint32_t)len; }
  IOLockUnlock(lock);
  return r;     /* the fake radio swallows frames */
}
int awdl_tx(const uint8_t *frame, size_t len) {
  using namespace fake;
  int r = 0;
  IOLockLock(lock);
  unsigned next = (awdl_txq_head + 1) % AWDL_TXQ_N;
  if (!realUp || len < 54 || len > AWDL_TXQ_MAX || next == awdl_txq_tail) {
    awdl_txq_drop++; r = -1;
  } else {
    memcpy(awdl_txq[awdl_txq_head], frame, len);
    awdl_txq_len[awdl_txq_head] = (uint16_t)len;
    awdl_txq_at[awdl_txq_head] = mach_absolute_time();
    awdl_txq_head = next;
    IOLockWakeup(lock, (event_t)&scanReq, false);   /* radio thread re-checks the ROC gate */
  }
  IOLockUnlock(lock);
  return r;
}
void sta_status_get(sta_status *st) { IOLockLock(fake::lock); *st = fake::status; IOLockUnlock(fake::lock); }

/* ============================ network side (WifiNet.cpp) ============================ */
struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  user_addr_t req_data __attribute__((aligned(8)));
};
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kHostApMode = 25, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90, kVirtualIfCreate = 94, kVirtualIfDelete = 95,
  kVirtualIfRole = 96, kVirtualIfParent = 97,
  kCurrentNetwork = 103, kRssiBounds = 106, kPowerDebugInfo = 115, kChannelsInfo = 207, kHwSupportedChannels = 254,
  kBeaconCache = 390, kCountryBandSupport = 423, kMimoConfig = 473, kHeartbeat = 481, kExternalPowerState = 483,
  kAppState = 485, kTriggerDisconnect = 511, kInfraEnumerated = 512, kFilterMonitorEvents = 564,
  kAccessoryState = 572, kRealTime3PartyApp = 582,
};
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };
enum { kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

struct channel { uint32_t version, channel, flags; };
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };
struct channels_info {
  uint32_t version;
  uint8_t pad0[8];
  uint16_t count;
  uint8_t pad1[0x320];
  uint8_t ch_num[400];
  uint8_t indoor_restricted[400];
  uint8_t dfs[400];
  uint8_t passive[400];
  uint8_t is_40mhz[400];
  uint8_t is_80mhz[400];
  uint8_t pad2[0x642];
  uint32_t ch_bitmap[400];
  uint8_t pad3[0x190];
  uint8_t is_6g[400];
  uint8_t pad4[0xaf0];
};
struct scan_result {
  uint32_t version; channel ch; uint16_t noise_known; int16_t noise, snr, rssi; uint16_t beacon_interval, capability; uint8_t bssid[6];
  uint8_t rate_count, unused0; uint32_t rates[15]; uint8_t ssid_length, ssid[32], unused1[3]; uint32_t age_ms; uint8_t flags, unused2;
  uint16_t elements_length; uint8_t elements[2048]; uint8_t tail[92];
};
struct assoc_request {
  uint32_t version; uint16_t mode, auth_lower, auth_upper, unused0; uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused1[2];
  uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64]; uint8_t rest[0x250 - 0x88];
};
struct assoc_request_ios27 {
  uint32_t version;
  uint16_t mode, unused0;
  uint32_t auth_lower, auth_upper;
  uint32_t ssid_length;
  uint8_t ssid[32];
  uint8_t bssid[6], unused1[2];
  uint32_t key_version, key_length, key_cipher;
  uint16_t key_flags, key_index;
  uint8_t key[64];
  uint8_t key_tail[0xd0 - 0x8c];
  uint16_t rsn_ie_len;
  uint8_t rsn_ie[0x1d8 - 0xd2];
  uint32_t pmk_len;
  uint8_t pmk[32];
  uint8_t tail[0x290 - 0x1fc];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == 2280 && __builtin_offsetof(scan_result, ssid_length) == 0x60 && __builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements) == 0x8c, "scan result layout");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, key) == 0x48, "association layout");
static_assert(sizeof(assoc_request_ios27) == 656 &&
              __builtin_offsetof(assoc_request_ios27, auth_lower) == 0x08 &&
              __builtin_offsetof(assoc_request_ios27, auth_upper) == 0x0c &&
              __builtin_offsetof(assoc_request_ios27, ssid_length) == 0x10 &&
              __builtin_offsetof(assoc_request_ios27, ssid) == 0x14 &&
              __builtin_offsetof(assoc_request_ios27, bssid) == 0x34 &&
              __builtin_offsetof(assoc_request_ios27, key_version) == 0x3c &&
              __builtin_offsetof(assoc_request_ios27, key_length) == 0x40 &&
              __builtin_offsetof(assoc_request_ios27, key_cipher) == 0x44 &&
              __builtin_offsetof(assoc_request_ios27, key) == 0x4c &&
              __builtin_offsetof(assoc_request_ios27, rsn_ie_len) == 0xd0 &&
              __builtin_offsetof(assoc_request_ios27, rsn_ie) == 0xd2 &&
              __builtin_offsetof(assoc_request_ios27, pmk_len) == 0x1d8 &&
              __builtin_offsetof(assoc_request_ios27, pmk) == 0x1dc,
              "ios27 association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(channels_info) == 10016 &&
              __builtin_offsetof(channels_info, count) == 0x000c &&
              __builtin_offsetof(channels_info, ch_num) == 0x032e &&
              __builtin_offsetof(channels_info, indoor_restricted) == 0x04be &&
              __builtin_offsetof(channels_info, dfs) == 0x064e &&
              __builtin_offsetof(channels_info, passive) == 0x07de &&
              __builtin_offsetof(channels_info, is_40mhz) == 0x096e &&
              __builtin_offsetof(channels_info, is_80mhz) == 0x0afe &&
              __builtin_offsetof(channels_info, ch_bitmap) == 0x12d0 &&
              __builtin_offsetof(channels_info, is_6g) == 0x1aa0, "channels info layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
uint8_t gMac[6];
/* AWDL (AirDrop) second interface. The MT6653 firmware has no native AWDL;
 * this is the BSD/Apple80211 surface sharingd/wifip2pd drive (awdl0 +
 * VIRTUAL_IF_CREATE role 6 + the AWDL setter range). The data plane
 * (plj110_awdl_data.h) queues validated IPv6 frames for the radio thread,
 * which sends them as QoS-data MPDUs inside ROC windows only; RX peer
 * frames are decapsulated back into awdl0. No window yet = queued,
 * then expired, never sent on the wrong channel.
 * Default on; plj110_awdl=0 removes the capability bit and the interface. */
ifnet_t gAwdlIf;
uint8_t gAwdlMac[6];
bool gAwdlUp;
uint32_t gAwdlTxDrop, gAwdlTxFrames, gAwdlRxFrames;
struct awdl_cfg { int32_t type; int32_t val; uint32_t len; uint8_t data[512]; };
awdl_cfg gAwdlCfg[64];   /* apple80211 types 108..171, last payload per type */
static const uint8_t kAwdlBssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
bool awdl_enabled() { return plj110_arg("plj110_awdl", 1) == 1; }
int awdl_create_if(const uint8_t mac[6]);
void awdl_set_up(bool up);
bool gPower = true;
bool gKeyed;
uint32_t gRxFrames, gRxErrors; int gRxLastError;
int gAssocResult = kAssocOk;
// Copyout can sleep across a cache reset. Keep an epoch above the index so
// even a reset from index 0 to index 0 invalidates the outstanding read.
struct scan_cursor {
  uint64_t state;
  uint64_t snapshot() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }
  static uint64_t next_epoch(uint64_t old) { return ((old >> 32) + 1) << 32; }
  bool advance(uint64_t old, uint64_t next) {
    return __atomic_compare_exchange_n(&state, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
  void reset() {
    uint64_t old;
    do { old = snapshot(); } while (!advance(old, next_epoch(old)));
  }
};
scan_cursor gScanCursor, gBeaconCursor;
unsigned gScanning, gResultsShown;
void reset_scan_cursors() { gScanCursor.reset(); gBeaconCursor.reset(); }
uint32_t gLogged[640 / 32];
uint32_t gRequests, gRefused;
thread_call_t gCachedScan;

void post_event_if(const char *ifname, uint32_t code, const void *payload, size_t length) {
  uint8_t data[128]; if (length > sizeof data - 16) length = sizeof data - 16;
  memset(data, 0, 16); snprintf(reinterpret_cast<char *>(data), 16, "%s", ifname); if (length) memcpy(data + 16, payload, length);
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = 6; msg.kev_subclass = 1; msg.event_code = code;
  msg.dv[0].data_length = static_cast<uint32_t>(16 + length); msg.dv[0].data_ptr = data;
  plj110_kev_post(&msg);
}
void post_event(uint32_t code, const void *payload, size_t length) { post_event_if("en0", code, payload, length); }
void post_link(bool up) {
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  plj110_kev_post(&msg);
}

void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); reset_scan_cursors(); post_event(kEvScanDone, nullptr, 0); }
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
void on_connect_done(int result) {
  gAssocResult = result == RES_OK ? kAssocOk : result == RES_BAD_KEY ? kAssocBadKey : result == RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  log("join finished: station result %d", result);
  if (result == RES_OK) post_link(true);
  post_event(kEvAssocDone, nullptr, 0);
  if (result == RES_OK) {
    post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
    sta_status st; sta_status_get(&st);
    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = static_cast<uint16_t>(st.signal_dbm + 95);
    post_event(kEvLinkChanged, &ev, sizeof ev);
  }
}
void on_link_lost(int reason) {
  log("link lost: reason %d", reason);
  post_link(false);
  link_event ev; memset(&ev, 0, sizeof ev); ev.down = 1; ev.involuntary = 1; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
}
void on_rx_if(ifnet_t ifp, const uint8_t *eth, size_t length) {
  if (!ifp || length < 14) return;
  enum : size_t { Align = 2 };
  mbuf_t m = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length + Align, nullptr, &m) || !m) { gRxErrors++; return; }
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    memcpy(mbuf_data(n), eth + done, take); mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { gRxErrors++; mbuf_freem(m); return; }
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, ifp);
  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);
  struct ifnet_stat_increment_param inc; memset(&inc, 0, sizeof inc); inc.packets_in = 1; inc.bytes_in = static_cast<uint32_t>(length);
  const errno_t e = ifnet_input(ifp, m, &inc);
  if (e) { gRxErrors++; gRxLastError = e; } else if (ifp == gAwdlIf) gAwdlRxFrames++; else gRxFrames++;
}
void on_rx(const uint8_t *eth, size_t length) { on_rx_if(gIf, eth, length); }
/* Backend hook: deliver a decapsulated Ethernet frame (IPv6 peer traffic)
 * received over AWDL into awdl0. No caller until the radio backend lands. */
void awdl_rx_inject(const uint8_t *eth, size_t length) { on_rx_if(gAwdlIf, eth, length); }
const sta_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx };

errno_t if_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  if (length >= 14 && length <= 2000) {
    uint8_t *frame = static_cast<uint8_t *>(IOMalloc(length));
    if (frame) {
      mbuf_copydata(m, 0, length, frame);
      if (!sta_tx(frame, length)) ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0);
      IOFree(frame, length);
    }
  }
  mbuf_freem(m);
  return 0;
}
errno_t awdl_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  static unsigned said;
  if (!gAwdlUp || length < 54 || length > PLJ110_AWDLD_ETH_MAX) {
    gAwdlTxDrop++;
    if (said++ < 8) log("awdl0 tx dropped (%zu B): %s", length, gAwdlUp ? "bad length" : "interface down");
    mbuf_freem(m);
    return 0;
  }
  uint8_t *frame = static_cast<uint8_t *>(IOMalloc(length));
  if (frame) {
    mbuf_copydata(m, 0, length, frame);
    enum plj110_awdld_bad bad = plj110_awdld_check_eth(frame, (unsigned)length);
    if (bad != PLJ110_AWDLD_OK) {
      gAwdlTxDrop++;
      if (said++ < 8) log("awdl0 tx dropped (%zu B): not AWDL IPv6 (reason %d, type %02x%02x)",
                          length, (int)bad, frame[12], frame[13]);
    } else if (!awdl_tx(frame, length)) {
      ifnet_stat_increment_out(gAwdlIf, 1, static_cast<uint32_t>(length), 0);
    } else {
      gAwdlTxDrop++;
      if (said++ < 8) log("awdl0 tx dropped (%zu B): queue full or radio down", length);
    }
    IOFree(frame, length);
  }
  mbuf_freem(m);
  return 0;
}
void if_event_stub(ifnet_t, const struct kev_msg *) {}

void fill_channel(channel &c, uint32_t mhz) {
  c.version = 1;
  if (mhz == 0) { c.channel = 0; c.flags = 0; return; }
  if (mhz >= 4900) { c.channel = (mhz - 5000) / 5; c.flags = 0x2 | 0x10; } else { c.channel = mhz == 2484 ? 14 : (mhz - 2407) / 5; c.flags = 0x2 | 0x8; }
}
void fill_result(scan_result &r, const bss_info &b) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  r.age_ms = b.age_ms; r.elements_length = b.ie_len > sizeof r.elements ? sizeof r.elements : b.ie_len; memcpy(r.elements, b.ie, r.elements_length);
}
int copy_out(const apple80211req &rq, const void *src, size_t size) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  return copyout(src, rq.req_data, rq.req_len < size ? rq.req_len : size);
}
int answer_value(apple80211req &rq, uint32_t value) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value }; return copyout(w, rq.req_data, rq.req_len < sizeof w ? rq.req_len : sizeof w);
}
int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size; return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  return copyin(rq.req_data, dst, rq.req_len < size ? rq.req_len : size);
}

void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; bss_info b;
  for (int i = 0, n = sta_bss_count(); i < n; ++i) {
    if (sta_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case STA_SCANNING: return 1; case STA_AUTH: return 2; case STA_ASSOC: case STA_KEYS: return 3; case STA_UP: return 4; default: return 0; } }

union Out { uint8_t raw[10016]; channels_list chans; channels_info chinfo; scan_result res; };

int apple80211(bool set, apple80211req &rq, bool isAwdl = false) {
  sta_status st; sta_status_get(&st);
  const int type = rq.req_type;
  Out *outp = static_cast<Out *>(IOMalloc(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFree(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; gPower = in[2] != 0; log("power set %u", in[2]); if (!gPower) sta_disconnect(); post_event(kEvPowerChanged, nullptr, 0); return 0; }
    case kScanReq: case kScanReqMultiple: {
      uint8_t buf[0x80]; if (copy_in(rq, buf, sizeof buf)) return EFAULT;
      uint32_t ssidLength; memcpy(&ssidLength, buf + 16, 4); const uint8_t *ssid = buf + 20;
      if (st.state >= STA_AUTH && sta_bss_count() > 0) {   /* joined: answer from the cache */
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); reset_scan_cursors(); __atomic_store_n(&gResultsShown, 24u, __ATOMIC_RELAXED); uint64_t at; clock_interval_to_deadline(2000, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }
      __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); reset_scan_cursors(); __atomic_store_n(&gResultsShown, 0u, __ATOMIC_RELAXED); sta_scan(ssidLength && ssidLength <= 32 ? ssid : nullptr, ssidLength <= 32 ? ssidLength : 0); return 0; }
    case kAssociate: {
      const bool ios27Layout = rq.req_len >= sizeof(assoc_request_ios27);
      union {
        assoc_request legacy;
        assoc_request_ios27 ios27;
      } assocBuf = {};
      const uint8_t *rawReq = nullptr;
      size_t rawSize = 0;
      uint32_t mode = 0, authLower = 0, authUpper = 0, ssidLength = 0;
      uint32_t keyLength = 0, keyCipher = 0, pmkLength = 0;
      const uint8_t *ssidPtr = nullptr, *bssidPtr = nullptr, *keyPtr = nullptr, *pmkPtr = nullptr;
      const uint8_t *rsnPtr = nullptr;
      size_t rsnSearchStart = 0;
      uint16_t rsnIeLen = 0;
      if (ios27Layout) {
        if (copy_in(rq, &assocBuf.ios27, sizeof assocBuf.ios27)) return EFAULT;
        rawReq = reinterpret_cast<const uint8_t *>(&assocBuf.ios27);
        rawSize = sizeof assocBuf.ios27;
        mode = assocBuf.ios27.mode;
        authLower = assocBuf.ios27.auth_lower;
        authUpper = assocBuf.ios27.auth_upper;
        ssidLength = assocBuf.ios27.ssid_length;
        ssidPtr = assocBuf.ios27.ssid;
        bssidPtr = assocBuf.ios27.bssid;
        keyLength = assocBuf.ios27.key_length;
        keyCipher = assocBuf.ios27.key_cipher;
        keyPtr = assocBuf.ios27.key;
        rsnIeLen = assocBuf.ios27.rsn_ie_len;
        rsnPtr = assocBuf.ios27.rsn_ie;
        rsnSearchStart = 0x8c;
        pmkLength = assocBuf.ios27.pmk_len;
        pmkPtr = assocBuf.ios27.pmk;
      } else {
        if (copy_in(rq, &assocBuf.legacy, sizeof assocBuf.legacy)) return EFAULT;
        rawReq = reinterpret_cast<const uint8_t *>(&assocBuf.legacy);
        rawSize = sizeof assocBuf.legacy;
        mode = assocBuf.legacy.mode;
        authLower = assocBuf.legacy.auth_lower;
        authUpper = assocBuf.legacy.auth_upper;
        ssidLength = assocBuf.legacy.ssid_length;
        ssidPtr = assocBuf.legacy.ssid;
        bssidPtr = assocBuf.legacy.bssid;
        keyLength = assocBuf.legacy.key_length;
        keyCipher = assocBuf.legacy.key_cipher;
        keyPtr = assocBuf.legacy.key;
        rsnSearchStart = 0x88;
      }
      if (ssidLength > 32) { memset(&assocBuf, 0, sizeof assocBuf); return EINVAL; }
      const bool hasBssid = (bssidPtr[0] | bssidPtr[1] | bssidPtr[2] | bssidPtr[3] | bssidPtr[4] | bssidPtr[5]) != 0;
      const bool hasKey = keyLength != 0 && keyLength <= 64;
      char pass[65]; memset(pass, 0, sizeof pass);
      if (hasKey) memcpy(pass, keyPtr, keyLength);
      unsigned passLength = keyLength;
      if (hasKey && keyCipher == 6 && keyLength == 32) {
        static const char hex[] = "0123456789abcdef";
        for (int idx = 0; idx < 32; idx++) { pass[2 * idx] = hex[keyPtr[idx] >> 4]; pass[2 * idx + 1] = hex[keyPtr[idx] & 15]; }
        passLength = 64;
      }
      gAssocResult = kAssocFailed;
      log("join: req len %u (%s), ssid length %u, bssid given %d, key length %u cipher %u pmk length %u",
          rq.req_len, ios27Layout ? "ios27" : "legacy", ssidLength, hasBssid, keyLength, keyCipher, pmkLength);
      {   /* rev252cm2: RSN element and PMK for WPA2 (layout of the rest learned from the log) */
        using namespace fake;
        joinRsnLen = 0; pmkSet = false;
        if (ios27Layout && rsnIeLen >= 20 && rsnIeLen <= sizeof(assocBuf.ios27.rsn_ie)) {
          for (unsigned off = 0; off + 7 <= rsnIeLen; off++) {
            if (rsnPtr[off] == 48 && rsnPtr[off + 1] >= 18 && rsnPtr[off + 1] <= sizeof joinRsn - 2 &&
                off + 2u + rsnPtr[off + 1] <= rsnIeLen &&
                rsnPtr[off + 2] == 1 && rsnPtr[off + 3] == 0 &&
                rsnPtr[off + 4] == 0x00 && rsnPtr[off + 5] == 0x0f && rsnPtr[off + 6] == 0xac) {
              joinRsnLen = (uint8_t)(2 + rsnPtr[off + 1]);
              memcpy(joinRsn, rsnPtr + off, joinRsnLen);
              log("join: RSN element in rsn_ie+0x%x, %u B, auth lower %u upper 0x%x mode %u",
                  off, joinRsnLen, authLower, authUpper, mode);
              break;
            }
          }
        }
        if (!joinRsnLen) {
          for (unsigned off = rsnSearchStart; off + 7 <= rawSize; off++) {
            if (rawReq[off] == 48 && rawReq[off + 1] >= 18 && rawReq[off + 1] <= sizeof joinRsn - 2 &&
                off + 2u + rawReq[off + 1] <= rawSize &&
                rawReq[off + 2] == 1 && rawReq[off + 3] == 0 &&
                rawReq[off + 4] == 0x00 && rawReq[off + 5] == 0x0f && rawReq[off + 6] == 0xac) {
              joinRsnLen = (uint8_t)(2 + rawReq[off + 1]);
              memcpy(joinRsn, rawReq + off, joinRsnLen);
              log("join: RSN element at +0x%x, %u B, auth lower %u upper 0x%x mode %u",
                  off, joinRsnLen, authLower, authUpper, mode);
              break;
            }
          }
        }
        if (!joinRsnLen) log("join: no RSN element in the request; auth lower %u upper 0x%x mode %u", authLower, authUpper, mode);
        if (hasKey && keyCipher == 6 && keyLength == 32) {
          memcpy(pmk, keyPtr, 32); pmkSet = true; log("join: PSK PMK given in key (32 B)");
        } else if (ios27Layout && pmkLength == 32) {
          uint8_t pmkOr = 0;
          for (int idx = 0; idx < 32; idx++) pmkOr |= pmkPtr[idx];
          if (pmkOr != 0) {
            memcpy(pmk, pmkPtr, 32); pmkSet = true; log("join: PSK PMK given in ios27 pmk field (32 B)");
          }
        }
      }
      gKeyed = hasKey || fake::pmkSet;
      int connRes = sta_connect(ssidPtr, ssidLength, hasBssid ? bssidPtr : nullptr,
                                hasKey ? pass : nullptr, hasKey ? passLength : 0);
      memset(pass, 0, sizeof pass); memset(&assocBuf, 0, sizeof assocBuf);
      return connRes ? EINVAL : 0; }
    case kDisassociate: case kDeauth: log("leave"); sta_disconnect(); post_link(false); return 0;
    case kCipherKey: {   /* rev252cm2: apple80211_key {version, key_len, cipher, u16 flags, u16 index, key[64], ...} */
      uint8_t kb[0x60]; if (copy_in(rq, kb, sizeof kb)) return EFAULT;
      uint32_t kv, kl, kc; uint16_t kf, ki;
      memcpy(&kv, kb, 4); memcpy(&kl, kb + 4, 4); memcpy(&kc, kb + 8, 4); memcpy(&kf, kb + 12, 2); memcpy(&ki, kb + 14, 2);
      log("cipher key set: req len %u version %u key len %u cipher %u flags 0x%x index %u", rq.req_len, kv, kl, kc, kf, ki);
      if (kc == 6 && kl == 32) {     /* rev252cm6: the 1X/PSK PMK; kick the in-driver 4-way handshake */
        IOLockLock(fake::lock); memcpy(fake::pmk, kb + 16, 32); fake::pmkSet = true; fake::whKick = true;
        IOLockWakeup(fake::lock, (event_t)&fake::scanReq, false); IOLockUnlock(fake::lock);
        log("cipher key set: PMK received (32 B); 4-way handshake armed");
      } else if (kc == 6 && kl == 64) {   /* a full PTK from userspace: it runs the handshake, we only install */
        IOLockLock(fake::lock);
        memcpy(plj110_kck, kb + 16, 16); memcpy(plj110_kek, kb + 32, 16); memcpy(plj110_tk, kb + 48, 16);
        plj110_ext_ptk = true; plj110_kck_ok = true;
        IOLockUnlock(fake::lock);
        log("cipher key set: full PTK received (64 B); userspace drives the handshake");
      }
      memset(kb, 0, sizeof kb);
      return 0; }
    case kScanCacheClear: reset_scan_cursors(); return 0;
    case kLocale: case kCountryCode: case kPowerSave: case kAuthType: return 0;
    case kFilterMonitorEvents: {   /* 33 B event filter; events themselves go out as KEV (post_event) */
      uint8_t filter[33]; if (copy_in(rq, filter, sizeof filter)) return EFAULT;
      static bool said; if (!said) { said = true; log("event filter set (len %u); KEV event monitoring accepted", rq.req_len); }
      return 0; }
    case kTriggerDisconnect:
      if (st.state > STA_IDLE) { log("trigger disconnect"); sta_disconnect(); post_link(false); }
      return 0;
    case kVirtualIfCreate: {
      /* wifip2pd creates awdl0: 32 B payload, MAC at +4, role at +12
       * (6 = AWDL), driver writes the BSD name back at +16. */
      if (rq.req_len < 32) return EINVAL;
      uint8_t buf[32]; if (copy_in(rq, buf, sizeof buf)) return EFAULT;
      uint32_t role; memcpy(&role, buf + 12, 4);
      log("virtual if create: role %u mac %02x:%02x:%02x:%02x:%02x:%02x", role,
          buf[4], buf[5], buf[6], buf[7], buf[8], buf[9]);
      if (role != 6 || !awdl_enabled()) return EOPNOTSUPP;
      const int e = awdl_create_if(buf + 4);
      if (e) return e;
      memcpy(buf + 4, gAwdlMac, 6);
      memset(buf + 16, 0, 16); snprintf(reinterpret_cast<char *>(buf + 16), 16, "awdl0");
      return copy_out(rq, buf, sizeof buf);
    }
    case kVirtualIfDelete:
      log("virtual if delete (awdl0 kept, marked down)");
      awdl_set_up(false);
      return 0;
    case kHostApMode: case kMimoConfig: case kHeartbeat: case kExternalPowerState: case kAppState:
    case kInfraEnumerated: case kAccessoryState: case kRealTime3PartyApp:
    case 365: case 383: case 541: case 542: case 543: case 544: case 545: case 547: case 548: case 560:
      return 0;   /* advisory / MWS coexistence setters: nothing to program on MT6653 yet, but not an error */
    default:
      /* AWDL setter range (sync params, channel sequence, service TLVs,
       * peer-manager configure/enable chain: 116/117/122/125/129/132/134/
       * 135/155 are fatal if refused). Accept and keep the last payload
       * per type for the radio backend; do not claim radio effect. */
      if (type >= 108 && type <= 171) {
        awdl_cfg &cfg = gAwdlCfg[type - 108];
        const uint32_t n = rq.req_len < sizeof cfg.data ? rq.req_len : static_cast<uint32_t>(sizeof cfg.data);
        cfg.type = type; cfg.val = rq.req_val; cfg.len = n;
        if (n && rq.req_data && copyin(rq.req_data, cfg.data, n)) return EFAULT;
        /* Probe (rapport/wifip2pd boundary): dump the first payload
         * per type once, so the setter semantics (sync/chanseq/
         * service/peer-manager) can be mapped from evidence before
         * any of it is acted on. Stored payloads are read back by
         * the getter below; radio effect comes from peer learning. */
        static uint64_t dumped;
        if (!(dumped & (1ull << (type - 108)))) {
            dumped |= 1ull << (type - 108);
            char hex[97]; unsigned hn = n < 32 ? n : 32;
            for (unsigned i = 0; i < hn; i++)
                snprintf(hex + 3 * i, 4, "%02x ", cfg.data[i]);
            hex[hn ? 3 * hn - 1 : 0] = 0;
            log("awdl set type %d len %u val %d first-payload: %s", type, rq.req_len, rq.req_val, hex);
        }
        return 0;
      }
      return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower ? 1 : 0; return copy_out(rq, w, 24);
  case kState: return answer_value(rq, isAwdl ? (gAwdlUp ? 4u : 0u) : static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
  case kOpMode: return answer_value(rq, 1);
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x8 : 0; return copy_out(rq, w, 12);
  case kPowerSave: return answer_value(rq, 0);
  case kCardCaps: {
    static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };
    for (uint8_t b : has) out.raw[b / 8] |= static_cast<uint8_t>(1u << (b % 8));
    if (awdl_enabled()) out.raw[8] |= 1u;   /* capability 64: AWDL; wifip2pd gates awdl0 creation on this bit */
    return answer_bytes(rq, out.raw, 12); }
  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40; w[2] = st.state == STA_UP ? 0x8 : 0; return copy_out(rq, w, 12);
  case kSsid: if (isAwdl || st.state < STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
  case kBssid: if (isAwdl) return answer_bytes(rq, kAwdlBssid, 6);
  if (st.state < STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
  case kChannel: if (!isAwdl && st.state < STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), isAwdl ? 5745 : st.freq_mhz); return copy_out(rq, w, 16);
  case kRssi: case kNoise: {
    if (type == kRssi && st.state != STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4); }
  case kRate: return answer_value(rq, st.state == STA_UP ? 54 : 0);
  case kTxPower: return answer_value(rq, 15);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "plj110wifi fake 1" : "MT6653"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }
  case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult));
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    static const uint16_t known[] = { 2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825 };
    for (uint16_t f : known) { fill_channel(out.chans.list[n], f); out.chans.list[n].flags |= 0x80; n++; }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans); }
  case kChannelsInfo: {
    out.chinfo.version = 1; unsigned count = 0;
    static const uint16_t known[] = { 2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825 };
    for (uint16_t freq : known) {
      channel ch = {};
      fill_channel(ch, freq);
      out.chinfo.ch_num[count] = static_cast<uint8_t>(ch.channel);
      out.chinfo.ch_bitmap[count] = ch.flags | 0x80u;
      count++;
    }
    out.chinfo.count = static_cast<uint16_t>(count);
    return copy_out(rq, &out.chinfo, sizeof out.chinfo); }
  case kScanResult: case kBeaconCache: {
    scan_cursor &cursor = type == kScanResult ? gScanCursor : gBeaconCursor;
    const uint64_t snapshot = cursor.snapshot();
    const unsigned idx = static_cast<uint32_t>(snapshot);
    bss_info b;
    if (idx >= static_cast<unsigned>(sta_bss_count()) || sta_bss_get(static_cast<int>(idx), &b)) {
      return cursor.advance(snapshot, scan_cursor::next_epoch(snapshot)) ? EIO : EAGAIN;
    }
    fill_result(out.res, b);
    const int err = copy_out(rq, &out.res, sizeof out.res);
    if (err) return err;
    if (!cursor.advance(snapshot, snapshot + 1)) return EAGAIN;
    if (type == kScanResult && __atomic_load_n(&gResultsShown, __ATOMIC_RELAXED) < 24 &&
        __atomic_fetch_add(&gResultsShown, 1u, __ATOMIC_RELAXED) < 24)
      log("scan result %u: %u MHz, %d dBm", idx + 1, b.freq_mhz, b.signal_dbm);
    return 0; }
  case kVirtualIfRole: return answer_value(rq, isAwdl ? 6u : 0u);   /* awdl0 = AirLink role 6, en0 = station */
  case kVirtualIfParent:
    if (isAwdl) snprintf(reinterpret_cast<char *>(out.raw), 16, "en0");
    return copy_out(rq, out.raw, 16);
  case kRssiBounds: w[0] = 1; return copy_out(rq, w, 16);
  case kPowerDebugInfo: w[0] = 1; return copy_out(rq, w, 2568);
  case kCountryBandSupport: return answer_value(rq, 0x3);   /* 2.4 + 5 GHz; no 6 GHz claim */
  case kCurrentNetwork: {
    if (st.state < STA_ASSOC) return ENOENT;
    bss_info b; const int count = sta_bss_count();
    for (int i = 0; i < count; i++) if (!sta_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) { fill_result(out.res, b); return copy_out(rq, &out.res, sizeof out.res); }
    return ENOENT; }
  default:
    if (type >= 108 && type <= 171) {
      const awdl_cfg &cfg = gAwdlCfg[type - 108];
      if (cfg.type == type && cfg.len) return copy_out(rq, cfg.data, cfg.len);
      /* Unset: answer a zeroed buffer of the requested length, not a
       * 4-byte value -- wifid/CoreWiFi length-check these structs and
       * a short answer reads as "AWDL not supported". */
      if (rq.req_len && rq.req_len <= sizeof out.raw)
        return copy_out(rq, out.raw, rq.req_len);
      return answer_value(rq, 0);
    }
    return EOPNOTSUPP;
  }
}

errno_t if_ioctl(ifnet_t ifp, unsigned long cmd, void *data) {
  const bool isAwdl = ifp != nullptr && ifp == gAwdlIf;
  switch (cmd) {
  case PLJ110_SIOCGA80211: case PLJ110_SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    int e = apple80211(cmd == PLJ110_SIOCSA80211, *rq, isAwdl);
    gRequests++; if (e == EOPNOTSUPP) gRefused++;
    static unsigned shown; const int type = rq->req_type; const bool first = type >= 0 && type < 640 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 640) gLogged[type / 32] |= 1u << (type % 32);
    if (shown < 300 || first) {
      ++shown; char who[24] = "?"; proc_selfname(who, sizeof who);
      IOLog("PLJ110 WIFI REQ: %u %s[%d] type %d %s len %u val %d -> %d (len %u val %d)\n", shown, who, proc_selfpid(), type,
            cmd == PLJ110_SIOCSA80211 ? "set" : "get", len, val, e, rq->req_len, rq->req_val);
    }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    sta_status st; sta_status_get(&st);
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0;
    m->ifm_status = IFM_AVALID | ((isAwdl ? gAwdlUp : st.state == STA_UP) ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    return 0;
  }
  case SIOCGIFDEVMTU: {   /* current, min, max */
    struct ifreq *r = static_cast<struct ifreq *>(data);
    r->ifr_devmtu.ifdm_current = isAwdl ? 1484 : 1500; r->ifr_devmtu.ifdm_min = 1280; r->ifr_devmtu.ifdm_max = isAwdl ? 1484 : 1500;
    return 0;
  }
  case SIOCSIFFLAGS: {
    if (isAwdl) {
      struct ifreq *r = static_cast<struct ifreq *>(data);
      awdl_set_up((r->ifr_flags & IFF_UP) != 0);
    }
    return 0;
  }
  case SIOCSIFMTU: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCSIFMEDIA: return 0;
  default: {
    static unsigned said;
    if (said++ < 16) { char who[24] = "?"; proc_selfname(who, sizeof who); log("interface request %lx from %s not handled", cmd, who); }
    return EOPNOTSUPP; }
  }
}

}  // namespace
}  // namespace plj110wifi

/* ---- registry entries: wifid/configd tell a wireless interface by these class names ---- */
class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);
class IO80211Interface : public IONetworkInterface {
  OSDeclareDefaultStructors(IO80211Interface);
 public:
  IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE {
    static unsigned said;
    if (said++ < 8) { char who[24] = "?"; proc_selfname(who, sizeof who);
      plj110wifi::log("%s asked for a user client of type %u: none offered (IO80211 falls back to the ioctl bind)", who, static_cast<unsigned>(type)); }
    return kIOReturnUnsupported;
  }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

namespace plj110wifi { namespace {

IOService *publish(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->attach(provider)) { OSSafeReleaseNULL(service); return nullptr; }
  service->setName(name);
  if (!service->start(provider)) { service->detach(provider); service->release(); return nullptr; }
  service->registerService();
  return service;
}
IO80211Controller *gController;   // retained for the awdl child attach
void publish_registry(const char *ifname) {
  IOService *platform = IOService::getPlatform();
  IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
  IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
  if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) { OSSafeReleaseNULL(controller); OSSafeReleaseNULL(wlan); log("registry objects not made"); return; }
  if (OSData *mac = OSData::withBytes(gMac, 6)) { controller->setProperty("IOMACAddress", mac); mac->release(); }
  controller->setProperty("IOBuiltin", true);
  controller = static_cast<IO80211Controller *>(publish(controller, platform, "PLJ110WLANController"));
  if (!controller) { wlan->release(); log("the controller did not start"); return; }
  gController = controller; controller->retain();
  wlan->setProperty("IOInterfaceName", ifname); wlan->setProperty("BSD Name", ifname); wlan->setProperty("IOInterfaceNamePrefix", "en");
  if (OSData *mac = OSData::withBytes(gMac, 6)) { wlan->setProperty("IOMACAddress", mac); mac->release(); }
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { wlan->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { wlan->setProperty("IOInterfaceUnit", n); n->release(); }
  wlan->setProperty("IOBuiltin", true); wlan->setProperty("IOPrimaryInterface", true); wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
  if (!publish(wlan, controller, "PLJ110WLAN")) log("the interface service did not start"); else wlan->release();
}

void publish_awdl_registry() {
  /* wifid/CoreWiFi enumerate virtual interfaces under the controller;
   * attaching awdl0 to the platform left it out of the CWFApple80211
   * cache ("AWDL is not supported", no hardware address, r2175). */
  IOService *parent = gController ? static_cast<IOService *>(gController)
                                  : IOService::getPlatform();
  IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
  if (!parent || !wlan || !wlan->init()) { OSSafeReleaseNULL(wlan); log("awdl registry object not made"); return; }
  wlan->setProperty("IOInterfaceName", "awdl0"); wlan->setProperty("BSD Name", "awdl0");
  wlan->setProperty("IOInterfaceNamePrefix", "awdl");
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { wlan->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { wlan->setProperty("IOInterfaceUnit", n); n->release(); }
  wlan->setProperty("IOBuiltin", true);
  wlan->setProperty("IO80211VirtualInterfaceRole", "AirLink");
  wlan->setProperty("IO80211InterfaceRole", "AirLink");
  wlan->setProperty("IO80211VirtualInterfaceParent", "en0");
  if (OSData *mac = OSData::withBytes(gAwdlMac, 6)) { wlan->setProperty("IOMACAddress", mac); mac->release(); }
  if (!publish(wlan, parent, "PLJ110AWDL")) log("the awdl interface service did not start"); else wlan->release();
  log("awdl registry parent=%s", gController ? "controller" : "platform-fallback");
}
void awdl_set_up(bool up) {
  const bool changed = gAwdlUp != up;
  gAwdlUp = up;
  if (gAwdlIf) ifnet_set_flags(gAwdlIf, up ? (IFF_UP | IFF_RUNNING) : 0, IFF_UP | IFF_RUNNING);
  log("awdl0 %s", up ? "up" : "down");
  if (changed) post_event_if("awdl0", kEvLinkChanged, nullptr, 0);
}
int awdl_create_if(const uint8_t mac[6]) {
  if (gAwdlIf) { awdl_set_up(true); return 0; }
  const bool given = mac && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
  if (given) memcpy(gAwdlMac, mac, 6);
  else { memcpy(gAwdlMac, gMac, 6); gAwdlMac[0] |= 0x02; gAwdlMac[5] ^= 0x01; }
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
  p.name = "awdl"; p.unit = 0; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.output = awdl_output; p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto;
  p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = if_ioctl; p.event = if_event_stub;
  static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }; p.broadcast_addr = bcast; p.broadcast_len = 6;
  ifnet_t ifp = nullptr; errno_t e = ifnet_allocate_extended(&p, &ifp);
  if (e || !ifp) { log("awdl0 ifnet allocation failed: %d", e); return e ? e : ENOMEM; }
  ifnet_set_mtu(ifp, 1484);
  ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
  ifnet_set_baudrate(ifp, 54000000ULL);
  ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6);
  ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
  e = ifnet_attach(ifp, nullptr);
  if (e) { log("awdl0 ifnet attach failed: %d", e); ifnet_release(ifp); return e; }
  ifnet_set_lladdr(ifp, gAwdlMac, 6);
  e = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr); if (e) log("awdl0 packet filter attach failed: %d", e);
  gAwdlIf = ifp;
  publish_awdl_registry();
  awdl_set_up(true);
  log("awdl0 created, mac %02x:%02x:%02x:%02x:%02x:%02x (radio backend pending, no peer traffic yet)",
      gAwdlMac[0], gAwdlMac[1], gAwdlMac[2], gAwdlMac[3], gAwdlMac[4], gAwdlMac[5]);
  return 0;
}

/* every 10 s: requests seen, address, packet counts */
void stats_thread(void *, wait_result_t) {
  for (unsigned round = 1; round <= 360; ++round) {
    IOSleep(10000);
    char text[32] = "none"; ifaddr_t *list = nullptr;
    if (gIf && !ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
      if (list[0]) { struct sockaddr_in a; memset(&a, 0, sizeof a);
        if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr); snprintf(text, sizeof text, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); } }
      ifnet_free_address_list(list); }
    sta_status st; sta_status_get(&st);
    IOLog("PLJ110 WIFI STATS: requests=%u refused=%u state=%u scans=%u joins=%u tx=%u/%u rx=%u rx_err=%u en0=%s awdl_up=%d awdl_tx=%u awdl_txdrop=%u awdl_rx=%u\n",
          gRequests, gRefused, st.state, fake::stats.scans, fake::stats.joins, fake::stats.tx_frames, fake::stats.tx_bytes, gRxFrames, gRxErrors, text,
          gAwdlUp ? 1 : 0, gAwdlTxFrames, gAwdlTxDrop, gAwdlRxFrames);
  }
  thread_terminate(current_thread());
}

bool gStarted;
void start(void) {
  if (gStarted) return;
  gStarted = true;
  static const uint8_t mac[6] = { 0x02, 0x58, 0x39, 0x57, 0x46, 0x01 };   /* locally administered, fake radio */
  memcpy(gMac, mac, 6);
  if (sta_start(gMac)) { log("station backend did not start"); return; }
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO; p.name = "en"; p.unit = 0; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.output = if_output; p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto; p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = if_ioctl; p.event = if_event_stub; static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }; p.broadcast_addr = bcast; p.broadcast_len = 6;
  ifnet_t ifp = nullptr; errno_t e = ifnet_allocate_extended(&p, &ifp);
  if (e || !ifp) { log("ifnet allocation failed: %d", e); return; }
  ifnet_set_mtu(ifp, 1500); ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff); ifnet_set_baudrate(ifp, 54000000ULL);
  ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6); ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
  e = ifnet_attach(ifp, nullptr);
  if (e) { log("ifnet attach failed: %d", e); ifnet_release(ifp); return; }
  ifnet_set_lladdr(ifp, gMac, 6);
  e = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr); if (e) log("packet filter attach failed: %d", e);
  gIf = ifp; ifnet_set_flags(ifp, IFF_UP, IFF_UP);
  sta_set_events(&gEvents);
  publish_registry("en0");
  /* iOS sharingd expects awdl0 to exist; macOS-style wifip2pd creates it via
   * VIRTUAL_IF_CREATE. Pre-create (idempotent) covers both. */
  if (awdl_enabled()) awdl_create_if(nullptr);
  thread_t t = nullptr; if (kernel_thread_start(stats_thread, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
  log("en0 is up (%s radio), hardware address %02x:%02x:%02x:%02x:%02x:%02x", fake::realWanted ? "MT6653" : "FAKE", gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5]);
}
thread_call_t gStartCall;
void start_fired(thread_call_param_t, thread_call_param_t) { start(); }

}  // namespace
}  // namespace plj110wifi

/* Called when configd first opens IONetworkStack: BSD networking is up by then. */
static void
plj110_wifi_maybe_start(void)
{
    if (plj110_arg("plj110_wifi_fake", 0) != 1 && plj110_arg("plj110_wifi_real", 0) != 1) {
        return;
    }
    if (!plj110wifi::gStartCall) {
        plj110wifi::gStartCall = thread_call_allocate(plj110wifi::start_fired, nullptr);
    }
    if (plj110wifi::gStartCall) {
        thread_call_enter(plj110wifi::gStartCall);   /* never inside configd's open */
    }
}

/*
 * B1/B2 round 1 (plj110_wifi_probe=1): READ-ONLY state of the MT6653 power pins and
 * of PCIe0, from MT6993 sources (mt6993.dts, pinctrl-mt6993.c, clk-mt6993-peri.c,
 * clk-mt6993-pd.c, conninfra connv3/platform/mt6993):
 *   GPIO block 0x1002d000: DIR 0x0/0x10..., DO 0x100+, DI 0x200+ (1 bit/pin,
 *   32 pins per word), MODE 0x300 + (pin/4)*0x10, 8-bit stride, 5-bit field.
 *   Pins: 65 PMIC faultb, 243/244 combo UART, 248 POR reset, 250 WF_RST,
 *   251 PMIC_EN (MT6376 enable; connsys PMIC on when high).
 *   pextp0cfg_ao 0x169b0000: CG status +0x14 (1 = gated): MAC0_TL 0, MAC0_REF 1,
 *   PHY0_MCU_BUS 6, PHY0_REF 7, MAC0_AXI_250 12, MAC0_AHB_APB 13; reset +0x8.
 *   ap_pd 0x1c040000 +0x12900 (1 = powered): PEXTP_MAC0 bit 16, PEXTP_PHY0 bit 17.
 * The PCIe0 MAC itself (0x16910000: RST_CTRL 0x148, LTSSM 0x150, LINK 0x154,
 * per pcie-mediatek-gen3.c) is read only when its power domain and all MAC
 * clocks are on: an unclocked MediaTek block can hang the bus. Nothing written.
 */
static void
plj110_wifi_probe_hw(void)
{
    if (plj110_arg("plj110_wifi_probe", 0) != 1) {
        return;
    }
    volatile uint32_t *gpio = (volatile uint32_t *)ml_io_map(0x1002d000, 0x1000);
    volatile uint32_t *cg = (volatile uint32_t *)ml_io_map(0x169b0000, 0x1000);
    volatile uint32_t *pd = (volatile uint32_t *)ml_io_map(0x1c052000, 0x1000);   /* 0x1c040000 + 0x12900 page */
    if (!gpio || !cg || !pd) {
        IOLog("PLJ110 WIFI PROBE: map failed gpio=%p cg=%p pd=%p\n", gpio, cg, pd);
        return;
    }
    static const struct { unsigned pin; const char *what; } pins[] = {
        { 65, "PMIC faultb" }, { 243, "combo UTXD" }, { 244, "combo URXD" },
        { 248, "POR reset" }, { 250, "WF_RST" }, { 251, "PMIC_EN" },
    };
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        unsigned pin = pins[i].pin, word = (pin / 32) * 0x10, bit = pin % 32;
        uint32_t dir = gpio[word / 4], dout = gpio[(0x100 + word) / 4], din = gpio[(0x200 + word) / 4];
        uint32_t mode = (gpio[(0x300 + (pin / 4) * 0x10) / 4] >> ((pin % 4) * 8)) & 0x1f;
        IOLog("PLJ110 WIFI PROBE: GPIO%u %-12s mode=%u dir=%s out=%u in=%u\n", pin, pins[i].what, mode,
            (dir >> bit) & 1 ? "out" : "in", (dout >> bit) & 1, (din >> bit) & 1);
    }
    uint32_t cgsta = cg[0x14 / 4], rst = cg[0x8 / 4], pdsta = pd[0x900 / 4];
    bool macPower = (pdsta >> 16) & 1, phyPower = (pdsta >> 17) & 1;
    const uint32_t macClocks = (1u << 0) | (1u << 1) | (1u << 12) | (1u << 13);
    IOLog("PLJ110 WIFI PROBE: pextp0 cg_sta=%08x (gated: tl=%u ref=%u phy_bus=%u phy_ref=%u axi=%u ahb=%u) rst=%08x pd=%08x mac_power=%d phy_power=%d\n",
        cgsta, cgsta & 1, (cgsta >> 1) & 1, (cgsta >> 6) & 1, (cgsta >> 7) & 1, (cgsta >> 12) & 1, (cgsta >> 13) & 1,
        rst, pdsta, macPower, phyPower);
    if (macPower && !(cgsta & macClocks)) {
        volatile uint32_t *mac = (volatile uint32_t *)ml_io_map(0x16910000, 0x1000);
        if (mac) {
            IOLog("PLJ110 WIFI PROBE: pcie0 MAC rst_ctrl=%08x ltssm=%08x link=%08x (link up = bit 8)\n",
                mac[0x148 / 4], mac[0x150 / 4], mac[0x154 / 4]);
        }
    } else {
        IOLog("PLJ110 WIFI PROBE: pcie0 MAC not read (power domain or clocks off)\n");
    }
}

/*
 * B1 round 1 (plj110_wifi_power=1): the FIRST hardware write of the Wi-Fi bring-up,
 * user-approved 2026-11-04. Only GPIO250 (WF_RST) and GPIO251 (PMIC_EN) are
 * changed, by read-modify-write of their own mode/dir/out bits, in the
 * connv3/gen4m order (connv3_core.c opfunc_power_on_internal):
 *   PRE_PWR_ON: wf_rst_on (GPIO250 out high; gen4m plat_priv.c, >= 200 ms
 *   since a previous toggle) -> connv3_hw_pwr_on: mdelay(30), pmic-en-set
 *   (GPIO251 out high), mdelay(20) -> gen4m connsys_power_on: mdelay(10).
 * Faultb (GPIO65) pull-up and the combo-UART pull-ups are NOT programmed this
 * round. Then about 3 s of observation (GPIO65 level, PCIe0 LTSSM/link; PCIe0
 * is powered and clocked per the 31.txt probe) and power-off in reverse
 * (connv3: mdelay(20) before pmic_en low; wf_rst_off), back to LK's state.
 * Runs once from a thread 20 s after IONetworkStack starts.
 */
static volatile uint32_t *plj110_gpio;
static void
plj110_gpio_rmw(unsigned off, uint32_t mask, uint32_t value)
{
    /* GPIO SET/CLR, not a whole-word RMW racing BT_RST/PMIC_EN. */
    plj110_gpio[(off + 8) / 4] = mask;
    plj110_gpio[(off + 4) / 4] = value & mask;
    __asm__ volatile ("dsb sy" ::: "memory");
}
static void
plj110_gpio_out(unsigned pin, unsigned level)
{
    unsigned word = (pin / 32) * 0x10, bit = 1u << (pin % 32);
    unsigned mode = 0x300 + (pin / 4) * 0x10, shift = (pin % 4) * 8;
    plj110_gpio_rmw(mode, 0x1fu << shift, 0);              /* function 0 = GPIO */
    plj110_gpio_rmw(0x100 + word, bit, level ? bit : 0);   /* DO first, then DIR: no glitch */
    plj110_gpio_rmw(word, bit, bit);                       /* DIR = out */
}
static unsigned
plj110_gpio_in(unsigned pin)
{
    return (plj110_gpio[(0x200 + (pin / 32) * 0x10) / 4] >> (pin % 32)) & 1;
}
/*
 * B1/B2 round 2 (plj110_wifi_power=2), 45.txt follow-up. Round 1 proved the two
 * GPIO writes land (GPIO250/251 read back 1) but faultb stayed 0 for 3 s and
 * LTSSM/link stayed 0. faultb was never pulled up, and connv3 does that itself
 * right after pmic-en-set (mt6993_pmic.c connv3_plt_pmic_common_power_ctrl_mt6993
 * -> "connsys-pin-pmic-faultb-enable" = GPIO65 GPIO mode, input-enable,
 * bias-pull-up R1R0_10; mt6993.dts), so round 1's 0 says nothing. Round 2 adds,
 * in the Linux order:
 *  1. faultb-enable: iocfg_lm0 0x13020000 (pio reg index 11) IES +0x50, PUPD
 *     +0x90 (0 = pull-up), R0 +0xb0 = 0, R1 +0xc0 = 1, all bit 1
 *     (pinctrl-mt6993.c, pinctrl-mtk-common-v2.c bias_set_pupd_r1_r0).
 *  2. 10 ms "pcie phy ready" (cmm_asic_connac3x.c), then the PCIe0 RC start of
 *     pcie-mediatek-gen3.c mtk_pcie_startup_port for mt6993 port 0, reduced to
 *     the link-relevant steps: RC mode (0x80 bit0), 26M request force-on and
 *     the BBCK1 PMRC bypass (pextp0cfg 0x169b0000 +0x7c bits 0/4, clkbuf
 *     force_26m + pre_init_6993), LTSSM-disable bit (0x84 bit2) cleared if
 *     set, assert MAC/PHY/BRG/PE resets (0x148), 50 ms, release MAC/PHY/BRG,
 *     50 ms, release PERST, then poll link (0x154 bit 8) for 500 ms logging
 *     every LTSSM (0x150 bits 28:24) change.
 *  3. Only when the link is up: type-0 config read of bus 1 dev 0 through
 *     CFGNUM 0x140 + window 0x1000 (vendor/device, class, BAR0). No config
 *     access while the link is down (completion timeouts could raise SError).
 *  4. Undo: PERST asserted again, 0x7c restored, faultb back to its default
 *     pull-down state, PMIC_EN low, 200 ms, WF_RST low.
 * No PMIC register, clock-buffer (MT6687) or PHY calibration write; the PHY
 * registers post_init_6993 touches (0x16900000 +0x3064/+0x5030/+0x4c) are only
 * read and logged.
 */
#define PLJ110_IOCFG_LM0 0x13020000u
static uint64_t
plj110_ms_since(uint64_t t0)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return ns / 1000000;
}
/* Config access through the gen3 window (pcie-mediatek-gen3.c mtk_pcie_config_tlp_header
 * + mtk_pcie_map_bus): CFGNUM 0x140 = force-BE | BE | bus<<8 | devfn, data at 0x1000+where. */
static uint32_t
plj110_pcie_cfg_rd(volatile uint32_t *mac, unsigned bus, unsigned devfn, unsigned where)
{
    mac[0x140 / 4] = (1u << 20) | (0xfu << 16) | (bus << 8) | devfn;
    __asm__ volatile ("dsb sy" ::: "memory");
    return mac[(0x1000 + (where & ~3u)) / 4];
}
static void
plj110_pcie_cfg_wr(volatile uint32_t *mac, unsigned bus, unsigned devfn, unsigned where, uint32_t v)
{
    mac[0x140 / 4] = (1u << 20) | (0xfu << 16) | (bus << 8) | devfn;
    __asm__ volatile ("dsb sy" ::: "memory");
    mac[(0x1000 + (where & ~3u)) / 4] = v;
    __asm__ volatile ("dsb sy" ::: "memory");
}
/*
 * Stage 6 (49.txt follow-up: ROM idle 0x1D1E, driver own taken in 5 ms): the
 * first DMA. Downloads the ROM patch through WFDMA host DMA0, polled, no MSI.
 * Firmware: plj110/tools/wifi_firmware.py embeds the vendor files from
 * .local/plj110/wifi-fw at build time (generated/plj110_wifi_firmware.inc, not in git).
 * Sources (gen4m): chips/mt6653/mt6653.c (rings, mt6653WfdmaManualPrefetch,
 * mt6653WfdmaControl, ...ConfigExt1/2), chips/common/cmm_asic_connac3x.c
 * (asicConnac3xFillInitCmdTxdInfo, u2TxInitCmdPort = TX_RING_CMD = HW ring 15,
 * u2TxFwDlPort = TX_RING_FWDL = HW ring 16), hal_pdma.c (descriptors), wlan_oid.c
 * (wlanSendInitSetQueryCmdImpl/wlanWaitInitEvt: event = 32-byte RXD + INIT_WIFI_EVENT
 * on RX_RING_EVT = HW ring 7), chips/common/fw_dl.c (wlanGetPatchInfoAndDownloadV2).
 * Kbuild.main sets CFG_ROM_PATCH_NO_SEM_CTRL=1 for MT6653 with WMT, so the
 * Android driver sends no PATCH_SEMAPHORE_CONTROL; neither do we.
 *  - DMA memory: one 64 KiB physically contiguous, cacheable buffer (DRAM starts
 *    at 0x140000000, so 36-bit addressing: GLO_CFG ADDR_EXT_EN, ring CTRL1 bits
 *    16-19, TX desc word 3, RX desc word 2); flush_dcache64 by PA around every
 *    device access (the PCIe RC is not dma-coherent in mt6993.dts).
 *  - Rings: TX15 (commands), TX16 (firmware data), RX7 (events), 16 entries.
 *  - Command = 32-byte CONNAC3X TXD (DW0 length | PKT_FT_CMD << 23, DW1 HF=command
 *    << 14) + INIT_HIF_TX_HEADER (u16 length-32, u16 PQ 0, CID, 0xA0, 0, seq, 28
 *    reserved bytes) + payload. Firmware data on TX16 is raw, 2048 B per packet.
 *  - Patch (V2, 2 sections, sec_info 0x01000000 = AES key 0): per section
 *    PATCH_START (CID 5, {addr, len, mode}, mode = ACK|ENC|RESET = 0x80000009)
 *    -> CMD_RESULT (EID 1) status 0 -> data -> after all sections PATCH_FINISH
 *    (CID 7, {0}) -> CMD_RESULT status 0.
 *  - Afterwards WFDMA is stopped and the rings cleared; the caller hands the
 *    MCU back and powers the chip off as before. The buffer is never freed.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "../../../generated/plj110_wifi_firmware.inc"
/* Device NVRAM (rev252bz): generated/plj110_wifi_nvram.inc from .local/plj110/wifi-nvram/WIFI, stub when absent. */
#include "../../../generated/plj110_wifi_nvram.inc"
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
/*
 * 60.txt follow-up: the TX15 descriptor read reaches the RC AXI master and never completes. Android does not
 * DMA from ordinary kernel memory on mt6993: gen4m (CFG_SUPPORT_WIFI_RSV_MEM, hif_mem.c halAllocHifMem)
 * places every TX/RX descriptor ring, command and FWDL buffer in the "wifi" node's memory-region, which LK
 * carves out as mblock-55 shared-dma-pool_wifi-reserve-memory_dma = 0xe2700000 + 0x1900000 ("MPU-in-lk":
 * mt6993.dts connsys-emi-config emi-mpu-region <6 11 47> covers layout idx 11 "WFDMA1"; plat_priv.c
 * kalSetDrvEmiMpuProtection opens such regions only to DOMAIN_AP + DOMAIN_CONN). Same address in 50..60.txt.
 * Upstream thread with the same idea for mediatek-gen3 (no IOMMU, firmware MPU limits PCIe DMA to a carve-out):
 * patchew 20260508063633.3894348-1-wenst@chromium.org. XNU RAM starts at 0x140000000, so this pool is not
 * XNU memory; it is mapped write-combine (Normal NC) and needs no cache maintenance.
 */
#define PLJ110_WIFI_RSV_PA 0xe2700000ULL
#define PLJ110_WIFI_RSV_SIZE 0x1900000ULL
/* LK mblock-52 consys_wifi_emi = the wifi node's conninfra-emi-addr/size (mt6993.dts size 0xc00000, LK fills the
 * address) = gen4m mt6653 rEmiInfo (EMI_ALLOC_TYPE_LK); mblock-54 wifi-misc-reserve-memory = EMI2. */
#define PLJ110_WIFI_EMI_PA 0xe1000000ULL
#define PLJ110_WIFI_EMI_SIZE 0xc00000ULL
#define PLJ110_WIFI_MISC_PA 0xe2600000ULL
#define PLJ110_WIFI_MISC_EMI2_SIZE 0x9a100u          /* sum of mt6653_wifi_misc_rsv_mem_info sizes */
#define PLJ110_EMI_BLK 0x10000u
#define PLJ110_EMI_NBLK ((unsigned)(PLJ110_WIFI_EMI_SIZE / PLJ110_EMI_BLK))
/* rev252bc panicked: one 12 MiB ml_io_map_wcomb does not fit io_map's 8 MiB permanent submap (kmem_alloc failed 3,
 * same as rev247-lo), and io_submap mappings are KMA_PERMANENT (cannot be unmapped). ml_io_map_unmappable maps in
 * kernel_map (KMA_DATA) and ml_io_unmap frees it there. Walk the EMI through 1 MiB windows, unmapped after use. */
#define PLJ110_EMI_WIN 0x100000u
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
static bool plj110_emi_have_before;
static uint32_t plj110_emi_sum_before[PLJ110_EMI_NBLK];
/* report=false: fill out[]; report=true: compare with plj110_emi_sum_before and log changed blocks. */
static void
plj110_emi_walk(const char *when, bool report)
{
    static uint32_t now[PLJ110_EMI_NBLK];
    uint32_t *out = report ? now : plj110_emi_sum_before;
    unsigned nz = 0, changed = 0, mapped = 0;
    for (unsigned c = 0; c < (unsigned)(PLJ110_WIFI_EMI_SIZE / PLJ110_EMI_WIN); c++) {
        volatile uint32_t *va = (volatile uint32_t *)ml_io_map_unmappable(
            (vm_offset_t)(PLJ110_WIFI_EMI_PA + (uint64_t)c * PLJ110_EMI_WIN), PLJ110_EMI_WIN, 0x6u /* VM_WIMG_WCOMB, arm memory_types.h */);
        if (!va) continue;
        mapped++;
        for (unsigned j = 0; j < PLJ110_EMI_WIN / PLJ110_EMI_BLK; j++) {
            unsigned b = c * (PLJ110_EMI_WIN / PLJ110_EMI_BLK) + j;
            const volatile uint32_t *w = va + (size_t)j * (PLJ110_EMI_BLK / 4);
            uint32_t h = 0x811c9dc5u, any = 0;
            for (unsigned k = 0; k < PLJ110_EMI_BLK / 4; k++) {
                uint32_t v = w[k];
                any |= v;
                h = (h ^ v) * 0x01000193u;
            }
            out[b] = h;
            nz += any != 0;
            if (report && plj110_emi_have_before && h != plj110_emi_sum_before[b] && ++changed <= 12) {
                unsigned first = 0;
                while (first < PLJ110_EMI_BLK / 4 && w[first] == 0) first++;
                if (first > PLJ110_EMI_BLK / 4 - 8) first = PLJ110_EMI_BLK / 4 - 8;
                IOLog("PLJ110 WIFI EMI %s: block +%06x changed; first nonzero +%06x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                    when, b * PLJ110_EMI_BLK, b * PLJ110_EMI_BLK + first * 4, w[first], w[first + 1], w[first + 2], w[first + 3],
                    w[first + 4], w[first + 5], w[first + 6], w[first + 7]);
            }
            if (!report && b == 0) {
                IOLog("PLJ110 WIFI EMI: first words %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3]);
            }
        }
        ml_io_unmap((vm_offset_t)va, PLJ110_EMI_WIN);
    }
    if (report) {
        IOLog("PLJ110 WIFI EMI %s: %u of %u 64K blocks changed since setup, %u nonzero, %u/12 windows mapped\n", when,
            changed, PLJ110_EMI_NBLK, nz, mapped);
    } else {
        plj110_emi_have_before = mapped == PLJ110_WIFI_EMI_SIZE / PLJ110_EMI_WIN;
        IOLog("PLJ110 WIFI EMI: %u of %u 64K blocks nonzero as LK left it, %u/12 windows mapped\n", nz, PLJ110_EMI_NBLK, mapped);
    }
}

/* 76.txt: after WIFI_START the RAM code sets N9_DONE (conn_on_misc 2, ep cfg 0x48c b29:28 = 2) but never INIT_DONE
 * and never answers. Look for firmware assert/exception text in the EMI (coredump/log areas). */
static void
plj110_emi_find_text(const char *when)
{
    static const char *const pat[] = { "ASSERT", "assert", "xception", "Exception", "panic", "FATAL", "fail" };
    unsigned hits = 0;
    for (unsigned c = 0; c < (unsigned)(PLJ110_WIFI_EMI_SIZE / PLJ110_EMI_WIN) && hits < 16; c++) {
        const volatile uint8_t *va = (const volatile uint8_t *)ml_io_map_unmappable(
            (vm_offset_t)(PLJ110_WIFI_EMI_PA + (uint64_t)c * PLJ110_EMI_WIN), PLJ110_EMI_WIN, 0x6u);
        if (!va) continue;
        for (uint32_t o = 0; o + 8 < PLJ110_EMI_WIN && hits < 16; o++) {
            uint8_t b0 = va[o];
            for (unsigned k = 0; k < sizeof pat / sizeof pat[0]; k++) {
                const char *q = pat[k];
                if (b0 != (uint8_t)q[0]) continue;
                unsigned j = 1;
                while (q[j] && o + j < PLJ110_EMI_WIN && va[o + j] == (uint8_t)q[j]) j++;
                if (q[j]) continue;
                char line[121];
                uint32_t st = o >= 40 ? o - 40 : 0;
                unsigned n = 0;
                for (uint32_t z = st; z < PLJ110_EMI_WIN && n < 120; z++, n++) {
                    uint8_t ch = va[z];
                    line[n] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
                }
                line[n] = 0;
                IOLog("PLJ110 WIFI EMI %s: text '%s' at +%06x: %s\n", when, q, c * PLJ110_EMI_WIN + o, line);
                hits++;
                o += 80;
                break;
            }
        }
        ml_io_unmap((vm_offset_t)va, PLJ110_EMI_WIN);
    }
    IOLog("PLJ110 WIFI EMI %s: %u text hits\n", when, hits);
}

#define PLJ110_WFDMA 0xd4000u                    /* WFDMA host DMA0 (chip 0x20024000) in BAR0 */
#define PLJ110_DMA_SIZE 0x10000u
#define PLJ110_RING_N 16u
#define PLJ110_D_TX15 0x0000u                    /* descriptor rings, 16 x 16 B */
#define PLJ110_D_TX16 0x0100u
#define PLJ110_D_RX7 0x0200u
#define PLJ110_B_CMD 0x1000u                     /* command buffer */
#define PLJ110_B_FW 0x2000u                      /* firmware data buffer */
#define PLJ110_B_RX 0x8000u                      /* RX buffers, 16 x 2 KiB */
#define PLJ110_BUF 0x800u
/* RC (pcie0 MAC) and pextp0cfg_ao maps, set by plj110_wifi_pcie_try for the DMA diagnostics */
static volatile uint32_t *plj110_rc_mac, *plj110_rc_pextp, *plj110_ep_bar;
static void
plj110_wifi_rc_diag(const char *when)
{
    volatile uint32_t *m = plj110_rc_mac, *p = plj110_rc_pextp, *b = plj110_ep_bar;
    if (!m || !p) {
        return;
    }
    if (b) {
        IOLog("PLJ110 WIFI CHIP %s: cb slp_prot hw=%08x sw=%08x slp_status=%08x pcie_slp_cfg0=%08x cfg1=%08x access_detect=%08x ep_axi_if=%08x lpctl=%08x conn_on_misc=%08x\n",
            when, b[0x1f5210 / 4], b[0x1f5214 / 4], b[0x1f500c / 4], b[0x1f5014 / 4], b[0x1f5018 / 4],
            b[0xe0128 / 4], b[0x1d01a8 / 4], b[0xe0010 / 4], b[0xe00f0 / 4]);
        /* WFDMA wrapper (0x20027000 -> bar 0xd7000) and host DMA0 debug probe, as
         * dbg_mt6653.c mt6653_show_wfdma_wrapper_info / _dbg_probe_info read them */
        /*
         * 57.txt follow-up (read-only): the MT6653's own PCIe MAC (PCIE_MAC_IREG chip 0x74030000 = bar 0x1d0000).
         * AXI slave port config/status and the outbound ATR tables ATR_AXI_SLV0-3 (0x800 + 0x100*slave, 8 x 0x20):
         * +0 SRC_ADDR_LSB[31:12]|ATR_SIZE[6:1]|IMPL[0], +4 SRC_MSB, +8 TRSL_LSB, +c TRSL_MSB, +10 TRSL_PARAM
         * (TRSF_PARAM[27:16] TRSL_ID[3:0]), +18/+1c TRSL_MASK. Only non-empty entries are printed.
         */
        {
            volatile uint32_t *pm = b + 0x1d0000 / 4;
            IOLog("PLJ110 WIFI EPMAC %s: slv_conf=%08x/%08x/%08x/%08x mst_conf=%08x/%08x pend_adt=%08x p_adt_win=%08x/%08x a_adt_slv=%08x/%08x/%08x/%08x istat_dma_pend=%08x if_ctrl=%08x basic_sta=%08x\n",
                when, pm[0x34 / 4], pm[0x3c / 4], pm[0x44 / 4], pm[0x4c / 4], pm[0x30 / 4], pm[0x38 / 4], pm[0x1d4 / 4],
                pm[0x1d8 / 4], pm[0x1dc / 4], pm[0x1e0 / 4], pm[0x1e4 / 4], pm[0x1e8 / 4], pm[0x1ec / 4], pm[0x1d0 / 4],
                pm[0x1a8 / 4], pm[0x18 / 4]);
            unsigned shown = 0;
            for (unsigned sl = 0; sl < 4; sl++) {
                for (unsigned t = 0; t < 8; t++) {
                    volatile uint32_t *e = pm + (0x800 + sl * 0x100 + t * 0x20) / 4;
                    uint32_t w0 = e[0], w1 = e[1], w2 = e[2], w3 = e[3], w4 = e[4], w6 = e[6], w7 = e[7];
                    if (!(w0 | w1 | w2 | w3 | w4 | w6 | w7)) {
                        continue;
                    }
                    shown++;
                    uint64_t src = ((uint64_t)w1 << 32) | (w0 & 0xfffff000u), trsl = ((uint64_t)w3 << 32) | (w2 & 0xfffff000u);
                    IOLog("PLJ110 WIFI ATR %s: slv%u t%u src=%llx size=2^%u impl=%u trsl=%llx param=%08x (trsf=%03x id=%u) mask=%08x/%08x\n",
                        when, sl, t, src, ((w0 >> 1) & 0x3f) + 1, w0 & 1, trsl, w4, (w4 >> 16) & 0xfff, w4 & 0xf, w7, w6);
                }
            }
            if (!shown) {
                IOLog("PLJ110 WIFI ATR %s: all ATR_AXI_SLV0-3 entries are zero\n", when);
            }
        }
        /* AXI0 R2A bridge (wrapper 0x500-0x51c): STS b11 RRESP_ERR, b10:3 RRESP_ERR_STS, b0 RD_AXI_ERR_DET_INT */
        IOLog("PLJ110 WIFI R2A %s: ctrl0=%08x ctrl1=%08x ctrl2=%08x sts=%08x dmawr_probe=%08x dmard_probe=%08x wr_dbg0=%08x wr_dbg1=%08x txfifo_dbg0=%08x txfifo_dbg1=%08x\n",
            when, b[0xd7500 / 4], b[0xd7504 / 4], b[0xd7508 / 4], b[0xd750c / 4], b[0xd7510 / 4], b[0xd7514 / 4],
            b[0xd7518 / 4], b[0xd751c / 4], b[0xd706c / 4], b[0xd7070 / 4]);
        IOLog("PLJ110 WIFI WFDMA %s: hif_misc=%08x axi_slpprot=%08x slpprot0=%08x slpprot1=%08x msi_cfg=%08x\n",
            when, b[0xd7044 / 4], b[0xd7050 / 4], b[0xd7078 / 4], b[0xd707c / 4], b[0xd702c / 4]);
        static const uint8_t dbg[] = { 0x0, 0x1, 0x2, 0x3, 0x30, 0x5, 0x7, 0xa, 0xb, 0xc, 0x62 };
        uint32_t pr[sizeof dbg];
        uint32_t idx0 = b[0xd4124 / 4];
        for (unsigned k = 0; k < sizeof dbg; k++) {
            b[0xd4124 / 4] = 0x100u + dbg[k];
            __asm__ volatile ("dsb sy" ::: "memory");
            pr[k] = b[0xd4128 / 4];
        }
        b[0xd4124 / 4] = idx0;
        IOLog("PLJ110 WIFI WFDMA %s: probe 00=%08x 01=%08x 02=%08x 03=%08x 30=%08x 05=%08x 07=%08x 0a=%08x 0b=%08x 0c=%08x 62=%08x\n",
            when, pr[0], pr[1], pr[2], pr[3], pr[4], pr[5], pr[6], pr[7], pr[8], pr[9], pr[10]);
    }
    IOLog("PLJ110 WIFI RC %s: pextp clk_con=%08x res_req=%08x pwrctl0=%08x pwrctl6=%08x pwrctl8=%08x req_ctrl=%08x slpprot_rdy=%08x\n",
        when, p[0x20 / 4], p[0x34 / 4], p[0x40 / 4], p[0x58 / 4], p[0x74 / 4], p[0x7c / 4], p[0x264 / 4]);
    IOLog("PLJ110 WIFI RC %s: int_sta=%08x axi_if=%08x misc=%08x res_sta=%08x res_ctrl=%08x axi0_err_addr=%08x axi0_err_info=%08x wcpl=%08x spc2=%08x ltssm=%08x link=%08x\n",
        when, m[0x184 / 4], m[0x1a8 / 4], m[0x348 / 4], m[0xd28 / 4], m[0xd2c / 4], m[0xe00 / 4], m[0xe08 / 4],
        m[0x340 / 4], m[0xd8 / 4], m[0x150 / 4], m[0x154 / 4]);
    {
        unsigned ec = 0x100, aer = 0;
        for (unsigned n = 0; ec >= 0x100 && ec < 0x1000 && n < 32; n++) {
            uint32_t h = plj110_pcie_cfg_rd(m, 1, 0, ec);
            if (h == 0 || h == 0xffffffffu) break;
            if ((h & 0xffff) == 0x0001) { aer = ec; break; }
            ec = (h >> 20) & 0xffc;
        }
        IOLog("PLJ110 WIFI AER %s: rc unc_sta=%08x cor_sta=%08x rp_sts=%08x pref=%08x/%08x/%08x | ep aer@%03x unc_sta=%08x unc_mask=%08x cor_sta=%08x hdr=%08x %08x %08x %08x\n",
            when, m[0x204 / 4], m[0x210 / 4], m[0x230 / 4], plj110_pcie_cfg_rd(m, 0, 0, 0x24), plj110_pcie_cfg_rd(m, 0, 0, 0x28),
            plj110_pcie_cfg_rd(m, 0, 0, 0x2c), aer, aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x04) : 0,
            aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x08) : 0, aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x10) : 0,
            aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x1c) : 0, aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x20) : 0,
            aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x24) : 0, aer ? plj110_pcie_cfg_rd(m, 1, 0, aer + 0x28) : 0);
    }
    /*
     * 59.txt follow-up (read-only): both bridges are PLDA. Did the EP's read reach the RC? RC inbound ATR
     * (ATR_PCIE_WIN0/1 at 0x600/0x700, 8 x 0x20; HW default, Linux never writes them), RC ISTATUS_LOCAL 0x184
     * (P_ATR b23:20, A_ATR b19:16: bit order POST/FETCH/DISCARD/DOORBELL), PENDING_ADT 0x1d4, P_ADT_WIN0/1
     * 0x1d8/0x1dc, A_ADT_SLV0 0x1e0, ERR_ADDR_L/H/INFO 0xe40-0xe48, TX credits 0xd30/0xd34. EP: ISTATUS_LOCAL
     * (chip MAC 0x184), DEVCAP2/DEVCTL2 (PCIe cap 0x80 + 0x24/0x28: completion timeout ranges / disable b4).
     */
    {
        IOLog("PLJ110 WIFI RCIN %s: istat_local=%08x pend_adt=%08x p_adt_win=%08x/%08x a_adt_slv0=%08x err_addr=%08x%08x err_info=%08x tx_credit=%08x/%08x ep istat_local=%08x devcap2=%08x devctl2/sta2=%08x\n",
            when, m[0x184 / 4], m[0x1d4 / 4], m[0x1d8 / 4], m[0x1dc / 4], m[0x1e0 / 4], m[0xe44 / 4], m[0xe40 / 4],
            m[0xe48 / 4], m[0xd30 / 4], m[0xd34 / 4], plj110_ep_bar ? plj110_ep_bar[0x1d0184 / 4] : 0,
            plj110_pcie_cfg_rd(m, 1, 0, 0x80 + 0x24), plj110_pcie_cfg_rd(m, 1, 0, 0x80 + 0x28));
        unsigned shown = 0;
        for (unsigned w = 0; w < 2; w++) {
            for (unsigned t = 0; t < 8; t++) {
                volatile uint32_t *e = m + (0x600 + w * 0x100 + t * 0x20) / 4;
                uint32_t w0 = e[0], w1 = e[1], w2 = e[2], w3 = e[3], w4 = e[4];
                if (!(w0 & 1) && !(w2 | w3 | w4)) {
                    continue;
                }
                shown++;
                IOLog("PLJ110 WIFI RCIN %s: win%u t%u src=%llx size=2^%u impl=%u trsl=%llx param=%08x (id=%u)\n", when, w, t,
                    ((uint64_t)w1 << 32) | (w0 & 0xfffff000u), ((w0 >> 1) & 0x3f) + 1, w0 & 1,
                    ((uint64_t)w3 << 32) | (w2 & 0xfffff000u), w4, w4 & 0xf);
            }
        }
        if (!shown) {
            IOLog("PLJ110 WIFI RCIN %s: no enabled RC inbound ATR entry (win0/1 t0-t7 all IMPL=0)\n", when);
        }
    }
    IOLog("PLJ110 WIFI RC %s: rc cmd/sta=%08x sec_sta=%08x ep cmd/sta=%08x ep devctl/sta=%08x\n", when,
        plj110_pcie_cfg_rd(m, 0, 0, 0x04), plj110_pcie_cfg_rd(m, 0, 0, 0x1c), plj110_pcie_cfg_rd(m, 1, 0, 0x04),
        plj110_pcie_cfg_rd(m, 1, 0, 0x80 + 0x08));
}
/* 58.txt follow-up (read-only): when does the chip PCIe MAC's pending outbound read (PENDING_ADT R b27:16) appear? */
static void
plj110_wifi_pend(volatile uint32_t *b, volatile uint32_t *mac, const char *when)
{
    volatile uint32_t *pm = b + 0x1d0000 / 4;
    uint32_t pend = pm[0x1d4 / 4];
    IOLog("PLJ110 WIFI PEND %s: pend_adt=%08x (R=%u W=%u) a_adt_slv0=%08x p_adt_win0=%08x dma_pend=%08x r2a_rd_probe=%08x r2a_sts=%08x ep cmd/sta=%08x devsta=%04x rc int_sta=%08x\n",
        when, pend, (pend >> 16) & 0xfff, pend & 0xfff, pm[0x1e0 / 4], pm[0x1d8 / 4], pm[0x1d0 / 4], b[0xd7514 / 4],
        b[0xd750c / 4], plj110_pcie_cfg_rd(mac, 1, 0, 0x04), plj110_pcie_cfg_rd(mac, 1, 0, 0x80 + 0x08) >> 16, mac[0x184 / 4]);
}
struct plj110_wdma {
    volatile uint32_t *bar;
    uint8_t *va;
    uint64_t pa;
    bool nc;                                 /* LK Wi-Fi pool mapped Normal non-cacheable: no cache maintenance */
    unsigned c15, c16, r7;                   /* next TX CPU index; next RX index to read */
    uint8_t seq;
    unsigned events;
};
static void
plj110_wd_wr(plj110_wdma *d, unsigned off, uint32_t v)
{
    d->bar[(PLJ110_WFDMA + off) / 4] = v;
    __asm__ volatile ("dsb sy" ::: "memory");
}
static uint32_t
plj110_wd_rd(plj110_wdma *d, unsigned off)
{
    return d->bar[(PLJ110_WFDMA + off) / 4];
}
static void
plj110_wd_sync(plj110_wdma *d, unsigned off, unsigned len)
{
    __asm__ volatile ("dsb sy" ::: "memory");
    if (!d->nc) {
        flush_dcache64((addr64_t)(d->pa + off), len, 1);
        __asm__ volatile ("dsb sy" ::: "memory");
    }
}
/* 53.txt follow-up (read-only): CONN_HIF_RST and DMASHDL (chip 0x20026000 -> bar 0xd6000) state */
static void
plj110_wd_state(plj110_wdma *d, const char *when)
{
    volatile uint32_t *s = d->bar + 0xd6000 / 4;
    IOLog("PLJ110 WIFI DMASHDL %s: hif_rst=%08x sw_ctrl=%08x opt=%08x page=%08x refill=%08x ctrl_sig=%08x pkt_max=%08x grp0=%08x grp1=%08x qmap0=%08x qmap1=%08x qmap2=%08x qmap3=%08x dbg0=%08x dbg1=%08x rd02=%08x\n",
        when, plj110_wd_rd(d, 0x100), s[0x04 / 4], s[0x08 / 4], s[0x0c / 4], s[0x10 / 4], s[0x18 / 4], s[0x1c / 4],
        s[0x20 / 4], s[0x24 / 4], s[0x60 / 4], s[0x64 / 4], s[0x68 / 4], s[0x6c / 4], s[0xc0 / 4], s[0xc4 / 4], s[0xc8 / 4]);
}
static void
plj110_wd_rx_desc(plj110_wdma *d, unsigned i)
{
    volatile uint32_t *r = (volatile uint32_t *)(void *)(d->va + PLJ110_D_RX7 + i * 16);
    uint64_t b = d->pa + PLJ110_B_RX + i * PLJ110_BUF;
    r[0] = (uint32_t)b;
    r[1] = PLJ110_BUF << 16;                     /* SDLen0 = buffer, DMADONE = 0 */
    r[2] = (uint32_t)(b >> 32) & 0xf;        /* RX: SDPtr1 carries address bits 32..35 */
    r[3] = 0;
}
/* Queue one buffer on TX ring 15 or 16 and wait until DIDX passes it. */
static bool
plj110_wd_tx(plj110_wdma *d, unsigned ring, unsigned boff, unsigned len)
{
    unsigned *cidx = ring == 15 ? &d->c15 : &d->c16;
    unsigned doff = (ring == 15 ? PLJ110_D_TX15 : PLJ110_D_TX16) + *cidx * 16;
    volatile uint32_t *t = (volatile uint32_t *)(void *)(d->va + doff);
    uint64_t b = d->pa + boff;
    t[0] = (uint32_t)b;
    t[1] = ((len & 0x3fffu) << 16) | (1u << 30);  /* SDLen0, LastSec0, DMADONE = 0 */
    t[2] = 0;
    t[3] = (uint32_t)(b >> 32) & 0xf;             /* SDPtr0Ext */
    plj110_wd_sync(d, boff, len);
    plj110_wd_sync(d, doff, 16);
    *cidx = (*cidx + 1) % PLJ110_RING_N;
    plj110_wd_wr(d, 0x308 + ring * 0x10, *cidx);
    uint64_t t0 = mach_absolute_time();
    uint32_t didx;
    while ((didx = plj110_wd_rd(d, 0x30c + ring * 0x10)) != *cidx) {
        if (plj110_ms_since(t0) > 200) {
            IOLog("PLJ110 WIFI DMA: TX%u stuck cidx=%u didx=%u ctrl0=%08x ctrl1=%08x glo=%08x int_sta=%08x\n",
                ring, *cidx, didx, plj110_wd_rd(d, 0x300 + ring * 0x10), plj110_wd_rd(d, 0x304 + ring * 0x10),
                plj110_wd_rd(d, 0x208), plj110_wd_rd(d, 0x200));
            plj110_wifi_rc_diag("stuck");
            plj110_wd_state(d, "stuck");
            unsigned prev = (*cidx + PLJ110_RING_N - 1) % PLJ110_RING_N;
            unsigned poff = (ring == 15 ? PLJ110_D_TX15 : PLJ110_D_TX16) + prev * 16;
            plj110_wd_sync(d, poff & ~63u, 64);
            volatile uint32_t *pd = (volatile uint32_t *)(void *)(d->va + poff);
            plj110_wd_sync(d, boff, 64);
            const uint32_t *pb = (const uint32_t *)(const void *)(d->va + boff);
            IOLog("PLJ110 WIFI DMA: TX%u desc[%u] after stall = %08x %08x %08x %08x (DMADONE=%u len=%u last=%u) buf %08x %08x %08x %08x | %08x %08x %08x %08x %08x\n",
                ring, prev, pd[0], pd[1], pd[2], pd[3], pd[1] >> 31, (pd[1] >> 16) & 0x3fff, (pd[1] >> 30) & 1,
                pb[0], pb[1], pb[2], pb[3], pb[8], pb[9], pb[10], pb[11], pb[17]);
            return false;
        }
        IODelay(5);
    }
    return true;
}
/* Wait for the next RX7 event; copies up to cap bytes, returns the length or -1. */
static int
plj110_wd_rx(plj110_wdma *d, unsigned ms, uint8_t *out, unsigned cap)
{
    unsigned i = d->r7;
    volatile uint32_t *r = (volatile uint32_t *)(void *)(d->va + PLJ110_D_RX7 + i * 16);
    uint64_t t0 = mach_absolute_time();
    for (;;) {
        plj110_wd_sync(d, PLJ110_D_RX7 + (i & ~3u) * 16, 64);
        if (r[1] & (1u << 31)) {
            break;
        }
        if (plj110_ms_since(t0) > ms) {
            static uint64_t no_evt_logs = 0;
            static uint64_t no_evt_diag = 0;
            if (++no_evt_logs <= 4 || !(no_evt_logs & 255)) {
                IOLog("PLJ110 WIFI DMA: no event on RX7[%u] after %u ms (count=%llu): cidx=%u didx=%u glo=%08x int_sta=%08x\n",
                    i, ms, (unsigned long long)no_evt_logs, plj110_wd_rd(d, 0x578), plj110_wd_rd(d, 0x57c),
                    plj110_wd_rd(d, 0x208), plj110_wd_rd(d, 0x200));
            }
            if (ms > 50 && (++no_evt_diag <= 4 || !(no_evt_diag & 31))) {
                plj110_wifi_rc_diag("no event");
            }
            return -1;
        }
        IODelay(20);
    }
    unsigned len = (r[1] >> 16) & 0x3fff;
    plj110_wd_sync(d, PLJ110_B_RX + i * PLJ110_BUF, PLJ110_BUF);
    const uint8_t *p = d->va + PLJ110_B_RX + i * PLJ110_BUF;
    memcpy(out, p, len < cap ? len : cap);
    d->events++;
    d->r7 = (i + 1) % PLJ110_RING_N;
    if ((i & 3) == 3) {                      /* hand back a whole cache line of descriptors */
        for (unsigned k = i - 3; k <= i; k++) {
            plj110_wd_rx_desc(d, k);
        }
        plj110_wd_sync(d, PLJ110_D_RX7 + (i - 3) * 16, 64);
        plj110_wd_wr(d, 0x578, i);
    }
    return (int)len;
}
/*
 * Send init command cid with payload; when evt != 0 wait for that event and copy
 * its payload (after INIT_WIFI_EVENT's 8 bytes) to res. Returns false on any failure.
 */
static bool
plj110_wd_cmd(plj110_wdma *d, uint8_t cid, const void *payload, unsigned plen, uint8_t evt, uint8_t *res, unsigned rcap)
{
    /* 32-byte connac3 TXD + 32-byte INIT_HIF_TX_HEADER (u2TxByteCount, u2PQ_ID,
     * INIT_WIFI_CMD {CID, PktTypeID 0xA0, rsv, SeqNum, u4Reserved,
     * au4D3toD7Rev[5]}) -> payload at 64 (gen4m wlanSendInitSetQueryCmdImpl:
     * cmd + sizeof(INIT_HIF_TX_HEADER) + sizeof(..._PENDING_FOR_HW_32BYTES);
     * mt76 mt76_connac2_mcu_txd is 64 bytes too). 63.txt: with 68 the ROM read
     * PATCH_START {addr,len,mode} 4 bytes late and answered status 14, CID 0. */
    uint8_t *c = d->va + PLJ110_B_CMD;
    unsigned len = 64 + plen;
    memset(c, 0, 64);
    uint32_t dw0 = (len & 0xffffu) | (2u << 23), dw1 = 1u << 14;
    memcpy(c + 0, &dw0, 4);
    memcpy(c + 4, &dw1, 4);
    uint16_t hl = (uint16_t)(len - 32);
    memcpy(c + 32, &hl, 2);
    uint8_t seq = ++d->seq;
    c[36] = cid;
    c[37] = 0xa0;
    c[39] = seq;
    memcpy(c + 64, payload, plen);
    if (!plj110_wd_tx(d, 15, PLJ110_B_CMD, len)) {
        IOLog("PLJ110 WIFI CMD: cid 0x%02x seq %u not consumed\n", cid, seq);
        return false;
    }
    if (!evt) {
        return true;
    }
    uint8_t ev[96];
    /* gen4m wlanSendInitSetQueryCmd waits CFG_DEFAULT_RX_RESPONSE_TIMEOUT (3-10 s).
     * 67.txt: PATCH_FINISH got no event within our former 1 s while the ROM
     * applies the patch; give it 10 s, every other init command 3 s. */
    unsigned wait_ms = (cid == 0x07 || cid == 0x02 || cid == 0x08) ? 10000 : 3000;
    uint64_t tw = mach_absolute_time();
    int n = plj110_wd_rx(d, wait_ms, ev, sizeof ev);
    if (n < 0) {
        IOLog("PLJ110 WIFI CMD: cid 0x%02x seq %u: no event in %u ms (rom_sram=%08x romcode_index=%08x)\n", cid, seq, wait_ms,
            d->bar[0x1ab160 / 4], d->bar[0xc1604 / 4]);
        return false;
    }
    IOLog("PLJ110 WIFI CMD: cid 0x%02x seq %u event after %llu ms\n", cid, seq, plj110_ms_since(tw));
    uint16_t rbc, ptype;
    memcpy(&rbc, ev + 32, 2);
    memcpy(&ptype, ev + 34, 2);
    uint8_t eid = ev[36], eseq = ev[37];
    uint32_t rxd0, rxd1;
    memcpy(&rxd0, ev, 4);
    memcpy(&rxd1, ev + 4, 4);
    IOLog("PLJ110 WIFI CMD: cid 0x%02x seq %u -> event len=%d rxd0=%08x rxd1=%08x bytes=%u type=%04x eid=%u seq=%u data=%02x %02x %02x %02x\n",
        cid, seq, n, rxd0, rxd1, rbc, ptype, eid, eseq,
        ev[40], ev[41], ev[42], ev[43]);
    if (eid != evt || eseq != seq) {
        IOLog("PLJ110 WIFI CMD: expected eid %u seq %u\n", evt, seq);
        return false;
    }
    if (res && rcap) {
        memcpy(res, ev + 40, rcap < sizeof ev - 40 ? rcap : sizeof ev - 40);
    }
    return true;
}
static uint32_t
plj110_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
/* RAM-mode unified command (gen4m asicConnac3xFillUniCmdTxdInfo, struct CONNAC3X_WIFI_UNI_CMD): 32-byte TXD (same
 * DW0/DW1 as init commands: len | PKT_FT CMD 2 << 23, HF COMMAND 1 << 14), then u16 u2Length (= total - 32), u16
 * u2CID, rsv, ucPktTypeID 0xA0, ucFragNum, ucSeqNum, u16 checksum, ucS2DIndex 0, ucOption (b1 UNI_CMD, b2 SET,
 * b0 ACK), 4 rsv -> payload at 48. Events (RX7): 32-byte RXD + WIFI_UNI_EVENT {u16 len incl. this 12-byte header,
 * u16 type, EID, seq, option (b1 UNI_EVENT, b2 unsolicited), rsv, ext EID, rsv2[2], s2d} -> data at 44.
 * Waits for an event with eid == want (and the command's seq unless it is unsolicited), logging and skipping others.
 * Returns the event length (bytes in out) or -1. */
static int
plj110_wd_unicmd(plj110_wdma *d, uint16_t cid, uint8_t opt, const void *payload, unsigned plen, uint8_t want, uint8_t *out,
    unsigned cap, unsigned wait_ms)
{
    uint8_t *c = d->va + PLJ110_B_CMD;
    unsigned len = 48 + plen;
    if (len > 0x1000) return -1;
    memset(c, 0, 48);
    uint32_t dw0 = (len & 0xffffu) | (2u << 23), dw1 = 1u << 14;
    memcpy(c + 0, &dw0, 4);
    memcpy(c + 4, &dw1, 4);
    uint16_t l2 = (uint16_t)(len - 32);
    memcpy(c + 32, &l2, 2);
    memcpy(c + 34, &cid, 2);
    c[37] = 0xa0;
    uint8_t seq = ++d->seq;
    c[39] = seq;
    c[43] = opt;
    memcpy(c + 48, payload, plen);
    if (!plj110_wd_tx(d, 15, PLJ110_B_CMD, len)) {
        IOLog("PLJ110 WIFI UNI: cid 0x%04x seq %u not consumed\n", cid, seq);
        return -1;
    }
    if (!want) {
        return 0;                            /* send only */
    }
    uint64_t tw = mach_absolute_time();
    for (unsigned k = 0; k < 32; k++) {
        unsigned left = plj110_ms_since(tw) >= wait_ms ? 0 : wait_ms - (unsigned)plj110_ms_since(tw);
        int n = plj110_wd_rx(d, left ? left : 1, out, cap);
        if (n < 0) {
            static uint64_t uni_miss_logs = 0;
            if (++uni_miss_logs <= 8 || !(uni_miss_logs & 255)) {
                IOLog("PLJ110 WIFI UNI: cid 0x%04x seq %u: no eid 0x%02x in %u ms (count=%llu)\n",
                    cid, seq, want, wait_ms, (unsigned long long)uni_miss_logs);
            }
            return -1;
        }
        uint16_t elen = 0, etype = 0;
        memcpy(&elen, out + 32, 2);
        memcpy(&etype, out + 34, 2);
        uint8_t eid = out[36], eseq = out[37], eopt = out[38];
        static uint64_t uni_rx_logs = 0;
        if (++uni_rx_logs <= 8 || !(uni_rx_logs & 255)) {
            IOLog("PLJ110 WIFI UNI: cid 0x%04x seq %u -> rx len=%d evt len=%u type=%04x eid=0x%02x seq=%u opt=%02x ext=%02x after %llu ms data=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                cid, seq, n, elen, etype, eid, eseq, eopt, out[40], plj110_ms_since(tw), out[44], out[45], out[46], out[47],
                out[48], out[49], out[50], out[51]);
        }
        if (eid == want && (eseq == seq || (eopt & 4))) {
            return n;
        }
    }
    return -1;
}

/* MAC_CAP (tag 9) geometry; defaults are the MT6653 values read on device
 * (hwBss=4 wmmSet=4 wtbl=32 swBss=6) until the cap query overwrites them.
 * gen4m: P2P-device BSS index = ucSwBssIdNum, its own-mac index =
 * ucHwBssIdNum (nicCfgChipCapMacCap / cnmGetBssInfoAndInit). */
static uint8_t plj110_cap_hw_bss = 4, plj110_cap_sw_bss = 6, plj110_cap_wtbl = 32, plj110_cap_wmm_set = 4;
/* gen4m nicUniCmdNicCapability / wlanQueryNicCapabilityV2: UNI_CMD_ID_CHIP_CONFIG 0x0E, query (opt UNI_CMD b1),
 * payload {4 rsv, TLV tag UNI_CMD_CHIP_CONFIG_TAG_NIC_CAPABILITY 3, len 4}; answer UNI_EVENT_ID_CHIP_CAPABILITY 0x43:
 * {u16 u2TotalElementNum, 2 pad} + TLVs {u16 tag, u16 len incl. 4-byte header} (TAG_CAP_*: 0 TX_RESOURCE,
 * 1 EFUSE ADDR, 5 HW_VERSION, 6 SW_VERSION, 7 MAC_ADDR, 8 PHY_CAP, 9 MAC_CAP, 0x14 ADIE_VERSION, ...). */
static bool
plj110_wifi_nic_cap(plj110_wdma *d)
{
    static uint8_t ev[2048];
    uint8_t pl[8] = { 0, 0, 0, 0, 3, 0, 4, 0 };
    int n = plj110_wd_unicmd(d, 0x0e, 0x02, pl, sizeof pl, 0x43, ev, sizeof ev, 3000);
    if (n < 48) {
        IOLog("PLJ110 WIFI CAP: NIC capability query FAILED\n");
        return false;
    }
    uint16_t elen, num;
    memcpy(&elen, ev + 32, 2);
    memcpy(&num, ev + 44, 2);
    unsigned end = 32 + (unsigned)elen;
    if (end > (unsigned)n) end = (unsigned)n;
    IOLog("PLJ110 WIFI CAP: NIC capability event %u B, %u elements\n", elen, num);
    unsigned off = 48, shown = 0;
    while (off + 4 <= end && shown < 48) {
        uint16_t tag, tl;
        memcpy(&tag, ev + off, 2);
        memcpy(&tl, ev + off + 2, 2);
        if (tl < 4 || off + tl > end) {
            IOLog("PLJ110 WIFI CAP: bad TLV tag %u len %u at %u\n", tag, tl, off);
            break;
        }
        const uint8_t *v = ev + off + 4;
        unsigned vl = tl - 4u;
        if (tag == 9 && vl >= 4) {
            plj110_cap_hw_bss = v[0]; plj110_cap_wmm_set = v[1]; plj110_cap_wtbl = v[2]; plj110_cap_sw_bss = v[3];
            IOLog("PLJ110 WIFI CAP: MAC_CAP hwBss=%u wmmSet=%u wtbl=%u swBss=%u\n", v[0], v[1], v[2], v[3]);
        } else if (tag == 7 && vl >= 6) {
            IOLog("PLJ110 WIFI CAP: tag 7 MAC_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n", v[0], v[1], v[2], v[3], v[4], v[5]);
        } else {
            uint32_t w[6] = {};
            memcpy(w, v, vl < sizeof w ? vl : sizeof w);
            IOLog("PLJ110 WIFI CAP: tag 0x%02x len %u: %08x %08x %08x %08x %08x %08x\n", tag, vl, w[0], w[1], w[2], w[3],
                w[4], w[5]);
        }
        off += tl;
        shown++;
    }
    return true;
}

/* ---------------- real radio (plj110_wifi_real=1): keeps the MT6653 up and serves scans ----------------
 * RX7 without waiting (no "no event" diagnostics). */
static int
plj110_wd_rx7_try(plj110_wdma *d, uint8_t *out, unsigned cap)
{
    unsigned i = d->r7;
    volatile uint32_t *r = (volatile uint32_t *)(void *)(d->va + PLJ110_D_RX7 + i * 16);
    plj110_wd_sync(d, PLJ110_D_RX7 + (i & ~3u) * 16, 64);
    if (!(r[1] & (1u << 31))) {
        return -1;
    }
    return plj110_wd_rx(d, 1, out, cap);
}

/* HW RX rings 4..6 (= gen4m RX_RING_DATA0..2, mt6653RxRingSwIdx2HwIdx: band 0 / band 1 / band 2 RX data): each
 * 32 x 2 KiB in the LK wifi pool after the first 64 KiB (0x11000 per ring). Ring regs WFDMA 0x500 + n*0x10: base,
 * cnt | addr[35:32] << 16, cidx, didx. rev252cm2: rings 5 and 6 too (96.txt: associated on 5 GHz with DBDC on =
 * band 1, every TX ok, rx 0: band-1 data goes to ring 5, which had no descriptors; after leave/rejoin RX7 stalled).
 * plj110_r4_try/plj110_r4_done serve the three rings round robin; done() completes the ring try() returned from. */
#define PLJ110_R4_N 32u
#define PLJ110_RXD_RINGS 3u
#define PLJ110_R4_PA (PLJ110_WIFI_RSV_PA + 0x10000ULL)
#define PLJ110_R4_SIZE 0x11000u
static uint8_t *plj110_rxr_va[PLJ110_RXD_RINGS];
static unsigned plj110_rxr_i[PLJ110_RXD_RINGS];
static unsigned plj110_rxr_cur, plj110_rxr_next;
static unsigned plj110_rxr_count[PLJ110_RXD_RINGS];
static inline uint64_t plj110_rxr_pa(unsigned k) { return PLJ110_R4_PA + (uint64_t)k * PLJ110_R4_SIZE; }
static void
plj110_rxr_desc(unsigned k, unsigned i)
{
    volatile uint32_t *r = (volatile uint32_t *)(void *)(plj110_rxr_va[k] + i * 16);
    uint64_t b = plj110_rxr_pa(k) + 0x1000 + i * PLJ110_BUF;
    r[0] = (uint32_t)b;
    r[1] = PLJ110_BUF << 16;
    r[2] = (uint32_t)(b >> 32) & 0xf;
    r[3] = 0;
}
static bool
plj110_r4_setup(plj110_wdma *d)
{
    for (unsigned k = 0; k < PLJ110_RXD_RINGS; k++) {
        if (!plj110_rxr_va[k]) plj110_rxr_va[k] = (uint8_t *)ml_io_map_wcomb((vm_offset_t)plj110_rxr_pa(k), PLJ110_R4_SIZE);
        if (!plj110_rxr_va[k]) {
            IOLog("PLJ110 WIFI RADIO: RX%u map failed\n", 4 + k);
            return false;
        }
        memset(plj110_rxr_va[k], 0, 0x1000);
        for (unsigned i = 0; i < PLJ110_R4_N; i++) plj110_rxr_desc(k, i);
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    for (unsigned k = 0; k < PLJ110_RXD_RINGS; k++) {
        unsigned ring = 4 + k, rb = 0x500 + ring * 0x10;
        uint64_t pa = plj110_rxr_pa(k);
        plj110_wd_wr(d, 0x280, 1u << ring);                           /* RST_DRX_PTR */
        plj110_wd_wr(d, rb, (uint32_t)pa);
        plj110_wd_wr(d, rb + 4, PLJ110_R4_N | (uint32_t)((pa >> 32) & 0xf) << 16);
        plj110_wd_wr(d, rb + 8, PLJ110_R4_N - 1);
        plj110_rxr_i[k] = 0;
        IOLog("PLJ110 WIFI RADIO: RX%u ring %08x/%08x cidx=%u didx=%u\n", ring, plj110_wd_rd(d, rb), plj110_wd_rd(d, rb + 4),
            plj110_wd_rd(d, rb + 8), plj110_wd_rd(d, rb + 12));
    }
    plj110_rxr_cur = plj110_rxr_next = 0;
    return true;
}
/* Next packet from RX4..6 (round robin) or -1. */
static int
plj110_r4_try(plj110_wdma *d, const uint8_t **pkt)
{
    (void)d;
    __asm__ volatile ("dsb sy" ::: "memory");
    for (unsigned j = 0; j < PLJ110_RXD_RINGS; j++) {
        unsigned k = (plj110_rxr_next + j) % PLJ110_RXD_RINGS;
        unsigned i = plj110_rxr_i[k];
        volatile uint32_t *r = (volatile uint32_t *)(void *)(plj110_rxr_va[k] + i * 16);
        if (!(r[1] & (1u << 31))) continue;
        unsigned len = (r[1] >> 16) & 0x3fff;
        *pkt = plj110_rxr_va[k] + 0x1000 + i * PLJ110_BUF;
        plj110_rxr_cur = k;
        if (plj110_rxr_count[k]++ == 0) IOLog("PLJ110 WIFI RADIO: first packet on RX%u (len %u)\n", 4 + k, len);
        return (int)(len > PLJ110_BUF ? PLJ110_BUF : len);
    }
    return -1;
}
static void
plj110_r4_done(plj110_wdma *d)
{
    unsigned k = plj110_rxr_cur;
    unsigned i = plj110_rxr_i[k];
    plj110_rxr_desc(k, i);
    __asm__ volatile ("dsb sy" ::: "memory");
    plj110_wd_wr(d, 0x500 + (4 + k) * 0x10 + 8, i);
    plj110_rxr_i[k] = (i + 1) % PLJ110_R4_N;
    plj110_rxr_next = (k + 1) % PLJ110_RXD_RINGS;
}

/* Find an 802.11 beacon / probe response inside an RX packet (RXD length varies with the RXD groups, so search
 * the first 160 bytes for a mgmt header whose fixed fields and SSID element are consistent) and add it. */
#include "plj110_awdl_rx.h"
static bool plj110_rx_awdl_data(const uint8_t *p, unsigned n);
#include "plj110_awdl_tx.h"
static struct plj110_awdl_rx_counters plj110_awdl_rx_c;
static unsigned plj110_awdl_rx_logs;
/* Learned AWDL peer (first/strongest sync source): the RX probe used
 * to only count PSF/MIF, so nothing ever armed ROC with real
 * sequences, adopted a master, or filled election/service TLVs.
 * plj110_awdl_learn() (defined after the ROC/TX glue) consumes the
 * parsed hit; scan_take calls it for every AWDL action frame. */
struct plj110_awdl_peer {
    bool     valid;
    uint8_t  mac[6];
    uint8_t  master[6];
    uint8_t  master_channel;
    uint8_t  seq[16];            /* peer EAW chanseq */
    uint8_t  local_seq[16];      /* our advertised seq, masked to peer */
    uint8_t  distance;
    uint32_t master_metric;
    uint32_t self_metric;        /* peer's own metric */
    uint16_t sui;
    uint32_t bitmask;
    uint64_t anchor_us;          /* peer AW-seq-0 phase estimate */
    uint64_t last_seen_us;
    uint32_t frames;
};
static struct plj110_awdl_peer plj110_awdl_peer;
static void plj110_awdl_learn(const struct plj110_awdl_rx_hit *hit);
/* AWDL RX probe: open the firmware action-frame RX filter (gen4m
 * PARAM_PACKET_FILTER_ACTION_FRAME via BAND_CONFIG tag 2, band ALL).
 * Without this bit MT6653 may never deliver broadcast action frames
 * outside a P2P role; beacons already arrive, action is the question.
 * Default on with AWDL; plj110_awdl=0 skips. Failure is non-fatal. */
static void
plj110_awdl_rx_filter_on(plj110_wdma *d)
{
    if (plj110_arg("plj110_awdl", 1) != 1) return;
    uint8_t pl[12];
    unsigned n = plj110_awdl_rx_filter_payload(pl, sizeof pl, PLJ110_RXF_AWDL_PROBE);
    static uint8_t ev[256];
    int r = plj110_wd_unicmd(d, PLJ110_AWDL_BAND_CONFIG_CMD, 0x07, pl, n, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 AWDL RX: action-frame RX filter %08x -> %s\n", PLJ110_RXF_AWDL_PROBE,
          r > 0 ? "answered" : "NO CMD_RESULT");
}
static unsigned plj110_scan_frames, plj110_scan_bcn;
/* rev252bw: probe responses (fc 0x50) apart from beacons. A probe response answers the firmware's probe request, so
 * any at all proves our radio transmits on air (86.txt: Auth got MPDU_ERROR, no ACK, 15 tries). */
static unsigned plj110_scan_presp;
static uint8_t plj110_scan_presp_da[6];
static unsigned plj110_scan_dumps;
static void
plj110_scan_take(const uint8_t *p, unsigned n)
{
    if (plj110_rx_awdl_data(p, n)) return;   /* AWDL peer data -> awdl0, not a beacon */
    {   /* AWDL action-frame probe: counts every packet scan_take sees
         * (scan RX4/RX7 + connected RX4-other). PSF/MIF are broadcast
         * DA + AWDL BSSID; see plj110_awdl_rx.h for outcome reading. */
        struct plj110_awdl_rx_hit hit;
        bool found = plj110_awdl_rx_probe(p, n, nullptr, &hit);
        plj110_awdl_rx_count(&plj110_awdl_rx_c, found ? &hit : nullptr);
        if (found && hit.awdl) plj110_awdl_learn(&hit);
        if (found && hit.awdl && plj110_awdl_rx_logs < 16) {
            plj110_awdl_rx_logs++;
            IOLog("PLJ110 AWDL RX: PSF/MIF subtype %u ver %u from %02x:%02x:%02x:%02x:%02x:%02x "
                  "sync=%u svc=%u elect=%u tlvs=%u master_ch=%u dist=%u sui=%u bitmask=0x%x "
                  "seq0=%u,%u,%u,%u (awdl %u, action %u, pkts %u)\n",
                  hit.subtype, hit.version, hit.sa[0], hit.sa[1], hit.sa[2], hit.sa[3],
                  hit.sa[4], hit.sa[5], hit.has_sync_tlv, hit.has_service_tlv,
                  hit.has_election_tlv, hit.tlv_count, hit.sync_master_channel,
                  hit.elect_distance, hit.service_sui, hit.service_bitmask,
                  hit.sync_seq[0], hit.sync_seq[1], hit.sync_seq[2], hit.sync_seq[3],
                  plj110_awdl_rx_c.awdl, plj110_awdl_rx_c.action_any, plj110_awdl_rx_c.packets);
        }
    }
    plj110_scan_frames++;
    if (plj110_scan_frames <= 2 && plj110_scan_dumps < 6) {         /* rev252ca: what rx4 carries (89: 40 frames, 0 beacons) */
        plj110_scan_dumps++;
        uint32_t w[24] = {};
        memcpy(w, p, n < sizeof w ? n : sizeof w);
        IOLog("PLJ110 WIFI RX4: len %u: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n"
              "PLJ110 WIFI RX4:   +64 %08x %08x %08x %08x %08x %08x %08x %08x\n", n, w[0], w[1], w[2], w[3], w[4], w[5],
              w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15], w[16], w[17], w[18], w[19], w[20],
              w[21], w[22], w[23]);
    }
    for (unsigned o = 16; o + 24 + 12 + 2 <= n && o <= 160; o += 2) {
        uint8_t fc = p[o];
        if ((fc != 0x80 && fc != 0x50) || p[o + 1] != 0) continue;
        const uint8_t *body = p + o + 24;
        unsigned blen = n - o - 24;
        if (body[12] != 0 || body[13] > 32 || 14u + body[13] > blen) continue;   /* SSID element first */
        uint16_t bint, caps;
        memcpy(&bint, body + 8, 2);
        memcpy(&caps, body + 10, 2);
        if (bint == 0 || bint > 10000) continue;
        plj110_scan_bcn++;
        if (fc == 0x50) { if (!plj110_scan_presp) memcpy(plj110_scan_presp_da, p + o + 4, 6); plj110_scan_presp++; }
        const uint8_t *bssid = p + o + 16;
        unsigned ielen = blen - 12;
        uint8_t ch = 0;
        for (unsigned q = 0; q + 2 <= ielen; ) {
            uint8_t id = body[12 + q], l = body[12 + q + 1];
            if (q + 2u + l > ielen) break;
            if (id == 3 && l >= 1) ch = body[12 + q + 2];
            q += 2u + l;
        }
        using namespace plj110wifi::fake;
        IOLockLock(lock);
        unsigned k = 0;
        while (k < rcount && memcmp(rbss[k].bssid, bssid, 6)) k++;
        if (k == rcount && rcount < 32) rcount++;
        if (k < rcount) {
            plj110wifi::bss_info &b = rbss[k];
            memset(&b, 0, sizeof b);
            memcpy(b.bssid, bssid, 6);
            b.ssid_len = body[13];
            memcpy(b.ssid, body + 14, b.ssid_len);
            b.freq_mhz = ch == 0 ? 0 : ch <= 14 ? (ch == 14 ? 2484u : 2407u + 5u * ch) : 5000u + 5u * ch;
            b.signal_dbm = -55;          /* RCPI not decoded yet */
            b.caps = caps;
            b.beacon_int = bint;
            b.ie_len = (uint16_t)(ielen < sizeof b.ie ? ielen : sizeof b.ie);
            memcpy(b.ie, body + 12, b.ie_len);
        }
        IOLockUnlock(lock);
        return;
    }
}

/* rev252cb: gen4m rlmDomainSendCmd (non single-SKU path, as Android's log shows rlmDomainGetDomainInfo and the
 * passive-scan hook): first the passive-scan table (arSupportedRegDomains_Passive default entry: 52-64 and 100-144
 * passive), then the domain (NVRAM ucRegChannelListMap 0 = by country code, country 0 -> the default group:
 * 2.4 GHz 1-13, 36-48, 52-64 DFS, 100-144 DFS, 149-177; 6 GHz sub-bands skipped). Each is
 * UNI_CMD_ID_SET_DOMAIN_INFO 0x15 {u32 country, bw2g CONFIG_BW_20M 1, bw5g CONFIG_BW_20_40M 0, bw6g, reg cat}
 * + tag SUBBAND 1 {u2Length 72, u2IsSetPassiveScan, rsv, num 8} + 8 x {class, band, span, first, num, dfs, rsv2}.
 * Spans: CHNL_SPAN_5 1, CHNL_SPAN_20 4; bands 1 = 2.4, 2 = 5 GHz. ACK requested to see the CMD_RESULT. */
static void
plj110_radio_domain(plj110_wdma *d)
{
    static const uint8_t passive[8][6] = {
        { 81, 1, 1, 1, 0, 0 }, { 82, 1, 1, 14, 0, 0 }, { 115, 2, 4, 36, 0, 0 }, { 118, 2, 4, 52, 4, 1 },
        { 121, 2, 4, 100, 12, 1 }, { 125, 2, 4, 149, 0, 0 }, {}, {} };
    static const uint8_t domain[8][6] = {
        { 81, 1, 1, 1, 13, 0 }, { 115, 2, 4, 36, 4, 0 }, { 118, 2, 4, 52, 4, 1 }, { 121, 2, 4, 100, 12, 1 },
        { 125, 2, 4, 149, 8, 0 }, {}, {}, {} };
    static uint8_t ev[256];
    for (int pass = 1; pass >= 0; pass--) {
        uint8_t pl[8 + 8 + 64] = {};
        pl[4] = 1; pl[5] = 0; pl[6] = 0; pl[7] = 0;            /* country 0, bw2g 20M, bw5g 20/40, bw6g, cat NULL */
        uint8_t *t = pl + 8;
        t[0] = 1; t[2] = 72;                                    /* tag SUBBAND, length incl. header */
        t[4] = (uint8_t)pass; t[7] = 8;                         /* u2IsSetPassiveScan, ucSubBandNum */
        const uint8_t (*tab)[6] = pass ? passive : domain;
        for (int i = 0; i < 8; i++) memcpy(t + 8 + i * 8, tab[i], 6);
        int n = plj110_wd_unicmd(d, 0x15, 0x07, pl, sizeof pl, 0x01, ev, sizeof ev, 1000);
        IOLog("PLJ110 WIFI DOMAIN: %s table -> %s (result %02x %02x %02x %02x %02x %02x %02x %02x)\n",
              pass ? "passive-scan" : "domain", n > 0 ? "answered" : "NO CMD_RESULT", n > 0 ? ev[44] : 0,
              n > 0 ? ev[45] : 0, n > 0 ? ev[46] : 0, n > 0 ? ev[47] : 0, n > 0 ? ev[48] : 0, n > 0 ? ev[49] : 0,
              n > 0 ? ev[50] : 0, n > 0 ? ev[51] : 0);
    }
}

/* rev252bz: the device NVRAM (TX power / calibration / front-end settings) as gen4m wlanLoadManufactureData sends
 * it on MT6653 (is_support_nvram_fragment): 37 fragments (generated table), each UNI_CMD_ID_NVRAM_SETTINGS 0x2E
 * {4 pad, tag FRAGMENT 0 len 1504, CMD_NVRAM_FRAGMENT 1500 B = fragment bytes then zeros}. We never sent it before:
 * 86/87 showed TX attempted (TX_DONE MPDU_ERROR x15) but never heard (no ACK, no probe responses). ACK requested
 * so each fragment's CMD_RESULT is visible. Boot-arg plj110_wifi_nvram=0 skips it. */
static void
plj110_radio_nvram(plj110_wdma *d)
{
#if PLJ110_WIFI_NVRAM_PRESENT
    int on = 1;
    PE_parse_boot_argn("plj110_wifi_nvram", &on, sizeof(on));
    if (!on) { IOLog("PLJ110 WIFI NVRAM: skipped (plj110_wifi_nvram=0)\n"); return; }
    static uint8_t pl[4 + 4 + 1500];
    static uint8_t ev[512];
    const unsigned count = sizeof plj110_wifi_nvram_frag / sizeof plj110_wifi_nvram_frag[0];
    unsigned answered = 0, bad = 0;
    for (unsigned i = 0; i < count; i++) {
        const unsigned off = plj110_wifi_nvram_frag[i][0], len = plj110_wifi_nvram_frag[i][1];
        if (off + len > sizeof plj110_wifi_nvram || len > 1500) { bad++; continue; }
        memset(pl, 0, sizeof pl);
        pl[4] = 0; pl[6] = (uint8_t)((4 + 1500) & 0xff); pl[7] = (uint8_t)((4 + 1500) >> 8);   /* tag 0, len 1504 */
        memcpy(pl + 8, plj110_wifi_nvram + off, len);
        int n = plj110_wd_unicmd(d, 0x2e, 0x07, pl, sizeof pl, 0x01, ev, sizeof ev, 1000);
        if (n > 0) answered++;
        if (n <= 0 || i < 2 || i + 1 == count)
            IOLog("PLJ110 WIFI NVRAM: fragment %u/%u off %u len %u id %u -> %s (result %02x %02x %02x %02x %02x %02x %02x %02x)\n",
                  i + 1, count, off, len, plj110_wifi_nvram_frag[i][2], n > 0 ? "answered" : "NO CMD_RESULT",
                  n > 0 ? ev[44] : 0, n > 0 ? ev[45] : 0, n > 0 ? ev[46] : 0, n > 0 ? ev[47] : 0,
                  n > 0 ? ev[48] : 0, n > 0 ? ev[49] : 0, n > 0 ? ev[50] : 0, n > 0 ? ev[51] : 0);
    }
    IOLog("PLJ110 WIFI NVRAM: %u/%u fragments answered, %u bad, %u B, sha256 %.16s\n", answered, count, bad,
          (unsigned)sizeof plj110_wifi_nvram, PLJ110_WIFI_NVRAM_SHA256);
#else
    (void)d;
    IOLog("PLJ110 WIFI NVRAM: not embedded (no .local/plj110/wifi-nvram/WIFI at build time)\n");
#endif
}

/* gen4m nicUniCmdBssActivateCtrl for wlan0 as Android logs it: DevInfo[OMAC=0, DBDC=255], BssInfo0[DBDC=255,
 * OMAC=0, WMM=3, ConnType=65537, ConnState=1, BcIdx=0, PhyMode=0, DTIM=0] + MLD tag (OwnMldId 32, link 0). */
static void
plj110_radio_activate(plj110_wdma *d, const uint8_t mac[6])
{
    static uint8_t ev[2048];
    uint8_t dev[16] = { 0, 0xff, 0, 0,  0, 0, 12, 0,  1, 0 };
    memcpy(dev + 10, mac, 6);
    int n = plj110_wd_unicmd(d, 0x01, 0x07, dev, sizeof dev, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI RADIO: DEVINFO active -> %s\n", n > 0 ? "answered" : "no CMD_RESULT");
    uint8_t bss[4 + 32 + 20] = {};
    uint8_t *b = bss + 4;                                          /* BASIC tag */
    b[0] = 0; b[2] = 32;
    b[4] = 1; b[5] = 0; b[6] = 0; b[7] = 0xff;                     /* active, omac, hw bss, dbdc auto */
    uint32_t ct = 65537;
    memcpy(b + 8, &ct, 4);
    b[12] = 1; b[13] = 3;                                          /* conn state, wmm */
    uint16_t sta = 0xfe;
    memcpy(b + 26, &sta, 2);                                       /* u2StaRecIdxOfAP (24 dtim, 25 phymode) */
    uint8_t *m = bss + 36;                                         /* MLD tag 0x1a */
    m[0] = 0x1a; m[2] = 20;
    m[4] = 0xff; m[5] = 32;
    memcpy(m + 6, mac, 6);
    m[12] = 0xff; m[13] = 0xff;
    n = plj110_wd_unicmd(d, 0x02, 0x07, bss, sizeof bss, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI RADIO: BSSINFO basic+mld -> %s\n", n > 0 ? "answered" : "no CMD_RESULT");
}

/* AWDL second BSS: a P2P-device BSS exactly as gen4m brings one up
 * (p2pDevFsmInit -> cnmGetBssInfoAndInit(P2P, fgIsP2pDevice) ->
 * nicActivateNetworkEx -> nicUniCmdBssActivateCtrl), because the MT6653
 * firmware has no native AWDL and this is the BSS the software AWDL stack
 * (ROC windows + action frames, separate lines) transmits from.
 *   BssIndex = ucSwBssIdNum (6), OwnMacIdx = ucHwBssIdNum (4),
 *   DEVINFO dbdc = ENUM_BAND_ALL 0xfe (P2P-dev special case; AIS uses
 *   AUTO 0xff), BSSINFO dbdc = AUTO, ConnType = CONNECTION_P2P_DEVICE
 *   (NETWORK_P2P = BIT(17)), WMM = MAX_HW_WMM_INDEX (wmmSet-1 = 3),
 *   BSSID = own (AWDL) MAC, OwnMldId = 32 + BssIndex, group/remap/link
 *   = 0xff. BcMcWlanidx: gen4m allocates a WTBL BC entry
 *   (secPrivacySeekForBcEntry); BSS0 owns widx 0 and the join STAREC is
 *   widx 1, so this BSS takes widx 2 (no STAREC is created for it yet;
 *   firmware acceptance of the index is part of device verification).
 * Activation order is DEVINFO then BSSINFO, as gen4m. Default on with
 * the awdl0 surface; plj110_awdl=0 skips it. Failure is logged, never fatal
 * to the station BSS. */
static uint8_t plj110_awdl_bss_idx, plj110_awdl_omac, plj110_awdl_bc_widx = 2;
static bool plj110_awdl_bss_active;
static void
plj110_radio_activate_awdl(plj110_wdma *d, const uint8_t mac[6])
{
    if (plj110_arg("plj110_awdl", 1) != 1) return;
    uint8_t awdl_mac[6];
    memcpy(awdl_mac, plj110wifi::gAwdlMac, 6);
    if (!(awdl_mac[0] | awdl_mac[1] | awdl_mac[2] | awdl_mac[3] | awdl_mac[4] | awdl_mac[5])) {
        memcpy(awdl_mac, mac, 6); awdl_mac[0] |= 0x02; awdl_mac[5] ^= 0x01;   /* same derivation as awdl_create_if */
    }
    plj110_awdl_bss_idx = plj110_cap_sw_bss;
    plj110_awdl_omac = plj110_cap_hw_bss;
    static uint8_t ev[2048];
    uint8_t dev[16] = { plj110_awdl_omac, 0xfe, 0, 0,  0, 0, 12, 0,  1, 0 };
    memcpy(dev + 10, awdl_mac, 6);
    int n = plj110_wd_unicmd(d, 0x01, 0x07, dev, sizeof dev, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 AWDL BSS: DEVINFO omac=%u dbdc=all mac=%02x:%02x:%02x:%02x:%02x:%02x -> %s\n",
        plj110_awdl_omac, awdl_mac[0], awdl_mac[1], awdl_mac[2], awdl_mac[3], awdl_mac[4], awdl_mac[5],
        n > 0 ? "answered" : "no CMD_RESULT");
    uint8_t bss[4 + 32 + 20] = {};
    bss[0] = plj110_awdl_bss_idx;
    uint8_t *b = bss + 4;                                          /* BASIC tag */
    b[0] = 0; b[2] = 32;
    b[4] = 1; b[5] = plj110_awdl_omac; b[6] = plj110_awdl_omac; b[7] = 0xff;
    uint32_t ct = 1u << 17;                                        /* CONNECTION_P2P_DEVICE */
    memcpy(b + 8, &ct, 4);
    b[12] = 0;                                                     /* ConnState disconnected (device BSS) */
    b[13] = plj110_cap_wmm_set ? (uint8_t)(plj110_cap_wmm_set - 1) : 0;   /* MAX_HW_WMM_INDEX */
    memcpy(b + 14, awdl_mac, 6);                                   /* BSSID = own MAC */
    uint16_t bc = plj110_awdl_bc_widx;
    memcpy(b + 20, &bc, 2);
    uint16_t sta = 0xfe;
    memcpy(b + 26, &sta, 2);                                       /* u2StaRecIdxOfAP = NOT_FOUND */
    uint8_t *m = bss + 36;                                         /* MLD tag 0x1a */
    m[0] = 0x1a; m[2] = 20;
    m[4] = 0xff; m[5] = (uint8_t)(32 + plj110_awdl_bss_idx);
    memcpy(m + 6, awdl_mac, 6);
    m[12] = 0xff; m[13] = 0xff;
    n = plj110_wd_unicmd(d, 0x02, 0x07, bss, sizeof bss, 0x01, ev, sizeof ev, 1000);
    plj110_awdl_bss_active = n > 0;
    IOLog("PLJ110 AWDL BSS: BSSINFO idx=%u omac=%u connType=P2P_DEVICE bcWidx=%u ownMldId=%u -> %s\n",
        plj110_awdl_bss_idx, plj110_awdl_omac, plj110_awdl_bc_widx, 32 + plj110_awdl_bss_idx,
        n > 0 ? "answered" : "no CMD_RESULT");
}


/* ROC timer glue: executes plj110_awdl_roc.h plans on the radio loop thread.
 * Root cause this exists: the scheduler header was pure logic with no
 * timer, so no CNM ROC request was ever sent and awdl0 had no airtime.
 * The glue deliberately runs on the radio loop, not a thread_call: the
 * loop owns the unicmd command buffer and RX rings, and a second thread
 * issuing unicmd would race scan/join/data event consumption. The loop
 * sleep deadline is capped at the next request/abort instant instead.
 * Grant wait is the same bounded unicmd pattern as the join privilege
 * (wait <= 16 ms, once per window); a late/denied/no grant aborts at
 * once so firmware never holds a stale privilege into the next slot.
 * Arming: the sync/chanseq line calls plj110_awdl_roc_arm() with learned
 * local/peer sequences. Until then, while awdl0 is up, a probe sequence
 * (slot 0 = ch149 only, ~16 ms per 262 ms period) proves ROC
 * grant/abort on device without claiming peer sync. plj110_awdl=0 disables.
 * Scan/join preempts: a pending scan/join aborts any held window first,
 * so ROC privilege never fights the scan channel list. */
// PLJ110_AWDL_ROC_GLUE_BEGIN
#include "plj110_awdl_roc.h"
#define PLJ110_AWDL_ROC_TOKEN 0xa1u   /* join privilege uses token 3 on BSS0 */
static struct plj110_awdl_roc_cfg plj110_roc_cfg;
static struct plj110_awdl_roc_plan plj110_roc_plan;
static struct plj110_awdl_roc_stats plj110_roc_stats;
static bool plj110_roc_armed;         /* real sequences from the sync line */
static bool plj110_roc_probe;         /* default ch149 probe while awdl0 up */
static bool plj110_roc_in_window;     /* ROC grant held; abort owed */
static bool plj110_roc_on_chan;       /* STA already on channel; no ROC held */
/* Data-plane gate (defined with the data plane below): the ROC glue
 * is the only writer. It was previously never set anywhere, so the
 * awdl0 TX queue always expired unsent despite granted windows. */
extern volatile bool plj110_awdl_window_open;
static uint8_t plj110_awdl_tgid;
static void plj110_awdl_gate(bool open, uint8_t channel, uint8_t dbdc)
{
    plj110_awdl_tgid = dbdc <= 1 ? dbdc : (channel > 14 ? 1 : 0);
    plj110_awdl_window_open = open;
}
static uint8_t plj110_roc_dbdc = 0xff;
static unsigned plj110_roc_logs;
static uint32_t plj110_roc_aborts, plj110_roc_late_aborts, plj110_roc_no_grant;

static uint64_t
plj110_roc_now_us(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

static void
plj110_roc_send_abort(plj110_wdma *d, const char *why)
{
    uint8_t pl[PLJ110_AWDL_ROC_ABORT_LEN];
    plj110_awdl_roc_build_abort(&plj110_roc_cfg, pl);
    int n = plj110_wd_unicmd(d, PLJ110_AWDL_CNM_CMD, 0x06, pl, sizeof pl, 0, nullptr, 0, 0);
    plj110_roc_aborts++;
    plj110_roc_in_window = false;
    plj110_awdl_gate(false, plj110_roc_plan.channel, 0xff);
    if (plj110_roc_logs < 16) {
        plj110_roc_logs++;
        IOLog("PLJ110 AWDL ROC: abort ch%u (%s) %s; planned=%u granted=%u missed=%u denied=%u aborts=%u\n",
            plj110_roc_plan.channel, why, n == 0 ? "sent" : "not consumed",
            plj110_roc_stats.windows_planned, plj110_roc_stats.windows_granted,
            plj110_roc_stats.windows_missed_late, plj110_roc_stats.windows_denied, plj110_roc_aborts);
    }
}

/* Sync/chanseq line entry: learned local/peer sequences + anchor. */
static void
plj110_awdl_roc_arm(const uint8_t local_seq[PLJ110_AWDL_SEQ_LEN],
    const uint8_t peer_seq[PLJ110_AWDL_SEQ_LEN], uint64_t anchor_us, uint32_t slot_us)
{
    memset(&plj110_roc_cfg, 0, sizeof plj110_roc_cfg);
    memcpy(plj110_roc_cfg.local_seq, local_seq, PLJ110_AWDL_SEQ_LEN);
    memcpy(plj110_roc_cfg.peer_seq, peer_seq, PLJ110_AWDL_SEQ_LEN);
    plj110_roc_cfg.anchor_us = anchor_us;
    plj110_roc_cfg.slot_us = slot_us;
    plj110_roc_cfg.guard_us = 1000;
    plj110_roc_cfg.max_roc_us = slot_us ? slot_us : 65536;  /* one EAW max */
    plj110_roc_armed = true;
    plj110_roc_probe = false;
    IOLog("PLJ110 AWDL ROC: armed with learned sequences slot_us=%u\n",
        slot_us ? slot_us : PLJ110_AWDL_SLOT_US);
}

static void
plj110_awdl_roc_disarm(plj110_wdma *d)
{
    if (plj110_roc_in_window) plj110_roc_send_abort(d, "disarm");
    plj110_roc_armed = plj110_roc_probe = plj110_roc_on_chan = false;
    plj110_awdl_gate(false, 0, 0xff);
}

/* Action-TX line entry: true only inside a granted/on-channel window. */
static bool
plj110_awdl_roc_airtime(uint8_t *channel_out, uint8_t *dbdc_out)
{
    if (!plj110_roc_in_window && !plj110_roc_on_chan) return false;
    if (plj110_roc_now_us() >= plj110_roc_plan.abort_at_us) return false;
    if (channel_out) *channel_out = plj110_roc_plan.channel;
    if (dbdc_out) *dbdc_out = plj110_roc_dbdc;
    return true;
}

/* Next instant the radio loop must wake for ROC, 0 = no deadline. */
static uint64_t
plj110_awdl_roc_next_deadline_us(void)
{
    if (!plj110_roc_armed && !plj110_roc_probe) return 0;
    if (plj110_roc_in_window || plj110_roc_on_chan) return plj110_roc_plan.abort_at_us;
    if (plj110_roc_plan.action != PLJ110_AWDL_ROC_NONE) return plj110_roc_plan.request_at_us;
    return 0;
}

static void
plj110_awdl_roc_tick(plj110_wdma *d, uint8_t sta_channel, bool radio_busy)
{
    if (plj110_arg("plj110_awdl", 1) != 1) {
        if (plj110_roc_in_window) plj110_roc_send_abort(d, "plj110_awdl=0");
        plj110_roc_on_chan = false;
        plj110_awdl_gate(false, 0, 0xff);
        return;
    }
    if (!plj110_awdl_bss_active) {
        static bool said;
        if (!said) { said = true; IOLog("PLJ110 AWDL ROC: AWDL BSS not active; ROC not started\n"); }
        return;
    }
    uint64_t now = plj110_roc_now_us();
    if (!plj110_roc_armed && !plj110_roc_probe) {
        if (!plj110wifi::gAwdlUp) return;
        /* Probe with the same sparse social EAW sequence we advertise
         * in PSF/MIF (slot = one EAW, 64 TU), so the chanseq we claim
         * is the airtime we actually take. The old probe claimed a
         * single EAW while ROC ran a 16 TU slot cycle, so claimed and
         * actual phases never matched. Peer learn re-arms with the
         * peer's sequence/phase. */
        memset(&plj110_roc_cfg, 0, sizeof plj110_roc_cfg);
        plj110_awdl_default_seq(plj110_roc_cfg.local_seq);
        memcpy(plj110_roc_cfg.peer_seq, plj110_roc_cfg.local_seq, 16);
        plj110_roc_cfg.anchor_us = now;
        plj110_roc_cfg.slot_us = 65536;   /* one EAW = 64 TU */
        plj110_roc_cfg.max_roc_us = 65536;
        plj110_roc_cfg.guard_us = 1000;
        plj110_roc_probe = true;
        IOLog("PLJ110 AWDL ROC: probe armed (social EAW seq 149/44) while awdl0 up; no peer sync yet\n");
    }
    if (plj110_roc_probe && !plj110wifi::gAwdlUp) {
        if (plj110_roc_in_window) plj110_roc_send_abort(d, "awdl0 down");
        plj110_roc_probe = plj110_roc_on_chan = false;
        plj110_awdl_gate(false, 0, 0xff);
        return;
    }
    plj110_roc_cfg.bss_index = plj110_awdl_bss_idx;
    plj110_roc_cfg.token = PLJ110_AWDL_ROC_TOKEN;
    plj110_roc_cfg.sta_channel = sta_channel;
    plj110_roc_cfg.lead_us = plj110_awdl_roc_adaptive_lead_us(&plj110_roc_stats);
    if (radio_busy) {                     /* scan/join owns the radio next */
        if (plj110_roc_in_window) plj110_roc_send_abort(d, "scan/join preempt");
        plj110_roc_on_chan = false;
        plj110_awdl_gate(false, 0, 0xff);
        return;
    }
    if (plj110_roc_in_window || plj110_roc_on_chan) {
        if (now < plj110_roc_plan.abort_at_us) return;
        if (plj110_roc_in_window) {
            if (now > plj110_roc_plan.abort_at_us + plj110_awdl_slot_us(&plj110_roc_cfg))
                plj110_roc_late_aborts++;
            plj110_roc_send_abort(d, "window end");
        }
        plj110_roc_on_chan = false;
        plj110_awdl_gate(false, plj110_roc_plan.channel, 0xff);
        now = plj110_roc_now_us();
    }
    if (!plj110_awdl_roc_plan_next(&plj110_roc_cfg, now, &plj110_roc_plan)) return;
    if (plj110_roc_plan.request_at_us > now) return;   /* loop deadline wakes us */
    plj110_roc_stats.windows_planned++;
    if (plj110_roc_plan.action == PLJ110_AWDL_ROC_ON_CHANNEL) {
        plj110_roc_on_chan = true;
        plj110_roc_dbdc = 0xff;
        plj110_awdl_gate(true, plj110_roc_plan.channel, 0xff);
        if (plj110_roc_logs < 16) {
            plj110_roc_logs++;
            IOLog("PLJ110 AWDL ROC: STA already on ch%u; window without ROC\n", plj110_roc_plan.channel);
        }
        return;
    }
    uint8_t pl[PLJ110_AWDL_ROC_REQ_LEN];
    plj110_awdl_roc_build_req(&plj110_roc_cfg, &plj110_roc_plan, pl);
    uint64_t sent = plj110_roc_now_us();
    uint64_t remain_ms = plj110_roc_plan.abort_at_us > sent
        ? (plj110_roc_plan.abort_at_us - sent) / 1000 : 0;
    unsigned wait_ms = remain_ms > 16 ? 16 : remain_ms ? (unsigned)remain_ms : 1;
    static uint8_t ev[512];
    int n = plj110_wd_unicmd(d, PLJ110_AWDL_CNM_CMD, 0x06, pl, sizeof pl, 0x27, ev, sizeof ev, wait_ms);
    uint64_t got = plj110_roc_now_us();
    if (n < 68) {
        plj110_roc_no_grant++;
        if (plj110_roc_logs < 16) {
            plj110_roc_logs++;
            IOLog("PLJ110 AWDL ROC: no grant event for ch%u in %u ms (len %d)\n",
                plj110_roc_plan.channel, wait_ms, n);
        }
        plj110_roc_in_window = true;          /* privilege may land late: release it */
        plj110_roc_send_abort(d, "no grant");
        return;
    }
    uint8_t status = 0xff, dbdc = 0xff;
    uint32_t interval = 0;
    bool ok = plj110_awdl_roc_parse_grant(ev + 48, (unsigned)n - 48,
        PLJ110_AWDL_ROC_TOKEN, plj110_roc_plan.channel, &status, &dbdc, &interval);
    if (status == 0xff) {                 /* stray grant, not ours */
        IOLog("PLJ110 AWDL ROC: stray grant ignored (not token/channel match)\n");
        plj110_roc_in_window = true;
        plj110_roc_send_abort(d, "stray grant");
        return;
    }
    bool usable = plj110_awdl_roc_on_grant(&plj110_roc_stats, &plj110_roc_cfg, &plj110_roc_plan,
        sent, got, status);
    if (!ok || status != 0) {
        if (plj110_roc_logs < 16) {
            plj110_roc_logs++;
            IOLog("PLJ110 AWDL ROC: grant denied ch%u status=%u\n", plj110_roc_plan.channel, status);
        }
        return;
    }
    if (!usable) {
        plj110_roc_in_window = true;
        plj110_roc_send_abort(d, "grant too late");
        return;
    }
    plj110_roc_in_window = true;
    plj110_roc_dbdc = dbdc;
    plj110_awdl_gate(true, plj110_roc_plan.channel, dbdc);
    if (plj110_roc_logs < 16 || plj110_roc_stats.windows_planned % 64 == 0) {
        if (plj110_roc_logs < 16) plj110_roc_logs++;
        IOLog("PLJ110 AWDL ROC: grant ch%u dbdc=%u interval=%u ms latency=%llu us "
              "planned=%u granted=%u missed=%u denied=%u no_grant=%u late_aborts=%u\n",
            plj110_roc_plan.channel, dbdc, interval, got - sent,
            plj110_roc_stats.windows_planned, plj110_roc_stats.windows_granted,
            plj110_roc_stats.windows_missed_late, plj110_roc_stats.windows_denied,
            plj110_roc_no_grant, plj110_roc_late_aborts);
    }
}
// PLJ110_AWDL_ROC_GLUE_END

/* gen4m nicUniCmdScanReqV2 with Android's values: active, SSID type 1 (wildcard, no list), channel type 4 with
 * 1-13, 36-64, 149-165, func mask 0x11, source 1, zero BSSID, random MAC in MISC. */
static void
plj110_radio_scan_req(plj110_wdma *d, uint8_t seq, const uint8_t mac[6])
{
    static const uint8_t chs[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 36, 40, 44, 48, 52, 56, 60, 64, 149, 153,
        157, 161, 165 };
    uint8_t pl[4 + 20 + 16 + 8 + 64 + 16] = {};
    unsigned at = 0;
    pl[0] = seq; pl[1] = 0;                                        /* seq, bss 0 */
    at = 4;
    uint8_t *t = pl + at;                                          /* SCAN_REQ tag 1, 20 B */
    t[0] = 1; t[2] = 20;
    t[4] = 1; t[5] = 0; t[6] = 0x11; t[7] = 1;
    at += 20;
    t = pl + at;                                                   /* BSSID tag 11, 16 B */
    t[0] = 11; t[2] = 16;
    t[11] = 10; t[13] = 10;                                        /* match ssid / short ssid ind = OOB max */
    at += 16;
    t = pl + at;                                                   /* CHANNEL tag 12 */
    unsigned nch = sizeof chs;
    unsigned clen = 8 + ((nch * 2 + 3) & ~3u);
    t[0] = 12; t[2] = (uint8_t)clen;
    t[4] = 4; t[5] = (uint8_t)nch;
    for (unsigned k = 0; k < nch; k++) {
        t[8 + 2 * k] = chs[k] <= 14 ? 1 : 2;                       /* BAND_2G4 1, BAND_5G 2 */
        t[8 + 2 * k + 1] = chs[k];
    }
    at += clen;
    t = pl + at;                                                   /* MISC tag 14, 16 B */
    t[0] = 14; t[2] = 16;
    memcpy(t + 4, mac, 6);
    at += 16;
    uint8_t ev[64];
    plj110_wd_unicmd(d, 0x16, 0x06, pl, at, 0, ev, sizeof ev, 0);
}

/* ---------------- open-network join (RUC-Web): CH privilege -> STAREC -> Auth -> Assoc -> connected ----------------
 * All mgmt frames go on the command ring (TX15) as a 32-byte connac3 TXD + the 802.11 frame, packet format COMMAND,
 * header format 802.11 normal. Bit layout from include/nic/nic_connac3x_tx.h (DS_VER 3600). widx/own-mac from BSS0. */
#define PLJ110_JOIN_WIDX 1u
#define PLJ110_JOIN_OMAC 0u
#define PLJ110_JOIN_PID 0x20u
/* rev252ci: TXD TGID = the HW band the channel grant names (UNI_EVENT_CNM_CH_PRIVILEGE_GRANT ucDBDCBand 0/1). */
static uint8_t plj110_join_tgid;                                       /* mgmt PID as Android's first one (PID[32]) */

/* rev252cm2: our RSN element: iOS's if it gave one, else version 1, the AP's group cipher, pairwise CCMP, the AP's
 * first AKM (00-0F-AC:1 802.1X for RUC-Mobile, :2 PSK), capabilities 0. */
static unsigned
plj110_join_rsn(const plj110wifi::bss_info *b, uint8_t *out)
{
    using namespace plj110wifi::fake;
    if (joinRsnLen) { memcpy(out, joinRsn, joinRsnLen); return joinRsnLen; }
    uint8_t group[4] = { 0x00, 0x0f, 0xac, 0x04 }, akm[4] = { 0x00, 0x0f, 0xac, 0x01 };
    for (unsigned q = 0; q + 2 <= b->ie_len; q += 2u + b->ie[q + 1]) {
        const uint8_t *e = b->ie + q;
        unsigned l = e[1];
        if (e[0] != 48 || q + 2 + l > b->ie_len || l < 8) continue;
        memcpy(group, e + 4, 4);
        unsigned pc = e[8] | e[9] << 8, ao = 10 + 4 * pc;
        if (l >= ao + 4 - 2 + 2 && (e[ao] | e[ao + 1] << 8) >= 1) memcpy(akm, e + ao + 2, 4);
        plj110_akm_suite = akm[3];                                 /* 1 = 802.1X, 2 = PSK (BSSINFO SEC auth mode) */
        break;
    }
    static const uint8_t ccmp[4] = { 0x00, 0x0f, 0xac, 0x04 };
    unsigned o = 0;
    out[o++] = 48; out[o++] = 20;
    out[o++] = 1; out[o++] = 0;
    memcpy(out + o, group, 4); o += 4;
    out[o++] = 1; out[o++] = 0; memcpy(out + o, ccmp, 4); o += 4;
    out[o++] = 1; out[o++] = 0; memcpy(out + o, akm, 4); o += 4;
    out[o++] = 0; out[o++] = 0;
    return o;
}

static unsigned
plj110_txd_mgmt(uint8_t *buf, unsigned framelen, unsigned machdr, uint8_t subtype,
            uint16_t widx, uint8_t omac, uint8_t tgid, uint8_t tx_count, bool force_rts)
{
    uint32_t dw[8] = {};
    unsigned total = 32 + framelen;
    unsigned etoff = (16 + machdr) >> 1;                       /* pse(16)+machdr, in words */
    /* rev252cf: queue MCU_Q0 | MAC_TXQ_ALTX_0 = 16, as gen4m authComposeAuthFrameHeaderAndFF sets FORCE_TX |
     * MGNT_2_CMD_QUE (nic_txd_v5.c nicConnac3TxGetTxDestQueue); rev252bt..ce used 17 (MCU_Q1 | ALTX), and 91.txt
     * still had every Auth unACKed on 5 GHz while firmware probe requests were answered. */
    dw[0] = (total & 0xffff) | ((etoff & 0x7f) << 16) | (2u << 23) | (16u << 25);  /* COMMAND, MCU_Q0|ALTX */
    dw[1] = (widx & 0xfff) | ((uint32_t)(tgid & 3) << 12) | (2u << 14) | (((machdr >> 1) & 0x1f) << 16)
        | (0u << 21) | ((uint32_t)omac << 25)
        | (1u << 31);                                          /* FIXED_RATE (Android: Rate mode 1 = MANUAL_DESC) */
    dw[2] = (subtype & 0xf) | (0u << 4) | (0x7fu << 16);       /* subtype, type MGMT 0, life-time max */
    dw[3] = ((uint32_t)tx_count << 11);                                       /* remaining tx count 30 (Android's Auth TXD), HW SN */
    dw[5] = PLJ110_JOIN_PID | (1u << 9);                           /* u2DW5_0: PID, TX_STATUS_TO_MCU (-> EVENT_TX_DONE) */
    /* DW6: msdu_count 1, DA_SRC_SEL, fixed-rate index 1 = FIXED_RATE_INDEX_OFDM_6M (Android RateIdx=1), FR_BW 8.
     * VALID_TXD_ARRIVAL_TIME (b28) left clear: MT6653 builds CFG_WIFI_TX_FIXED_RATE_NO_VTA=1. */
    /* rev252ci: + DIS_MAT b3. Android's real Auth TXD (android-join-2 kmsg, connac3x_dump_tmac_info) has DIS_MAT=1:
     * gen4m sets it for MSDU_CONTROL_FLAG_FORCE_TX. Without it the MAC applies MLD-to-link address translation to
     * the 802.11 header; 92.txt got a CTS to the RTS (RA from the WTBL) but never an ACK to the Auth MPDU. */
    dw[6] = (1u << 10) | (1u << 2) | (1u << 3) | (1u << 16) | (8u << 22);
    /* DW7: TXD_LENGTH 1 page (0); FORCE_RTS_CTS b13 (CFG_CONNAC3X_DS_VER >= 3500), as gen4m nicTxSetForceRts for Auth
     * (an AP that never answers then shows TX_DONE status 2 RTS_ERROR instead of 3 MPDU_ERROR). */
    dw[7] = force_rts ? (1u << 13) : 0;
    memcpy(buf, dw, 32);
    return total;
}

/* Send a prebuilt 802.11 mgmt frame (at PLJ110_B_FW+32 already, with TXD space at PLJ110_B_FW) on TX15. */
static bool
plj110_tx_mgmt_bss(plj110_wdma *d, uint8_t subtype, const uint8_t *frame, unsigned framelen,
               uint16_t widx, uint8_t omac, uint8_t tgid, uint8_t tx_count, bool force_rts)
{
    uint8_t *b = d->va + PLJ110_B_FW;
    unsigned total = plj110_txd_mgmt(b, framelen, 24, subtype, widx, omac, tgid, tx_count, force_rts);
    memcpy(b + 32, frame, framelen);
    return plj110_wd_tx(d, 15, PLJ110_B_FW, total);
}
static bool
plj110_tx_mgmt(plj110_wdma *d, uint8_t subtype, const uint8_t *frame, unsigned framelen)
{
    /* Station join path unchanged: BSS0 widx/omac, grant TGID, 30 tries, RTS. */
    return plj110_tx_mgmt_bss(d, subtype, frame, framelen, PLJ110_JOIN_WIDX, PLJ110_JOIN_OMAC,
                          plj110_join_tgid, 30, true);
}

/* AWDL PSF/MIF TX glue: builds action frames (plj110_awdl_tx.h) and queues
 * them on the AWDL BSS (bc widx / omac from plj110_radio_activate_awdl),
 * only inside a granted ROC / on-channel window (plj110_awdl_roc_airtime),
 * because the sync TLV channel must match the actual TX channel and
 * broadcast action frames must not pollute the STA channel. Broadcast
 * mgmt gets one TX try and no RTS/CTS (no ACK exists to wait for).
 * MIF carries sync+service+election+chanseq; PSF sync+service+chanseq.
 * With a learned peer we follow its master (distance+1, its metric);
 * alone we claim mastership of our own sparse social sequence.
 * Service sui is MAC-derived non-zero; bitmask bit0 is a probe value
 * (bit semantics undocumented in public research -- the RX log prints
 * real peers' sui/bitmask so this can be corrected from evidence).
 * Default on with AWDL; plj110_awdl=0 disables. Radio loop thread. */
// PLJ110_AWDL_TX_GLUE_BEGIN
static struct plj110_awdl_tx_state plj110_awdl_tx_st;
static unsigned plj110_awdl_tx_logs;
static void
plj110_awdl_tx_tick(plj110_wdma *d, const uint8_t mac[6])
{
    if (plj110_arg("plj110_awdl", 1) != 1 || !plj110wifi::gAwdlUp || !plj110_awdl_bss_active) return;
    uint8_t channel = 0, dbdc = 0xff;
    if (!plj110_awdl_roc_airtime(&channel, &dbdc) || !channel) return;
    uint64_t now = plj110_roc_now_us();
    struct plj110_awdl_tx_cfg cfg = {};
    memcpy(cfg.own_mac, plj110wifi::gAwdlMac, 6);
    if (!(cfg.own_mac[0] | cfg.own_mac[1] | cfg.own_mac[2] |
          cfg.own_mac[3] | cfg.own_mac[4] | cfg.own_mac[5])) {
        memcpy(cfg.own_mac, mac, 6); cfg.own_mac[0] |= 0x02; cfg.own_mac[5] ^= 0x01;
    }
    cfg.current_channel = channel;
    const bool peer_fresh = plj110_awdl_peer.valid &&
        now - plj110_awdl_peer.last_seen_us < 5000000;
    if (plj110_roc_armed) memcpy(cfg.seq, plj110_roc_cfg.local_seq, PLJ110_AWDL_SEQ_ENTRIES);
    else plj110_awdl_default_seq(cfg.seq);
    cfg.service_sui = plj110_awdl_service_sui(cfg.own_mac);
    cfg.service_bitmask = 1u;   /* probe bit; see header comment */
    static uint8_t elect[PLJ110_AWDL_ELECTION_PAYLOAD];
    if (peer_fresh) {
        memcpy(cfg.master_mac, plj110_awdl_peer.master, 6);
        cfg.master_channel = plj110_awdl_peer.master_channel;
        uint8_t dist = plj110_awdl_peer.distance < 250
            ? (uint8_t)(plj110_awdl_peer.distance + 1) : 250;
        plj110_awdl_build_election(elect, 0, cfg.service_sui, dist,
            plj110_awdl_peer.master, plj110_awdl_peer.master_metric, 60);
    } else {
        plj110_awdl_build_election(elect, 0, cfg.service_sui, 0,
            cfg.own_mac, 60, 60);
    }
    cfg.election_payload = elect;
    cfg.election_len = sizeof elect;
    int subtype = plj110_awdl_tx_due(&plj110_awdl_tx_st, &cfg, now);
    if (subtype < 0) return;
    struct plj110_awdl_tx_timing tm;
    plj110_awdl_tx_timing_at(&cfg, plj110_awdl_tx_st.anchor_us, now, &tm);
    static uint8_t fr[PLJ110_AWDL_FRAME_MAX];
    unsigned n = plj110_awdl_build_action(fr, sizeof fr, &cfg, (uint8_t)subtype, &tm,
                                      (uint32_t)now, (uint32_t)now, plj110_awdl_tx_st.seq_ctrl);
    if (!n) { plj110_awdl_tx_st.build_fail++; return; }
    uint8_t tgid = dbdc <= 1 ? dbdc : (channel > 14 ? 1 : 0);
    bool ok = plj110_tx_mgmt_bss(d, 0xd, fr, n, plj110_awdl_bc_widx, plj110_awdl_omac, tgid, 1, false);
    if (ok) plj110_awdl_tx_mark_sent(&plj110_awdl_tx_st, &cfg, (uint8_t)subtype, now);
    if (plj110_awdl_tx_logs < 16 || (plj110_awdl_tx_st.psf_sent + plj110_awdl_tx_st.mif_sent) % 256 == 0) {
        if (plj110_awdl_tx_logs < 16) plj110_awdl_tx_logs++;
        IOLog("PLJ110 AWDL TX: %s ch%u len %u %s (psf=%u mif=%u build_fail=%u widx=%u omac=%u tgid=%u)\n",
              subtype == PLJ110_AWDL_SUBTYPE_MIF ? "MIF" : "PSF", channel, n,
              ok ? "queued" : "TX FAILED", plj110_awdl_tx_st.psf_sent, plj110_awdl_tx_st.mif_sent,
              plj110_awdl_tx_st.build_fail, plj110_awdl_bc_widx, plj110_awdl_omac, tgid);
    }
}
// PLJ110_AWDL_TX_GLUE_END

/* Consume one parsed peer PSF/MIF: adopt its phase/master, mask our
 * advertised sequence onto its social EAWs (guaranteed overlap, at
 * most 4 windows per cycle), and arm ROC with EAW slots. Re-arms on
 * peer/sequence/master change or every 2 s of continued contact;
 * identical repeats only refresh last_seen. Own frames are ignored
 * (firmware may loop our broadcast back). */
static void
plj110_awdl_learn(const struct plj110_awdl_rx_hit *hit)
{
    if (!hit->has_sync_tlv) return;
    if (!memcmp(hit->sa, plj110wifi::gAwdlMac, 6)) return;
    uint64_t now = plj110_roc_now_us();
    const uint8_t *seq = hit->has_chanseq_tlv ? hit->chanseq : hit->sync_seq;
    bool any = false;
    for (unsigned i = 0; i < 16; i++) if (seq[i]) any = true;
    if (!any) return;
    struct plj110_awdl_peer *pr = &plj110_awdl_peer;
    bool changed = !pr->valid || memcmp(pr->mac, hit->sa, 6) ||
        memcmp(pr->seq, seq, 16) ||
        (hit->has_election_tlv && memcmp(pr->master, hit->elect_master_addr, 6));
    bool stale = now - pr->last_seen_us > 2000000;
    memcpy(pr->mac, hit->sa, 6);
    memcpy(pr->seq, seq, 16);
    pr->master_channel = hit->sync_master_channel;
    if (hit->has_election_tlv) {
        memcpy(pr->master, hit->elect_master_addr, 6);
        pr->distance = hit->elect_distance;
        pr->master_metric = hit->elect_master_metric;
        pr->self_metric = hit->elect_self_metric;
    } else {
        memcpy(pr->master, hit->sync_master_addr, 6);
    }
    pr->sui = hit->service_sui;
    pr->bitmask = hit->service_bitmask;
    pr->last_seen_us = now;
    pr->frames++;
    pr->valid = true;
    if (!changed && !stale) return;
    /* Phase: current AW index is next_aw_seq-1, tx_down TU remain in
     * it. Anchor = start of AW seq 0 (modulo the u16 seq wrap, which
     * the ROC phase maths tolerates). */
    uint32_t aw_tu = hit->sync_aw_period_tu ? hit->sync_aw_period_tu : 16;
    uint32_t into_tu = aw_tu > hit->sync_tx_down_counter
        ? aw_tu - hit->sync_tx_down_counter : 0;
    uint64_t rel_us = ((uint64_t)(uint16_t)(hit->sync_next_aw_seq - 1) * aw_tu
        + into_tu) * 1024;
    pr->anchor_us = now > rel_us ? now - rel_us : now;
    /* Local sequence: peer's social EAWs, first four only. */
    memset(pr->local_seq, 0, 16);
    unsigned kept = 0;
    for (unsigned i = 0; i < 16 && kept < 4; i++) {
        if (plj110_awdl_is_social(seq[i])) { pr->local_seq[i] = seq[i]; kept++; }
    }
    if (!kept) {   /* no social EAW: mirror first non-empty slots */
        for (unsigned i = 0; i < 16 && kept < 4; i++)
            if (seq[i]) { pr->local_seq[i] = seq[i]; kept++; }
    }
    plj110_awdl_tx_st.anchor_us = pr->anchor_us;
    plj110_awdl_tx_st.next_psf_us = plj110_awdl_tx_st.next_mif_us = now;
    plj110_awdl_roc_arm(pr->local_seq, pr->seq, pr->anchor_us, 65536);
    IOLog("PLJ110 AWDL LEARN: peer %02x:%02x:%02x:%02x:%02x:%02x master %02x:%02x:%02x:%02x:%02x:%02x "
          "ch%u dist=%u master_metric=%u peer_metric=%u sui=%u bitmask=0x%x windows=%u frames=%u\n",
          pr->mac[0], pr->mac[1], pr->mac[2], pr->mac[3], pr->mac[4], pr->mac[5],
          pr->master[0], pr->master[1], pr->master[2], pr->master[3], pr->master[4], pr->master[5],
          pr->master_channel, pr->distance, pr->master_metric, pr->self_metric,
          pr->sui, pr->bitmask, kept, pr->frames);
}

/* Locate an 802.11 mgmt frame of a given subtype addressed to us inside an RX7/RX4 packet. Returns body offset or 0. */
static unsigned
plj110_find_mgmt(const uint8_t *p, unsigned n, uint8_t subtype, const uint8_t mac[6])
{
    uint8_t fc0 = (uint8_t)(subtype << 4);                     /* type mgmt (00), subtype in high nibble */
    for (unsigned o = 16; o + 24 <= n && o <= 196; o += 2) {
        if (p[o] != fc0 || (p[o + 1] & 0x0c)) continue;
        if (memcmp(p + o + 4, mac, 6) != 0) continue;          /* DA = us */
        return o;
    }
    return 0;
}

/* Wait up to ms for a mgmt frame of subtype from the AP on RX7 (events ignored) or RX4; copies body to out. */
static int
plj110_wait_mgmt(plj110_wdma *d, uint8_t subtype, const uint8_t mac[6], uint8_t *out, unsigned cap, unsigned ms)
{
    static uint8_t ev[2048];
    uint64_t t0 = mach_absolute_time();
    /* rev252br: what arrived while waiting, logged on timeout (diagnostic only) */
    unsigned n4 = 0, n7 = 0, ne = 0;
    uint8_t lastEid = 0;
    while (plj110_ms_since(t0) < ms) {
        const uint8_t *pk;
        int pn;
        bool any = false;
        while ((pn = plj110_r4_try(d, &pk)) >= 0) {
            any = true;
            n4++;
            unsigned o = plj110_find_mgmt(pk, (unsigned)pn, subtype, mac);
            if (o) { unsigned l = (unsigned)pn - o; if (l > cap) l = cap; memcpy(out, pk + o, l); plj110_r4_done(d); return (int)l; }
            plj110_r4_done(d);
        }
        while ((pn = plj110_wd_rx7_try(d, ev, sizeof ev)) >= 0) {
            any = true;
            uint32_t rxd0;
            memcpy(&rxd0, ev, 4);
            if (n7 + ne < 6)                                   /* rev252bt: what each rx7 packet is (TX_DONE eid 0x0f?) */
                IOLog("PLJ110 WIFI WAIT: rx7 len=%d pkt_type=%u eid=0x%02x opt=%02x bytes36=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                      pn, rxd0 >> 27, ev[36], ev[38], ev[36], ev[37], ev[38], ev[39], ev[40], ev[41], ev[42], ev[43]);
            if ((rxd0 >> 27) == 7 && ev[36] == 0x2d && pn >= 80) {
                /* rev252bu: UNI_EVENT_ID_STATUS_TO_HOST {4 pad} + UNI_EVENT_TX_DONE tag at 48 (gen4m nic_uni_cmd_event.h).
                 * status = TX_RESULT_*: 0 success (ACKed), 1 life timeout, 2 RTS error, 3 MPDU error (no ACK),
                 * 4 aging timeout, 5 flushed, 7 unspecified, 33 dropped in FW, 35 inactive BSS. */
                static const char *const res[] = { "SUCCESS", "LIFE_TIMEOUT", "RTS_ERROR", "MPDU_ERROR(no ACK)",
                    "AGING_TIMEOUT", "FLUSHED", "BIP_ERROR", "UNSPECIFIED" };
                const uint8_t *g = ev + 48;
                uint16_t gtag, sn, rate;
                uint32_t delay, ts;
                memcpy(&gtag, g, 2);
                memcpy(&sn, g + 6, 2);
                memcpy(&rate, g + 10, 2);
                memcpy(&delay, g + 20, 4);
                memcpy(&ts, g + 24, 4);
                IOLog("PLJ110 WIFI TXDONE: tag=%u pid=0x%02x status=%u (%s) sn=%u widx=%u tx_count=%u rate=0x%04x flag=%02x "
                      "rsp_rate=%u rate_idx=%u bw=%u txpwr=%u flush=%u delay_us=%u tsf=%u\n", gtag, g[4], g[5],
                      g[5] < 8 ? res[g[5]] : (g[5] == 33 ? "DROPPED_IN_FW" : (g[5] == 35 ? "INACTIVE_BSS" : "other")),
                      sn, g[8], g[9], rate, g[12], g[14], g[15], g[16], g[17], g[18], delay * 32, ts);
                ne++; lastEid = ev[36];
                continue;
            }
            if ((rxd0 >> 27) == 7 && (ev[36] == 0x01 || ev[36] == 0x0e || ev[36] == 0x0f)) { ne++; lastEid = ev[36]; continue; }  /* event, not a frame */
            n7++;
            unsigned o = plj110_find_mgmt(ev, (unsigned)pn, subtype, mac);
            if (o) { unsigned l = (unsigned)pn - o; if (l > cap) l = cap; memcpy(out, ev + o, l); return (int)l; }
        }
        if (!any) IOSleep(5);
    }
    IOLog("PLJ110 WIFI WAIT: subtype %u timed out after %u ms: rx4 packets %u, rx7 frames %u, rx7 events %u (last eid 0x%02x)\n",
          subtype, ms, n4, n7, ne, lastEid);
    return -1;
}

static bool
plj110_radio_ch_privilege(plj110_wdma *d, const plj110wifi::bss_info *b, uint8_t token)
{
    static uint8_t ev[512];
    uint8_t ch = b->freq_mhz >= 4900 ? (uint8_t)((b->freq_mhz - 5000) / 5) : (uint8_t)((b->freq_mhz - 2407) / 5);
    uint8_t band = b->freq_mhz >= 4900 ? 2 : 1;                /* eRfBand: 1=2.4G, 2=5G (ChReq b=1 for 2.4 in Android) */
    uint8_t pl[4 + 24] = {};
    uint8_t *t = pl + 4;
    t[0] = 0; t[2] = 24;                                       /* tag CH_PRIVILEGE_REQ, len 24 */
    t[4] = 0;                                                  /* ucBssIndex 0 */
    t[5] = token;
    t[6] = ch;                                                /* ucPrimaryChannel */
    t[7] = 0;                                                  /* ucRfSco */
    t[8] = band;                                              /* ucRfBand */
    t[9] = 0;                                                  /* ucRfChannelWidth 20 MHz */
    t[10] = ch;                                               /* seg1 */
    t[11] = 0;                                                /* seg2 */
    t[12] = 0; t[13] = ch; t[14] = 0;                         /* fromAP width/seg1/seg2 */
    t[15] = 0;                                                /* ucReqType CH_REQ_TYPE_JOIN */
    uint32_t iv = 4000;
    memcpy(t + 16, &iv, 4);                                   /* u4MaxInterval */
    t[20] = 0xff;                                             /* ucDBDCBand = AUTO */
    int n = plj110_wd_unicmd(d, 0x27, 0x06, pl, sizeof pl, 0x27, ev, sizeof ev, 2000);
    if (n < 68) { IOLog("PLJ110 WIFI JOIN: no CH grant (event len %d)\n", n); return false; }
    /* Event data at 44 = UNI_EVENT_CNM {4 pad}; tag at 48 = UNI_EVENT_CNM_CH_PRIVILEGE_GRANT {u16 tag, u16 len, bss,
     * token, status, primary ch, sco, band, width, seg1, seg2, req type, dbdc, rsv, u32 interval}. rev252bs and
     * earlier read the padding (ev[46]/ev[47]), so their "status=0 ch=0" said nothing about the grant. */
    const uint8_t *g = ev + 48;
    uint16_t gtag, glen;
    memcpy(&gtag, g, 2);
    memcpy(&glen, g + 2, 2);
    uint32_t giv;
    memcpy(&giv, g + 16, 4);
    IOLog("PLJ110 WIFI JOIN: CH grant tag=%u len=%u bss=%u token=%u status=%u ch=%u sco=%u band=%u width=%u s1=%u s2=%u "
          "req=%u dbdc=%u interval=%u ms (asked ch=%u band=%u)\n", gtag, glen, g[4], g[5], g[6], g[7], g[8], g[9], g[10],
          g[11], g[12], g[13], g[14], giv, ch, band);
    plj110_join_tgid = g[14] <= 1 ? g[14] : 0;                  /* Android 5 GHz grant: band 1, TXD TGID 1 */
    if (gtag != 0 || g[6] != 0 || g[7] != ch)                 /* warn only for now: keep the Auth attempt for data */
        IOLog("PLJ110 WIFI JOIN: CH grant NOT as asked (status/channel/tag); continuing anyway\n");
    return true;
}

/* Release the channel privilege, as Android after every join attempt (aisFsmReleaseCh -> nicUniCmdChAbortPrivilege:
 * "bss=2,token=3,dbdc=255"). No event is expected. */
static void
plj110_radio_ch_abort(plj110_wdma *d, uint8_t token)
{
    uint8_t pl[4 + 12] = {};
    uint8_t *t = pl + 4;
    t[0] = 1; t[2] = 12;                                      /* tag CH_PRIVILEGE_ABORT, len 12 */
    t[4] = 0;                                                 /* ucBssIndex 0 */
    t[5] = token;
    t[6] = 0xff;                                              /* ucDBDCBand AUTO */
    int n = plj110_wd_unicmd(d, 0x27, 0x06, pl, sizeof pl, 0, nullptr, 0, 0);
    IOLog("PLJ110 WIFI JOIN: CH privilege token %u abort %s\n", token, n == 0 ? "sent" : "not consumed");
}

/* AP rate sets from its beacon IEs (Supported Rates 1, Extended 50) as gen4m RATE_SET bits: 1M b0, 2M b1, 5.5M b2,
 * 11M b3, (22M b4, 33M b5 unused), 6M b6 .. 54M b13; basic = rates with the high bit. rev252bs sent basic 0x00ff and
 * desired 0x0fff, which set the PBCC 22M/33M bits and claimed 9M as basic. */
static void
plj110_ap_rates(const plj110wifi::bss_info *b, uint16_t *op, uint16_t *basic, uint8_t *dtim)
{
    static const uint8_t unit[14] = { 2, 4, 11, 22, 44, 66, 12, 18, 24, 36, 48, 72, 96, 108 };
    *op = 0; *basic = 0; *dtim = 1;
    for (unsigned o = 0; o + 2 <= b->ie_len;) {
        uint8_t id = b->ie[o], l = b->ie[o + 1];
        if (o + 2u + l > b->ie_len) break;
        if (id == 1 || id == 50) {
            for (unsigned k = 0; k < l; k++) {
                uint8_t r = b->ie[o + 2 + k];
                for (unsigned s = 0; s < 14; s++) {
                    if (s == 4 || s == 5 || unit[s] != (r & 0x7f)) continue;
                    *op |= (uint16_t)(1u << s);
                    if (r & 0x80) *basic |= (uint16_t)(1u << s);
                }
            }
        } else if (id == 5 && l >= 2 && b->ie[o + 3]) {
            *dtim = b->ie[o + 3];                              /* TIM: DTIM count, DTIM period */
        }
        o += 2u + l;
    }
    if (!*op) { *op = 0x3fcf; *basic = 0x000f; }               /* no IEs kept: 11b/g set, 11b basic */
    if (!*basic) *basic = *op & 0x000f ? (uint16_t)(*op & 0x000f) : (uint16_t)(*op & 0x0040);
}

/* gen4m nicUpdateBssEx -> nicUniCmdSetBssInfo (UNI_CMD_ID_BSSINFO 0x02) with the tags it always sends for an AIS
 * BSS: BASIC, RLM + PROTECT + IFS_TIME, RATE, SEC, QBSS, MLD. Android sends it before the channel request
 * (ConnState 1, BSSID 0, eBand 1) and after the association (ConnState 0, BSSID = AP, StaRecIdxOfAP = AP widx). */
static void
plj110_radio_bssinfo(plj110_wdma *d, const uint8_t mac[6], const plj110wifi::bss_info *b, int mode)
{
    /* mode 0 pre-join, 1 connected, 2 disconnecting. rev252cm3: Android's disconnect BSSINFO (android-join-2 kmsg
     * 54.2949 nicUpdateBssEx ConnState[1] BSSID[AP], u2StaRecIdxOfAP = the AP's widx) keeps BSSID and StaRecIdxOfAP;
     * the STAREC is removed only after it. 96/97.txt: ours cleared both with the STAREC still present and the
     * firmware never answered again. */
    bool connected = mode != 0;
    static uint8_t ev[512];
    uint8_t ch = b->freq_mhz >= 4900 ? (uint8_t)((b->freq_mhz - 5000) / 5) : (uint8_t)((b->freq_mhz - 2407) / 5);
    bool g24 = b->freq_mhz < 4900;
    uint16_t op, basic;
    uint8_t dtim;
    plj110_ap_rates(b, &op, &basic, &dtim);
    uint8_t pl[4 + 32 + 16 + 8 + 20 + 16 + 8 + 8 + 20] = {};
    unsigned at = 4;                                           /* ucBssInfoIdx 0 + 3 pad */
    uint8_t *t = pl + at;                                      /* BASIC tag 0, len 32 */
    t[0] = 0; t[2] = 32;
    t[4] = 1; t[5] = PLJ110_JOIN_OMAC; t[6] = PLJ110_JOIN_OMAC; t[7] = 0xff;   /* active, omac, hw bss, dbdc auto */
    uint32_t ct = 65537;                                       /* CONNECTION_INFRA_STA */
    memcpy(t + 8, &ct, 4);
    t[12] = mode == 1 ? 0 : 1;                                 /* MEDIA_STATE_CONNECTED 0 / DISCONNECTED 1 */
    t[13] = 3;                                                 /* WMM set as at activation */
    if (connected) memcpy(t + 14, b->bssid, 6);
    uint16_t bcmc = 0, bint = b->beacon_int ? b->beacon_int : 100, sta = connected ? PLJ110_JOIN_WIDX : 0xfe;
    memcpy(t + 20, &bcmc, 2);
    memcpy(t + 22, &bint, 2);
    t[24] = dtim;
    t[25] = g24 ? (uint8_t)((1u << 1) | (1u << 2)) : (uint8_t)(1u << 0);   /* WMODE_B|WMODE_G, or WMODE_A */
    memcpy(t + 26, &sta, 2);                                   /* u2StaRecIdxOfAP (a WLAN index) */
    uint16_t nonht = g24 ? 1 : 2;                              /* PHY_TYPE_ERP_INDEX / PHY_TYPE_OFDM_INDEX */
    memcpy(t + 28, &nonht, 2);
    at += 32;
    t = pl + at;                                               /* RLM tag 2, len 16 */
    t[0] = 2; t[2] = 16;
    t[4] = ch; t[5] = ch; t[6] = 0; t[7] = 0;                  /* primary, seg0, seg1, BW_20 */
    t[8] = 1; t[9] = 1;                                        /* tx/rx streams (legacy) */
    t[10] = 0; t[11] = 0;                                      /* HT op info1, SCO none */
    t[12] = g24 ? 1 : 2;                                       /* BAND_2G4 1 / BAND_5G 2 */
    at += 16;
    t = pl + at;                                               /* PROTECT tag 3, len 8: none */
    t[0] = 3; t[2] = 8;
    at += 8;
    t = pl + at;                                               /* IFS_TIME tag 0x17, len 20 */
    t[0] = 0x17; t[2] = 20;
    t[4] = 1;                                                  /* fgSlotValid */
    uint16_t slot = (b->caps & (1u << 10)) ? 9 : 20;           /* short slot time capability */
    memcpy(t + 8, &slot, 2);
    at += 20;
    t = pl + at;                                               /* RATE tag 0x0b, len 16 */
    t[0] = 0x0b; t[2] = 16;
    memcpy(t + 4, &op, 2);
    memcpy(t + 6, &basic, 2);
    at += 16;
    t = pl + at;                                               /* SEC tag 0x10, len 8 */
    t[0] = 0x10; t[2] = 8;
    /* rev252cm6: Android's RUC-Mobile 802.1X BSSINFO (android-join-2 55.25 pre-join, 55.31 connected) carries
     * AuthMode 6 = WPA2 (7 = WPA2-PSK), EncStatus 6 = ENUM_ENCRYPTION3_ENABLED (CCMP); disconnecting -> 0/1. */
    if (mode != 2 && plj110wifi::fake::joinSecure) { t[4] = plj110_akm_suite == 2 ? 7 : 6; t[5] = 6; }
    else { t[4] = 0; t[5] = 1; }
    at += 8;
    t = pl + at;                                               /* QBSS tag 0x0f, len 8: no WMM (assoc has no WMM IE) */
    t[0] = 0x0f; t[2] = 8;
    at += 8;
    t = pl + at;                                               /* MLD tag 0x1a, len 20 as at activation */
    t[0] = 0x1a; t[2] = 20;
    t[4] = 0xff; t[5] = 32;
    memcpy(t + 6, mac, 6);
    t[12] = 0xff; t[13] = 0xff;
    at += 20;
    int n = plj110_wd_unicmd(d, 0x02, 0x07, pl, at, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI JOIN: BSSINFO %s ch=%u op_rates=%04x basic=%04x dtim=%u bcn=%u slot=%u -> %s\n",
          mode == 1 ? "connected" : mode == 2 ? "disconnecting" : "pre-join", ch, op, basic, dtim, bint, slot, n > 0 ? "answered" : "no CMD_RESULT");
}

/* gen4m nicUniCmdUpdateStaRec (UNI_CMD_ID_STAREC_INFO 0x03) tags for a legacy AP: BASIC, STATE, PHY_INFO, RA,
 * BA_OFFLOAD, UAPSD (HT/VHT/HE skipped: no HT tags sent, the peer is used as 11b/g). */
static bool plj110_starec_live;                                    /* rev252cm3: a STAREC for widx 1 exists in FW */
static void plj110_radio_starec_remove(plj110_wdma *d);
static bool
plj110_radio_starec(plj110_wdma *d, const plj110wifi::bss_info *b, uint8_t staState, uint16_t aid)
{
    plj110_starec_live = true;
    static uint8_t ev[512];
    uint8_t rcpi = (uint8_t)((b->signal_dbm + 110) * 2);
    uint16_t op, basic;
    uint8_t dtim;
    plj110_ap_rates(b, &op, &basic, &dtim);
    bool g24 = b->freq_mhz < 4900;
    uint8_t pl[8 + 20 + 16 + 12 + 16 + 16 + 8] = {};
    pl[0] = 0;                                                /* ucBssInfoIdx 0 */
    pl[1] = PLJ110_JOIN_WIDX;                                     /* ucWlanIdxL (HnVer at 6 = 0) */
    unsigned at = 8;
    uint8_t *t = pl + at;                                     /* STAREC_BASIC tag 0 */
    t[0] = 0; t[2] = 20;
    uint32_t ct = 0x10002;                                    /* CONNECTION_INFRA_AP = STA_TYPE_AP|NETWORK_INFRA */
    memcpy(t + 4, &ct, 4);
    t[8] = 1;                                                 /* ucConnectionState STATE_CONNECTED (gen4m always) */
    t[9] = 0;                                                 /* ucIsQBSS */
    memcpy(t + 10, &aid, 2);                                  /* u2AID */
    memcpy(t + 12, b->bssid, 6);                              /* aucPeerMacAddr */
    uint16_t ei = 3;                                          /* V2 | NEWSTAREC */
    memcpy(t + 18, &ei, 2);
    at += 20;
    t = pl + at;                                              /* STAREC_STATE tag 7 */
    t[0] = 7; t[2] = 16;
    t[4] = staState;                                          /* ucStaState */
    t[13] = 0;                                                /* ucActionType STA_REC_CMD_ACTION_STA */
    at += 16;
    t = pl + at;                                              /* STAREC_PHY_INFO tag 0x15 */
    t[0] = 0x15; t[2] = 12;
    memcpy(t + 4, &basic, 2);                                 /* u2BSSBasicRateSet */
    t[6] = g24 ? 0x03 : 0x04;                                 /* PHY_TYPE_SET_802_11BG / 11A */
    t[9] = rcpi;                                              /* ucRCPI */
    at += 12;
    t = pl + at;                                              /* STAREC_RA tag 1 */
    t[0] = 1; t[2] = 16;
    memcpy(t + 4, &op, 2);                                    /* u2DesiredNonHTRateSet */
    at += 16;
    t = pl + at;                                              /* STAREC_BA_OFFLOAD tag 0x16: no aggregation */
    t[0] = 0x16; t[2] = 16;
    at += 16;
    t = pl + at;                                              /* STAREC_UAPSD tag 0x24: none */
    t[0] = 0x24; t[2] = 8;
    at += 8;
    int n = plj110_wd_unicmd(d, 0x03, 0x07, pl, at, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI JOIN: STAREC state %u aid %u rates %04x basic %04x rcpi %u -> %s\n", staState, aid, op, basic, rcpi,
          n > 0 ? "answered" : "no CMD_RESULT");
    return true;
}

static bool plj110_radio_join_granted(plj110_wdma *d, const uint8_t mac[6], const plj110wifi::bss_info *b);

/* rev252ck: DBDC on before a join, as Android is when it joins (android-join-2: cnmUpdateDbdcSetting Enable, 5 GHz
 * grants then name band 1 and the Auth TXD carries TGID 1). gen4m nicUniCmdSetMbmc: UNI_CMD_ID_MBMC 0x28 {4 pad,
 * tag SETTING 0 len 8, ucMbmcEn 1, ucAAModeEn 0, ucRfBand 0 (unused), ucReason 0}. Ours granted 5 GHz on band 0
 * (91-94.txt) with every Auth unACKed. Once per radio bring-up. Boot-arg plj110_wifi_dbdc=0 skips. */
static void
plj110_radio_dbdc(plj110_wdma *d)
{
    static bool done;
    if (done || plj110_arg("plj110_wifi_dbdc", 1) != 1) return;
    done = true;
    static uint8_t ev[256];
    uint8_t pl[4 + 8] = {};
    pl[4] = 0; pl[6] = 8;                                     /* tag 0, len 8 */
    pl[8] = 1;                                                /* ucMbmcEn */
    int n = plj110_wd_unicmd(d, 0x28, 0x07, pl, sizeof pl, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI DBDC: enable -> %s (result %02x %02x %02x %02x %02x %02x %02x %02x)\n", n > 0 ? "answered" : "NO CMD_RESULT",
          n > 0 ? ev[44] : 0, n > 0 ? ev[45] : 0, n > 0 ? ev[46] : 0, n > 0 ? ev[47] : 0, n > 0 ? ev[48] : 0,
          n > 0 ? ev[49] : 0, n > 0 ? ev[50] : 0, n > 0 ? ev[51] : 0);
    IOSleep(20);                                              /* Android waits for the HW switch-done event */
}

static bool
plj110_radio_join(plj110_wdma *d, const uint8_t mac[6], const plj110wifi::bss_info *b)
{
    const uint8_t *ap = b->bssid;
    IOLog("PLJ110 WIFI JOIN: '%.*s' %02x:%02x:%02x:%02x:%02x:%02x %u MHz, own (SA/TA, DEVINFO) %02x:%02x:%02x:%02x:%02x:%02x\n",
        b->ssid_len, (const char *)b->ssid, ap[0], ap[1], ap[2], ap[3], ap[4], ap[5], b->freq_mhz,
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    /* rev252cm6: a fresh join starts without stage 2 keys (PSK PMK or the 1X PMK re-arms them). */
    plj110_ptk_ready = plj110_gtk_ready = plj110_kck_ok = plj110_ext_ptk = false;
    plj110_m1_len = 0; plj110_gtk_len = 0; plj110_gtk_keyid = 0;
    plj110_akm_suite = 0;
    /* The pre-join BSSINFO carries the security mode (Android sends AuthMode 6/7 + EncStatus 6 there), so pick the
     * AKM suite from the AP's RSN IE before it. plj110_join_rsn does the same later for the assoc request. */
    for (unsigned q = 0; q + 2 <= b->ie_len; q += 2u + b->ie[q + 1])
        if (b->ie[q] == 48 && b->ie[q + 1] >= 14 && q + 2u + b->ie[q + 1] <= b->ie_len) {
            unsigned pc = b->ie[q + 8] | b->ie[q + 9] << 8, ao = q + 10 + 4 * pc;
            if (ao + 6 <= q + 2u + b->ie[q + 1] && (b->ie[ao] | b->ie[ao + 1] << 8) >= 1) plj110_akm_suite = b->ie[ao + 5];
            break;
        }
    plj110_radio_dbdc(d);
    if (plj110_starec_live) plj110_radio_starec_remove(d);            /* Android pre-join STAREC len 16 (free old) */
    plj110_radio_bssinfo(d, mac, b, 0);                           /* Android: nicUpdateBssEx before the CH request */
    if (!plj110_radio_ch_privilege(d, b, 3)) { plj110_radio_ch_abort(d, 3); return false; }
    bool ok = plj110_radio_join_granted(d, mac, b);
    plj110_radio_ch_abort(d, 3);                                  /* Android releases it after success too */
    return ok;
}

static bool
plj110_radio_join_granted(plj110_wdma *d, const uint8_t mac[6], const plj110wifi::bss_info *b)
{
    static uint8_t rx[512];
    const uint8_t *ap = b->bssid;
    plj110_radio_starec(d, b, 0, 0);                              /* STA_STATE_1 */

    /* Auth frame, open system, transaction 1 */
    uint8_t fr[128];
    memset(fr, 0, sizeof fr);
    fr[0] = 0xb0;                                             /* FC: mgmt auth */
    memcpy(fr + 4, ap, 6);                                    /* DA */
    memcpy(fr + 10, mac, 6);                                  /* SA */
    memcpy(fr + 16, ap, 6);                                   /* BSSID */
    /* u2SeqCtrl at 22 = 0 (HW fills); body at 24: algo(0), seq(1), status(0). rev252cl: actually write the
     * transaction sequence number 1 (it was left 0; 95.txt: first ACKed Auth answered status 14, out-of-sequence). */
    fr[26] = 1;
    unsigned fl = 24 + 6;
    int n = -1;
    for (unsigned attempt = 1; attempt <= 3 && n < 30; attempt++) {   /* rev252bu: 3 tries -> 3 TX_DONE results */
        if (!plj110_tx_mgmt(d, 0xb, fr, fl)) { IOLog("PLJ110 WIFI JOIN: auth TX stuck\n"); return false; }
        IOLog("PLJ110 WIFI JOIN: auth attempt %u queued on TX15 (see PLJ110 WIFI TXDONE for the air result)\n", attempt);
        n = plj110_wait_mgmt(d, 0xb, mac, rx, sizeof rx, 600);
    }
    if (n < 30) { IOLog("PLJ110 WIFI JOIN: no auth response\n"); return false; }
    uint16_t astatus;
    memcpy(&astatus, rx + 24 + 4, 2);
    IOLog("PLJ110 WIFI JOIN: auth resp seq=%u status=%u\n", rx[24 + 2], astatus);
    if (astatus != 0) return false;

    /* Assoc request: cap, listen interval, SSID, rates */
    memset(fr, 0, sizeof fr);
    fr[0] = 0x00;                                             /* FC: mgmt assoc req */
    memcpy(fr + 4, ap, 6);
    memcpy(fr + 10, mac, 6);
    memcpy(fr + 16, ap, 6);
    unsigned o = 24;
    /* rev252cj: capability and rates from the AP's own beacon. rev252bn..ci sent a fixed 2.4 GHz set with CCK
     * 1/2/5.5/11 Mbps marked basic, which a 5 GHz AP cannot accept (it would answer status 18, rates). ESS, plus
     * short preamble / short slot only where the AP advertises them; listen interval 2 (Android's). */
    bool sec = plj110wifi::fake::joinSecure;
    uint16_t cap = (uint16_t)(0x0001 | (b->caps & (0x0020 | 0x0400)) | (sec ? 0x0010 : 0));
    memcpy(fr + o, &cap, 2); o += 2;
    uint16_t li = 2;
    memcpy(fr + o, &li, 2); o += 2;
    fr[o++] = 0; fr[o++] = b->ssid_len; memcpy(fr + o, b->ssid, b->ssid_len); o += b->ssid_len;   /* SSID */
    bool have_rates = false;
    for (unsigned q = 0; q + 2 <= b->ie_len;) {                  /* Supported Rates (1), Extended Rates (50) */
        uint8_t id = b->ie[q], l = b->ie[q + 1];
        if (q + 2u + l > b->ie_len) break;
        if ((id == 1 || id == 50) && l && o + 2u + l <= sizeof fr) {
            memcpy(fr + o, b->ie + q, 2u + l); o += 2u + l;
            if (id == 1) have_rates = true;
        }
        q += 2u + l;
    }
    if (!have_rates) {                                          /* no IEs kept: OFDM on 5 GHz, b/g on 2.4 GHz */
        static const uint8_t a_rates[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
        static const uint8_t g_rates[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
        fr[o++] = 1; fr[o++] = 8; memcpy(fr + o, b->freq_mhz >= 4900 ? a_rates : g_rates, 8); o += 8;
    }
    if (sec) {                                                  /* rev252cm2: RSN element */
        uint8_t rsn[64];
        unsigned rl = plj110_join_rsn(b, rsn);
        if (rl && o + rl <= sizeof fr) { memcpy(fr + o, rsn, rl); o += rl; }
        IOLog("PLJ110 WIFI JOIN: RSN element %u B (%s): AKM %02x-%02x-%02x:%u\n", rl,
            plj110wifi::fake::joinRsnLen ? "from iOS" : "built", rl >= 22 ? rsn[rl - 6] : 0, rl >= 22 ? rsn[rl - 5] : 0,
            rl >= 22 ? rsn[rl - 4] : 0, rl >= 22 ? rsn[rl - 3] : 0);
    }
    IOLog("PLJ110 WIFI JOIN: assoc request cap %04x listen %u rates from %s, %u B\n", cap, li,
          have_rates ? "beacon" : "default", o);
    if (!plj110_tx_mgmt(d, 0x0, fr, o)) { IOLog("PLJ110 WIFI JOIN: assoc TX stuck\n"); return false; }
    n = plj110_wait_mgmt(d, 0x1, mac, rx, sizeof rx, 1500);       /* assoc response subtype 1 */
    if (n < 6) { IOLog("PLJ110 WIFI JOIN: no assoc response\n"); return false; }
    uint16_t sstatus, aid;
    memcpy(&sstatus, rx + 24 + 2, 2);
    memcpy(&aid, rx + 24 + 4, 2);
    IOLog("PLJ110 WIFI JOIN: assoc resp status=%u aid=%u\n", sstatus, aid & 0x3fff);
    if (sstatus != 0) return false;

    plj110_radio_bssinfo(d, mac, b, 1);                           /* Android aisUpdateBssInfoForJOIN -> nicUpdateBssEx */
    plj110_radio_starec(d, b, 2, (uint16_t)(aid & 0x3fff));       /* STA_STATE_3 = connected */
    IOLog("PLJ110 WIFI JOIN: '%.*s' CONNECTED\n", b->ssid_len, (const char *)b->ssid);
    return true;
}

/* ---------------- rev252cm: data path (open network, no keys) ----------------
 * TX: Ethernet II -> 802.11 data (ToDS, A1 BSSID, A2 us, A3 DA) + LLC/SNAP, same TXD and command ring (TX15,
 * MCU_Q0|ALTX, fixed OFDM 6M, DIS_MAT) as the Auth/Assoc frames that the AP ACKed; type DATA, no TX status.
 * RX: connac3 RXD (nic_rxd_v3.c): 32 B fixed, then groups 4,1,2,3 (16 B each) and 5 (96 B) per GROUP_VLD
 * (DW1 b16-20), + HEADER_OFFSET (DW2 b13-15, x2). DW2 b7 HEADER_TRAN: payload already Ethernet II. Otherwise an
 * 802.11 data frame (FromDS) whose LLC/SNAP is stripped here. Packets of another RXD type are searched for a
 * FromDS data header from our BSSID (as the scan path searches for beacons). */
static unsigned plj110_dtx_unkeyed;
static unsigned plj110_dtx, plj110_dtx_fail, plj110_drx, plj110_drx_bad, plj110_drx_prot, plj110_drx_other, plj110_drx_dumps, plj110_drx_odumps;
static uint8_t plj110_drx_eth[2048];

/* rev252cm4: one line per IPv4/ARP packet (first 160 each way): DNS, DHCP, TCP flags, ICMP. Diagnoses where the
 * captive-portal probe stops (98.txt: IP fine, no sheet).
 * rev252cm5: 99.txt drowned the 160-line TX budget in the 1 Hz gateway ARP keepalive, so the probe's own DNS/TCP TX
 * never appeared (last TX line 224 s, probe traffic 232 s). ARP now has its own 40-line budget per direction and the
 * IPv4 budget is 400. DNS questions get their QNAME decoded and TCP:80 payloads that start like HTTP get their first
 * bytes printed, so the next run shows whether captive.apple.com is ever asked for and what the hijacked 302 says. */
static unsigned plj110_plog[2], plj110_plog_arp[2];
#define PLJ110_PLOG_IP_MAX   400
#define PLJ110_PLOG_ARP_MAX  40
static void
plj110_pkt_log(int rx, const uint8_t *e, unsigned len)
{
    if (len < 14) return;
    unsigned et = e[12] << 8 | e[13];
    const uint8_t *ip = e + 14;
    if (et == 0x0806 && len >= 42) {
        if (plj110_plog_arp[rx] >= PLJ110_PLOG_ARP_MAX) return;
        plj110_plog_arp[rx]++;
        IOLog("PLJ110 WIFI PKT %s: ARP op %u %u.%u.%u.%u -> %u.%u.%u.%u\n", rx ? "RX" : "TX", ip[7], ip[14], ip[15], ip[16],
            ip[17], ip[24], ip[25], ip[26], ip[27]);
        return;
    }
    if (et != 0x0800 || len < 34) return;
    if (plj110_plog[rx] >= PLJ110_PLOG_IP_MAX) return;
    plj110_plog[rx]++;
    unsigned ihl = (ip[0] & 15) * 4, pr = ip[9];
    const uint8_t *l4 = ip + ihl;
    unsigned sp = 0, dp = 0;
    if ((pr == 6 || pr == 17) && 14 + ihl + 4 <= len) { sp = l4[0] << 8 | l4[1]; dp = l4[2] << 8 | l4[3]; }
    IOLog("PLJ110 WIFI PKT %s: %s %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u len %u%s%s%s%s\n", rx ? "RX" : "TX",
        pr == 6 ? "TCP" : pr == 17 ? "UDP" : pr == 1 ? "ICMP" : "IP", ip[12], ip[13], ip[14], ip[15], sp, ip[16], ip[17],
        ip[18], ip[19], dp, len,
        pr == 6 && 14 + ihl + 14 <= len && (l4[13] & 2) ? " SYN" : "", pr == 6 && 14 + ihl + 14 <= len && (l4[13] & 16) ? " ACK" : "",
        pr == 6 && 14 + ihl + 14 <= len && (l4[13] & 4) ? " RST" : "", pr == 6 && 14 + ihl + 14 <= len && (l4[13] & 1) ? " FIN" : "");
    /* DNS: decode the first question's QNAME (UDP 53). */
    if (pr == 17 && (sp == 53 || dp == 53) && 14 + ihl + 12 + 8 <= len) {
        const uint8_t *dns = l4 + 8;
        unsigned avail = len - 14 - ihl - 8;
        unsigned qd = dns[6] << 8 | dns[7];
        if (qd >= 1) {
            char name[80]; unsigned o = 0, p = 12;
            while (p < avail && dns[p] && o < sizeof name - 1) {
                unsigned lbl = dns[p++];
                if (p + lbl > avail) break;
                if (o && o < sizeof name - 1) name[o++] = '.';
                for (unsigned k = 0; k < lbl && o < sizeof name - 1; k++) name[o++] = (char)dns[p + k];
                p += lbl;
            }
            name[o] = 0;
            if (o) IOLog("PLJ110 WIFI DNS %s: %s (%u.%u.%u.%u:%u -> %u.%u.%u.%u:%u)\n", rx ? "RX" : "TX", name, ip[12], ip[13],
                ip[14], ip[15], sp, ip[16], ip[17], ip[18], ip[19], dp);
        }
    }
    /* HTTP: print the first bytes of a TCP:80 payload that looks like a request or response. */
    if (pr == 6 && (sp == 80 || dp == 80) && 14 + ihl + 20 <= len) {
        unsigned thl = (l4[12] >> 4) * 4;
        if (thl >= 20 && 14 + ihl + thl < len) {
            const uint8_t *pl = l4 + thl;
            unsigned plen = len - 14 - ihl - thl;
            unsigned head = plen < 160 ? plen : 160;
            if (head >= 4 && (!memcmp(pl, "GET ", 4) || !memcmp(pl, "POST", 4) || !memcmp(pl, "HEAD", 4) ||
                    !memcmp(pl, "HTTP", 4) || !memcmp(pl, "PUT ", 4))) {
                char text[168]; unsigned o = 0;
                for (unsigned k = 0; k < head && o < sizeof text - 1; k++) {
                    unsigned char c = pl[k];
                    if (c == '\r') continue;
                    text[o++] = (c == '\n') ? '|' : (c >= 0x20 && c < 0x7f) ? (char)c : '.';
                }
                text[o] = 0;
                IOLog("PLJ110 WIFI HTTP %s: %s\n", rx ? "RX" : "TX", text);
            }
        }
    }
}

static bool
plj110_tx_data(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t *eth, unsigned len)
{
    plj110_pkt_log(0, eth, len);
    if (len < 14) return false;
    bool eapol = eth[12] == 0x88 && eth[13] == 0x8e;
    bool mc = (eth[0] & 1) != 0;                               /* multicast/broadcast: GTK, BC WTBL entry */
    /* rev252cm6: before the keys only EAPOL leaves; after PTK/GTK everything does (gen4m fgTransmitKeyExist). */
    if (plj110wifi::fake::joinSecure && !eapol && !(mc ? plj110_gtk_ready : plj110_ptk_ready)) { plj110_dtx_unkeyed++; return false; }
    bool prot = !eapol && (mc ? plj110_gtk_ready : plj110_ptk_ready);  /* PF bit; EAPOL never encrypted */
    if (eapol && len >= 19) IOLog("PLJ110 WIFI EAPOL: TX type %u len %u%s\n", eth[15], len, eth[15] == 3 ? " (key)" : "");
    uint8_t *b = d->va + PLJ110_B_FW;
    uint8_t *f = b + 32;
    unsigned pl = len - 14;
    static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    f[0] = 0x08; f[1] = 0x01; f[2] = 0; f[3] = 0;              /* data, ToDS, duration by HW */
    memcpy(f + 4, bssid, 6);
    memcpy(f + 10, mac, 6);
    memcpy(f + 16, eth, 6);                                    /* A3 = DA */
    f[22] = 0; f[23] = 0;                                      /* sequence: HW SN */
    memcpy(f + 24, snap, 6);
    memcpy(f + 30, eth + 12, 2);
    memcpy(f + 32, eth + 14, pl);
    unsigned flen = 32 + pl;
    unsigned total = 32 + flen;
    uint32_t dw[8] = {};
    dw[0] = (total & 0xffff) | ((((16u + 24u + 6u) >> 1) & 0x7f) << 16) | (2u << 23) | (16u << 25);
    dw[1] = ((mc ? 0u : PLJ110_JOIN_WIDX) & 0xfff) | ((uint32_t)(plj110_join_tgid & 3) << 12) | (2u << 14) | ((24u >> 1) << 16)
        | (0u << 21) | (PLJ110_JOIN_OMAC << 25) | (1u << 31);      /* TID 0, fixed rate; BC widx for multicast */
    dw[2] = 0u | (2u << 4) | (0x7fu << 16);                    /* subtype 0, type DATA, life-time max */
    /* DW3: rev252cm6 PROTECTED_FRAME b1 (nic_connac3x_tx.h CONNAC3X_TX_DESC_PROTECTED_FRAME, gen4m sets it from
     * MSDU_OPT_PROTECTED_FRAME when the peer key exists), BMC b4 + NO_ACK b0 for multicast
     * (nic_txd_v3.c: STA_REC_INDEX_BMCAST -> SET_BMC + SET_NO_ACK). */
    dw[3] = (15u << 11) | (prot ? (1u << 1) : 0u) | (mc ? ((1u << 4) | 1u) : 0u);
    dw[5] = 0;                                                 /* no TX status for data */
    dw[6] = (1u << 10) | (1u << 2) | (1u << 3) | (1u << 16) | (8u << 22);
    memcpy(b, dw, 32);
    bool ok = plj110_wd_tx(d, 15, PLJ110_B_FW, total);
    if (ok) plj110_dtx++; else plj110_dtx_fail++;
    if (plj110_dtx + plj110_dtx_fail <= 6) {
        IOLog("PLJ110 WIFI DATA: TX %s len %u to %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x\n", ok ? "ok" : "FAILED", len,
            eth[0], eth[1], eth[2], eth[3], eth[4], eth[5], eth[12], eth[13]);
    }
    return ok;
}

/* ======================= AWDL data plane (IPv6) =======================
 * TX: drain the awdl0 queue as QoS-data MPDUs (A3 = AWDL BSSID) on the
 * second BSS, but only while an ROC window is open -- the ROC glue
 * sets plj110_awdl_window_open/plj110_awdl_tgid on grant/on-channel
 * and clears it on abort/window end; plj110_awdl_tx_now=1 is
 * the single-channel probe override. RX: decapsulate peer MPDUs found
 * in any RX packet (plj110_scan_take paths + connected RX7) and inject the
 * Ethernet/IPv6 frame into awdl0; learn peer MAC<->IPv6 bindings.
 * Unicast TX still uses the BSS broadcast WTBL entry (bcWidx) until a
 * per-peer STAREC line lands -- logged, not hidden. */
static struct plj110_awdld_counters plj110_awdld_c;
static struct plj110_awdld_peers plj110_awdld_peer_tab;
volatile bool plj110_awdl_window_open;   /* written by ROC glue gate */
static unsigned plj110_awdld_tx_logs, plj110_awdld_rx_logs, plj110_awdld_gate_logs;

static bool
plj110_tx_awdl_data(plj110_wdma *d, const uint8_t *eth, unsigned len)
{
    static uint8_t mpdu[PLJ110_AWDLD_HDR_LEN + 8 + PLJ110_AWDLD_MTU];
    unsigned ml = plj110_awdld_encap(eth, len, plj110wifi::gAwdlMac, mpdu, sizeof mpdu);
    if (!ml) { plj110_awdld_c.tx_drop_bad++; return false; }
    uint8_t *b = d->va + PLJ110_B_FW;
    memcpy(b + 32, mpdu, ml);
    uint32_t dw[8];
    plj110_awdld_txd(dw, ml, plj110_awdld_tid(eth, len), (eth[0] & 1) != 0,
                 plj110_awdl_bc_widx, plj110_awdl_tgid, plj110_awdl_omac);
    memcpy(b, dw, 32);
    bool ok = plj110_wd_tx(d, 15, PLJ110_B_FW, 32 + ml);
    if (ok) {
        plj110_awdld_c.tx_sent++;
        plj110wifi::gAwdlTxFrames++;
        struct plj110_awdld_peer *p = plj110_awdld_peer_find(&plj110_awdld_peer_tab, eth);
        if (p) p->tx++;
    }
    if (plj110_awdld_tx_logs++ < 8)
        IOLog("PLJ110 AWDL DATA: TX %s len %u to %02x:%02x:%02x:%02x:%02x:%02x nh %u tid %u widx %u tgid %u\n",
              ok ? "queued-to-fw" : "FAILED", len, eth[0], eth[1], eth[2], eth[3], eth[4], eth[5],
              len >= 14 + 7 ? eth[14 + 6] : 0, plj110_awdld_tid(eth, len), plj110_awdl_bc_widx, plj110_awdl_tgid);
    return ok;
}

static void
plj110_awdl_data_drain(plj110_wdma *d)
{
    using namespace plj110wifi::fake;
    if (!plj110wifi::awdl_enabled() || !lock) return;
    bool gate = plj110_awdl_bss_active &&
                (plj110_awdl_window_open || plj110_arg("plj110_awdl_tx_now", 0) == 1);
    static uint8_t frame[AWDL_TXQ_MAX];
    for (unsigned k = 0; k < 16; k++) {
        unsigned fl = 0;
        bool expired = false, queued = false;
        IOLockLock(lock);
        if (awdl_txq_head != awdl_txq_tail) {
            queued = true;
            if (plj110_ms_since(awdl_txq_at[awdl_txq_tail]) > 2000) {
                expired = true;
                awdl_txq_tail = (awdl_txq_tail + 1) % AWDL_TXQ_N;
            } else if (gate) {
                fl = awdl_txq_len[awdl_txq_tail];
                memcpy(frame, awdl_txq[awdl_txq_tail], fl);
                awdl_txq_tail = (awdl_txq_tail + 1) % AWDL_TXQ_N;
            }
        }
        IOLockUnlock(lock);
        if (expired) { plj110_awdld_c.tx_expired++; continue; }
        if (!queued) break;
        if (!fl) {   /* head frame is fresh but the window is closed */
            if (plj110_awdld_gate_logs++ < 4)
                IOLog("PLJ110 AWDL DATA: tx queued, ROC window closed (bss_active=%d); holding, expires in 2 s\n",
                      plj110_awdl_bss_active ? 1 : 0);
            break;
        }
        plj110_tx_awdl_data(d, frame, fl);
    }
}

/* Deliver one validated Ethernet/IPv6 peer frame into awdl0. */
static void
plj110_rx_awdl_eth(const uint8_t *eth, unsigned len)
{
    plj110_awdld_c.rx_frames++;
    if (eth[0] & 1) plj110_awdld_c.rx_mcast++;
    plj110_awdld_peer_learn(&plj110_awdld_peer_tab, eth, len, plj110_ms_since(0));
    if (plj110_awdld_rx_logs++ < 8)
        IOLog("PLJ110 AWDL DATA: RX len %u from %02x:%02x:%02x:%02x:%02x:%02x nh %u peers %u -> awdl0\n",
              len, eth[6], eth[7], eth[8], eth[9], eth[10], eth[11],
              len >= 14 + 7 ? eth[14 + 6] : 0,
              plj110_awdld_peer_count(&plj110_awdld_peer_tab, plj110_ms_since(0), 60000));
    plj110wifi::awdl_rx_inject(eth, len);
}

static bool
plj110_rx_awdl_data(const uint8_t *p, unsigned n)
{
    if (!plj110wifi::awdl_enabled()) return false;
    static uint8_t eth[PLJ110_AWDLD_ETH_MAX];
    unsigned el = plj110_awdld_find_rx(p, n, plj110wifi::gAwdlMac, eth, sizeof eth);
    if (!el) return false;
    plj110_rx_awdl_eth(eth, el);
    return true;
}

/* ======================= rev252cm6: WPA2 stage 2, 4-way handshake + keys ======================= *
 * gen4m order (android-join-2 kmsg 55.93, RUC-Mobile 802.1X): M1 (KeyInfo 0x008a) -> M2 (0x010a) -> M3 (0x13ca)
 * -> PTK install (STAREC INSTALL_KEY_V3, wlanIdx = the AP's, pairwise CCMP-128 TK 16 B) -> M4 (0x030a) -> GTK
 * install (BC WTBL entry 0, keyid from the GTK KDE). iOS keeps KCK/KEK/TK in firmware too: userspace only sets the
 * PMK (APPLE80211_IOC_CIPHER_KEY, cipher 6, 32 B), so the handshake runs here like stage 1 assumed.
 * PTK = PRF-512(PMK, "Pairwise key expansion", minmax(AA,SPA) || minmax(ANonce,SNonce)) (802.11i H.4), KCK 16,
 * KEK 16, TK 16. MIC version 2 = HMAC-SHA1-128(KCK, EAPOL-Key body, MIC field zeroed), version 1 = HMAC-MD5-128
 * (wpa_supplicant wpa_eapol_key_mic). GTK KDE 00-0F-AC-01: info byte bits0-1 KeyID, bit2 Tx (wpa.c gd.keyidx/gd.tx);
 * AES Key Wrap (RFC 3394) unwrapped with the KEK when the Secure bit is set. Key install mirrors gen4m
 * wlanSetAddKeyImpl -> nicUniCmdInstallKey (UNI_CMD_STAREC_INSTALL_KEY3 tag 0x27, 68 B): pairwise widx = the AP
 * STAREC (PLJ110_JOIN_WIDX), group widx = 0 = the BSSINFO u2BcMcWlanidx BC entry. */
/* These headers have no __cplusplus guards: without extern "C" the C++ TU
 * mangles the references and the link fails against the C-built corecrypto
 * objects (ccrypto.o / cchmac.o). */
extern "C" {
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha1.h>
#include <corecrypto/ccaes.h>
}
#include <sys/random.h>                                        /* read_random: the SNonce */

/* PRF with HMAC-SHA1 (802.11i H.4): R_i = HMAC(key, label || 0 || data || i), concatenated then truncated. */
static void
plj110_prf512(const uint8_t key[32], const char *label, const uint8_t *data, unsigned dlen, uint8_t out[64])
{
    unsigned ll = strlen(label);
    uint8_t buf[64 + 128];
    if (ll + 2 + dlen > sizeof buf - 1) { memset(out, 0, 64); return; }
    memcpy(buf, label, ll);
    buf[ll] = 0;
    memcpy(buf + ll + 1, data, dlen);
    const struct ccdigest_info *di = ccsha1_di();
    for (unsigned i = 0; i < 4; i++) {
        buf[ll + 1 + dlen] = (uint8_t)i;
        cchmac(di, 32, key, ll + 2 + dlen, buf, out + 20 * i);
    }
}

/* EAPOL-Key MIC: version 1 = HMAC-MD5-128 (corecrypto here has no MD5: logged unsupported), version 2+ =
 * HMAC-SHA1-128 (first 16 bytes). RUC-Mobile uses version 2 (android-join-2 KeyInfo 0x...8a/0x...0a/0x...ca). */
static void
plj110_eapol_mic(const uint8_t *kck, unsigned klen, unsigned ver, const uint8_t *body, unsigned blen, uint8_t mic[16])
{
    uint8_t hash[64];
    const struct ccdigest_info *di = ccsha1_di();
    cchmac(di, klen, kck, blen, body, hash);
    memcpy(mic, hash, 16);
}

/* RFC 3394 AES Key Wrap unwrap with a 128-bit KEK; returns the plain length or 0.
 * The kernel's corecrypto links CBC only (ccrypto.o: ccaes_cbc_*), no ECB: one ECB block = one CBC block with a
 * zero IV (P = D(C) xor IV). */
static bool
plj110_aes_dec_block(const uint8_t kek[16], const uint8_t in[16], uint8_t out[16])
{
    const ccmode_cbc *dec = ccaes_cbc_decrypt_mode();
    cccbc_ctx_decl(dec->size, ctx);
    cccbc_iv iv;                                                /* cccbc_iv = a 16 B aligned struct */
    memset(&iv, 0, sizeof iv);
    cccbc_init(dec, ctx, 16, kek);
    bool ok = cccbc_update(dec, ctx, &iv, 1, in, out) == 0;
    cccbc_ctx_clear(dec->size, ctx);
    return ok;
}
static unsigned
plj110_key_unwrap(const uint8_t kek[16], const uint8_t *in, unsigned inlen, uint8_t *out)
{
    if (inlen < 24 || inlen % 8 || inlen > 40) return 0;       /* 16, 24 or 32 B key */
    unsigned n = inlen / 8 - 1;
    uint8_t a[16], r[4][8];
    memcpy(a, in, 8);
    for (unsigned i = 0; i < n; i++) memcpy(r[i], in + 8 + 8 * i, 8);
    for (int j = 5; j >= 0; j--) {
        for (unsigned i = n; i >= 1; i--) {
            uint64_t t = (uint64_t)(6u * (unsigned)j + i);
            uint8_t b[16];
            for (unsigned k = 0; k < 8; k++) b[k] = a[k] ^ (uint8_t)(t >> (56 - 8 * k));
            memcpy(b + 8, r[i - 1], 8);
            if (!plj110_aes_dec_block(kek, b, b)) return 0;
            memcpy(a, b, 8);
            memcpy(r[i - 1], b + 8, 8);
        }
    }
    static const uint8_t iv[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };
    if (memcmp(a, iv, 8)) return 0;
    for (unsigned i = 0; i < n; i++) memcpy(out + 8 * i, r[i], 8);
    return 8 * n;
}

/* gen4m nicUniCmdInstallKey: UNI_CMD_STAREC {bss 0, widxL} + tag 0x27 (68 B). */
static bool
plj110_radio_install_key(plj110_wdma *d, bool pairwise, const uint8_t *peer, uint8_t widx, uint8_t keyid, const uint8_t *key,
    unsigned keylen, const uint8_t *rsc)
{
    static uint8_t ev[256];
    uint8_t pl[8 + 68] = {};
    pl[0] = 0;
    pl[1] = widx;
    uint8_t *t = pl + 8;
    uint16_t tl = 68;
    t[0] = 0x27; t[1] = 0;                                     /* u2Tag first, then u2Length (our other TLVs) */
    memcpy(t + 2, &tl, 2);
    t[4] = 1;                                                  /* ucAddRemove 1 = add */
    t[5] = pairwise ? 1 : 0;                                   /* ucTxKey */
    t[6] = pairwise ? 1 : 0;                                   /* ucKeyType 1 = unicast */
    t[7] = 0;                                                  /* ucIsAuthenticator */
    memcpy(t + 8, peer, 6);
    t[14] = 0;                                                 /* ucBssIdx */
    t[15] = 4;                                                 /* ucAlgorithmId CIPHER_SUITE_CCMP */
    t[16] = keyid;
    t[17] = (uint8_t)keylen;
    t[18] = widx;
    t[19] = 0;                                                 /* ucMgmtProtection */
    memcpy(t + 20, key, keylen > 32 ? 32 : keylen);
    if (rsc) memcpy(t + 52, rsc, 8);
    int n = plj110_wd_unicmd(d, 0x03, 0x07, pl, sizeof pl, 0x01, ev, sizeof ev, 1000);
    IOLog("PLJ110 WIFI KEY: install %s widx %u keyid %u len %u -> %s\n", pairwise ? "PTK" : "GTK", widx, keyid, keylen,
        n > 0 ? "answered" : "NO CMD_RESULT");
    return n > 0;
}

/* Build an EAPOL-Key body: descriptor 2, KeyInfo, lengths, replay, nonce, RSC, zero MIC, key data. */
static unsigned
plj110_eapol_key_body(uint8_t *body, uint16_t keyinfo, uint16_t keylen16, const uint8_t *replay, const uint8_t *nonce,
    const uint8_t *rsc, const uint8_t *keydata, unsigned kdlen)
{
    memset(body, 0, 95 + kdlen);
    body[0] = 2;                                               /* descriptor type RSN */
    memcpy(body + 1, &keyinfo, 2);
    memcpy(body + 3, &keylen16, 2);
    if (replay) memcpy(body + 5, replay, 8);
    if (nonce) memcpy(body + 13, nonce, 32);
    if (rsc) memcpy(body + 61, rsc, 8);
    memcpy(body + 93, &kdlen, 2);
    if (kdlen) memcpy(body + 95, keydata, kdlen);
    return 95 + kdlen;
}

static bool
plj110_tx_eapol(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6], uint8_t eapover, const uint8_t *body, unsigned blen)
{
    uint8_t eth[128];
    if (blen > sizeof eth - 18) return false;
    memcpy(eth, bssid, 6);                                     /* DA = AP */
    memcpy(eth + 6, mac, 6);
    eth[12] = 0x88; eth[13] = 0x8e;
    eth[14] = eapover; eth[15] = 3;                            /* EAPOL-Key */
    memcpy(eth + 16, &blen, 2);
    memcpy(eth + 18, body, blen);
    return plj110_tx_data(d, mac, bssid, eth, 18u + blen);
}

/* PTK from the PMK; KCK/KEK/TK split (CCMP-128). */
static void
plj110_derive_ptk(const uint8_t mac[6], const uint8_t bssid[6])
{
    using namespace plj110wifi::fake;
    uint8_t data[6 + 6 + 32 + 32], *o = data;
    if (memcmp(bssid, mac, 6) < 0) { memcpy(o, bssid, 6); memcpy(o + 6, mac, 6); }
    else { memcpy(o, mac, 6); memcpy(o + 6, bssid, 6); }
    o += 12;
    if (memcmp(plj110_anonce, plj110_snonce, 32) < 0) { memcpy(o, plj110_anonce, 32); memcpy(o + 32, plj110_snonce, 32); }
    else { memcpy(o, plj110_snonce, 32); memcpy(o + 32, plj110_anonce, 32); }
    uint8_t ptk[64];
    plj110_prf512(pmk, "Pairwise key expansion", data, sizeof data, ptk);
    memcpy(plj110_kck, ptk, 16);
    memcpy(plj110_kek, ptk + 16, 16);
    memcpy(plj110_tk, ptk + 32, 16);
    plj110_kck_ok = true;
}

/* EAPOL-Key frame fields inside an Ethernet frame. */
struct plj110_keyframe {
    uint16_t keyinfo, keylen16, kdlen;
    const uint8_t *replay, *nonce, *rsc, *mic, *keydata;
    uint8_t *body;                                             /* points into the Ethernet frame */
    unsigned blen;
    uint8_t ver;                                               /* EAPOL proto version from the header */
};

static bool
plj110_key_parse(const uint8_t *eth, unsigned len, plj110_keyframe *kf)
{
    memset(kf, 0, sizeof *kf);
    if (len < 18 + 95) return false;
    uint16_t blen;
    memcpy(&blen, eth + 16, 2);
    if (18u + blen > len || blen < 95) return false;
    kf->ver = eth[14];
    kf->body = __DECONST(uint8_t *, eth + 18);
    kf->blen = blen;
    const uint8_t *b = eth + 18;
    memcpy(&kf->keyinfo, b + 1, 2);
    memcpy(&kf->keylen16, b + 3, 2);
    memcpy(&kf->kdlen, b + 93, 2);
    if (95u + kf->kdlen != blen) return false;
    kf->replay = b + 5;
    kf->nonce = b + 13;
    kf->rsc = b + 61;
    kf->mic = b + 77;
    kf->keydata = b + 95;
    return true;
}

/* Verify the MIC of a received key frame (kck required). */
static bool
plj110_key_mic_ok(plj110_keyframe *kf, const uint8_t *kck)
{
    uint8_t zero[16], mic[16];
    memcpy(zero, kf->mic, 16);
    memset(kf->body + 77, 0, 16);
    plj110_eapol_mic(kck, 16, kf->keyinfo & 3, kf->body, kf->blen, mic);
    memcpy(kf->body + 77, zero, 16);
    return !memcmp(mic, kf->mic, 16);
}

/* Parse the GTK KDE (00-0F-AC-01) out of the key data; unwraps when secure. Returns the GTK length or 0. */
static unsigned
plj110_parse_gtk(const plj110_keyframe *kf, bool secure, uint8_t *gtk, unsigned cap, uint8_t *keyid)
{
    if (!kf->kdlen) return 0;
    const uint8_t *kd = kf->keydata;
    unsigned o = 0;
    while (o + 2 <= kf->kdlen) {
        uint8_t t = kd[o], l = kd[o + 1];
        if (l < 4 || o + 2u + l > kf->kdlen) break;
        if (t == 0xdd && !memcmp(kd + o + 2, "\x00\x0f\xac\x01", 4) && l >= 6) {
            const uint8_t *g = kd + o + 6;                     /* info byte then data */
            unsigned gl = l - 5;
            *keyid = g[0] & 0x3;
            if (secure && gl >= 24 && gl <= 40) {
                unsigned n = plj110_key_unwrap(plj110_kek, g + 1, gl, gtk);
                if (!n || n > cap) { IOLog("PLJ110 WIFI KEY: GTK unwrap FAILED (wrapped %u)\n", gl); return 0; }
                return n;
            }
            if (gl <= cap) { memcpy(gtk, g + 1, gl); return gl; }
            return 0;
        }
        o += 2u + l;
    }
    return 0;
}

/* M1 -> SNonce + PTK + M2. */
static void
plj110_4wh_m2(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6])
{
    using namespace plj110wifi::fake;
    plj110_keyframe kf;
    if (!plj110_key_parse(plj110_m1, plj110_m1_len, &kf)) { plj110_m1_len = 0; return; }
    if (!pmkSet) { IOLog("PLJ110 WIFI KEY: M1 held, PMK not set yet (1X EAP pending)\n"); return; }
    memcpy(plj110_anonce, kf.nonce, 32);
    read_random(plj110_snonce, sizeof plj110_snonce);
    plj110_derive_ptk(mac, bssid);
    uint16_t ki = (uint16_t)((kf.keyinfo & 3) | 0x100 | 0x08); /* version | MIC | pairwise */
    uint8_t body[96];
    unsigned bl = plj110_eapol_key_body(body, ki, 0, kf.replay, plj110_snonce, NULL, NULL, 0);
    plj110_eapol_mic(plj110_kck, 16, kf.keyinfo & 3, body, bl, body + 77);
    bool ok = plj110_tx_eapol(d, mac, bssid, kf.ver, body, bl);
    IOLog("PLJ110 WIFI KEY: M1 -> PTK (KCK/KEK/TK 16/16/16), M2 keyinfo %04x -> %s\n", ki, ok ? "sent" : "SEND FAILED");
}

/* M3 -> verify, install PTK + GTK, M4. */
static void
plj110_4wh_m3(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t *eth, unsigned len)
{
    using namespace plj110wifi::fake;
    plj110_keyframe kf;
    if (!plj110_key_parse(eth, len, &kf)) return;
    if (!plj110_key_mic_ok(&kf, plj110_kck)) { IOLog("PLJ110 WIFI KEY: M3 MIC BAD\n"); return; }
    IOLog("PLJ110 WIFI KEY: M3 ok (keyinfo %04x, %u B key data)\n", kf.keyinfo, kf.kdlen);
    if (!plj110_radio_install_key(d, true, bssid, PLJ110_JOIN_WIDX, 0, plj110_tk, 16, NULL)) return;
    plj110_ptk_ready = true;
    if (!plj110_ext_ptk) {                                         /* ext PTK: userspace sends its own M4 */
        uint16_t ki = (uint16_t)((kf.keyinfo & 3) | 0x100 | 0x08 | 0x200);   /* + Secure, like Android M4 0x030a */
        uint8_t body[96];
        unsigned bl = plj110_eapol_key_body(body, ki, 0, kf.replay, NULL, NULL, NULL, 0);
        plj110_eapol_mic(plj110_kck, 16, kf.keyinfo & 3, body, bl, body + 77);
        bool ok = plj110_tx_eapol(d, mac, bssid, kf.ver, body, bl);
        IOLog("PLJ110 WIFI KEY: M4 keyinfo %04x -> %s; unicast data %s\n", ki, ok ? "sent" : "SEND FAILED",
            plj110_ptk_ready ? "PROTECTED" : "open");
    } else IOLog("PLJ110 WIFI KEY: PTK installed (userspace PTK); unicast data PROTECTED\n");
    if (kf.kdlen) {                                            /* GTK from M3 (Secure set) */
        uint8_t kid = 0;
        unsigned gl = plj110_parse_gtk(&kf, (kf.keyinfo & 0x200) != 0, plj110_gtk, sizeof plj110_gtk, &kid);
        if (gl) {
            plj110_gtk_len = gl; plj110_gtk_keyid = kid;
            if (plj110_radio_install_key(d, false, bssid, 0, kid, plj110_gtk, gl, kf.rsc)) {
                plj110_gtk_ready = true;
                IOLog("PLJ110 WIFI KEY: GTK %u B keyid %u installed (BC entry), broadcasts protected\n", gl, kid);
            }
        }
    }
}

/* GTK rekey M1 -> install + GTK M2. */
static void
plj110_gtk_m1(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t *eth, unsigned len)
{
    plj110_keyframe kf;
    if (!plj110_key_parse(eth, len, &kf)) return;
    if (!plj110_key_mic_ok(&kf, plj110_kck)) { IOLog("PLJ110 WIFI KEY: GTK M1 MIC BAD\n"); return; }
    uint8_t kid = 0;
    unsigned gl = plj110_parse_gtk(&kf, (kf.keyinfo & 0x200) != 0, plj110_gtk, sizeof plj110_gtk, &kid);
    if (!gl) { IOLog("PLJ110 WIFI KEY: GTK M1 without a usable GTK KDE\n"); return; }
    plj110_gtk_len = gl; plj110_gtk_keyid = kid;
    if (!plj110_radio_install_key(d, false, bssid, 0, kid, plj110_gtk, gl, kf.rsc)) return;
    plj110_gtk_ready = true;
    if (plj110_ext_ptk) { IOLog("PLJ110 WIFI KEY: rekey GTK installed (userspace PTK)\n"); return; }
    uint16_t ki = (uint16_t)((kf.keyinfo & 3) | 0x100 | 0x200);          /* Android GTK M2 0x0302 */
    uint8_t body[96];
    unsigned bl = plj110_eapol_key_body(body, ki, 0, kf.replay, NULL, NULL, NULL, 0);
    plj110_eapol_mic(plj110_kck, 16, kf.keyinfo & 3, body, bl, body + 77);
    bool ok = plj110_tx_eapol(d, mac, bssid, kf.ver, body, bl);
    IOLog("PLJ110 WIFI KEY: rekey GTK %u B keyid %u, GTK M2 keyinfo %04x -> %s\n", gl, kid, ki, ok ? "sent" : "SEND FAILED");
}

/* EAPOL-Key frames from the AP, intercepted in the radio thread (RX4/RX7). Returns true when consumed here;
 * false = hand the frame to the network stack (ext-PTK mode: userspace runs the handshake). */
static bool
plj110_rx_eapol_key(plj110_wdma *d, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t *eth, unsigned len)
{
    using namespace plj110wifi::fake;
    if (len < 20) return true;
    uint16_t keyinfo;
    memcpy(&keyinfo, eth + 18 + 1, 2);
    if ((keyinfo & 3) == 1) IOLog("PLJ110 WIFI KEY: AP uses MIC version 1 (HMAC-MD5); this build only does SHA1\n");
    bool ack = keyinfo & 0x80, pair = keyinfo & 0x08, mic = keyinfo & 0x100, secure = keyinfo & 0x200;
    if (ack && pair && !mic && !secure) {                      /* M1 */
        if (len > sizeof plj110_m1) return true;
        memcpy(plj110_m1, eth, len); plj110_m1_len = len;
        if (plj110_ext_ptk) return false;                          /* userspace drives the handshake: forward M1 */
        if (status.state == plj110wifi::STA_UP) plj110_4wh_m2(d, mac, bssid);
        else IOLog("PLJ110 WIFI KEY: M1 stored (%u B), not associated yet\n", len);
        return true;
    }
    if (ack && !pair && mic) {                                 /* GTK M1 */
        if (plj110_ptk_ready || plj110_ext_ptk) plj110_gtk_m1(d, mac, bssid, eth, len);
        return true;
    }
    if (!ack && pair && mic) {                                 /* M3 (Install bit varies) */
        if (plj110_kck_ok) plj110_4wh_m3(d, mac, bssid, eth, len);
        else IOLog("PLJ110 WIFI KEY: M3 without a derived KCK (PMK missing at M1?)\n");
        return true;
    }
    IOLog("PLJ110 WIFI KEY: RX keyinfo %04x ignored\n", keyinfo);
    return true;
}

/* 802.11 data frame at h (len bytes) -> Ethernet in plj110_drx_eth; returns its length, 0 if nothing to deliver. */
static unsigned
plj110_rx_80211(const uint8_t *h, unsigned len, const uint8_t mac[6])
{
    if (len < 24) { plj110_drx_bad++; return 0; }
    uint8_t fc0 = h[0], fc1 = h[1];
    if ((fc0 & 0x0c) != 0x08) { plj110_drx_other++; return 0; }
    if (fc0 & 0x40) return 0;                                  /* null / QoS null */
    if ((fc1 & 3) != 2) { plj110_drx_other++; return 0; }          /* not FromDS */
    bool prot = (fc1 & 0x40) != 0;                             /* rev252cm6: keys may exist now */
    if (prot && !plj110_ptk_ready && !plj110_gtk_ready) { plj110_drx_prot++; return 0; }
    const uint8_t *da = h + 4, *sa = h + 16;
    if (memcmp(da, mac, 6) && !(da[0] & 1)) { plj110_drx_other++; return 0; }
    if (!memcmp(sa, mac, 6)) return 0;                         /* our own broadcast echoed by the AP */
    unsigned hl = 24;
    if (fc0 & 0x80) {
        if (len >= 26 && (h[24] & 0x80)) { plj110_drx_bad++; return 0; }   /* A-MSDU: not negotiated */
        hl += 2;
        if (fc1 & 0x80) hl += 4;                               /* +HTC */
    }
    if (prot) hl += 8;                                         /* CCMP header (PN + KeyID), FW decrypted */
    unsigned ccmp_tail = prot ? 8 : 0;                         /* CCMP MIC after the payload */
    if (len < hl + 8 + ccmp_tail) { plj110_drx_bad++; return 0; }
    const uint8_t *l = h + hl;
    if (l[0] != 0xaa || l[1] != 0xaa || l[2] != 0x03 || l[3] || l[4] || (l[5] && l[5] != 0xf8)) { plj110_drx_bad++; return 0; }
    unsigned pl = len - hl - 8 - ccmp_tail;
    if (14 + pl > sizeof plj110_drx_eth) { plj110_drx_bad++; return 0; }
    memcpy(plj110_drx_eth, da, 6);
    memcpy(plj110_drx_eth + 6, sa, 6);
    memcpy(plj110_drx_eth + 12, l + 6, 2);
    memcpy(plj110_drx_eth + 14, l + 8, pl);
    return 14 + pl;
}

/* One RX packet (any ring) while associated. Returns Ethernet length in plj110_drx_eth, 0 if none. */
static unsigned
plj110_rx_data(plj110_wdma *d, const uint8_t *p, unsigned n, const uint8_t mac[6], const uint8_t bssid[6])
{
    if (n < 32) return 0;
    uint32_t dw0, dw1, dw2;
    memcpy(&dw0, p, 4); memcpy(&dw1, p + 4, 4); memcpy(&dw2, p + 8, 4);
    unsigned cnt = dw0 & 0xffff;
    if (cnt < 32 || cnt > n) cnt = n;
    unsigned r = 0;
    bool structured = (dw0 >> 27) == 2;                        /* RX_PKT_TYPE_RX_DATA */
    if (structured) {
        unsigned g = (dw1 >> 16) & 0x1f, off = 32;
        off += (g & 8 ? 16 : 0) + (g & 1 ? 16 : 0) + (g & 2 ? 16 : 0) + (g & 4 ? 16 : 0) + (g & 16 ? 96 : 0);
        off += ((dw2 >> 13) & 7) << 1;
        if (off + 14 > cnt) plj110_drx_bad++;
        else if (dw2 & (1u << 7)) {                            /* HEADER_TRAN: Ethernet II already (FW decrypted) */
            unsigned el = cnt - off;
            if (el > sizeof plj110_drx_eth) plj110_drx_bad++;
            else if (!memcmp(p + off, plj110wifi::gAwdlMac, 6)) {
                /* FW translated an AWDL-BSS frame to Ethernet: dst is the
                 * AWDL MAC, so this is awdl0 traffic, never en0's. */
                memcpy(plj110_drx_eth, p + off, el);
                if (plj110_awdld_check_eth(plj110_drx_eth, el) == PLJ110_AWDLD_OK)
                    plj110_rx_awdl_eth(plj110_drx_eth, el);
                else plj110_awdld_c.rx_bad++;
            }
            else if (memcmp(p + off, mac, 6) && !(p[off] & 1)) plj110_drx_other++;
            else { memcpy(plj110_drx_eth, p + off, el); r = el; }
        } else r = plj110_rx_80211(p + off, cnt - off, mac);
    } else {
        for (unsigned o = 16; o + 32 <= n && o <= 196; o += 2) {
            if ((p[o] & 0x0c) != 0x08 || (p[o + 1] & 3) != 2) continue;
            if (memcmp(p + o + 10, bssid, 6)) continue;        /* A2 = BSSID */
            if (memcmp(p + o + 4, mac, 6) && !(p[o + 4] & 1)) continue;
            r = plj110_rx_80211(p + o, n - o, mac);
            structured = true;
            break;
        }
    }
    if (structured && plj110_drx_dumps < 6) {
        plj110_drx_dumps++;
        uint32_t w[16] = {};
        memcpy(w, p, n < sizeof w ? n : sizeof w);
        IOLog("PLJ110 WIFI DATA: RX len %u -> eth %u: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x "
              "%08x %08x %08x %08x\n", n, r, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11],
              w[12], w[13], w[14], w[15]);
    }
    if (r) {
        plj110_drx++;
        plj110_pkt_log(1, plj110_drx_eth, r);
        if (r >= 20 && plj110_drx_eth[12] == 0x88 && plj110_drx_eth[13] == 0x8e) {
            if (plj110_drx_eth[15] == 3) {                         /* rev252cm6: key frames run the 4WH in here */
                if (plj110_rx_eapol_key(d, mac, bssid, plj110_drx_eth, r)) return 0;   /* consumed, not for the stack */
                return r;                                      /* ext-PTK mode: userspace answers M1/M3 */
            }
            IOLog("PLJ110 WIFI EAPOL: RX type %u len %u (EAP code %u) -> userspace\n", plj110_drx_eth[15], r,
                r > 18 ? plj110_drx_eth[18] : 0);
        }
    }
    return r;
}

/* Deauthentication (12) / disassociation (10) from our AP: reason code, or -1. */
static int
plj110_rx_kick(const uint8_t *p, unsigned n, const uint8_t mac[6], const uint8_t bssid[6])
{
    static const uint8_t st[2] = { 0x0c, 0x0a };
    for (unsigned k = 0; k < 2; k++) {
        unsigned o = plj110_find_mgmt(p, n, st[k], mac);
        if (o && o + 26 <= n && !memcmp(p + o + 10, bssid, 6)) {
            uint32_t rd0; memcpy(&rd0, p, 4);
            IOLog("PLJ110 WIFI DATA: %s at +%u (rxd0 %08x len %u): fc %02x%02x A1 %02x:%02x:%02x:%02x:%02x:%02x A2 "
                "%02x:%02x:%02x:%02x:%02x:%02x seq %02x%02x reason %u\n", k ? "disassoc" : "deauth", o, rd0, n, p[o],
                p[o + 1], p[o + 4], p[o + 5], p[o + 6], p[o + 7], p[o + 8], p[o + 9], p[o + 10], p[o + 11], p[o + 12],
                p[o + 13], p[o + 14], p[o + 15], p[o + 23], p[o + 22], p[o + 24] | p[o + 25] << 8);
            return p[o + 24] | p[o + 25] << 8;
        }
    }
    return -1;
}

/* rev252cm3: gen4m nicUniCmdRemoveStaRec: STAREC {bss 0, widx} + tag REMOVE 0x25 {len 8, ucActionType 0 = STA}. */
static void
plj110_radio_starec_remove(plj110_wdma *d)
{
    static uint8_t ev[256];
    uint8_t pl[8 + 8] = {};
    pl[0] = 0;
    pl[1] = PLJ110_JOIN_WIDX;
    pl[8] = 0x25; pl[10] = 8;
    pl[12] = 0;
    int n = plj110_wd_unicmd(d, 0x03, 0x07, pl, sizeof pl, 0x01, ev, sizeof ev, 1000);
    plj110_starec_live = false;
    IOLog("PLJ110 WIFI LEAVE: STAREC remove widx %u -> %s\n", PLJ110_JOIN_WIDX, n > 0 ? "answered" : "NO CMD_RESULT");
}

/* rev252cm2: tear down an association (Android aisFsmDisconnect: deauth to the AP, STAREC back to state 1, BSSINFO
 * not connected). 96.txt: iOS left and rejoined RUC-Web with none of this; the rejoin's first BSSINFO got no
 * CMD_RESULT and RX7 never delivered again. */
static plj110wifi::bss_info plj110_cur_bss;
static bool plj110_assoc;
static void
plj110_radio_leave(plj110_wdma *d, const uint8_t mac[6], bool send_deauth, const char *why)
{
    if (!plj110_assoc) return;
    plj110_assoc = false;
    /* rev252cm6: drop the stage 2 key state; the firmware STAREC remove invalidates its WTBL keys. */
    plj110_ptk_ready = plj110_gtk_ready = plj110_kck_ok = plj110_ext_ptk = false;
    plj110_m1_len = 0; plj110_gtk_len = 0; plj110_gtk_keyid = 0;
    memset(plj110_kck, 0, sizeof plj110_kck); memset(plj110_kek, 0, sizeof plj110_kek);
    memset(plj110_tk, 0, sizeof plj110_tk); memset(plj110_gtk, 0, sizeof plj110_gtk);
    const plj110wifi::bss_info *b = &plj110_cur_bss;
    if (send_deauth) {
        uint8_t fr[26] = {};
        fr[0] = 0xc0;                                          /* deauthentication */
        memcpy(fr + 4, b->bssid, 6);
        memcpy(fr + 10, mac, 6);
        memcpy(fr + 16, b->bssid, 6);
        fr[24] = 3;                                            /* reason 3: STA leaving */
        bool ok = plj110_tx_mgmt(d, 0x0c, fr, sizeof fr);
        IOLog("PLJ110 WIFI LEAVE: deauth to %02x:%02x:%02x:%02x:%02x:%02x %s\n", b->bssid[0], b->bssid[1], b->bssid[2],
            b->bssid[3], b->bssid[4], b->bssid[5], ok ? "queued" : "FAILED");
        IOSleep(20);
    }
    plj110_radio_bssinfo(d, mac, b, 2);                            /* ConnState 1, BSSID + AP widx kept */
    plj110_radio_starec_remove(d);                                 /* Android cnmStaFreeAllStaByNetwork */
    IOLog("PLJ110 WIFI LEAVE: '%.*s' torn down (%s)\n", b->ssid_len, (const char *)b->ssid, why);
}

static void
plj110_wifi_radio_loop(plj110_wdma *d)
{
    using namespace plj110wifi::fake;
    static uint8_t ev[2048];
    uint8_t mac[6] = { 0x02, 0x58, 0x39, 0x57, 0x46, 0x01 };
    if (lock) memcpy(mac, status.mac, 6);
    if (!lock) {
        IOLog("PLJ110 WIFI RADIO: en0/station not started (configd not up yet?); waiting\n");
        for (unsigned k = 0; k < 600 && !lock; k++) IOSleep(100);
        if (!lock) { IOLog("PLJ110 WIFI RADIO: no station; giving up\n"); return; }
        memcpy(mac, status.mac, 6);
    }
    if (!plj110_r4_setup(d)) return;
    if (plj110_arg("plj110_wifi_domain", 1) == 1) plj110_radio_domain(d);   /* Android: rlmDomainSendCmd, then NVRAM */
    plj110_radio_nvram(d);                                   /* Android: wlanLoadManufactureData before networks */
    plj110_radio_activate(d, mac);
    plj110_radio_activate_awdl(d, mac);   /* second BSS for software AWDL; failure non-fatal */
    plj110_awdl_rx_filter_on(d);           /* action-frame RX filter for AWDL probe */
    IOLockLock(lock);
    rcount = 0;
    realUp = true;
    IOLockUnlock(lock);
    IOLog("PLJ110 WIFI RADIO: up; MAC %02x:%02x:%02x:%02x:%02x:%02x, serving scans\n", mac[0], mac[1], mac[2], mac[3],
        mac[4], mac[5]);
    plj110wifi::post_event(plj110wifi::kEvPowerChanged, nullptr, 0);   /* wifid bound long before the radio: tell it to look again */
    uint8_t seq = 0;
    unsigned idle_logs = 0;
    static uint8_t txf[plj110wifi::fake::TXQ_MAX];
    uint64_t dstat_t = mach_absolute_time();
    unsigned dstat_last = 0;
    for (;;) {
        IOLockLock(lock);
        bool conn = status.state == plj110wifi::STA_UP;
        if (!scanReq && !joinReq && txq_head == txq_tail) {
            uint64_t dl;                                       /* associated: poll the RX rings every 4 ms */
            unsigned sleep_ms = conn ? 4 : 200;
            uint64_t roc_dl = plj110_awdl_roc_next_deadline_us();  /* ROC request/abort instants */
            if (roc_dl) {
                uint64_t roc_now = plj110_roc_now_us();
                unsigned until = roc_dl > roc_now
                    ? (unsigned)((roc_dl - roc_now + 999) / 1000) : 1;
                if (until < sleep_ms) sleep_ms = until ? until : 1;
            }
            clock_interval_to_deadline(sleep_ms, kMillisecondScale, &dl);
            IOLockSleepDeadline(lock, (event_t)&scanReq, dl, THREAD_UNINT);
        }
        conn = status.state == plj110wifi::STA_UP;
        uint8_t cbssid[6];
        memcpy(cbssid, status.bssid, 6);
        uint16_t cfreq = status.freq_mhz;
        bool roc_busy = scanReq || joinReq || leaveReq;
        const plj110wifi::sta_events *dev = events;
        IOLockUnlock(lock);
        {   /* AWDL ROC timer tick (radio-loop owned unicmd; see glue above) */
            uint8_t sta_ch = !conn || !cfreq ? 0
                : cfreq >= 4900 ? (uint8_t)((cfreq - 5000) / 5)
                                : (uint8_t)((cfreq - 2407) / 5);
            plj110_awdl_roc_tick(d, sta_ch, roc_busy);
            plj110_awdl_tx_tick(d, mac);   /* PSF/MIF inside the ROC window */
        }
        if (conn) {
            /* rev252cm: send what if_output queued, then deliver what the rings hold */
            for (unsigned k = 0; k < 32; k++) {
                IOLockLock(lock);
                unsigned fl = 0;
                if (txq_head != txq_tail) {
                    fl = txq_len[txq_tail];
                    memcpy(txf, txq[txq_tail], fl);
                    txq_tail = (txq_tail + 1) % plj110wifi::fake::TXQ_N;
                }
                IOLockUnlock(lock);
                if (!fl) break;
                plj110_tx_data(d, mac, cbssid, txf, fl);
            }
            plj110_awdl_data_drain(d);   /* no-op unless an ROC window is open */
            if (whKick) {          /* rev252cm6: the 1X PMK arrived while an M1 was stored: start the handshake */
                IOLockLock(lock);
                whKick = false;
                IOLockUnlock(lock);
                if (plj110_m1_len && !plj110_ptk_ready) {
                    IOLog("PLJ110 WIFI KEY: PMK arrived after M1, starting the 4-way handshake\n");
                    plj110_4wh_m2(d, mac, cbssid);
                }
            }
            int kick = -1;
            const uint8_t *dp;
            int dn;
            for (unsigned k = 0; k < 64 && (dn = plj110_r4_try(d, &dp)) >= 0; k++) {
                unsigned el = plj110_rx_data(d, dp, (unsigned)dn, mac, cbssid);
                if (el) { if (dev && dev->rx) dev->rx(plj110_drx_eth, el); }
                else {
                    int kr = plj110_rx_kick(dp, (unsigned)dn, mac, cbssid);
                    if (kr >= 0) kick = kr;
                    else if (plj110_drx_odumps < 8) {
                        uint32_t rd0;
                        memcpy(&rd0, dp, 4);
                        bool bcn = false;
                        for (unsigned o = 16; o <= 160 && o + 2 <= (unsigned)dn; o += 2)
                            if ((dp[o] == 0x80 || dp[o] == 0x50) && !dp[o + 1]) { bcn = true; break; }
                        if (!bcn) {
                            plj110_drx_odumps++;
                            uint32_t w[12] = {};
                            memcpy(w, dp, (unsigned)dn < sizeof w ? (unsigned)dn : sizeof w);
                            IOLog("PLJ110 WIFI DATA: rx4 other len %d: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x "
                                "%08x %08x\n", dn, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
                        }
                    }
                    plj110_scan_take(dp, (unsigned)dn);                /* beacons keep the scan list fresh */
                }
                plj110_r4_done(d);
            }
            while ((dn = plj110_wd_rx7_try(d, ev, sizeof ev)) >= 0) {
                uint32_t rxd0;
                memcpy(&rxd0, ev, 4);
                unsigned cap = (unsigned)(dn < (int)sizeof ev ? dn : (int)sizeof ev);
                if ((rxd0 >> 27) != 7 || (ev[36] != 0x2d && ev[36] != 0x01)) {
                    unsigned el = plj110_rx_data(d, ev, cap, mac, cbssid);   /* data on RX7 too (M1 can arrive here) */
                    if (el) { if (dev && dev->rx) dev->rx(plj110_drx_eth, el); continue; }
                    if (plj110_rx_awdl_data(ev, cap)) continue;   /* AWDL peer data on RX7 */
                    int kr = plj110_rx_kick(ev, cap, mac, cbssid);
                    if (kr >= 0) { kick = kr; continue; }
                }
                if (idle_logs < 40) {
                    idle_logs++;
                    IOLog("PLJ110 WIFI RADIO: connected event eid=0x%02x opt=%02x len=%d\n", ev[36], ev[38], dn);
                }
            }
            if (plj110_ms_since(dstat_t) >= 5000) {
                unsigned tot = plj110_dtx + plj110_dtx_fail + plj110_drx + plj110_drx_bad + plj110_drx_prot + plj110_drx_other;
                if (tot != dstat_last) {
                    IOLog("PLJ110 WIFI DATA: tx %u (fail %u, queue drops %u, unkeyed drops %u) rx %u (bad %u, protected %u, "
                        "other %u) rx rings %u/%u/%u\n", plj110_dtx, plj110_dtx_fail, txq_drop, plj110_dtx_unkeyed, plj110_drx, plj110_drx_bad,
                        plj110_drx_prot, plj110_drx_other, plj110_rxr_count[0], plj110_rxr_count[1], plj110_rxr_count[2]);
                    dstat_last = tot;
                }
                dstat_t = mach_absolute_time();
            }
            if (kick >= 0) {
                IOLog("PLJ110 WIFI DATA: AP sent deauth/disassoc, reason %d; link down\n", kick);
                IOLockLock(lock);
                status.state = plj110wifi::STA_IDLE;
                txq_head = txq_tail = 0;
                IOLockUnlock(lock);
                plj110_radio_leave(d, mac, false, "AP deauth");
                if (dev && dev->link_lost) dev->link_lost(kick);
            }
        }
        IOLockLock(lock);
        bool go = scanReq;
        bool dojoin = joinReq;
        bool doleave = leaveReq;
        scanReq = false;
        joinReq = false;
        leaveReq = false;
        plj110wifi::bss_info jt;
        static plj110wifi::bss_info alt;                          /* rev252ck: same SSID on the other band, open */
        bool have_alt = false;
        if (dojoin) {
            memcpy(&jt, &joinTarget, sizeof jt);
            for (unsigned k = 0; k < rcount; k++) {
                const plj110wifi::bss_info &c = rbss[k];
                if (c.ssid_len == jt.ssid_len && !memcmp(c.ssid, jt.ssid, jt.ssid_len) && !(c.caps & 0x0010) &&
                    ((c.freq_mhz >= 4900) != (jt.freq_mhz >= 4900))) { memcpy(&alt, &c, sizeof alt); have_alt = true; break; }
            }
        }
        IOLockUnlock(lock);
        if (doleave || dojoin) plj110_radio_leave(d, mac, true, dojoin ? "rejoin" : "iOS disconnect");
        if (dojoin) {
            bool ok = plj110_radio_join(d, mac, &jt);
            if (!ok) IOLog("PLJ110 WIFI JOIN: failed\n");
            if (!ok && have_alt) {                            /* one try on the other band: splits band vs frame */
                IOLog("PLJ110 WIFI JOIN: retry on the other band %u MHz\n", alt.freq_mhz);
                ok = plj110_radio_join(d, mac, &alt);
                if (ok) memcpy(&jt, &alt, sizeof jt); else IOLog("PLJ110 WIFI JOIN: other band failed too\n");
            }
            IOLockLock(lock);
            joinResult = ok ? plj110wifi::RES_OK : plj110wifi::RES_FAILED;
            status.state = ok ? plj110wifi::STA_UP : plj110wifi::STA_IDLE;
            if (ok) {
                memcpy(&plj110_cur_bss, &jt, sizeof jt);
                plj110_assoc = true;
                memcpy(status.bssid, jt.bssid, 6); status.ssid_len = jt.ssid_len;
                memcpy(status.ssid, jt.ssid, 32); status.freq_mhz = jt.freq_mhz;
            }
            const plj110wifi::sta_events *e = events;
            IOLockUnlock(lock);
            if (e && e->connect_done) e->connect_done(ok ? plj110wifi::RES_OK : plj110wifi::RES_FAILED);
            continue;
        }
        /* keep the rings moving between scans (associated: the data path above drains them) */
        const uint8_t *pk;
        int pn;
        if (!conn) plj110_awdl_data_drain(d);
        while (!conn && (pn = plj110_r4_try(d, &pk)) >= 0) { plj110_scan_take(pk, (unsigned)pn); plj110_r4_done(d); }
        while (!conn && (pn = plj110_wd_rx7_try(d, ev, sizeof ev)) >= 0) {
            uint32_t rxd0;
            memcpy(&rxd0, ev, 4);
            if ((rxd0 >> 27) != 7) continue;         /* stray frame between scans */
            if (idle_logs < 40) {
                idle_logs++;
                IOLog("PLJ110 WIFI RADIO: idle event eid=0x%02x opt=%02x len=%d\n", ev[36], ev[38], pn);
            }
        }
        if (!go) continue;
        seq = (uint8_t)(seq + 1 ? seq + 1 : 1);
        IOLockLock(lock);
        rcount = 0;
        IOLockUnlock(lock);
        plj110_scan_frames = plj110_scan_bcn = plj110_scan_presp = 0;
        uint64_t ts = mach_absolute_time();
        plj110_radio_scan_req(d, seq, mac);
        bool done = false;
        while (!done && plj110_ms_since(ts) < 8000) {
            bool any = false;
            while ((pn = plj110_r4_try(d, &pk)) >= 0) { any = true; plj110_scan_take(pk, (unsigned)pn); plj110_r4_done(d); }
            while ((pn = plj110_wd_rx7_try(d, ev, sizeof ev)) >= 0) {
                any = true;
                uint32_t rxd0;
                memcpy(&rxd0, ev, 4);
                /* 79/80.txt: the scan frames come on RX7 with RXD type 7 too and "eid" 0; let the parser decide */
                if ((rxd0 >> 27) != 7 || (ev[36] != 0x0e && ev[36] != 0x01)) {
                    if (plj110_scan_frames < 3) {
                        IOLog("PLJ110 WIFI RADIO: rx7 frame type %u len %d: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                            rxd0 >> 27, pn, ((uint32_t *)ev)[0], ((uint32_t *)ev)[1], ((uint32_t *)ev)[2],
                            ((uint32_t *)ev)[3], ((uint32_t *)ev)[4], ((uint32_t *)ev)[5], ((uint32_t *)ev)[6],
                            ((uint32_t *)ev)[7]);
                        for (unsigned o = 32; o < 128 && o + 16 <= (unsigned)pn; o += 16) {
                            IOLog("PLJ110 WIFI RADIO:   +%02x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                                o, ev[o], ev[o + 1], ev[o + 2], ev[o + 3], ev[o + 4], ev[o + 5], ev[o + 6], ev[o + 7],
                                ev[o + 8], ev[o + 9], ev[o + 10], ev[o + 11], ev[o + 12], ev[o + 13], ev[o + 14], ev[o + 15]);
                        }
                    }
                    plj110_scan_take(ev, (unsigned)(pn < (int)sizeof ev ? pn : (int)sizeof ev));
                    continue;
                }
                uint8_t eid = ev[36];
                if (eid == 0x0e) {
                    uint8_t cc = pn >= 52 ? ev[52] : 0;
                    uint32_t bc = 0;
                    if (pn >= 60) memcpy(&bc, ev + 56, 4);
                    IOLog("PLJ110 WIFI RADIO: SCAN_DONE seq %u after %llu ms: channels %u, fw beacons %u\n", ev[44],
                        plj110_ms_since(ts), cc, bc);
                    done = true;
                } else {
                    IOLog("PLJ110 WIFI RADIO: scan event eid=0x%02x opt=%02x len=%d %02x %02x %02x %02x\n", eid, ev[38], pn,
                        ev[44], ev[45], ev[46], ev[47]);
                }
            }
            if (!any) IOSleep(5);
        }
        IOLockLock(lock);
        unsigned nfound = rcount;
        if (status.state == plj110wifi::STA_SCANNING) status.state = plj110wifi::STA_IDLE;
        stats.scans++;
        const plj110wifi::sta_events *e = events;
        IOLockUnlock(lock);
        IOLog("PLJ110 WIFI RADIO: scan %u %s in %llu ms: rx4 frames %u, beacons %u (probe responses %u, first DA "
            "%02x:%02x:%02x:%02x:%02x:%02x), networks %u\n", seq, done ? "done" : "TIMED OUT", plj110_ms_since(ts),
            plj110_scan_frames, plj110_scan_bcn, plj110_scan_presp, plj110_scan_presp_da[0], plj110_scan_presp_da[1], plj110_scan_presp_da[2],
            plj110_scan_presp_da[3], plj110_scan_presp_da[4], plj110_scan_presp_da[5], nfound);
        for (unsigned k = 0; k < nfound && k < 32; k++) {
            IOLog("PLJ110 WIFI RADIO:   %02x:%02x:%02x:%02x:%02x:%02x %4u MHz caps %04x '%.*s'\n", rbss[k].bssid[0],
                rbss[k].bssid[1], rbss[k].bssid[2], rbss[k].bssid[3], rbss[k].bssid[4], rbss[k].bssid[5],
                rbss[k].freq_mhz, rbss[k].caps, rbss[k].ssid_len, (const char *)rbss[k].ssid);
        }
        if (e && e->scan_done) e->scan_done();
    }
}

/* gen4m wlanImageSectionDownloadStage for a connac tailer image (RAM N9 or PHY): tailer = 36 B common (ucRegionNum at
 * [2]) + 40 B per region {crc, realsize, blocksize, rsv, addr, len, feature, type}; region data back to back from 0.
 * Per region: INIT_CMD_ID_DOWNLOAD_CONFIG 0x01 {addr, len, wlanGetDataMode} + raw data on TX16. wlanGetDataMode:
 * feature b0 ENCRY -> RESET b3 | key b1-2 | ENCRYPTION b0 (+ b6 if feature b4); IMG_DL_IDX_PHY_FW adds
 * WORKING_PDA_OPTION b4; ACK b31. *entry = addr of the region with DOWNLOAD_CONFIG_VALID_RAM_ENTRY (feature b5). */
/* rev252ca: gen4m fw_dl.c steps between the ROM patch and the PHY/N9 RAM code that we skipped:
 * kalSyncTimeToFW (MT6653: CCIF to the modem, not a Wi-Fi command; skipped), asicConnac3xQueryPmicInfo
 * (INIT_CMD_ID_QUERY_INFO 0x22 {BIT(PMIC), 4 rsv} -> event 9) and wlanPhyAction (pre_cal.c): COM_FEM via
 * wlanSendPhyActionV2 (connfem SKU available) then CAL via wlanSendPhyAction (V1, CONNFEM build: 4 tags).
 * Android (android-pull dmesg 14.539-14.590): TX CMD 0x22 LEN 72, 0x08 LEN 682, 0x08 LEN 880; ours are the
 * same lengths (64-byte header + 8 / 618 / 816). INIT_CMD_ID_PHY_ACTION 0x08 -> INIT_EVENT_ID_PHY_ACTION 5:
 * {HAL_PHY_ACTION_TLV_HEADER magic 0x556789AA, tags, version 1, len}{TLV tag, len}{ucEvent, ucStatus, ...}.
 * The device has external FEMs (QM42655 2.4 GHz, QM45655 5 GHz, live DT connfem `sku`), which the firmware
 * only drives after COM_FEM: 86-89 had TX never heard (no ACK, no probe responses). CAL uses
 * FORCE_CAL_REQ 0x01 (no EMI backup here; Android may have used its backup). Boot-arg plj110_wifi_phyact=0 skips. */
static void
plj110_wifi_pre_phy(plj110_wdma *d)
{
    if (plj110_arg("plj110_wifi_phyact", 1) != 1) { IOLog("PLJ110 WIFI PHYACT: skipped (plj110_wifi_phyact=0)\n"); return; }
    uint8_t res[32];
    {
        uint8_t q[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };              /* u4QueryBitmap = BIT(PMIC_INFO) */
        memset(res, 0, sizeof res);
        bool c = plj110_wd_cmd(d, 0x22, q, sizeof q, 9, res, sizeof res);
        IOLog("PLJ110 WIFI PHYACT: QUERY_INFO PMIC %s: elements %u len %u tag %u pmic_id %02x%02x%02x%02x len %u\n",
              c ? "answered" : "FAILED", res[0] | res[1] << 8, res[2] | res[3] << 8, res[4] | res[5] << 8,
              res[11], res[10], res[9], res[8], res[12] | res[13] << 8);
    }
#if PLJ110_WIFI_NVRAM_PRESENT && PLJ110_WIFI_CONNFEM_PRESENT
    static uint8_t b[8 + 4 + 4 + 4 + PLJ110_WIFI_EPAELNA_LEN + 4 + 116 + 4 + 40 + PLJ110_WIFI_CONNFEM_LEN];
    const uint32_t magic = 0x556789AAu;
    auto rsp = [&](const char *what, bool c) {
        /* res: TLV header (8) + TLV (4) + INIT_EVENT_PHY_ACTION_RSP {ucEvent, ucStatus, rsv2, emi addr, len, temp} */
        uint32_t m, ea, el, tp;
        memcpy(&m, res, 4); memcpy(&ea, res + 16, 4); memcpy(&el, res + 20, 4); memcpy(&tp, res + 24, 4);
        IOLog("PLJ110 WIFI PHYACT: %s %s: magic %08x tags %u ver %u tlv tag %u len %u event %02x status %u emi %08x/%u temp %u\n",
              what, c ? "answered" : "FAILED", m, res[4], res[5], res[8] | res[9] << 8, res[10] | res[11] << 8,
              res[12], res[13], ea, el, tp);
    };
    {   /* COM_FEM, V2: header + one TLV {COM_FEM 2, PALIGN_4(len)} + connfem SKU tag */
        unsigned n = 0;
        memset(b, 0, sizeof b);
        memcpy(b, &magic, 4); b[4] = 1; b[5] = 1;
        uint16_t bl = 4 + PLJ110_WIFI_CONNFEM_LEN; memcpy(b + 6, &bl, 2);
        n = 8;
        uint16_t tg = 2, tl = (PLJ110_WIFI_CONNFEM_LEN + 3) & ~3u;
        memcpy(b + n, &tg, 2); memcpy(b + n + 2, &tl, 2); n += 4;
        memcpy(b + n, plj110_wifi_connfem_sku, PLJ110_WIFI_CONNFEM_LEN); n += PLJ110_WIFI_CONNFEM_LEN;
        memset(res, 0, sizeof res);
        uint64_t t0 = mach_absolute_time();
        bool c = plj110_wd_cmd(d, 0x08, b, n, 5, res, sizeof res);
        IOLog("PLJ110 WIFI PHYACT: COM_FEM payload %u B (Android 618) in %llu ms\n", n, plj110_ms_since(t0));
        rsp("COM_FEM", c);
    }
    {   /* CAL, V1 with CONNFEM: TLVs CAL{cmd FORCE_CAL 1, save 1, skip 0}, NVRAM{ePA/eLNA}, COM_FEM{116 B zero:
         * connfem v1 API "Not support"}, LAA{40 B zero} */
        unsigned n = 0;
        memset(b, 0, sizeof b);
        memcpy(b, &magic, 4); b[4] = 4; b[5] = 1;
        uint16_t bl = 4 + 4 + 4 + PLJ110_WIFI_EPAELNA_LEN + 4 + 116 + 4 + 40; memcpy(b + 6, &bl, 2);
        n = 8;
        auto tlv = [&](uint16_t tag, uint16_t len) { memcpy(b + n, &tag, 2); memcpy(b + n + 2, &len, 2); n += 4; };
        tlv(1, 4); b[n] = 0x01; b[n + 1] = 1; b[n + 2] = 0; n += 4;
        tlv(0, PLJ110_WIFI_EPAELNA_LEN); memcpy(b + n, plj110_wifi_epaelna, PLJ110_WIFI_EPAELNA_LEN); n += PLJ110_WIFI_EPAELNA_LEN;
        tlv(2, 116); n += 116;
        tlv(3, 40); n += 40;
        memset(res, 0, sizeof res);
        uint64_t t0 = mach_absolute_time();
        bool c = plj110_wd_cmd(d, 0x08, b, n, 5, res, sizeof res);
        IOLog("PLJ110 WIFI PHYACT: CAL payload %u B (Android 816) in %llu ms\n", n, plj110_ms_since(t0));
        rsp("CAL FORCE", c);
    }
#else
    IOLog("PLJ110 WIFI PHYACT: no NVRAM/connfem embedded; COM_FEM/CAL not sent\n");
#endif
}

static bool
plj110_wifi_dl_image(plj110_wdma *d, const char *tag, const uint8_t *rf, uint32_t rlen, bool phy, uint32_t *entry)
{
    unsigned nreg = rlen >= 36 ? rf[rlen - 36 + 2] : 0;
    bool rok = nreg >= 1 && nreg <= 16 && rlen >= 36 + 40 * nreg;
    uint32_t at = 0, rsent = 0;
    uint64_t tr = mach_absolute_time();
    *entry = 0;
    if (!rok) {
        IOLog("PLJ110 WIFI %s: bad tailer (regions %u)\n", tag, nreg);
        return false;
    }
    IOLog("PLJ110 WIFI %s: %u B, %u regions, version %.10s date %.15s\n", tag, rlen, nreg,
        (const char *)(rf + rlen - 36 + 7), (const char *)(rf + rlen - 36 + 17));
    for (unsigned r = 0; rok && r < nreg; r++) {
        const uint8_t *t = rf + rlen - 36 - 40 * (nreg - r);
        uint32_t addr, len;
        memcpy(&addr, t + 16, 4);
        memcpy(&len, t + 20, 4);
        uint8_t feat = t[24];
        if (feat & 0x20) *entry = addr;
        if ((feat & 0x40) || len == 0) {
            IOLog("PLJ110 WIFI %s: region %u addr=%08x len=%u feat=%02x not downloaded\n", tag, r, addr, len, feat);
            at += len;
            continue;
        }
        if (at > rlen - 36 - 40 * nreg || len > rlen - 36 - 40 * nreg - at) {
            IOLog("PLJ110 WIFI %s: region %u runs past the data\n", tag, r);
            return false;
        }
        if (feat & 0x80) {
            IOLog("PLJ110 WIFI %s: region %u addr=%08x feat=%02x is DL_TO_EMI (not implemented)\n", tag, r, addr, feat);
            return false;
        }
        uint32_t mode = 1u << 31;
        if (feat & 0x01) {
            mode |= (1u << 3) | (feat & 0x06u) | 1u;
            if (feat & 0x10) mode |= 1u << 6;
        }
        if (phy) mode |= 1u << 4;
        uint32_t cfg[3] = { addr, len, mode };
        uint8_t res[4] = {};
        bool c = plj110_wd_cmd(d, 0x01, cfg, sizeof cfg, 1, res, sizeof res);
        IOLog("PLJ110 WIFI %s: region %u addr=%08x len=%u feat=%02x mode=%08x DOWNLOAD_CONFIG %s status=%u\n",
            tag, r, addr, len, feat, mode, c ? "answered" : "FAILED", res[0]);
        if (!c || res[0] != 0) return false;
        for (uint32_t o = 0; o < len; o += 2048) {
            unsigned chunk = len - o < 2048 ? len - o : 2048;
            memcpy(d->va + PLJ110_B_FW, rf + at + o, chunk);
            if (!plj110_wd_tx(d, 16, PLJ110_B_FW, chunk)) {
                IOLog("PLJ110 WIFI %s: region %u data stuck at %u/%u\n", tag, r, o, len);
                return false;
            }
            rsent += chunk;
        }
        at += len;
    }
    IOLog("PLJ110 WIFI %s: %u B in %llu ms, entry %08x\n", tag, rsent, plj110_ms_since(tr), *entry);
    return true;
}

static void
plj110_wifi_stage6(volatile uint32_t *bar)
{
    if (!PLJ110_WIFI_FW_PRESENT || plj110_wifi_patch_len < 96) {
        IOLog("PLJ110 WIFI FW: no firmware embedded (build without .local/plj110/wifi-fw); skipping DMA\n");
        return;
    }
    IOLog("PLJ110 WIFI FW: patch %s %u B sha256 %.16s..., ram %u B %.16s..., phy %u B %.16s...\n",
        plj110_wifi_patch_name, plj110_wifi_patch_len, plj110_wifi_patch_sha256, plj110_wifi_ram_len, plj110_wifi_ram_sha256,
        plj110_wifi_phy_len, plj110_wifi_phy_sha256);
    IOByteCount seglen = 0;
    plj110_wdma d = {};
    d.bar = bar;
    if (plj110_arg("plj110_wifi_rsvmem", 1) == 1) {
        static_assert(PLJ110_DMA_SIZE <= PLJ110_WIFI_RSV_SIZE, "DMA area must fit the LK Wi-Fi pool");
        d.va = (uint8_t *)ml_io_map_wcomb((vm_offset_t)PLJ110_WIFI_RSV_PA, PLJ110_DMA_SIZE);
        d.pa = PLJ110_WIFI_RSV_PA;
        d.nc = true;
        seglen = PLJ110_DMA_SIZE;
        IOLog("PLJ110 WIFI DMA: using LK wifi-reserve-memory pool pa=%llx size=%llx (plj110_wifi_rsvmem=1, Normal NC map va=%p)\n",
            PLJ110_WIFI_RSV_PA, PLJ110_WIFI_RSV_SIZE, d.va);
    } else {
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, PLJ110_DMA_SIZE, 0xfffffffffULL & ~0xfffULL);
        if (!md) {
            IOLog("PLJ110 WIFI DMA: buffer allocation failed\n");
            return;
        }
        d.va = (uint8_t *)md->getBytesNoCopy();
        d.pa = md->getPhysicalSegment(0, &seglen, kIOMemoryMapperNone);
    }
    if (!d.va || !d.pa || seglen < PLJ110_DMA_SIZE) {
        IOLog("PLJ110 WIFI DMA: buffer va=%p pa=%llx seg=%llx unusable\n", d.va, d.pa, (uint64_t)seglen);
        return;                              /* leaked on purpose */
    }
    memset(d.va, 0, PLJ110_DMA_SIZE);
    for (unsigned i = 0; i < PLJ110_RING_N; i++) {
        plj110_wd_rx_desc(&d, i);
    }
    plj110_wd_sync(&d, 0, PLJ110_DMA_SIZE);
    uint32_t glo0 = plj110_wd_rd(&d, 0x208);
    uint32_t hi = (uint32_t)(d.pa >> 32) & 0xf;
    IOLog("PLJ110 WIFI DMA: buffer pa=%llx va=%p glo_cfg=%08x int_sta=%08x tx15 ctrl=%08x/%08x/%08x/%08x rx7 ctrl=%08x/%08x/%08x/%08x\n",
        d.pa, d.va, glo0, plj110_wd_rd(&d, 0x200), plj110_wd_rd(&d, 0x3f0), plj110_wd_rd(&d, 0x3f4), plj110_wd_rd(&d, 0x3f8),
        plj110_wd_rd(&d, 0x3fc), plj110_wd_rd(&d, 0x570), plj110_wd_rd(&d, 0x574), plj110_wd_rd(&d, 0x578), plj110_wd_rd(&d, 0x57c));
    plj110_wifi_rc_diag("before DMA");
    plj110_wd_state(&d, "before DMA");
    /*
     * 54.txt follow-up: DMADONE stayed 0 with no PCIe error, consistent with WFDMA reading the TXD and
     * then waiting for DMASHDL pages. Bypass test, as gen4m does when DMASHDL is disabled
     * (cmm_asic_connac3x.c asicConnac3xWfdmaInitForUSB): GLO_CFG_EXT0 bit 6 TX_DMASHDL_EN off and
     * DMASHDL SW_CONTROL (0x20026004) bit 28 DMASHDL_BYPASS on. Both restored in the teardown.
     */
    uint32_t ext0Orig = plj110_wd_rd(&d, 0x2b0), shdlOrig = bar[0xd6004 / 4];
    plj110_wd_wr(&d, 0x2b0, ext0Orig & ~(1u << 6));
    bar[0xd6004 / 4] = shdlOrig | (1u << 28);
    __asm__ volatile ("dsb sy" ::: "memory");
    IOLog("PLJ110 WIFI DMASHDL: bypass test: ext0 %08x -> %08x, sw_ctrl %08x -> %08x\n",
        ext0Orig, plj110_wd_rd(&d, 0x2b0), shdlOrig, bar[0xd6004 / 4]);
    /* 52.txt follow-up: if the WFDMA wrapper's AXI sleep protection is enabled, release it */
    uint32_t axislp0 = bar[0xd7050 / 4];
    if (axislp0 & 0x00010001u) {
        bar[0xd7050 / 4] = axislp0 & ~0x00010001u;
        __asm__ volatile ("dsb sy" ::: "memory");
        IODelay(10);
        IOLog("PLJ110 WIFI WFDMA: AXI sleep protection was ENABLED (%08x); cleared -> %08x\n", axislp0, bar[0xd7050 / 4]);
    } else {
        IOLog("PLJ110 WIFI WFDMA: AXI sleep protection off (%08x)\n", axislp0);
    }
    /* halWpdmaInitRing order: DMA off, rings, prefetch + index reset, DMA on */
    const uint32_t gloOff = 0x5030b850u | (1u << 26);
    plj110_wd_wr(&d, 0x208, gloOff);
    static const unsigned txr[2] = { 15, 16 };
    for (unsigned k = 0; k < 2; k++) {
        unsigned n = txr[k];
        uint64_t base = d.pa + (n == 15 ? PLJ110_D_TX15 : PLJ110_D_TX16);
        plj110_wd_wr(&d, 0x300 + n * 0x10, (uint32_t)base);
        plj110_wd_wr(&d, 0x308 + n * 0x10, 0);
        plj110_wd_wr(&d, 0x304 + n * 0x10, PLJ110_RING_N | hi << 16);
    }
    plj110_wd_wr(&d, 0x570, (uint32_t)(d.pa + PLJ110_D_RX7));
    plj110_wd_wr(&d, 0x574, PLJ110_RING_N | hi << 16);
    plj110_wd_wr(&d, 0x578, PLJ110_RING_N - 1);
    static const struct { uint16_t off; uint32_t v; } pf[] = {      /* mt6653WfdmaManualPrefetch, no MDDP */
        { 0x690, 0x00000008 }, { 0x694, 0x00800008 }, { 0x698, 0x01000008 },     /* RX4..6 */
        { 0x69c, 0x01800004 }, { 0x6a0, 0x01c00004 },                            /* RX7, RX8 */
        { 0x640, 0x02000004 },                                                   /* TX16 */
        { 0x600, 0x02000010 }, { 0x604, 0x03000010 }, { 0x608, 0x04000010 }, { 0x60c, 0x05000010 },
        { 0x610, 0x06000004 }, { 0x614, 0x06400004 },                            /* TX4, TX5 */
        { 0x63c, 0x06800004 },                                                   /* TX15 */
    };
    for (unsigned k = 0; k < sizeof(pf) / sizeof(pf[0]); k++) {
        plj110_wd_wr(&d, pf[k].off, pf[k].v);
    }
    plj110_wd_wr(&d, 0x20c, 0xffffffffu);        /* RST_DTX_PTR */
    plj110_wd_wr(&d, 0x280, 0xffffffffu);        /* RST_DRX_PTR */
    plj110_wd_wr(&d, 0x3f8, 0);
    plj110_wd_wr(&d, 0x408, 0);
    plj110_wd_wr(&d, 0x578, PLJ110_RING_N - 1);
    plj110_wd_wr(&d, 0x208, gloOff | (1u << 0) | (1u << 2));          /* TX_DMA_EN | RX_DMA_EN */
    plj110_wd_wr(&d, 0x2b4, 0x8c800404u | 0x10000000u);               /* EXT1 + TX_FCTRL_MODE */
    plj110_wd_wr(&d, 0x2b8, 0x00001404u);                             /* EXT2 */
    IOLog("PLJ110 WIFI DMA: rings up glo=%08x ext1=%08x ext2=%08x tx15=%08x/%08x/%u/%u tx16=%08x/%08x/%u/%u rx7=%08x/%08x/%u/%u int_sta=%08x\n",
        plj110_wd_rd(&d, 0x208), plj110_wd_rd(&d, 0x2b4), plj110_wd_rd(&d, 0x2b8),
        plj110_wd_rd(&d, 0x3f0), plj110_wd_rd(&d, 0x3f4), plj110_wd_rd(&d, 0x3f8), plj110_wd_rd(&d, 0x3fc),
        plj110_wd_rd(&d, 0x400), plj110_wd_rd(&d, 0x404), plj110_wd_rd(&d, 0x408), plj110_wd_rd(&d, 0x40c),
        plj110_wd_rd(&d, 0x570), plj110_wd_rd(&d, 0x574), plj110_wd_rd(&d, 0x578), plj110_wd_rd(&d, 0x57c), plj110_wd_rd(&d, 0x200));

    /* gen4m halHifSwInfoInit -> mt6653SetupMcuEmiAddr runs before any firmware download: CONN_ON_EMI_ADDR
     * 0x20060d1c = EMI base >> 16, MCU_SW_CR 0x7c05b2e0 = EMI size, 0x7c05b2ec/0x7c05b2e4 = EMI2 (misc pool)
     * base >> 16 / size. 71/72.txt: FINISH answers 0x11 at once with section 0 only but hangs once section 1 is
     * in -> guess: the patch starts and uses the EMI we never told it about. Boot-arg plj110_wifi_emi=1 (default). */
    if (plj110_arg("plj110_wifi_emi", 1) == 1) {
        IOLog("PLJ110 WIFI EMI: before emi_addr=%08x emi_size=%08x emi2_addr=%08x emi2_size=%08x\n",
            bar[0xe0d1c / 4], bar[0x1ab2e0 / 4], bar[0x1ab2ec / 4], bar[0x1ab2e4 / 4]);
        bar[0xe0d1c / 4] = (uint32_t)(PLJ110_WIFI_EMI_PA >> 16);
        bar[0x1ab2e0 / 4] = (uint32_t)PLJ110_WIFI_EMI_SIZE;
        bar[0x1ab2ec / 4] = (uint32_t)(PLJ110_WIFI_MISC_PA >> 16);
        bar[0x1ab2e4 / 4] = PLJ110_WIFI_MISC_EMI2_SIZE;
        __asm__ volatile ("dsb sy" ::: "memory");
        IOLog("PLJ110 WIFI EMI: set emi_addr=%08x emi_size=%08x emi2_addr=%08x emi2_size=%08x (pa %llx size %llx, emi2 %llx)\n",
            bar[0xe0d1c / 4], bar[0x1ab2e0 / 4], bar[0x1ab2ec / 4], bar[0x1ab2e4 / 4], PLJ110_WIFI_EMI_PA,
            PLJ110_WIFI_EMI_SIZE, PLJ110_WIFI_MISC_PA);
        plj110_emi_walk("setup", false);
    }
    /* 74.txt: with the EMI set, the chip writes host EMI after PATCH_FINISH (7 blocks changed, +1c8000 = 10ff8a55
     * MT6653_WIFI_OFF_MAGIC_NUM) but still never answers. gen4m wlanCopyPlatCfgToSysram ("should be called before
     * patch download", CFG_SUPPORT_XONVRAM=y in configs/MT6653/mobile/defconfig) fills conninfra sysram
     * CONNAC3X_PLAT_CFG_ADDR 0x7c05b28c (64 B, bar 0x1ab28c): XO NVRAM from offset 0 (Android userspace blob, length
     * unknown here -> not written), connv3_get_plat_config() in the LAST 4 bytes (0x7c05b2c8): u16 ext_32K_ticks
     * (connv3 DT ext-32k-ticks 0x8000), byte2 = 1 (1.2 V 32K) | co_clock<<1 (DT co-clock 0) | uvlo(1)<<2 |
     * rising_uvlo(1)<<4 = 0x15, byte3 0 -> LE word 0x00158000. Boot-args plj110_wifi_platcfg=1 (default),
     * plj110_wifi_platcfg_val=<word>. */
    {
        IOLog("PLJ110 WIFI PLATCFG before: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
            bar[0x1ab28c / 4], bar[0x1ab290 / 4], bar[0x1ab294 / 4], bar[0x1ab298 / 4], bar[0x1ab29c / 4],
            bar[0x1ab2a0 / 4], bar[0x1ab2a4 / 4], bar[0x1ab2a8 / 4], bar[0x1ab2ac / 4], bar[0x1ab2b0 / 4],
            bar[0x1ab2b4 / 4], bar[0x1ab2b8 / 4], bar[0x1ab2bc / 4], bar[0x1ab2c0 / 4], bar[0x1ab2c4 / 4],
            bar[0x1ab2c8 / 4]);
        /* XO NVRAM = the CONNXO NVRAM record (vendor libwifinvram "WR-BUF:XONV" via /dev/wmtWifi -> gen4m
         * wlanXonvBufHandler -> sysram 0x7c05b28c). The phone's calibrated /mnt/vendor/nvdata/APCFG/APRDEB/CONNXO is
         * not in hand; libcustom_nvram.so stConnxoCfgDefault (27 B) = 19 00 98 f8 c1 a8 + 21 zero bytes.
         * Boot-arg plj110_wifi_xonv=1 (default) writes that default (padded to 28 B). */
        if (plj110_arg("plj110_wifi_xonv", 1) == 1) {
            /* The phone's calibrated CONNXO (Android pull, kept in .local, not in git) is passed as boot-args
             * plj110_wifi_xo0..plj110_wifi_xo6 (LE words of the 27-byte record padded to 28); defaults = vendor default. */
            static const uint32_t xonv[7] = { 0xca9f0019u, 0x000095bfu, 0, 0x80800000u, 0x00008080u, 0, 0 }; /* this device calibrated CONNXO, was boot-args */
            static const char *const xoname[7] = { "plj110_wifi_xo0", "plj110_wifi_xo1", "plj110_wifi_xo2", "plj110_wifi_xo3",
                "plj110_wifi_xo4", "plj110_wifi_xo5", "plj110_wifi_xo6" };
            for (unsigned k = 0; k < 7; k++) {
                int v = 0;
                bar[0x1ab28c / 4 + k] = PE_parse_boot_argn(xoname[k], &v, sizeof v) ? (uint32_t)v : xonv[k];
            }
            __asm__ volatile ("dsb sy" ::: "memory");
            IOLog("PLJ110 WIFI PLATCFG: XO NVRAM (CONNXO 27 B) written, reads %08x %08x %08x %08x %08x\n",
                bar[0x1ab28c / 4], bar[0x1ab290 / 4], bar[0x1ab294 / 4], bar[0x1ab298 / 4], bar[0x1ab29c / 4]);
        }
        if (plj110_arg("plj110_wifi_platcfg", 1) == 1) {
            uint32_t pv = (uint32_t)plj110_arg("plj110_wifi_platcfg_val", 0x00158000);
            bar[0x1ab2c8 / 4] = pv;
            __asm__ volatile ("dsb sy" ::: "memory");
            IOLog("PLJ110 WIFI PLATCFG: custom option word 0x7c05b2c8 <- %08x, reads %08x\n", pv, bar[0x1ab2c8 / 4]);
        }
    }

    /* ROM patch, PATCH_FORMAT_V2 */
    const uint8_t *fw = plj110_wifi_patch;
    unsigned nsec = plj110_be32(fw + 32 + 12);
    char date[17];
    memcpy(date, fw, 16);
    date[16] = 0;
    for (unsigned k = 0; k < 16; k++) {
        if (date[k] < 0x20 || date[k] > 0x7e) date[k] = '.';
    }
    uint32_t swhw;
    memcpy(&swhw, fw + 20, 4);
    IOLog("PLJ110 WIFI PATCH: date %s platform %.4s swhw %08x sections %u\n", date, (const char *)(fw + 16), swhw, nsec);
    bool ok = nsec >= 1 && nsec <= 8 && 96 + 64 * nsec <= plj110_wifi_patch_len;
    unsigned sent = 0;
    /* 69.txt: ROM answers PATCH_START but never PATCH_FINISH. mt76 (connac2/3 load_patch) takes the patch
     * semaphore first (cid 0x10, payload {1,0,0,0}; event status 0 none, 1 already patched, 2 got it, 3 released)
     * and releases it at the end; gen4m's CFG_ROM_PATCH_NO_SEM_CTRL skips it. Boot-arg plj110_wifi_sem=1 (default). */
    bool semheld = false, patched = false;
    if (ok && plj110_arg("plj110_wifi_sem", 1) == 1) {
        uint8_t sg[4] = { 1, 0, 0, 0 }, sres[4] = {};
        bool sc = plj110_wd_cmd(&d, 0x10, sg, sizeof sg, 4, sres, sizeof sres);
        IOLog("PLJ110 WIFI PATCH: PATCH_SEM_CONTROL get %s status=%u (0 none,1 already patched,2 got sem,3 released)\n",
            sc ? "answered" : "no event", sres[0]);
        semheld = sc && sres[0] == 2;
    }
    uint64_t tp = mach_absolute_time();
    unsigned maxsec = (unsigned)plj110_arg("plj110_wifi_nsec", 8);   /* experiment: send only the first N sections */
    for (unsigned s = 0; ok && s < nsec && s < maxsec; s++) {
        const uint8_t *m = fw + 96 + 64 * s;
        uint32_t type = plj110_be32(m), off = plj110_be32(m + 4), addr = plj110_be32(m + 12), len = plj110_be32(m + 16);
        uint32_t info = plj110_be32(m + 20);
        if ((type & 0xffff) != 2) {
            IOLog("PLJ110 WIFI PATCH: section %u type %08x not binary, skipped\n", s, type);
            continue;
        }
        if (off > plj110_wifi_patch_len || len > plj110_wifi_patch_len - off) {
            IOLog("PLJ110 WIFI PATCH: section %u outside the file\n", s);
            ok = false;
            break;
        }
        uint32_t mode = 1u << 31;                                 /* DOWNLOAD_CONFIG_ACK_OPTION */
        if (info != 0xffffffffu) {
            unsigned enc = info >> 24;
            if (enc == 1) mode |= 1u | ((info & 0xffu) << 1 & 0x6u) | (1u << 3);
            else if (enc == 2) mode |= 1u | (1u << 6) | (1u << 3);
        }
        uint32_t cfg[3] = { addr, len, mode };
        uint8_t res[4] = {};
        bool c = plj110_wd_cmd(&d, 0x05, cfg, sizeof cfg, 1, res, sizeof res);
        IOLog("PLJ110 WIFI PATCH: section %u addr=%08x len=%u info=%08x mode=%08x PATCH_START %s status=%u cid=%02x\n",
            s, addr, len, info, mode, c ? "answered" : "FAILED", res[0], res[1]);
        if (!c || res[0] != 0) {
            ok = false;
            break;
        }
        for (uint32_t at = 0; at < len; at += 2048) {
            unsigned chunk = len - at < 2048 ? len - at : 2048;
            memcpy(d.va + PLJ110_B_FW, fw + off + at, chunk);
            if (!plj110_wd_tx(&d, 16, PLJ110_B_FW, chunk)) {
                IOLog("PLJ110 WIFI PATCH: section %u data stuck at %u/%u\n", s, at, len);
                ok = false;
                break;
            }
            sent += chunk;
        }
        if (ok) {
            IOLog("PLJ110 WIFI PATCH: section %u data sent (%u B) t=%llu ms int_sta=%08x\n", s, len, plj110_ms_since(tp),
                plj110_wd_rd(&d, 0x200));
            /* 68.txt: slpprot0 b28 / CB slp_status b5 / R2A dmawr_probe were only seen after the PATCH_FINISH
             * timeout; dump right after the data to see whether they already flip during the data phase. */
            plj110_wifi_rc_diag(s == 0 ? "after data s0" : "after data s1");
        }
    }
    if (ok && plj110_arg("plj110_wifi_aliveprobe", 0) == 1) {
        /* 70.txt: the semaphore get is answered (status 2) but PATCH_FINISH and the later release get nothing, so the
         * ROM stops answering after the data. Probe: is it still alive right after the last data chunk? */
        uint8_t pq[4] = { 1, 0, 0, 0 }, pres[4] = {};
        bool pc = plj110_wd_cmd(&d, 0x10, pq, sizeof pq, 4, pres, sizeof pres);
        IOLog("PLJ110 WIFI PATCH: probe after data (sem get) %s status=%u\n", pc ? "ANSWERED = ROM alive" : "NO EVENT = ROM silent", pres[0]);
    }
    if (ok) {
        uint8_t fin[4] = { 0, 0, 0, 0 }, res[4] = {};
        bool c = plj110_wd_cmd(&d, 0x07, fin, sizeof fin, 1, res, sizeof res);
        IOLog("PLJ110 WIFI PATCH: PATCH_FINISH %s status=%u cid=%02x; %u B in %llu ms -> %s\n",
            c ? "answered" : "FAILED", res[0], res[1], sent, plj110_ms_since(tp),
            (c && res[0] == 0) ? "ROM PATCH DOWNLOADED" : "patch download failed");
        if (plj110_arg("plj110_wifi_emi", 1) == 1) plj110_emi_walk("after PATCH_FINISH", true);
        patched = c && res[0] == 0;
    }
    if (semheld) {
        uint8_t sr[4] = { 0, 0, 0, 0 }, sres[4] = {};
        bool sc = plj110_wd_cmd(&d, 0x10, sr, sizeof sr, 4, sres, sizeof sres);
        IOLog("PLJ110 WIFI PATCH: PATCH_SEM_CONTROL release %s status=%u\n", sc ? "answered" : "no event", sres[0]);
    }
    IOLog("PLJ110 WIFI MCU: after patch rom_sram=%08x romcode_index=%08x conn_on_misc=%08x events=%u\n",
        bar[0x1ab160 / 4], bar[0xc1604 / 4], bar[0xe00f0 / 4], d.events);
    /* RAM code (75.txt: ROM patch downloaded). gen4m wlanConnacFormatDownload(N9): tailer = 36 B common
     * (ucRegionNum at [2]) + 40 B per region before it {crc, realsize, blocksize, rsv, addr, len, feature, type};
     * region data back to back from offset 0. Per region (not FW_FEATURE_NOT_DOWNLOAD b6; DL_TO_EMI b7 not handled):
     * INIT_CMD_ID_DOWNLOAD_CONFIG 0x01 {addr, len, wlanGetDataMode(feature)} + raw data on TX16, then
     * wlanConfigWifiFunc: INIT_CMD_ID_WIFI_START 0x02 {override = START_OVERRIDE_START_ADDRESS if a region has
     * DOWNLOAD_CONFIG_VALID_RAM_ENTRY b5, addr = that region's addr}. Ready (CFG_MTK_WIFI_ON_READ_BY_CFG_SPACE):
     * EP cfg 0x48c bits 29:28 == 3. Skipped vs gen4m: kalSyncTimeToFW, queryPmicInfo, phyAction (cal), XO/connfem.
     * Boot-arg plj110_wifi_ram=1 (default). */
    if (patched && plj110_arg("plj110_wifi_ram", 1) == 1) {
        /* 2026-11-06 Android dmesg (gen4m DEBUG): after the patch it downloads WIFI_MT6653_PHY_RAM_CODE (4 regions,
         * cid 0x01 x4) + WIFI_START ("FW_START EVT success" in 8 ms), THEN the N9 RAM code (6 regions) + WIFI_START
         * (success after 154 ms), then "Ready bit asserted". wlanDownloadPhyFw: WIFI_START override =
         * START_CRC_CHECK b3 (| START_OVERRIDE b0 if an entry region exists), address 0. Boot-arg plj110_wifi_phyfw=1. */
        bool rok = true;
        uint32_t entry = 0;
        plj110_wifi_pre_phy(&d);                             /* rev252ca: PMIC query + PHY_ACTION COM_FEM/CAL */
        if (plj110_arg("plj110_wifi_phyfw", 1) == 1) {
            uint32_t pentry = 0;
            rok = plj110_wifi_dl_image(&d, "PHY", plj110_wifi_phy, plj110_wifi_phy_len, true, &pentry);
            if (rok) {
                uint32_t st[2] = { (pentry ? 1u : 0u) | (1u << 3), 0 };
                uint8_t res[4] = {};
                bool c = plj110_wd_cmd(&d, 0x02, st, sizeof st, 1, res, sizeof res);
                IOLog("PLJ110 WIFI PHY: WIFI_START override=%08x %s status=%u -> %s\n", st[0], c ? "answered" : "FAILED",
                    res[0], (c && res[0] == 0) ? "PHY STARTED" : "PHY start failed");
                rok = c && res[0] == 0;
            }
        }
        if (rok) {
            rok = plj110_wifi_dl_image(&d, "RAM", plj110_wifi_ram, plj110_wifi_ram_len, false, &entry);
        }
        if (rok) {
            uint32_t st[2] = { entry ? 1u : 0u, entry };
            uint8_t res[4] = {};
            IOLog("PLJ110 WIFI RAM: WIFI_START override=%u addr=%08x\n", st[0], entry);
            bool c = plj110_wd_cmd(&d, 0x02, st, sizeof st, 1, res, sizeof res);
            IOLog("PLJ110 WIFI RAM: WIFI_START %s status=%u -> %s\n", c ? "answered" : "FAILED", res[0],
                (c && res[0] == 0) ? "RAM CODE STARTED" : "start failed");
            volatile uint32_t *m = plj110_rc_mac;
            volatile uint32_t *e0 = (volatile uint32_t *)ml_io_map_unmappable((vm_offset_t)PLJ110_WIFI_EMI_PA, 0x4000, 0x6u);
            uint64_t tw = mach_absolute_time();
            uint32_t last = 0xffffffffu, lastmisc = 0xffffffffu, laste[8] = {}, lastrx[14] = {};
            bool first = true, fwready = false;
            unsigned wait = (unsigned)plj110_arg("plj110_wifi_ready_ms", 20000);
            while (m && plj110_ms_since(tw) < wait) {
                uint32_t v = plj110_pcie_cfg_rd(m, 1, 0, 0x48c), misc = bar[0xe00f0 / 4];
                bool ch = first || v != last || misc != lastmisc;
                uint32_t ew[8] = {}, rx[14];
                for (unsigned k = 0; e0 && k < 8; k++) {
                    ew[k] = e0[k];
                    ch |= ew[k] != laste[k];
                }
                for (unsigned k = 0; k < 14; k++) {
                    rx[k] = plj110_wd_rd(&d, 0x50c + k * 0x10);
                    ch |= rx[k] != lastrx[k];
                }
                if (ch) {
                    IOLog("PLJ110 WIFI RAM: +%llu ms ep cfg 0x48c=%08x (sync=%u own=%u) conn_on_misc=%08x rom_sram=%08x emi0=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                        plj110_ms_since(tw), v, (v >> 28) & 7, (v >> 14) & 1, misc, bar[0x1ab160 / 4], ew[0], ew[1], ew[2],
                        ew[3], ew[4], ew[5], ew[6], ew[7]);
                    IOLog("PLJ110 WIFI RAM: +%llu ms rx didx 0-13: %u %u %u %u %u %u %u %u %u %u %u %u %u %u int_sta=%08x\n",
                        plj110_ms_since(tw), rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7], rx[8], rx[9], rx[10],
                        rx[11], rx[12], rx[13], plj110_wd_rd(&d, 0x200));
                    last = v;
                    lastmisc = misc;
                    memcpy(laste, ew, sizeof laste);
                    memcpy(lastrx, rx, sizeof lastrx);
                    first = false;
                }
                if (((v >> 28) & 3) == 3) {
                    IOLog("PLJ110 WIFI RAM: FW READY after %llu ms\n", plj110_ms_since(tw));
                    fwready = true;
                    break;
                }
                IOSleep(20);
            }
            if (e0) ml_io_unmap((vm_offset_t)e0, 0x4000);
            if (fwready) {
                int power_error = plj110_conn_power_done(PLJ110_CONN_WIFI);
                if (power_error) {
                    IOLog("PLJ110 WIFI RAM: connv3 power-done errno=%d; not publishing ready\n", power_error);
                    fwready = false;
                }
            }
            if (fwready && plj110_arg("plj110_wifi_cap", 1) == 1) {
                plj110_wifi_nic_cap(&d);
            }
            if (fwready && plj110_arg("plj110_wifi_real", 0) == 1) {
                plj110_wifi_radio_loop(&d);              /* does not return while the radio is up */
            }
            if (plj110_arg("plj110_wifi_emitext", 0) == 1) plj110_emi_find_text("after WIFI_START");
            if (plj110_arg("plj110_wifi_emi", 1) == 1) plj110_emi_walk("after WIFI_START", true);
        }
        IOLog("PLJ110 WIFI MCU: after RAM rom_sram=%08x romcode_index=%08x conn_on_misc=%08x events=%u\n",
            bar[0x1ab160 / 4], bar[0xc1604 / 4], bar[0xe00f0 / 4], d.events);
    }
    /* teardown: DMA off, wait idle, indexes reset, ring registers cleared */
    plj110_wd_wr(&d, 0x208, gloOff);
    uint64_t ti = mach_absolute_time();
    while ((plj110_wd_rd(&d, 0x208) & 0xau) && plj110_ms_since(ti) < 100) {
        IODelay(50);
    }
    plj110_wd_wr(&d, 0x20c, 0xffffffffu);
    plj110_wd_wr(&d, 0x280, 0xffffffffu);
    for (unsigned k = 0; k < 2; k++) {
        plj110_wd_wr(&d, 0x300 + txr[k] * 0x10, 0);
        plj110_wd_wr(&d, 0x304 + txr[k] * 0x10, 0);
    }
    plj110_wd_wr(&d, 0x570, 0);
    plj110_wd_wr(&d, 0x574, 0);
    plj110_wd_wr(&d, 0x208, glo0 & ~0x5u);
    plj110_wd_wr(&d, 0x2b0, ext0Orig);
    bar[0xd6004 / 4] = shdlOrig;
    __asm__ volatile ("dsb sy" ::: "memory");
    if (axislp0 & 0x00010001u) {
        bar[0xd7050 / 4] = axislp0;
        __asm__ volatile ("dsb sy" ::: "memory");
    }
    IOLog("PLJ110 WIFI DMA: stopped glo=%08x int_sta=%08x (buffer kept)\n", plj110_wd_rd(&d, 0x208), plj110_wd_rd(&d, 0x200));
}

/*
 * Stage 4 (47.txt follow-up): stage 3 released the MAC/PHY resets, base_conf
 * became 14110f01 and the link trained to L0 (LTSSM 0x10) 16 ms after PERST,
 * but the bus-1 config read returned ffffffff: the root port (bus 0 devfn 0,
 * a type-1 bridge) still had secondary/subordinate bus 0, so nothing was
 * forwarded. Stage 4, all inside the link-up window:
 *  - pre_init_6993 safety bits first: AXI_IF_CTRL 0x1a8 |= AXI0_SLV_RESP_MASK
 *    (bit 12) | SW_CPLTO_DATA_SEL (bit 28) so a completion timeout answers
 *    zeros instead of an AXI slave error (SError).
 *  - RC: id, bus numbers 0x18 = 00 01 01, memory window 0x20 = 0x5000..0x57f0,
 *    command |= MEM | MASTER.
 *  - EP bus 1 devfn 0: id/class/header, capability walk (PCIe cap link status),
 *    BAR0 (and BAR1 if 64-bit) sizing with restore.
 *  - Translation table 0 (0x800, mtk_pcie_set_trans_table): cpu 0x50000000 ->
 *    pci 0x50000000, 128 MiB (pcie0 ranges in mt6993.dts), MEM type; BAR0 =
 *    0x50000000; EP command = MEM only (no bus master, no DMA).
 *  - Read-only MMIO through BAR0 via mt6653_bus2chip_cr_mapping: CB TOP
 *    0x70000000 (bus 0x1e0000), CB infra1 0x70010200..208 (0x1c0200), conn_infra
 *    cfg 0x7c011000 (0x101000, IP version, expect 0x03040001), WF_TOP_CFG
 *    0x80020010 (0xb0010), TOP_HCR 0x88000000 (0x140000, expect 6653 in it).
 *  - Undo: EP command 0, BAR0 back, table 0 disabled, RC command/bus/window
 *    restored, AXI_IF_CTRL restored.
 */
static void
plj110_wifi_pcie_stage4(volatile uint32_t *mac, unsigned stage)
{
    uint32_t axi0 = mac[0x1a8 / 4];
    mac[0x1a8 / 4] = axi0 | (1u << 12) | (1u << 28);
    __asm__ volatile ("dsb sy" ::: "memory");
    uint32_t rcid = plj110_pcie_cfg_rd(mac, 0, 0, 0x00), rccls = plj110_pcie_cfg_rd(mac, 0, 0, 0x08);
    uint32_t rccmd = plj110_pcie_cfg_rd(mac, 0, 0, 0x04), rcbus = plj110_pcie_cfg_rd(mac, 0, 0, 0x18);
    uint32_t rcmem = plj110_pcie_cfg_rd(mac, 0, 0, 0x20);
    /* 55.txt follow-up: prefetchable window (never programmed by us). Linux pci_setup_bridge disables it
     * when nothing behind the bridge is prefetchable: base 0xfff0 / limit 0 in 0x24, upper 32 bits 0. */
    uint32_t rcio = plj110_pcie_cfg_rd(mac, 0, 0, 0x1c), rcpf = plj110_pcie_cfg_rd(mac, 0, 0, 0x24);
    uint32_t rcpfbu = plj110_pcie_cfg_rd(mac, 0, 0, 0x28), rcpflu = plj110_pcie_cfg_rd(mac, 0, 0, 0x2c);
    IOLog("PLJ110 WIFI EP: RC id=%08x class=%08x cmd=%08x bus=%08x mem=%08x axi_if=%08x->%08x\n",
        rcid, rccls, rccmd, rcbus, rcmem, axi0, mac[0x1a8 / 4]);
    plj110_pcie_cfg_wr(mac, 0, 0, 0x18, (rcbus & 0xff000000u) | 0x00010100u);
    plj110_pcie_cfg_wr(mac, 0, 0, 0x20, 0x57f05000u);
    if (stage >= 6) {
        plj110_pcie_cfg_wr(mac, 0, 0, 0x24, 0x0000fff0u);
        plj110_pcie_cfg_wr(mac, 0, 0, 0x28, 0);
        plj110_pcie_cfg_wr(mac, 0, 0, 0x2c, 0);
        IOLog("PLJ110 WIFI EP: RC windows: io/sec %08x, pref %08x/%08x/%08x -> %08x/%08x/%08x (disabled as Linux)\n",
            rcio, rcpf, rcpfbu, rcpflu, plj110_pcie_cfg_rd(mac, 0, 0, 0x24), plj110_pcie_cfg_rd(mac, 0, 0, 0x28),
            plj110_pcie_cfg_rd(mac, 0, 0, 0x2c));
    }
    plj110_pcie_cfg_wr(mac, 0, 0, 0x04, (rccmd & 0xffffu) | 0x6u);
    IOLog("PLJ110 WIFI EP: RC bus=%08x mem=%08x cmd=%08x int_sta=%08x\n",
        plj110_pcie_cfg_rd(mac, 0, 0, 0x18), plj110_pcie_cfg_rd(mac, 0, 0, 0x20), plj110_pcie_cfg_rd(mac, 0, 0, 0x04), mac[0x184 / 4]);
    uint32_t id = plj110_pcie_cfg_rd(mac, 1, 0, 0x00);
    IOLog("PLJ110 WIFI EP: id=%08x cmd/sta=%08x class/rev=%08x hdr=%08x subsys=%08x cap=%02x int=%08x int_sta=%08x\n",
        id, plj110_pcie_cfg_rd(mac, 1, 0, 0x04), plj110_pcie_cfg_rd(mac, 1, 0, 0x08), plj110_pcie_cfg_rd(mac, 1, 0, 0x0c),
        plj110_pcie_cfg_rd(mac, 1, 0, 0x2c), plj110_pcie_cfg_rd(mac, 1, 0, 0x34) & 0xff, plj110_pcie_cfg_rd(mac, 1, 0, 0x3c), mac[0x184 / 4]);
    if (id == 0xffffffffu || id == 0) {
        IOLog("PLJ110 WIFI EP: no endpoint answer; stopping before BAR/MMIO\n");
        goto undo_rc;
    }
    {
        unsigned capp = plj110_pcie_cfg_rd(mac, 1, 0, 0x34) & 0xfc;
        for (unsigned n = 0; capp >= 0x40 && n < 16; n++) {
            uint32_t h = plj110_pcie_cfg_rd(mac, 1, 0, capp);
            if ((h & 0xff) == 0x10) {
                uint32_t lcap = plj110_pcie_cfg_rd(mac, 1, 0, capp + 0x0c), lsta = plj110_pcie_cfg_rd(mac, 1, 0, capp + 0x10) >> 16;
                IOLog("PLJ110 WIFI EP: cap 0x%02x PCIe ver=%u type=%u linkcap=%08x link speed=Gen%u width=x%u devcap=%08x\n",
                    capp, (h >> 16) & 0xf, (h >> 20) & 0xf, lcap, lsta & 0xf, (lsta >> 4) & 0x3f, plj110_pcie_cfg_rd(mac, 1, 0, capp + 4));
            } else {
                IOLog("PLJ110 WIFI EP: cap 0x%02x id=0x%02x hdr=%08x\n", capp, h & 0xff, h);
            }
            capp = (h >> 8) & 0xfc;
        }
    }
    {
        uint32_t bar0 = plj110_pcie_cfg_rd(mac, 1, 0, 0x10), bar1 = plj110_pcie_cfg_rd(mac, 1, 0, 0x14);
        bool is64 = ((bar0 >> 1) & 3) == 2;
        plj110_pcie_cfg_wr(mac, 1, 0, 0x10, 0xffffffffu);
        uint32_t sz0 = plj110_pcie_cfg_rd(mac, 1, 0, 0x10);
        uint32_t sz1 = 0xffffffffu;
        if (is64) {
            plj110_pcie_cfg_wr(mac, 1, 0, 0x14, 0xffffffffu);
            sz1 = plj110_pcie_cfg_rd(mac, 1, 0, 0x14);
        }
        uint64_t mask = ((uint64_t)(is64 ? sz1 : 0xffffffffu) << 32) | (sz0 & ~0xfu);
        uint64_t size = mask ? (~mask + 1) : 0;
        IOLog("PLJ110 WIFI EP: BAR0 orig=%08x/%08x sizing=%08x/%08x %s size=0x%llx\n",
            bar0, bar1, sz0, sz1, is64 ? "64-bit" : "32-bit", size);
        if (size < 0x200000 || size > 0x8000000) {
            IOLog("PLJ110 WIFI EP: BAR0 size outside 2..128 MiB; not mapping\n");
            plj110_pcie_cfg_wr(mac, 1, 0, 0x10, bar0);
            if (is64) plj110_pcie_cfg_wr(mac, 1, 0, 0x14, bar1);
            goto undo_rc;
        }
        /* translation table 0: cpu 0x50000000 -> pci 0x50000000, 128 MiB, MEM */
        volatile uint32_t *tt = mac + 0x800 / 4;
        uint32_t tt0[5] = { tt[0], tt[1], tt[2], tt[3], tt[4] };
        tt[0] = 0x50000000u | ((((27u - 1u) << 1) & 0x7eu) | 1u);
        tt[1] = 0; tt[2] = 0x50000000u; tt[3] = 0; tt[4] = 0;
        __asm__ volatile ("dsb sy" ::: "memory");
        plj110_pcie_cfg_wr(mac, 1, 0, 0x10, 0x50000000u | (bar0 & 0xfu));
        if (is64) plj110_pcie_cfg_wr(mac, 1, 0, 0x14, 0);
        uint32_t epcmd = plj110_pcie_cfg_rd(mac, 1, 0, 0x04);
        plj110_pcie_cfg_wr(mac, 1, 0, 0x04, (epcmd & 0xfff8u) | 0x2u);       /* MEM only */
        IOLog("PLJ110 WIFI EP: tt0=%08x/%08x/%08x/%08x/%08x (was %08x) BAR0=%08x cmd=%08x\n",
            tt[0], tt[1], tt[2], tt[3], tt[4], tt0[0], plj110_pcie_cfg_rd(mac, 1, 0, 0x10), plj110_pcie_cfg_rd(mac, 1, 0, 0x04));
        volatile uint32_t *bar = (volatile uint32_t *)ml_io_map(0x50000000, 0x200000);
        if (bar) {
            if (stage >= 6) {
                plj110_wifi_pend(bar, mac, "first BAR access (EP cmd MEM only)");
            }
            static const struct { uint32_t off; const char *what; } r[] = {
                { 0x1e0000, "CB_TOP 0x70000000" }, { 0x1e0004, "CB_TOP 0x70000004" },
                { 0x1c0200, "CB_INFRA1 0x70010200" }, { 0x1c0204, "CB_INFRA1 0x70010204" },
                { 0x1c0208, "CB_INFRA1 0x70010208" }, { 0x101000, "CONN_CFG IPVER 0x7c011000" },
                { 0xb0010, "WF_TOP_CFG IPVER 0x80020010" }, { 0x140000, "TOP_HCR 0x88000000" },
                { 0x140004, "TOP_FVR 0x88000004" }, { 0xe00f0, "CONN_ON_MISC 0x200600f0" },
            };
            for (unsigned i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
                uint32_t v = bar[r[i].off / 4];
                IOLog("PLJ110 WIFI MMIO: %-26s bar+0x%06x = %08x int_sta=%08x\n", r[i].what, r[i].off, v, mac[0x184 / 4]);
            }
            if (stage >= 5) {
                /*
                 * Stage 5 (48.txt follow-up: EP 14c3:6653 Gen4 x1, BAR0 2 MiB, CB_INFRA1
                 * HCR 0x6653, conn_infra/WF IP version 0x03040001). gen4m mt6653.c
                 * mt6653_mcu_check_idle polls the ROM state at sram 0x7c05b160 (bar
                 * 0x1ab160) and WF_TOP_CFG_ON_ROMCODE_INDEX 0x81021604 (bar 0xc1604) for
                 * MCU_IDLE 0x1D1E; the driver-own handshake is CONN_HOST_CSR_TOP
                 * WF_BAND0_LPCTL 0x20060010 (bar 0xe0010): write PCIE_LPCR_HOST_CLR_OWN
                 * (bit1), owned when OWNER_STATE_SYNC (bit2) reads 0
                 * (mt6653LowPowerOwnClear); SET_OWN (bit0) hands it back (bit2 = 1).
                 * Also read WFDMA host DMA0 GLO_CFG 0x20024208 (bar 0xd4208).
                 */
                uint32_t rom = bar[0x1ab160 / 4], romidx = bar[0xc1604 / 4], lp0 = bar[0xe0010 / 4];
                IOLog("PLJ110 WIFI MCU: rom_sram=%08x romcode_index=%08x (idle=00001d1e) lpctl=%08x irq_stat=%08x wakeup_top=%08x\n",
                    rom, romidx, lp0, bar[0xe0014 / 4], bar[0xe01a0 / 4]);
                bar[0xe0010 / 4] = 1u << 1;                         /* HOST_CLR_OWN: driver own */
                __asm__ volatile ("dsb sy" ::: "memory");
                uint64_t td = mach_absolute_time();
                uint32_t lp = bar[0xe0010 / 4];
                while ((lp & (1u << 2)) && plj110_ms_since(td) < 200) {
                    IODelay(100);
                    lp = bar[0xe0010 / 4];
                }
                IOLog("PLJ110 WIFI MCU: driver own %s after %llu ms lpctl=%08x irq_stat=%08x\n",
                    (lp & (1u << 2)) ? "NOT taken" : "TAKEN", plj110_ms_since(td), lp, bar[0xe0014 / 4]);
                IOLog("PLJ110 WIFI MCU: owned: rom_sram=%08x romcode_index=%08x wfdma0 glo_cfg=%08x conn_on_misc=%08x hcr=%08x\n",
                    bar[0x1ab160 / 4], bar[0xc1604 / 4], bar[0xd4208 / 4], bar[0xe00f0 / 4], bar[0x140000 / 4]);
                if (stage >= 6) {
                    plj110_wifi_pend(bar, mac, "after driver own");
                }
                if (stage >= 6 && !(lp & (1u << 2))) {
                    /*
                     * 51.txt: host side clean (no AXI error, sleep protect released, resources
                     * acked) yet TX15 never fetched -> the chip never issued the read. Do the two
                     * writes mt6653_mcu_init makes before anything else (WMT build skips mcu_reset):
                     * CB_INFRA_SLP_PROT_SW_CTRL 0x70025214 = 0 (static window bar 0x1f5214, the same
                     * path gen4m's HAL_MCR_WR takes) and CONN_HOST_CSR_TOP AP2CONN_ACCESS_DETECT_EN
                     * 0x20060128 (bar 0xe0128) = 0. Both restored afterwards.
                     */
                    plj110_ep_bar = bar;
                    uint32_t slp0 = bar[0x1f5214 / 4], det0 = bar[0xe0128 / 4];
                    plj110_wifi_rc_diag("as ROM left it");
                    IOLog("PLJ110 WIFI CHIP: cb remap_wf=%08x (def 74037001)\n", bar[0x1f6554 / 4]);
                    bar[0x1f5214 / 4] = 0;
                    __asm__ volatile ("dsb sy" ::: "memory");
                    bar[0xe0128 / 4] = 0;
                    __asm__ volatile ("dsb sy" ::: "memory");
                    IODelay(100);
                    IOLog("PLJ110 WIFI CHIP: slp_prot_sw %08x -> %08x, access_detect %08x -> %08x\n",
                        slp0, bar[0x1f5214 / 4], det0, bar[0xe0128 / 4]);
                    /*
                     * 56.txt + mt76 comparison: mt76 cold-starts MT7927 (same BAR layout as MT6653) with
                     * mt7927_wfsys_reset before any DMA (mt7925/pci.c probe, mt792x_dma.c): CONN_CFG_EMI_CTL_0
                     * 0x7c011100 (bar 0x101100) bit1 SLPPROT_EN = 1; CB_INFRA_RGU WF reset (bar 0x1f8600) bit4
                     * set, 1-2 ms, clear, 5-10 ms; CB crypto-top MCU_OWN_SET (bar 0x1f5034) = 1; poll
                     * ROMCODE_INDEX (bar 0xc1604) & 0xffff == 0x1d1e for 200 ms. gen4m's equivalent
                     * mt6653_mcu_reset is compiled out of WMT builds.
                     */
                    uint32_t emi0 = bar[0x101100 / 4], rgu0 = bar[0x1f8600 / 4];
                    IOLog("PLJ110 WIFI WFSYS: before reset emi_ctl0=%08x rgu_wf_rst=%08x mcu_own=%08x romcode=%08x lpctl=%08x\n",
                        emi0, rgu0, bar[0x1f5030 / 4], bar[0xc1604 / 4], bar[0xe0010 / 4]);
                    bar[0x101100 / 4] = emi0 | (1u << 1);
                    __asm__ volatile ("dsb sy" ::: "memory");
                    bar[0x1f8600 / 4] = bar[0x1f8600 / 4] | (1u << 4);
                    __asm__ volatile ("dsb sy" ::: "memory");
                    IODelay(1500);
                    bar[0x1f8600 / 4] = bar[0x1f8600 / 4] & ~(1u << 4);
                    __asm__ volatile ("dsb sy" ::: "memory");
                    IOSleep(8);
                    bar[0x1f5034 / 4] = 1u;
                    __asm__ volatile ("dsb sy" ::: "memory");
                    uint64_t tw = mach_absolute_time();
                    uint32_t rc = bar[0xc1604 / 4];
                    while ((rc & 0xffffu) != 0x1d1eu && plj110_ms_since(tw) < 200) {
                        IODelay(500);
                        rc = bar[0xc1604 / 4];
                    }
                    bool wfOk = (rc & 0xffffu) == 0x1d1eu;
                    IOLog("PLJ110 WIFI WFSYS: reset %s after %llu ms romcode=%08x rgu_wf_rst=%08x emi_ctl0=%08x mcu_own=%08x lpctl=%08x\n",
                        wfOk ? "DONE, ROM idle" : "TIMEOUT", plj110_ms_since(tw), rc, bar[0x1f8600 / 4], bar[0x101100 / 4],
                        bar[0x1f5030 / 4], bar[0xe0010 / 4]);
                    plj110_wifi_pend(bar, mac, "after WFSYS reset");
                    if (wfOk && (bar[0xe0010 / 4] & (1u << 2))) {   /* lost driver own in the reset: take it again */
                        bar[0xe0010 / 4] = 1u << 1;
                        __asm__ volatile ("dsb sy" ::: "memory");
                        uint64_t to = mach_absolute_time();
                        while ((bar[0xe0010 / 4] & (1u << 2)) && plj110_ms_since(to) < 200) {
                            IODelay(100);
                        }
                        IOLog("PLJ110 WIFI WFSYS: driver own again %s lpctl=%08x\n",
                            (bar[0xe0010 / 4] & (1u << 2)) ? "NOT taken" : "taken", bar[0xe0010 / 4]);
                    }
                    plj110_pcie_cfg_wr(mac, 1, 0, 0x04, (epcmd & 0xfff8u) | 0x6u);   /* MEM | BUS MASTER */
                    IOLog("PLJ110 WIFI EP: bus master on cmd/sta=%08x\n", plj110_pcie_cfg_rd(mac, 1, 0, 0x04));
                    plj110_wifi_pend(bar, mac, "right after bus master on");
                    IODelay(1000);
                    plj110_wifi_pend(bar, mac, "1 ms after bus master on");
                    if (wfOk && !(bar[0xe0010 / 4] & (1u << 2))) {
                        plj110_wifi_stage6(bar);
                    } else {
                        plj110_wifi_rc_diag("after failed WFSYS reset");
                        IOLog("PLJ110 WIFI WFSYS: DMA skipped (ROM not idle or no driver own)\n");
                    }
                    bar[0x101100 / 4] = emi0;
                    __asm__ volatile ("dsb sy" ::: "memory");
                    plj110_pcie_cfg_wr(mac, 1, 0, 0x04, (epcmd & 0xfff8u) | 0x2u);   /* MEM only again */
                    bar[0xe0128 / 4] = det0;
                    bar[0x1f5214 / 4] = slp0;
                    __asm__ volatile ("dsb sy" ::: "memory");
                    plj110_ep_bar = NULL;
                    IOLog("PLJ110 WIFI EP: bus master off cmd/sta=%08x ltssm=%08x link=%08x\n",
                        plj110_pcie_cfg_rd(mac, 1, 0, 0x04), mac[0x150 / 4], mac[0x154 / 4]);
                }
                bar[0xe0010 / 4] = 1u << 0;                         /* HOST_SET_OWN: back to FW */
                __asm__ volatile ("dsb sy" ::: "memory");
                IODelay(1000);
                IOLog("PLJ110 WIFI MCU: fw own requested lpctl=%08x\n", bar[0xe0010 / 4]);
            }
        } else {
            IOLog("PLJ110 WIFI MMIO: ml_io_map(0x50000000) failed\n");
        }
        IOLog("PLJ110 WIFI EP: after MMIO ltssm=%08x link=%08x cmd/sta=%08x\n", mac[0x150 / 4], mac[0x154 / 4], plj110_pcie_cfg_rd(mac, 1, 0, 0x04));
        plj110_pcie_cfg_wr(mac, 1, 0, 0x04, epcmd & 0xfff8u);
        plj110_pcie_cfg_wr(mac, 1, 0, 0x10, bar0);
        if (is64) plj110_pcie_cfg_wr(mac, 1, 0, 0x14, bar1);
        tt[0] = tt0[0]; tt[1] = tt0[1]; tt[2] = tt0[2]; tt[3] = tt0[3]; tt[4] = tt0[4];
        __asm__ volatile ("dsb sy" ::: "memory");
    }
undo_rc:
    plj110_pcie_cfg_wr(mac, 0, 0, 0x04, rccmd & 0xffffu);
    plj110_pcie_cfg_wr(mac, 0, 0, 0x20, rcmem);
    plj110_pcie_cfg_wr(mac, 0, 0, 0x18, rcbus);
    if (stage >= 6) {
        plj110_pcie_cfg_wr(mac, 0, 0, 0x2c, rcpflu);
        plj110_pcie_cfg_wr(mac, 0, 0, 0x28, rcpfbu);
        plj110_pcie_cfg_wr(mac, 0, 0, 0x24, rcpf);
    }
    mac[0x140 / 4] = (1u << 20) | (0xfu << 16);
    mac[0x1a8 / 4] = axi0;
    __asm__ volatile ("dsb sy" ::: "memory");
    IOLog("PLJ110 WIFI EP: undone (RC cmd/bus/mem, EP cmd/BAR, tt0, axi_if)\n");
}

/*
 * Stage 3 (46.txt follow-up): stage 2 showed faultb=1 after the pull-up (MT6653
 * PMIC up, no fault) but every PCIe0 MAC and PHY register read 0 and the RC
 * writes (setting/rst) did not stick. The MAC/PHY resets are a ti,syscon-reset
 * in pextp0cfg_ao (mt6993.dts: assert = write 1 to +0x8, deassert = write 1 to
 * +0xc, MAC bit 0, PHY bit 1, STATUS_NONE), so the 0 we read at +0x8 never
 * meant "released". mtk_pcie_power_up does reset_control_deassert(mac) before
 * the MAC is touched and deassert(phy) before phy_init. The MTCMOS status (ap_pd
 * 0x1c052900 bits 16/17, clk-mt6993-pd.c PD_AP_HWV_0 sta 0x12900) and the
 * pextp0 clock gates (cg_sta 0) were already on in 45/46.txt. No PHY efuse
 * calibration yet (nvmem pcie0_calibration), so a link, if any, is uncalibrated.
 */
static void
plj110_wifi_pcie_try(volatile uint32_t *mac, volatile uint32_t *cg, uint64_t t0, unsigned stage)
{
    volatile uint32_t *phy = (volatile uint32_t *)ml_io_map(0x16900000, 0x10000);
    if (stage >= 3) {
        IOLog("PLJ110 WIFI PCIE: stage 3 before reset release: base_conf=%08x setting=%08x phy glb_4c=%08x\n",
            mac[0x14 / 4], mac[0x80 / 4], phy ? phy[0x4c / 4] : 0);
        cg[0xc / 4] = 1u << 0;                             /* deassert PCIe0 MAC reset */
        __asm__ volatile ("dsb sy" ::: "memory");
        IODelay(100);
        IOLog("PLJ110 WIFI PCIE: MAC reset released: base_conf=%08x setting=%08x rst=%08x ltssm=%08x\n",
            mac[0x14 / 4], mac[0x80 / 4], mac[0x148 / 4], mac[0x150 / 4]);
        cg[0xc / 4] = 1u << 1;                             /* deassert PCIe0 PHY reset */
        __asm__ volatile ("dsb sy" ::: "memory");
        IODelay(100);
    }
    if (phy) {
        IOLog("PLJ110 WIFI PCIE: phy trx_64=%08x rx_30=%08x glb_4c=%08x misc=%08x\n",
            phy[0x3064 / 4], phy[0x5030 / 4], phy[0x4c / 4], mac[0x348 / 4]);
    }
    uint32_t req0 = cg[0x7c / 4];
    const uint32_t req_orig = req0;
    plj110_rc_mac = mac;
    plj110_rc_pextp = cg;
    /*
     * Stage 6b (50.txt: TX15 stuck with TX_DMA_BUSY, i.e. the EP's first read of host
     * memory never completed): do what Linux does before link start on mt6993
     * (pcie-mediatek-gen3.c mtk_pcie_pre_init_6993) and hold the SW votes that keep
     * the RC out of HW low-power mode (control_vote_v2: PEXTP_PWRCTL_6 = RC driver,
     * PWRCTL_8 = Wi-Fi driver, HWMODE_EN bit 0 = 0), then wait for PEXTP_SLPPROT_RDY
     * bits 2|3 (port 0 MAC/PHY sleep protection) to clear. All restored below.
     */
    uint32_t sv_res = mac[0xd2c / 4], sv_wcpl = mac[0x340 / 4], sv_spc2 = mac[0xd8 / 4];
    uint32_t sv_pw0 = cg[0x40 / 4], sv_pw6 = cg[0x58 / 4], sv_pw8 = cg[0x74 / 4];
    if (stage >= 6) {
        plj110_wifi_rc_diag("as LK left it");
        mac[0xd2c / 4] = (sv_res & ~0xffu) | (1u << 10) | 0xau;   /* APSRC_ACK, SYS_CLK_RDY 10 us */
        mac[0x340 / 4] = 0x4u;                                    /* write completion timeout 4 ms */
        mac[0xd8 / 4] = sv_spc2 | 1u;                             /* record cplto cfg address */
        req0 |= 1u << 12;                                         /* RG_PEXTP_DDREN_ACK_SEL (kept below) */
        cg[0x40 / 4] = sv_pw0 | 0xff00u;                          /* PEXTP_TIMER_SET max */
        cg[0x58 / 4] = sv_pw6 & ~1u;                              /* RC vote: HW mode off */
        cg[0x74 / 4] = sv_pw8 & ~1u;                              /* Wi-Fi vote: HW mode off */
        __asm__ volatile ("dsb sy" ::: "memory");
        IODelay(500);
        uint64_t tv = mach_absolute_time();
        while ((cg[0x264 / 4] & 0xcu) && plj110_ms_since(tv) < 10) {
            IODelay(10);
        }
        IOLog("PLJ110 WIFI RC: votes held: pwrctl6=%08x pwrctl8=%08x slpprot_rdy=%08x (%s after %llu ms)\n",
            cg[0x58 / 4], cg[0x74 / 4], cg[0x264 / 4], (cg[0x264 / 4] & 0xcu) ? "STILL PROTECTED" : "released",
            plj110_ms_since(tv));
    }
    IOLog("PLJ110 WIFI PCIE: before setting=%08x cfgctrl=%08x rst=%08x ltssm=%08x link=%08x req_ctrl=%08x base_conf=%08x\n",
        mac[0x80 / 4], mac[0x84 / 4], mac[0x148 / 4], mac[0x150 / 4], mac[0x154 / 4], req0, mac[0x14 / 4]);
    mac[0x80 / 4] = mac[0x80 / 4] | 1u;                    /* RC mode */
    cg[0x7c / 4] = req0 | (1u << 0) | (1u << 4);           /* 26M force on, BBCK1 bypass */
    if (mac[0x84 / 4] & (1u << 2)) {
        mac[0x84 / 4] = mac[0x84 / 4] & ~(1u << 2);        /* LTSSM enable */
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    uint32_t rst = mac[0x148 / 4] | 0xfu;
    mac[0x148 / 4] = rst;                                  /* assert MAC/PHY/BRG/PE */
    __asm__ volatile ("dsb sy" ::: "memory");
    IOSleep(50);
    rst &= ~0x7u;
    mac[0x148 / 4] = rst;                                  /* release MAC/PHY/BRG */
    __asm__ volatile ("dsb sy" ::: "memory");
    IOSleep(50);
    rst &= ~0x8u;
    mac[0x148 / 4] = rst;                                  /* release PERST# */
    __asm__ volatile ("dsb sy" ::: "memory");
    uint64_t tp = mach_absolute_time();
    IOLog("PLJ110 WIFI PCIE: t=%llu ms PERST released rst=%08x\n", plj110_ms_since(t0), mac[0x148 / 4]);
    uint32_t lastS = ~0u, link = 0, polls = 0;
    while (plj110_ms_since(tp) < 500) {
        uint32_t l = mac[0x150 / 4];
        uint32_t st = (l >> 24) & 0x1f;
        link = mac[0x154 / 4];
        if (st != lastS) {
            IOLog("PLJ110 WIFI PCIE: +%llu ms ltssm_state=0x%02x reg=%08x link=%08x\n", plj110_ms_since(tp), st, l, link);
            lastS = st;
        }
        if (link & (1u << 8)) {
            break;
        }
        polls++;
        IODelay(20);
    }
    IOLog("PLJ110 WIFI PCIE: %s after %llu ms polls=%u ltssm=%08x link=%08x\n",
        (link & (1u << 8)) ? "LINK UP" : "link down", plj110_ms_since(tp), polls, mac[0x150 / 4], link);
    if ((link & (1u << 8)) && stage >= 4) {
        plj110_wifi_pcie_stage4(mac, stage);
        IOSleep(200);
        IOLog("PLJ110 WIFI PCIE: after stage 4 ltssm=%08x link=%08x\n", mac[0x150 / 4], mac[0x154 / 4]);
    } else if (link & (1u << 8)) {
        uint32_t id[5];
        static const unsigned where[5] = { 0x00, 0x08, 0x10, 0x14, 0x2c };
        for (unsigned i = 0; i < 5; i++) {
            mac[0x140 / 4] = (1u << 20) | (0xfu << 16) | (1u << 8);   /* force BE, BE=f, bus 1 devfn 0 */
            __asm__ volatile ("dsb sy" ::: "memory");
            id[i] = mac[(0x1000 + where[i]) / 4];
        }
        mac[0x140 / 4] = (1u << 20) | (0xfu << 16);           /* back to RC config */
        IOLog("PLJ110 WIFI PCIE: EP id=%08x class/rev=%08x bar0=%08x bar1=%08x subsys=%08x (want 665314c3)\n",
            id[0], id[1], id[2], id[3], id[4]);
        IOSleep(1000);
        IOLog("PLJ110 WIFI PCIE: after 1 s ltssm=%08x link=%08x\n", mac[0x150 / 4], mac[0x154 / 4]);
    }
    mac[0x148 / 4] = mac[0x148 / 4] | 0x8u;                /* PERST# asserted again */
    if (stage >= 6) {
        req0 = req_orig;
        mac[0xd2c / 4] = sv_res;
        mac[0x340 / 4] = sv_wcpl;
        mac[0xd8 / 4] = sv_spc2;
        cg[0x40 / 4] = sv_pw0;
        cg[0x58 / 4] = sv_pw6;
        cg[0x74 / 4] = sv_pw8;
    }
    cg[0x7c / 4] = req0;
    __asm__ volatile ("dsb sy" ::: "memory");
    IOLog("PLJ110 WIFI PCIE: PERST asserted, req_ctrl restored=%08x rst=%08x\n", cg[0x7c / 4], mac[0x148 / 4]);
    if (stage >= 3) {
        cg[0x8 / 4] = (1u << 0) | (1u << 1);               /* MAC + PHY reset asserted again (LK state) */
        __asm__ volatile ("dsb sy" ::: "memory");
        IOLog("PLJ110 WIFI PCIE: MAC/PHY reset asserted again: base_conf=%08x\n", mac[0x14 / 4]);
    }
}
static void
plj110_wifi_power_thread(void *arg, wait_result_t)
{
    unsigned stage = (unsigned)(uintptr_t)arg;
    IOSleep(20000);
    plj110_gpio = (volatile uint32_t *)ml_io_map(0x1002d000, 0x1000);
    volatile uint32_t *mac = (volatile uint32_t *)ml_io_map(0x16910000, 0x2000);
    volatile uint32_t *cg = (volatile uint32_t *)ml_io_map(0x169b0000, 0x1000);
    volatile uint32_t *pd = (volatile uint32_t *)ml_io_map(0x1c052000, 0x1000);
    volatile uint32_t *io = (volatile uint32_t *)ml_io_map(PLJ110_IOCFG_LM0, 0x1000);
    if (!plj110_gpio || !mac || !cg || !pd || !io) {
        IOLog("PLJ110 WIFI POWER: map failed; nothing written\n");
        thread_terminate(current_thread());
        return;
    }
    uint32_t pdsta = pd[0x900 / 4], cgsta = cg[0x14 / 4];
    bool pcieReadable = ((pdsta >> 16) & 1) && !(cgsta & 0x3003u);
    IOLog("PLJ110 WIFI POWER: stage %u before: PMIC_EN in=%u WF_RST in=%u faultb in=%u pcie0 readable=%d iocfg ies=%08x pupd=%08x r0=%08x r1=%08x\n",
        stage, plj110_gpio_in(251), plj110_gpio_in(250), plj110_gpio_in(65), pcieReadable,
        io[0x50 / 4], io[0x90 / 4], io[0xb0 / 4], io[0xc0 / 4]);
    uint64_t t0 = mach_absolute_time();
    plj110_gpio_out(250, 1);                               /* wf_rst_on */
    IOLog("PLJ110 WIFI POWER: WF_RST high (GPIO250 in=%u)\n", plj110_gpio_in(250));
    int power_error = plj110_conn_power_acquire(PLJ110_CONN_WIFI);
    if (power_error) {
        IOLog("PLJ110 WIFI POWER: connv3 acquire errno=%d; no PCIe bring-up\n", power_error);
        IOSleep(200); plj110_gpio_out(250, 0);
        thread_terminate(current_thread()); return;
    }
    IOSleep(10);
    if (stage >= 2 && pcieReadable) {
        plj110_wifi_pcie_try(mac, cg, t0, stage);
    } else if (stage >= 2) {
        IOLog("PLJ110 WIFI PCIE: skipped, PCIe0 MAC not powered/clocked (pd=%08x cg=%08x)\n", pdsta, cgsta);
    }
    uint32_t lastL = ~0u, lastK = ~0u, lastF = ~0u;
    for (unsigned i = 0; i < 60; i++) {                /* 3 s, every 50 ms; log changes only */
        uint32_t f = plj110_gpio_in(65), l = pcieReadable ? mac[0x150 / 4] : 0, k = pcieReadable ? mac[0x154 / 4] : 0;
        if (f != lastF || l != lastL || k != lastK || i == 59) {
            IOLog("PLJ110 WIFI POWER: t=%llu ms faultb=%u ltssm=%08x link=%08x rst_ctrl=%08x\n",
                plj110_ms_since(t0), f, l, k, pcieReadable ? mac[0x148 / 4] : 0);
            lastF = f; lastL = l; lastK = k;
        }
        IOSleep(50);
    }
    /* Native radio_loop never returns while up, so its lease stays held.
     * A returning diagnostic/failed path releases ONLY Wi-Fi, never BT. */
    power_error = plj110_conn_power_release(PLJ110_CONN_WIFI);
    IOLog("PLJ110 WIFI POWER: connv3 release errno=%d remaining=%u\n", power_error, plj110_conn_power_radios());
    IOSleep(200);                                      /* gen4m RST_PIN_MIN_WAIT_TIME */
    plj110_gpio_out(250, 0);                               /* wf_rst_off */
    IOLog("PLJ110 WIFI POWER: off again: PMIC_EN in=%u WF_RST in=%u faultb in=%u\n",
        plj110_gpio_in(251), plj110_gpio_in(250), plj110_gpio_in(65));
    thread_terminate(current_thread());
}
static void
plj110_wifi_power_test(void)
{
    int stage = plj110_arg("plj110_wifi_power", 0);
    if (stage < 1 || stage > 6) {
        return;
    }
    thread_t t = NULL;
    if (kernel_thread_start(plj110_wifi_power_thread, (void *)(uintptr_t)stage, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
        IOLog("PLJ110 WIFI POWER: armed: stage %d power-on test in 20 s\n", stage);
    }
}

/* B0: print the shim's read-only copy of LK's Wi-Fi DT facts (/chosen/plj110-lk-wifi-dt). */
static void
plj110_wifi_print_lk_dt(void)
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *d = chosen ? OSDynamicCast(OSData, chosen->getProperty("plj110-lk-wifi-dt")) : NULL;
    const uint8_t *p = d ? static_cast<const uint8_t *>(d->getBytesNoCopy()) : NULL;
    unsigned len = d ? d->getLength() : 0;
    if (!p || len < 9 || memcmp(p, "PLJ1", 4)) {
        IOLog("PLJ110 LK DT: no Wi-Fi DT copy (placeholder %s)\n", d ? "empty" : "absent");
        OSSafeReleaseNULL(chosen);
        return;
    }
    unsigned used = p[4] | (unsigned)p[5] << 8 | (unsigned)p[6] << 16, lines = 0;
    if (used > len - 9) {
        used = len - 9;
    }
    const char *text = reinterpret_cast<const char *>(p + 8);
    for (unsigned at = 0; at < used;) {
        unsigned end = at;
        while (end < used && text[end] != '\n') {
            end++;
        }
        IOLog("PLJ110 LK DT: %.*s\n", (int)(end - at), text + at);
        lines++;
        at = end + 1;
    }
    IOLog("PLJ110 LK DT: %u lines, %u bytes\n", lines, used);
    OSSafeReleaseNULL(chosen);
}
