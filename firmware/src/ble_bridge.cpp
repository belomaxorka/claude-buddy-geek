#include "ble_bridge.h"
#include <Arduino.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <string.h>
#include <esp_random.h>
#include <esp32-hal-alloc-ble-mem.h>    // keep the core from releasing BT memory
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <host/ble_hs.h>
#include <host/ble_store.h>
#include <host/util/util.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>

// Nordic UART Service written straight on NimBLE instead of the Arduino BLE
// library. Reason: the desktop app starts pairing when *subscribing* to TX is
// refused, so the subscription itself (the CCCD) must demand an authenticated
// link. The 4.0 library always leaves the CCCD open, and then the app connects,
// never asks for a passkey and only shows "No response".

extern "C" void ble_store_config_init(void);

// 6e40000X-b5a3-f393-e0a9-e50e24dcca9e, little-endian
#define NUS_UUID(n) BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, \
                                     0x93, 0xf3, 0xa3, 0xb5, n, 0x00, 0x40, 0x6e)
static const ble_uuid128_t UUID_SVC = NUS_UUID(0x01);
static const ble_uuid128_t UUID_RX  = NUS_UUID(0x02);
static const ble_uuid128_t UUID_TX  = NUS_UUID(0x03);

// Written by the BLE host task, drained by the main loop. Large enough for a
// few snapshots back to back, Cyrillic text included.
static const size_t RX_CAP = 8192;
static uint8_t  rxBuf[RX_CAP];
static volatile size_t rxHead = 0, rxTail = 0;

static char              devName[24];
static uint8_t           ownAddr = BLE_OWN_ADDR_PUBLIC;
static uint16_t          txHandle = 0;
static volatile uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
static volatile bool     secure = false;
static volatile bool     advertising = false;
static volatile bool     renewOnDisconnect = false;
static volatile bool     freshPairing = false;
static volatile uint32_t freshRxAt = 0;        // first data after a new pairing
static ble_addr_t        identity;             // our static random address
static volatile uint32_t passkey = 0;

static void rxPush(const uint8_t* p, size_t n) {
  if (freshPairing && !freshRxAt) freshRxAt = millis() | 1;
  for (size_t i = 0; i < n; i++) {
    size_t next = (rxHead + 1) % RX_CAP;
    if (next == rxTail) return;   // full: drop, the JSON parser rejects the line
    rxBuf[rxHead] = p[i];
    rxHead = next;
  }
}

static int onAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
  for (struct os_mbuf* m = ctxt->om; m; m = SLIST_NEXT(m, om_next)) rxPush(m->om_data, m->om_len);
  return 0;
}

static struct ble_gatt_chr_def chrs[3];
static struct ble_gatt_svc_def svcs[2];

static void defineService() {
  chrs[0].uuid = &UUID_RX.u;
  chrs[0].access_cb = onAccess;
  chrs[0].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP |
                  BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN;
  chrs[1].uuid = &UUID_TX.u;
  chrs[1].access_cb = onAccess;
  chrs[1].val_handle = &txHandle;
  chrs[1].flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC |
                  BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN;
  svcs[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
  svcs[0].uuid = &UUID_SVC.u;
  svcs[0].characteristics = chrs;
}

// --- Who we are on the air -------------------------------------------------
// A PC that still holds a key for our address never asks for a passkey again:
// it retries the old key, we don't have it, the link drops, forever. "Forget"
// in the Claude app does not remove the Windows pairing either. So whenever our
// keys are gone (erased flash, "forget pairing"), show up as a new device: new
// address, new name. While we do have keys, the address never changes.
static void setName(uint8_t a, uint8_t b) {
  snprintf(devName, sizeof(devName), "Claude-%02X%02X", a, b);
  ble_svc_gap_device_name_set(devName);
}

static void useIdentity() {
  ownAddr = BLE_OWN_ADDR_RANDOM;
  ble_hs_id_set_rnd(identity.val);
  setName(identity.val[1], identity.val[0]);
}

static void newIdentity() {
  if (ble_hs_id_gen_rnd(0, &identity) != 0) return;
  Preferences p;
  p.begin("ble_id", false);
  p.putBytes("addr", identity.val, sizeof(identity.val));
  p.end();
  useIdentity();
  Serial.printf("[ble] new identity %s\n", devName);
}

static void loadIdentity() {
  Preferences p;
  p.begin("ble_id", true);
  bool have = p.getBytes("addr", identity.val, sizeof(identity.val)) == sizeof(identity.val);
  p.end();
  identity.type = BLE_ADDR_RANDOM;
  if (have) { useIdentity(); return; }

  int bonds = 0;
  ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &bonds);
  if (!bonds) { newIdentity(); return; }
  // Paired by 0.1.0, which used the factory address: keep that pairing alive.
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_BT);
  ownAddr = BLE_OWN_ADDR_PUBLIC;
  setName(mac[4], mac[5]);
}

