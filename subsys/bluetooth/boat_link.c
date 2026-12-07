/* SPDX-FileCopyrightText: 2026 Thomas Staples */
/* SPDX-License-Identifier: Apache-2.0 */

#include "boat_link.h"
#include "pairability_priv.h"

#include "applib/app_message/app_message_internal.h"
#include "comm/ble/gap_le_advert.h"
#include "comm/bt_lock.h"
#include "kernel/event_loop.h"
#include "process_management/app_manager.h"
#include "pbl/util/size.h"
#include "pbl/util/uuid.h"

#include <applib/dict.h>
#include <pbl/logging/logging.h>
#include <pbl/pp/protocol.h>
#include <pbl/pp/session.h>
#include <pbl/pp/transport.h>
#include <pbl/util/byteorder.h>

#include <host/ble_gatt.h>
#include <host/ble_hs.h>
#include <host/ble_store.h>
#include <host/ble_uuid.h>

#include <stddef.h>
#include <string.h>

PBL_LOG_MODULE_DECLARE(bt, CONFIG_BT_LOG_LEVEL);

#define BOAT_PKT_MAX 32 // today 18 B; room for more fields without a firmware change

// 8ef6e892-fa94-456c-8ede-14054ede5f44, little-endian as NimBLE stores it
#define BOAT_SVC_UUID_BYTES                                                                    \
  0x44, 0x5f, 0xde, 0x4e, 0x05, 0x14, 0xde, 0x8e, 0x6c, 0x45, 0x94, 0xfa, 0x92, 0xe8, 0xf6, \
      0x8e
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(BOAT_SVC_UUID_BYTES);
// 2f8cca03-424d-4f56-aeed-07e9f1fb7794
static const ble_uuid128_t s_chr_uuid =
    BLE_UUID128_INIT(0x94, 0x77, 0xfb, 0xf1, 0xe9, 0x07, 0xed, 0xae, 0x56, 0x4f, 0x4d, 0x42, 0x03,
                     0xca, 0x8c, 0x2f);
// The boat watchface (boat/watchface/package.json), e6ba32e3-a51a-4be1-98b2-e2b665914fc5
static const Uuid s_face_uuid = {0xe6, 0xba, 0x32, 0xe3, 0xa5, 0x1a, 0x4b, 0xe1,
                                 0x98, 0xb2, 0xe2, 0xb6, 0x65, 0x91, 0x4f, 0xc5};
// The loopback session's own UUID: never an app's, so it never takes other apps' traffic.
static const Uuid s_loopback_uuid = {'B', 'o', 'a', 't', 'L', 'i', 'n', 'k',
                                     'L', 'o', 'o', 'p', 'b', 'a', 'c', 'k'};

// -- Connection tracking (BT host task) ----------------------------------------------------------

static uint16_t s_conns[2] = {BLE_HS_CONN_HANDLE_NONE, BLE_HS_CONN_HANDLE_NONE};
static ble_addr_t s_boat_addr; // last boat seen, so it is still recognised while pairable
static bool s_have_boat_addr;

bool boat_link_owns(uint16_t conn_handle) {
  for (size_t i = 0; i < ARRAY_LENGTH(s_conns); i++) {
    if (s_conns[i] == conn_handle) {
      return conn_handle != BLE_HS_CONN_HANDLE_NONE;
    }
  }
  return false;
}

static bool prv_any_boat(void) {
  return s_conns[0] != BLE_HS_CONN_HANDLE_NONE || s_conns[1] != BLE_HS_CONN_HANDLE_NONE;
}

static bool prv_forget(uint16_t conn_handle) {
  for (size_t i = 0; i < ARRAY_LENGTH(s_conns); i++) {
    if (s_conns[i] == conn_handle) {
      s_conns[i] = BLE_HS_CONN_HANDLE_NONE;
      return true;
    }
  }
  return false;
}

// -- Advertising ----------------------------------------------------------------------------------

static GAPLEAdvertisingJobRef s_job;

static void prv_job_unscheduled_cb(GAPLEAdvertisingJobRef job, bool completed, void *data) {
  s_job = NULL;
}

// On air only while no boat is connected: with the phone and the boat both up the connection
// pool is full and every attempt would be refused.
static void prv_advert_update(void) {
  typedef struct {
    struct pbl_bt_ad_data ad;
    uint8_t data[PBL_BT_AD_REPORT_DATA_MAX_LENGTH];
  } BoatAdBuf;
  static BoatAdBuf s_ad = {
    .ad = {.ad_data_length = 21},
    .data = {0x02, 0x01, 0x06,       // flags: LE general discoverable, no BR/EDR
             0x11, 0x07, BOAT_SVC_UUID_BYTES}, // complete list of 128-bit service UUIDs
  };
  // 100 ms for 30 s so a dropped link (wrist in the water) comes straight back, then ~1 s, which
  // costs little while the boat is away all day.
  static const GAPLEAdvertisingJobTerm terms[] = {
    {.duration_secs = 30, .interval = GAPLEAdvertisingInterval_Medtronic},
    {.duration_secs = GAPLE_ADVERTISING_DURATION_INFINITE,
     .interval = GAPLEAdvertisingInterval_Long},
  };

  bt_lock();
  if (s_job) {
    gap_le_advert_unschedule(s_job);
    s_job = NULL;
  }
  if (!prv_any_boat()) {
    s_job = gap_le_advert_schedule(&s_ad.ad, terms, ARRAY_LENGTH(terms), prv_job_unscheduled_cb,
                                   NULL, GAPLEAdvertisingJobTagBoat);
    if (!s_job) {
      PBL_LOG_ERR("boat: advert job failed");
    }
  }
  bt_unlock();
}

bool boat_link_claim(const struct ble_gap_conn_desc *desc) {
  // The phone is always bonded, a new phone can only pair while the watch is pairable, and phones
  // connect from a resolvable private address, which the ESP32 never uses. So an unbonded,
  // non-RPA peer outside the pairing window is the boat.
  // ponytail: any such peer counts; check the packet or address if strangers ever connect.
  struct ble_store_key_sec key = {.peer_addr = desc->peer_id_addr};
  struct ble_store_value_sec value;
  const ble_addr_t *ota = &desc->peer_ota_addr;
  const bool rpa = ota->type == BLE_ADDR_RANDOM && (ota->val[5] & 0xc0) == 0x40;
  const bool known_boat = s_have_boat_addr && ble_addr_cmp(&desc->peer_id_addr, &s_boat_addr) == 0;
  if (!known_boat &&
      (rpa || pairability_is_enabled() || ble_store_read_peer_sec(&key, &value) == 0)) {
    // A phone link. Drop a boat handle it reuses: that boat link died with a stack restart.
    prv_forget(desc->conn_handle);
    return false;
  }
  // Two connections at most, so a slot is always free here.
  s_conns[s_conns[0] == BLE_HS_CONN_HANDLE_NONE ? 0 : 1] = desc->conn_handle;
  s_boat_addr = desc->peer_id_addr;
  s_have_boat_addr = true;
  PBL_LOG_INFO("boat: connected hdl=%u itvl=%u lat=%u", desc->conn_handle, desc->conn_itvl,
               desc->conn_latency);
  prv_advert_update();
  // The controller stopped advertising on connect behind the scheduler's back: re-air the phone's
  // job if one is scheduled.
  gap_le_advert_force_data_refresh();
  return true;
}

bool boat_link_release(uint16_t conn_handle) {
  if (conn_handle == BLE_HS_CONN_HANDLE_NONE || !prv_forget(conn_handle)) {
    return false;
  }
  PBL_LOG_INFO("boat: disconnected hdl=%u", conn_handle);
  prv_advert_update();
  gap_le_advert_force_data_refresh();
  return true;
}

// -- Watchface delivery (KernelMain) ------------------------------------------------------------

static struct pbl_pp_session *s_session;
static uint8_t s_pkt[BOAT_PKT_MAX];
static uint8_t s_pkt_len;
static uint8_t s_txn;
static uint8_t s_frame[sizeof(struct pbl_pp_header) + offsetof(AppMessagePush, dictionary) +
                       sizeof(Dictionary) + sizeof(Tuple) + BOAT_PKT_MAX];

// The watchface's ACKs come back this way; nothing reads them.
static void prv_send_next(struct pbl_pp_session *session) {
  pbl_pp_session_send_queue_consume(session, pbl_pp_session_send_queue_length(session));
}