static int onGap(struct ble_gap_event* ev, void*);

static bool advertise() {
  struct ble_gap_ext_adv_params ap = {};
  ap.connectable = 1;
  ap.scannable = 1;
  ap.legacy_pdu = 1;             // visible to every Bluetooth 4.x host
  ap.own_addr_type = ownAddr;
  ap.primary_phy = BLE_HCI_LE_PHY_1M;
  ap.secondary_phy = BLE_HCI_LE_PHY_1M;
  ap.tx_power = 127;             // no preference
  ap.itvl_min = BLE_GAP_ADV_ITVL_MS(100);
  ap.itvl_max = BLE_GAP_ADV_ITVL_MS(150);
  ble_gap_ext_adv_stop(0);
  int rc = ble_gap_ext_adv_configure(0, &ap, nullptr, onGap, nullptr);
  if (!rc && ownAddr == BLE_OWN_ADDR_RANDOM) rc = ble_gap_ext_adv_set_addr(0, &identity);

  struct ble_hs_adv_fields f = {};
  f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  f.uuids128 = &UUID_SVC; f.num_uuids128 = 1; f.uuids128_is_complete = 1;
  struct ble_hs_adv_fields sr = {};
  sr.name = (const uint8_t*)devName; sr.name_len = strlen(devName); sr.name_is_complete = 1;

  struct os_mbuf* m;
  if (!rc) {
    m = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0);
    rc = m ? ble_hs_adv_set_fields_mbuf(&f, m) : BLE_HS_ENOMEM;
    if (!rc) rc = ble_gap_ext_adv_set_data(0, m);
  }
  if (!rc) {
    m = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0);
    rc = m ? ble_hs_adv_set_fields_mbuf(&sr, m) : BLE_HS_ENOMEM;
    if (!rc) rc = ble_gap_ext_adv_rsp_set_data(0, m);
  }
  if (!rc) rc = ble_gap_ext_adv_start(0, 0, 0);
  if (rc) Serial.printf("[ble] advertising failed: %d\n", rc);
  advertising = rc == 0;
  return advertising;
}

static int onGap(struct ble_gap_event* ev, void*) {
  struct ble_gap_conn_desc d;
  switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
      advertising = false;
      if (ev->connect.status == 0) {
        conn = ev->connect.conn_handle;
        secure = false;
        Serial.println("[ble] connected");
      } else {
        advertise();
      }
      return 0;

    case BLE_GAP_EVENT_DISCONNECT:
      conn = BLE_HS_CONN_HANDLE_NONE;
      secure = false;
      passkey = 0;
      freshPairing = false;
      freshRxAt = 0;
      Serial.printf("[ble] disconnected (0x%x)\n", ev->disconnect.reason);
      if (renewOnDisconnect) { renewOnDisconnect = false; newIdentity(); }
      advertise();
      return 0;

    case BLE_GAP_EVENT_PASSKEY_ACTION: {
      if (ev->passkey.params.action != BLE_SM_IOACT_DISP) return 0;
      struct ble_sm_io io = {};
      io.action = BLE_SM_IOACT_DISP;
      io.passkey = 100000 + esp_random() % 900000;   // never 0, always 6 digits
      passkey = io.passkey;
      int rc = ble_sm_inject_io(ev->passkey.conn_handle, &io);
      Serial.printf("[ble] pairing: passkey is on the screen (%d)\n", rc);
#ifdef BUDDY_TEST
      Serial.printf("TEST-PASSKEY %06lu\n", (unsigned long)io.passkey);
#endif
      return 0;
    }

    case BLE_GAP_EVENT_ENC_CHANGE:
      freshPairing = passkey != 0 && ev->enc_change.status == 0;
      passkey = 0;
      secure = ev->enc_change.status == 0 &&
               ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0 &&
               d.sec_state.encrypted && d.sec_state.authenticated;
      Serial.printf("[ble] link %s (%d)\n", secure ? "encrypted" : "NOT secure", ev->enc_change.status);
      return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
      // The desktop forgot us and pairs anew: drop the old key. The new
      // pairing still needs the passkey from our screen.
      if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0)
        ble_store_util_delete_peer(&d.peer_id_addr);
      return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_SUBSCRIBE:
      if (ev->subscribe.attr_handle == txHandle)
        Serial.printf("[ble] notifications %s\n", ev->subscribe.cur_notify ? "on" : "off");
      return 0;

    default:
      return 0;
  }
}