static void prv_reset(struct pbl_pp_session *session) {
}

static void prv_set_responsiveness(struct pbl_pp_session *session, enum pbl_bt_consumer consumer,
                                   enum pbl_bt_response_time_state state,
                                   uint16_t max_period_secs,
                                   pbl_bt_responsiveness_granted_cb_t granted_handler) {
  if (granted_handler) {
    launcher_task_add_callback((void (*)(void *))granted_handler, NULL);
  }
}

static const struct pbl_pp_transport s_transport = {
  .name = "Boat",
  .priority = 0U,
  .shared = true,
  .send_next = prv_send_next,
  .reset = prv_reset,
  .set_responsiveness = prv_set_responsiveness,
};

static void prv_open_session_cb(void *unused) {
  bt_lock();
  if (!s_session) {
    // App destination: a system session would close the phone's.
    s_session = pbl_pp_session_open(&s_transport, PBL_PP_DESTINATION_APP, &s_loopback_uuid);
    if (!s_session) {
      PBL_LOG_ERR("boat: session open failed");
    }
  }
  bt_unlock();
}

static void prv_push_cb(void *unused) {
  const PebbleProcessMd *md = app_manager_get_current_app_md();
  if (!s_session || !md || !uuid_equal(&md->uuid, &s_face_uuid)) {
    return; // the boat watchface is not on screen
  }

  AppMessagePush *push = (AppMessagePush *)(s_frame + sizeof(struct pbl_pp_header));
  *push = (AppMessagePush){
    .header = {.command = CMD_PUSH, .transaction_id = s_txn++},
    .uuid = s_face_uuid,
  };
  DictionaryIterator iter;
  dict_write_begin(&iter, (uint8_t *)&push->dictionary,
                   sizeof(s_frame) - ((uint8_t *)&push->dictionary - s_frame));
  dict_write_data(&iter, 0, s_pkt, s_pkt_len);
  const uint16_t payload_len = offsetof(AppMessagePush, dictionary) + dict_write_end(&iter);

  struct pbl_pp_header *hdr = (struct pbl_pp_header *)s_frame;
  hdr->length = pbl_cpu_to_be16(payload_len);
  hdr->endpoint_id = pbl_cpu_to_be16(APP_MESSAGE_ENDPOINT_ID);

  bt_lock();
  pbl_pp_session_receive(s_session, s_frame, sizeof(*hdr) + payload_len);
  bt_unlock();
}

// -- GATT (BT host task) --------------------------------------------------------------------------

static int prv_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                      void *arg) {
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
    return BLE_ATT_ERR_UNLIKELY;
  }
  const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
  if (len > sizeof(s_pkt)) {
    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  }
  // ponytail: one buffer shared with KernelMain. At 1 Hz it cannot be overwritten mid-push in
  // practice, and a torn copy would only show one mixed frame.
  os_mbuf_copydata(ctxt->om, 0, len, s_pkt);
  s_pkt_len = (uint8_t)len;
  launcher_task_add_callback(prv_push_cb, NULL);
  return 0;
}

static const struct ble_gatt_svc_def s_svcs[] = {
  {
    .type = BLE_GATT_SVC_TYPE_PRIMARY,
    .uuid = &s_svc_uuid.u,
    .characteristics =
        (struct ble_gatt_chr_def[]){
          {
            .uuid = &s_chr_uuid.u,
            .access_cb = prv_access,
            .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
          },
          {0},
        },
  },
  {0},
};

int boat_link_service_init(void) {
  // A stack restart ended every link; stale handles would swallow a phone's disconnect.
  s_conns[0] = s_conns[1] = BLE_HS_CONN_HANDLE_NONE;

  int rc = ble_gatts_count_cfg(s_svcs);
  if (rc == 0) {
    rc = ble_gatts_add_svcs(s_svcs);
  }
  if (rc != 0) {
    PBL_LOG_ERR("boat: GATT service failed 0x%04x", (uint16_t)rc);
  }
  return rc;
}

void boat_link_bt_started(void) {
  gap_le_advert_set_allow_advert_while_connected(true);
  prv_advert_update();
  launcher_task_add_callback(prv_open_session_cb, NULL);
}