static void onSync() {
  ble_hs_util_ensure_addr(0);
  loadIdentity();
  advertise();
}
static void onReset(int reason) { Serial.printf("[ble] host reset %d\n", reason); }

static void hostTask(void*) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

// On Windows the Claude app never sees our replies in the very connection the
// passkey was typed in: it stays "Connected", "No response". Any later
// connection works. So once the app has started talking after a new pairing,
// hang up once; it reconnects by itself within seconds, without a passkey.
void blePoll() {
  if (!freshPairing || !freshRxAt || millis() - freshRxAt < 2500) return;
  freshPairing = false;
  Serial.println("[ble] paired, renewing the link");
  ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

const char* bleName() { return devName; }

bool bleInit() {
  esp_err_t err = nimble_port_init();
  if (err != ESP_OK) { Serial.printf("[ble] init failed: %s\n", esp_err_to_name(err)); return false; }

  ble_hs_cfg.sync_cb = onSync;
  ble_hs_cfg.reset_cb = onReset;
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;   // drop the oldest bond when full
  // LE Secure Connections only, passkey shown here and typed on the desktop.
  ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_mitm = 1;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_sc_only = 1;
  // No identity key from us: our address is static, and Windows refuses to pair
  // a new address that brings the identity key of a device it already knows.
  ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

  ble_svc_gap_init();
  ble_svc_gatt_init();
  defineService();
  int rc = ble_gatts_count_cfg(svcs);
  if (!rc) rc = ble_gatts_add_svcs(svcs);
  if (rc) { Serial.printf("[ble] service failed: %d\n", rc); return false; }
  ble_att_set_preferred_mtu(256);
  ble_store_config_init();
  nimble_port_freertos_init(hostTask);

  for (int i = 0; i < 200 && !advertising; i++) delay(10);
  Serial.printf("[ble] advertising as '%s': %s\n", devName, advertising ? "OK" : "FAILED");
  return advertising;
}

bool bleConnected()   { return conn != BLE_HS_CONN_HANDLE_NONE; }
bool bleSecure()      { return secure; }
uint32_t blePasskey() { return passkey; }

void bleClearBonds() {
  int rc = ble_store_clear();
  Preferences p;
  p.begin("ble_id", false);
  p.remove("addr");
  p.end();
  renewOnDisconnect = true;      // or on the next boot, whichever comes first
  Serial.printf("[ble] bonds cleared (%d)\n", rc);
}

size_t bleAvailable() { return (rxHead + RX_CAP - rxTail) % RX_CAP; }

int bleRead() {
  if (rxHead == rxTail) return -1;
  int b = rxBuf[rxTail];
  rxTail = (rxTail + 1) % RX_CAP;
  return b;
}

size_t bleWrite(const uint8_t* data, size_t len) {
  uint16_t c = conn;
  if (c == BLE_HS_CONN_HANDLE_NONE || !secure) return 0;
  uint16_t mtu = ble_att_mtu(c);
  size_t chunk = mtu > 23 ? mtu - 3 : 20;
  if (chunk > 180) chunk = 180;
  size_t sent = 0;
  while (sent < len) {
    size_t n = min(len - sent, chunk);
    int rc = BLE_HS_ENOMEM;
    for (int attempt = 0; attempt < 5 && rc == BLE_HS_ENOMEM; attempt++) {
      struct os_mbuf* m = ble_hs_mbuf_from_flat(data + sent, n);
      if (m) rc = ble_gatts_notify_custom(c, txHandle, m);   // consumes m
      if (rc == BLE_HS_ENOMEM) delay(10);
    }
    if (rc) return sent;
    sent += n;
    delay(4);
  }
  return sent;
}
