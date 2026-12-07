/* SPDX-FileCopyrightText: 2025 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "nimble_gattc_op_queue.h"
#include "nimble_type_conversions.h"
#include "pairability_priv.h"

#include <stdio.h>

#include <pbl/bluetooth/advert.h>
#include <pbl/bluetooth/bonding_sync.h>
#include <pbl/bluetooth/gatt.h>
#include <pbl/bluetooth/pairing_confirm.h>
#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <os/os_mbuf.h>

#ifdef CONFIG_MINIMED_SAKE
#include "comm/ble/gap_le_advert.h"
#include "minimed_sake_sender.h"
#include "minimed_sake_service.h"
#include "minimed_transport_nimble.h"
#include "popups/minimed_sake_ui.h"
#endif

#ifdef CONFIG_BOAT_LINK
#include "boat_link.h"
#endif

PBL_LOG_MODULE_DECLARE(bt, CONFIG_BT_LOG_LEVEL);

static const ble_uuid16_t s_device_name_chr_uuid = BLE_UUID16_INIT(0x2A00);
static char s_device_name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
static bool s_pairing_in_progress;
static uint16_t s_pairing_conn_handle;

#ifdef CONFIG_MINIMED_SAKE
// True if the last advertising-enable attempt succeeded. Used to log the "adv START FAIL" line
// only once per failure episode: with both links up the connection pool is full, NimBLE refuses
// connectable advertising, and the scheduler retries every second -- a line per second would
// flood the 8-line on-watch ring.
static bool s_last_adv_enable_ok = true;
#endif

#ifdef CONFIG_MINIMED_SAKE
static uint16_t s_sake_conn_handle = BLE_HS_CONN_HANDLE_NONE;
// A pump connection we rejected in NORMAL (terminated on connect). Its connect was NOT routed to
// the Pebble stack, so its disconnect must not be either -- the stack would dereference a
// GAPLEConnection that was never created (NULL -> hard fault). Tracked so the disconnect handler
// can recognise and swallow it.
static uint16_t s_rejected_pump_conn = BLE_HS_CONN_HANDLE_NONE;

// Re-advertise under the current mode after a forget-pump. The advert payload is job-owned (the
// pump's Medtronic job in DUAL, the phone's Pebble jobs in NORMAL), but the advertising scheduler
// skips re-pushing data when its job pointer is unchanged -- so a payload change (e.g. FE82 after
// forget) must invalidate the scheduler's cache. gap_le_advert_force_data_refresh does that.
// Drops the active PUMP link if any (frees its slot and the ensuing disconnect re-airs). The phone
// link is never touched.
void minimed_sake_force_readvertise(void) {
  gap_le_advert_force_data_refresh();
  // If the pump link is up, drop it too: this frees the connection slot for a fresh first-pair
  // and the ensuing disconnect makes the scheduler re-air -- now with the refreshed, FE82 payload.
  if (s_sake_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(s_sake_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
  }
}

// Drop recorded link handles. Called before the NORMAL kill-switch restart so a stale handle from
// before the restart cannot alias (and swallow) a later phone connection's disconnect.
void minimed_sake_clear_link_state(void) {
  s_sake_conn_handle = BLE_HS_CONN_HANDLE_NONE;
  s_rejected_pump_conn = BLE_HS_CONN_HANDLE_NONE;
  // The pump link is guaranteed dead here (see callers), so the watchface's indicator must not be
  // left showing a stale "connected" from before the restart/toggle.
  minimed_sake_sender_send_pump_link_state(PUMP_LINK_OFFLINE);
  minimed_sake_sender_commit();
}

// True while the pump link is tracked as connected. Used by the pump-liveness watchdog.
bool minimed_sake_pump_connected(void) {
  return s_sake_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}
#endif

static int prv_device_name_read_event_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                                         struct ble_gatt_attr *attr, void *arg) {
  if (error->status != 0) {
    nimble_gattc_op_queue_complete();
    return 0;
  }

  size_t len = MIN(OS_MBUF_PKTLEN(attr->om), sizeof(s_device_name) - 1);
  os_mbuf_copydata(attr->om, 0, len, s_device_name);
  s_device_name[len] = '\0';

  return 0;
}

static int prv_device_name_read_op_start(void *ctx) {
  const uint16_t conn_handle = *(uint16_t *)ctx;

  int rc = ble_gattc_read_by_uuid(conn_handle, 1, UINT16_MAX, (ble_uuid_t *)&s_device_name_chr_uuid,
                                  prv_device_name_read_event_cb, nullptr);
  if (rc != 0) {
    PBL_LOG_ERR("Pairing device name read failed to start (rc=0x%04x)", (uint16_t)rc);
  }

  return rc;
}

void pbl_bt_advert_advertising_disable(void) {
  int rc;

  if (ble_gap_adv_active() == 0) {
    return;
  }

  rc = ble_gap_adv_stop();
  PBL_ASSERT(rc == 0, "Failed to stop advertising (0x%04x)", (uint16_t)rc);
#ifdef CONFIG_MINIMED_SAKE
  if (minimed_sake_get_mode() == MinimedSakeModeDual) {
    minimed_sake_log("adv DISABLE");
  }
#endif
}

bool pbl_bt_advert_client_get_tx_power(int8_t *tx_power) {
  return false;
}

#ifdef CONFIG_MINIMED_SAKE
// With the host out of sync the controller has stopped answering. Another command only queues
// behind a reset, so the advert jobs wait for the host to sync again. Logs once per episode.
static bool prv_host_unsynced(void) {
  static bool s_logged;
  if (ble_hs_synced()) {
    s_logged = false;
    return false;
  }
  if (!s_logged) {
    s_logged = true;
    PBL_LOG_WRN("Host not synced, advertising waits");
  }
  return true;
}
#endif

bool pbl_bt_advert_set_advertising_data(const struct pbl_bt_ad_data *ad_data) {
  int rc;

#ifdef CONFIG_MINIMED_SAKE
  if (prv_host_unsynced()) {
    return false;
  }
#endif

  rc = ble_gap_adv_set_data((uint8_t *)&ad_data->data, ad_data->ad_data_length);
  if (rc != 0) {
    PBL_LOG_ERR("Failed to set advertising data (0x%04x)", (uint16_t)rc);
    return false;
  }

  if (ad_data->scan_resp_data_length > 0) {
    rc = ble_gap_adv_rsp_set_data((uint8_t *)&ad_data->data[ad_data->ad_data_length],
                                  ad_data->scan_resp_data_length);
  } else {
    // The pump advert carries no scan response, and a stale one from a previous phone job would
    // make the watch answer active scans as a Pebble while impersonating a Medtronic peripheral.
    // NULL/0 is the documented way to clear it (NimBLE only rejects NULL with a nonzero length).
    rc = ble_gap_adv_rsp_set_data(NULL, 0);
  }
  if (rc != 0) {
    PBL_LOG_ERR("Failed to set scan response data (0x%04x)", (uint16_t)rc);
    return false;
  }

#ifdef CONFIG_MINIMED_SAKE
  // DIAGNOSTIC (v29): dump the actual bytes handed to the controller. In DUAL mode the scheduler
  // time-shares the pump's Medtronic payload and the phone's Pebble payload, so b[5]b[6] tells
  // which was pushed (82fe/81fe = pump, anything else = phone).
  {
    const uint8_t *b = ad_data->data;
    char line[32];
    snprintf(line, sizeof(line), "adv %02x%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4],
             b[5], b[6]);
    minimed_sake_log(line);
  }
#endif

  return true;
}

#ifdef CONFIG_MINIMED_SAKE
// Connection interval / peripheral latency / supervision timeout, in milliseconds, to the on-watch
// log. Interval x (latency + 1) is how often the radio actually has to wake.
static void prv_log_conn_params(const struct ble_gap_conn_desc *desc) {
  char line[32];
  snprintf(line, sizeof(line), "prm %ums lat%u sv%ums",
           (unsigned)(desc->conn_itvl * BLE_HCI_CONN_ITVL / 1000), (unsigned)desc->conn_latency,
           (unsigned)(desc->supervision_timeout * BLE_HCI_CONN_SPVN_TMO_UNITS));
  PBL_LOG_INFO("minimed: %s", line); // flash only: the battery work reads it, the ring does not
}
#endif

static void prv_handle_connection_event(struct ble_gap_event *event) {
  // we only want to notify on a successful connection
  if (event->connect.status != 0)
    return;

  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->connect.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_connection_event: Failed to find connection descriptor");
    return;
  }

#ifdef CONFIG_BOAT_LINK
  // The boat link is private to boat_link.c: the Pebble stack only ever sees the phone.
  if (boat_link_claim(&desc)) {
    return;
  }
#endif

#ifdef CONFIG_MINIMED_SAKE
  // Pump recognition: the known pump identity, or any connection while the pump-pairing window is
  // open (DUAL with the pump not yet bonded -- its identity is unknown until the handshake). The
  // gateway check stops a reconnecting phone in that window from being swallowed as the pump.
  const bool is_pump =
      minimed_sake_addr_is_pump(&desc.peer_id_addr) ||
      (minimed_sake_pump_pairing_window() &&
       !minimed_sake_addr_is_gateway(desc.peer_id_addr.val, desc.peer_id_addr.type));

  if (minimed_sake_get_mode() == MinimedSakeModeNormal && is_pump) {
    // The bonded pump reconnects by identity address regardless of the advertised payload (it holds
    // the bond + our IRK -- HW-confirmed: it handshakes in NORMAL even though we advertise a plain
    // Pebble payload). In NORMAL we advertise for the phone, so a pump connection here would run
    // SAKE and squat the connection, blocking the phone. Reject it: the freed slot lets the phone
    // win.
    minimed_sake_log_evt("pump conn in NORMAL -> drop");
    s_rejected_pump_conn = event->connect.conn_handle; // so its disconnect is swallowed, not routed
    int rc = ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0) {
      // Surface it: the pump may squat a slot until the link drops on its own. But KEEP the
      // marker. It records "this connect was never routed to the fw stack", which is true whether
      // or not the terminate succeeded (we return either way, so no GAPLEConnection exists). The
      // connection always ends eventually, and routing that disconnect would deref a NULL
      // GAPLEConnection in gap_le_connect.c -- the exact v31 hard fault. Clearing it here re-armed
      // that crash for e.g. a link that died in the window before the terminate reached the
      // controller. The marker is dropped either by this connection's own disconnect or when a
      // later phone connection reuses the handle (see the stale-handle clear below).
      char line[32];
      snprintf(line, sizeof(line), "pump drop FAIL 0x%04x", (uint16_t)rc);
      minimed_sake_log_evt(line);
    }
    return;
  }

  if (minimed_sake_get_mode() == MinimedSakeModeDual && is_pump) {
    // DUAL: the pump link is driver-private. Record it for the SAKE layer and report, but do NOT
    // route the connect into the Pebble firmware stack -- the phone keeps its own connection
    // bookkeeping there, and routing the pump would flip its single-connection state and free the
    // advert scheduler incorrectly.
    s_sake_conn_handle = event->connect.conn_handle;
    minimed_sake_sender_send_pump_link_state(PUMP_LINK_UP);
    minimed_sake_sender_commit();
    minimed_sake_report(MinimedSakeStageConnected);
    {
      char line[32];
      snprintf(line, sizeof(line), "conn PUMP m=D %02x:%02x t%u", desc.peer_id_addr.val[5],
               desc.peer_id_addr.val[0], desc.peer_id_addr.type);
      minimed_sake_log_evt(line);
      prv_log_conn_params(&desc);
    }
    // The link-layer controller stopped advertising when this connected, but the scheduler still
    // believes it is on air (its s_is_advertising state). Re-arm it so the phone can still connect
    // while the pump holds a link.
    gap_le_advert_force_data_refresh();
    return;
  }

  if (minimed_sake_get_mode() == MinimedSakeModeDual) {
    char line[32];
    snprintf(line, sizeof(line), "conn phone m=D %02x:%02x t%u", desc.peer_id_addr.val[5],
             desc.peer_id_addr.val[0], desc.peer_id_addr.type);
    minimed_sake_log_evt(line);
    prv_log_conn_params(&desc);
  }

  // A phone connection reusing a handle a pump (swallowed/rejected) link used before a Bluetooth
  // stack restart: that pump link is gone, so drop the stale markers -- otherwise this phone's
  // disconnect would be swallowed as the pump's and the firmware stack would think it is still
  // connected forever. Handle reuse is possible now that there are two connection slots.
  if (event->connect.conn_handle == s_sake_conn_handle) {
    s_sake_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    minimed_sake_sender_send_pump_link_state(
        PUMP_LINK_OFFLINE); // the pump link this handle meant is gone
    minimed_sake_sender_commit();
  }
  if (event->connect.conn_handle == s_rejected_pump_conn) {
    s_rejected_pump_conn = BLE_HS_CONN_HANDLE_NONE;
  }
#endif

  struct pbl_bt_conn_complete_event complete_event = {
    .handle = event->connect.conn_handle,
    .is_master = desc.role == BLE_GAP_ROLE_MASTER,
    .status = PBL_BT_HCI_STATUS_SUCCESS,
    .mtu = ble_att_mtu(event->connect.conn_handle),
  };

  // If OTA address != ID address, then the address must be resolved.
  // This happens for an already paired devices.
  complete_event.is_resolved = ble_addr_cmp(&desc.peer_id_addr, &desc.peer_ota_addr) != 0;

  {
    struct pbl_bt_addr ota_addr, id_addr;
    nimble_addr_to_pebble_addr(&desc.peer_ota_addr, &ota_addr);
    nimble_addr_to_pebble_addr(&desc.peer_id_addr, &id_addr);
    PBL_LOG_DBG("Conn compl: ota=" PBL_BT_ADDR_FMT " atype=%u", PBL_BT_ADDR_XPLODE(ota_addr),
                desc.peer_ota_addr.type);
    PBL_LOG_DBG("Conn compl: id=" PBL_BT_ADDR_FMT " atype=%u", PBL_BT_ADDR_XPLODE(id_addr),
                desc.peer_id_addr.type);
  }

  if (complete_event.is_resolved) {
    int rc;
    struct ble_store_key_sec key_sec;
    struct ble_store_value_sec value_sec;

    key_sec.idx = 0;
    key_sec.peer_addr = desc.peer_id_addr;

    rc = ble_store_read_peer_sec(&key_sec, &value_sec);
    if (rc != 0) {
      // We can get a resolved address in case of a repeated pairing event,
      // where peer security is deleted. An identity resolved event will be
      // received later after the new pairing is completed.
      PBL_LOG_INFO("Address resolved but no stored peer security (rc=%d)", rc);
      complete_event.is_resolved = false;
    } else {
      memcpy(complete_event.irk.data, value_sec.irk, 16);
    }
  } else {
    // If the address is not resolved, pairing is gonna happen.
    // Trigger name read to have it ready for the pairing confirmation.
    memset(s_device_name, 0, sizeof(s_device_name));
    uint16_t *conn_handle = pbl_malloc_check(sizeof(*conn_handle));
    *conn_handle = event->connect.conn_handle;
    nimble_gattc_op_queue_push(prv_device_name_read_op_start, conn_handle);
  }

  nimble_conn_params_to_pebble(&desc, &complete_event.conn_params);
  nimble_addr_to_pebble_device(&desc.peer_id_addr, &complete_event.peer_address);

  s_pairing_in_progress = false;

  pbl_bt_handle_le_connection_complete_event(&complete_event);
}

static void prv_end_pairing(uint16_t conn_handle, bool success) {
  if (!s_pairing_in_progress || conn_handle != s_pairing_conn_handle) {
    return;
  }

  struct pbl_bt_pairing_confirm_ctx *ctx =
      (struct pbl_bt_pairing_confirm_ctx *)((uintptr_t)conn_handle);
  pbl_bt_cb_pairing_confirm_handle_completed(ctx, success);
  s_pairing_in_progress = false;
}

static void prv_handle_disconnection_event(struct ble_gap_event *event) {
  // A link dropped mid-pairing raises no pairing complete event.
  prv_end_pairing(event->disconnect.conn.conn_handle, false);

#ifdef CONFIG_BOAT_LINK
  // Never routed in on connect, so routing it out would deref a missing GAPLEConnection.
  if (boat_link_release(event->disconnect.conn.conn_handle)) {
    return;
  }
#endif

#ifdef CONFIG_MINIMED_SAKE
  const uint16_t conn_handle = event->disconnect.conn.conn_handle;
  // Layer 2 diagnostic: every host-delivered disconnect, BEFORE the swallow routing, with the two
  // tracked pump handles so the reason it was (or was not) swallowed is visible. An untracked
  // disconnect that also fails the pump-address test is a pump link the driver never recorded
  // (e.g. a handle cleared early or a second pump link) and would route into the fw stack.
  {
    char line[64];
    snprintf(line, sizeof(line), "disc hdl=%u r=0x%02x sake=%u rej=%u %02x:%02x", conn_handle,
             (uint8_t)event->disconnect.reason, s_sake_conn_handle, s_rejected_pump_conn,
             event->disconnect.conn.peer_id_addr.val[5],
             event->disconnect.conn.peer_id_addr.val[0]);
    minimed_sake_log_evt(line);
  }
  if (conn_handle == s_rejected_pump_conn) {
    // A pump connection we rejected in NORMAL. The stack never saw it connect, so do NOT route its
    // disconnect (that path derefs a never-created GAPLEConnection -> NULL crash). The controller
    // stopped advertising when this connected and the scheduler was never told, so force the Pebble
    // advert back on air here -- otherwise we sit off-air and the phone can't take the freed slot.
    s_rejected_pump_conn = BLE_HS_CONN_HANDLE_NONE;
    gap_le_advert_force_data_refresh();
    minimed_sake_log_evt("pump drop done -> re-advertise");
    return;
  }
  // A pump link went down: either the recorded pump link (handle match, any mode -- covers a
  // disconnect in the window after toggling to NORMAL but before the stack restart) or a known
  // pump identity (covers a stale/reused handle after a stack restart). The pump's connect was
  // swallowed, so the firmware stack never created a GAPLEConnection for it -- routing this
  // disconnect would deref NULL (hard fault).
  if (conn_handle == s_sake_conn_handle ||
      minimed_sake_addr_is_pump(&event->disconnect.conn.peer_id_addr)) {
    s_sake_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    minimed_sake_sender_send_pump_link_state(PUMP_LINK_OFFLINE);
    minimed_sake_sender_commit();
    minimed_transport_nimble_link_down(); // stop the session; the link is gone
    {
      char line[32];
      snprintf(line, sizeof(line), "disc pump reason=0x%02x", (uint8_t)event->disconnect.reason);
      minimed_sake_log_evt(line);
    }
    minimed_sake_report(MinimedSakeStageDisconnected);
    // The pump just dropped and DUAL expects it to come straight back -- re-arm its advert job at
    // the fast interval instead of leaving it wherever the back-off had gotten to.
    minimed_sake_pump_advert_update();
    gap_le_advert_force_data_refresh();
    return;
  }
  {
    // Untracked disconnect routed into the fw stack: the phone, or a pump the driver never
    // recorded. Name it so a mis-swallowed pump shows up as "disc UNTRACKED <pump addr>" instead
    // of silently passing as a phone disconnect.
    char line[40];
    snprintf(line, sizeof(line), "disc UNTRACKED r=0x%02x %02x:%02x",
             (uint8_t)event->disconnect.reason, event->disconnect.conn.peer_id_addr.val[5],
             event->disconnect.conn.peer_id_addr.val[0]);
    minimed_sake_log_evt(line);
  }
#endif

  struct pbl_bt_gatt_device_disconnection_event gatt_event;
  nimble_addr_to_pebble_addr(&event->disconnect.conn.peer_id_addr, &gatt_event.dev_address);
  pbl_bt_cb_gatt_handle_disconnect(&gatt_event);

  struct pbl_bt_disconn_complete_event disconnection_event = {
    .handle = event->disconnect.conn.conn_handle,
    .reason = event->disconnect.reason,
    .status = PBL_BT_HCI_STATUS_SUCCESS,
  };
  nimble_addr_to_pebble_device(&event->disconnect.conn.peer_id_addr,
                               &disconnection_event.peer_address);
  pbl_bt_handle_le_disconnection_complete_event(&disconnection_event);
}

static void prv_handle_enc_change_event(struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_enc_change_event: Failed to find connection descriptor");
    return;
  }
#ifdef CONFIG_BOAT_LINK
  if (boat_link_owns(event->enc_change.conn_handle)) {
    return;
  }
#endif

  PBL_LOG_INFO("Encryption change: status=0x%04x encrypted=%u bonded=%u",
               (uint16_t)event->enc_change.status, desc.sec_state.encrypted, desc.sec_state.bonded);
#ifdef CONFIG_MINIMED_SAKE
  // The pump link (swallowed, so no GAPLEConnection exists): routing this would deref NULL in
  // pbl_bt_handle_le_encryption_change_event (gap_le_connect.c) -- the v31 hard-fault class.
  // Handle match in any mode (a stale handle is cleared on the phone-routing connect path).
  if (event->enc_change.conn_handle == s_sake_conn_handle) {
    // The pump link (DUAL): encryption/status change is driver-private. The firmware stack never
    // created a GAPLEConnection for the pump, so routing this would deref NULL in
    // pbl_bt_handle_le_encryption_change_event (gap_le_connect.c) -- the v31 hard-fault class.
    if (desc.sec_state.encrypted) {
      minimed_sake_report(MinimedSakeStageEncrypted);
    }
    return;
  }
  if (desc.sec_state.encrypted) {
    minimed_sake_report(MinimedSakeStageEncrypted);
  }
#endif

  struct pbl_bt_encryption_change enc_change_event = {
    .encryption_enabled = desc.sec_state.encrypted,
    .status = event->enc_change.status, // doesn't technically match but only logged so this is fine
  };
  nimble_addr_to_pebble_addr(&desc.peer_id_addr, &enc_change_event.dev_address);
  pbl_bt_handle_le_encryption_change_event(&enc_change_event);
}

static void prv_handle_conn_params_updated_event(struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_conn_params_updated_event: Failed to find connection descriptor");
    return;
  }
#ifdef CONFIG_BOAT_LINK
  if (boat_link_owns(event->conn_update.conn_handle)) {
    return;
  }
#endif

  if (event->conn_update.status != 0) {
    PBL_LOG_ERR("Connection parameters update failed: 0x%04x", (uint16_t)event->conn_update.status);
  } else {
    PBL_LOG_DBG(
        "Connection parameters updated: "
        "itvl=%u ms, latency=%u, spvn timeout=%u ms",
        desc.conn_itvl * BLE_HCI_CONN_ITVL / 1000, desc.conn_latency,
        desc.supervision_timeout * BLE_HCI_CONN_SPVN_TMO_UNITS);
  }
#ifdef CONFIG_MINIMED_SAKE
  prv_log_conn_params(&desc); // the link's duty cycle changed; keep the on-watch record current
#endif

  struct pbl_bt_conn_update_complete_event conn_params_update_event = {
    .status = nimble_hs_status_to_hci(event->conn_update.status),
  };
  nimble_conn_params_to_pebble(&desc, &conn_params_update_event.conn_params);
  nimble_addr_to_pebble_addr(&desc.peer_id_addr, &conn_params_update_event.dev_address);

  pbl_bt_handle_le_conn_params_update_event(&conn_params_update_event);
}

static void prv_handle_conn_update_req_event(struct ble_gap_event *event) {
  *event->conn_update_req.self_params = *event->conn_update_req.peer_params;

  PBL_LOG_INFO(
      "Connection update request: "
      "itvl=(%u, %u) ms, latency=%u, spvn timeout=%u ms",
      event->conn_update_req.self_params->itvl_min * BLE_HCI_CONN_ITVL / 1000,
      event->conn_update_req.self_params->itvl_max * BLE_HCI_CONN_ITVL / 1000,
      event->conn_update_req.self_params->latency,
      event->conn_update_req.self_params->supervision_timeout * BLE_HCI_CONN_SPVN_TMO_UNITS);
}

static void prv_handle_passkey_event(struct ble_gap_event *event) {
  char passkey_str[7];
  uint32_t passkey = 0;
  const char *device_name = nullptr;
  struct pbl_bt_pairing_confirm_ctx *ctx =
      (struct pbl_bt_pairing_confirm_ctx *)((uintptr_t)event->passkey.conn_handle);

  if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
    passkey = event->passkey.params.numcmp;
  }

  if (s_device_name[0] != '\0') {
    device_name = s_device_name;
  }

  snprintf(passkey_str, sizeof(passkey_str), "%06" PRIu32, passkey);
  pbl_bt_cb_pairing_confirm_handle_request(ctx, device_name, passkey_str);
  s_pairing_in_progress = true;
  s_pairing_conn_handle = event->passkey.conn_handle;
}

static void prv_handle_pairing_complete_event(struct ble_gap_event *event) {
  PBL_LOG_INFO("Pairing complete: status=0x%04x", (uint16_t)event->pairing_complete.status);

  prv_end_pairing(event->pairing_complete.conn_handle, event->pairing_complete.status == 0);
}

static void prv_handle_identity_resolved_event(struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->identity_resolved.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_identity_resolved_event: Failed to find connection descriptor");
    return;
  }

  struct pbl_bt_addr_change addr_change_event;
  nimble_addr_to_pebble_device(&desc.peer_ota_addr, &addr_change_event.device);
  nimble_addr_to_pebble_device(&desc.peer_id_addr, &addr_change_event.new_device);
  pbl_bt_handle_le_connection_handle_update_address(&addr_change_event);
}

static void prv_handle_mtu_change_event(struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->mtu.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_mtu_change_event: Failed to find connection descriptor");
    return;
  }
#ifdef CONFIG_BOAT_LINK
  if (boat_link_owns(event->mtu.conn_handle)) {
    return;
  }
#endif

#ifdef CONFIG_MINIMED_SAKE
  if (event->mtu.conn_handle == s_sake_conn_handle) {
    char line[32];
    snprintf(line, sizeof(line), "mtu %u ch%u", event->mtu.value, event->mtu.channel_id);
    PBL_LOG_DBG("minimed: %s", line);
  }
#endif
  struct pbl_bt_gatt_device_mtu_update_event mtu_update_event = {.mtu = event->mtu.value};
  nimble_addr_to_pebble_addr(&desc.peer_id_addr, &mtu_update_event.dev_address);
  pbl_bt_cb_gatt_handle_mtu_update(&mtu_update_event);
}

extern int pebble_pairing_service_get_connectivity_send_notification(uint16_t conn_handle,
                                                                     uint16_t attr_handle);
static void prv_handle_subscription_event(struct ble_gap_event *event) {
  PBL_LOG_DBG("prv_handle_subscription_event: connhandle: %d attr:%d notify:%d/%d indicate:%d/%d",
              event->subscribe.conn_handle, event->subscribe.attr_handle,
              event->subscribe.prev_notify, event->subscribe.cur_notify,
              event->subscribe.prev_indicate, event->subscribe.cur_indicate);
#ifdef CONFIG_MINIMED_SAKE
  if (event->subscribe.conn_handle == s_sake_conn_handle) {
    // Reason 1 = the pump wrote the CCCD, 3 = restored from the bond on encryption.
    char line[32];
    snprintf(line, sizeof(line), "sub a%u r%u n%u>%u i%u>%u", event->subscribe.attr_handle,
             event->subscribe.reason, event->subscribe.prev_notify, event->subscribe.cur_notify,
             event->subscribe.prev_indicate, event->subscribe.cur_indicate);
    PBL_LOG_DBG("minimed: %s", line);
  }
  minimed_sake_handle_subscribe(event->subscribe.conn_handle, event->subscribe.attr_handle,
                                event->subscribe.cur_notify);
#endif
}

static void prv_handle_notification_rx_event(struct ble_gap_event *event) {
#ifdef CONFIG_MINIMED_SAKE
  // In DUAL mode the pump's CGM notifications/indications land here (watch = GATT client). Let the
  // MiniMed transport take the ones on its characteristics before the normal Pebble routing.
  if (minimed_sake_get_mode() == MinimedSakeModeDual &&
      minimed_transport_nimble_handle_notify(event->notify_rx.conn_handle,
                                             event->notify_rx.attr_handle, event->notify_rx.om)) {
    return;
  }
#endif
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->notify_rx.conn_handle, &desc) != 0) {
    PBL_LOG_ERR("prv_handle_notification_rx_event: Failed to find connection descriptor");
    return;
  }

  struct pbl_bt_gatt_server_notif_indic_event notification_event = {
    .attr_handle = event->notify_rx.attr_handle,
    .attr_val = event->notify_rx.om->om_data,
    .attr_val_len = event->notify_rx.om->om_len,
  };
  nimble_addr_to_pebble_addr(&desc.peer_id_addr, &notification_event.dev_address);

  if (event->notify_rx.indication == 1) {
    pbl_bt_cb_gatt_handle_indication(&notification_event);
  } else {
    pbl_bt_cb_gatt_handle_notification(&notification_event);
  }
}

static void prv_handle_notification_tx_event(struct ble_gap_event *event) {
  PBL_LOG_DBG("notification tx event; status=%d attr_handle=%d indication=%d\n",
              event->notify_tx.status, event->notify_tx.attr_handle, event->notify_tx.indication);
#ifdef CONFIG_MINIMED_SAKE
  if (event->notify_tx.conn_handle == s_sake_conn_handle) {
    char line[32];
    snprintf(line, sizeof(line), "ntx a%u st%d i%u", event->notify_tx.attr_handle,
             event->notify_tx.status, event->notify_tx.indication);
    PBL_LOG_DBG("minimed: %s", line);
  }
#endif
}

static int prv_handle_pairing_request_event(struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;
  struct ble_store_value_sec value_sec;
  int rc;

#ifdef CONFIG_MINIMED_SAKE
  if (event->pairing_request.conn_handle == s_sake_conn_handle) {
    minimed_sake_log_evt("pump pair req");
    // The pump pairs from its own menu, not from the phone pairing screen that makes the watch
    // pairable, so accept it while the watch advertises for first pairing.
    if (minimed_sake_pump_pairing_window()) {
      return 0;
    }
  }
#endif

  if (pairability_is_enabled()) {
    return 0;
  }

  rc = ble_gap_conn_find(event->pairing_request.conn_handle, &desc);
  if (rc != 0) {
    return BLE_SM_ERR_UNSPECIFIED;
  }

  // Bonded peers are handled by the repeat pairing policy
  struct ble_store_key_sec key_sec = {.peer_addr = desc.peer_id_addr};
  if (ble_store_read_peer_sec(&key_sec, &value_sec) == 0) {
    return 0;
  }

  PBL_LOG_INFO("Pairing request rejected: not pairable");
  return BLE_SM_ERR_PAIR_NOT_SUPP;
}

static int prv_handle_repeat_pairing_event(struct ble_gap_event *event) {
#if defined(CONFIG_BT_REPEAT_PAIRING_ALWAYS) || \
    (MYNEWT_VAL(BLE_SM_SC_ONLY) && (MYNEWT_VAL(BLE_SM_IO_CAP) == BLE_HS_IO_DISPLAY_YESNO))
  struct ble_gap_conn_desc desc;
  int ret;

  ret = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
  if (ret != 0) {
    return ret;
  }

  PBL_LOG_INFO("Repeat pairing: deleting stored peer keys and retrying");
  ble_store_util_delete_peer(&desc.peer_id_addr);

  return BLE_GAP_REPEAT_PAIRING_RETRY;
#else
  PBL_LOG_WRN("BLE_GAP_EVENT_REPEAT_PAIRING ignored");
  return BLE_GAP_REPEAT_PAIRING_IGNORE;
#endif
}

static void prv_handle_phy_update_event(struct ble_gap_event *event) {
  if (event->phy_updated.status != 0) {
    PBL_LOG_ERR("PHY update failed: 0x%04x", (uint16_t)event->phy_updated.status);
    return;
  }

  PBL_LOG_DBG("PHY update complete; conn_handle=%d, tx_phy=%d, rx_phy=%d",
              event->phy_updated.conn_handle, event->phy_updated.tx_phy, event->phy_updated.rx_phy);
}

static int prv_handle_gap_event(struct ble_gap_event *event, void *arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      PBL_LOG_DBG("BLE_GAP_EVENT_CONNECT");
      prv_handle_connection_event(event);
      break;
    case BLE_GAP_EVENT_DISCONNECT:
      PBL_LOG_DBG("BLE_GAP_EVENT_DISCONNECT reason=0x%x", event->disconnect.reason);
      prv_handle_disconnection_event(event);
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      PBL_LOG_DBG("BLE_GAP_EVENT_ENC_CHANGE");
      prv_handle_enc_change_event(event);
      break;
    case BLE_GAP_EVENT_CONN_UPDATE:
      PBL_LOG_DBG("BLE_GAP_EVENT_CONN_UPDATE");
      prv_handle_conn_params_updated_event(event);
      break;
    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
      PBL_LOG_DBG("BLE_GAP_EVENT_CONN_UPDATE_REQ");
      prv_handle_conn_update_req_event(event);
      break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
      PBL_LOG_DBG("BLE_GAP_EVENT_PASSKEY_ACTION");
      prv_handle_passkey_event(event);
      break;
    case BLE_GAP_EVENT_IDENTITY_RESOLVED:
      PBL_LOG_DBG("BLE_GAP_EVENT_IDENTITY_RESOLVED");
      prv_handle_identity_resolved_event(event);
      break;
    case BLE_GAP_EVENT_PAIRING_COMPLETE:
      PBL_LOG_DBG("BLE_GAP_EVENT_PAIRING_COMPLETE");
      prv_handle_pairing_complete_event(event);
      break;
    case BLE_GAP_EVENT_MTU:
      PBL_LOG_DBG("BLE_GAP_EVENT_MTU");
      prv_handle_mtu_change_event(event);
      break;
    case BLE_GAP_EVENT_SUBSCRIBE:
      PBL_LOG_DBG("BLE_GAP_EVENT_SUBSCRIBE");
      prv_handle_subscription_event(event);
      break;
    case BLE_GAP_EVENT_NOTIFY_RX:
      // no log here because it's incredibly noisy
      prv_handle_notification_rx_event(event);
      break;
    case BLE_GAP_EVENT_NOTIFY_TX:
      PBL_LOG_DBG("BLE_GAP_EVENT_NOTIFY_TX");
      prv_handle_notification_tx_event(event);
      break;
    case BLE_GAP_EVENT_PAIRING_REQUEST:
      PBL_LOG_DBG("BLE_GAP_EVENT_PAIRING_REQUEST");
      return prv_handle_pairing_request_event(event);
    case BLE_GAP_EVENT_REPEAT_PAIRING:
      PBL_LOG_DBG("BLE_GAP_EVENT_REPEAT_PAIRING");
      return prv_handle_repeat_pairing_event(event);
    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
      PBL_LOG_DBG("BLE_GAP_EVENT_PHY_UPDATE_COMPLETE");
      prv_handle_phy_update_event(event);
      break;
    default:
      PBL_LOG_WRN("Unhandled GAP event: %d", event->type);
#ifdef CONFIG_MINIMED_SAKE
      {
        // Layer 2 diagnostic: an unhandled GAP event could carry a disconnect-like signal (e.g. a
        // termination the host routed oddly). Name it on-watch so a silent pump drop is not
        // invisible here.
        char line[32];
        snprintf(line, sizeof(line), "gap evt unhandled %d", (int)event->type);
        minimed_sake_log_evt(line);
      }
#endif
      break;
  }
  return 0;
}

bool pbl_bt_advert_advertising_enable(uint32_t min_interval_ms, uint32_t max_interval_ms) {
  int rc;
  uint8_t own_addr_type;
  struct ble_gap_adv_params advp = {
    .conn_mode = BLE_GAP_CONN_MODE_UND,
    .disc_mode = BLE_GAP_DISC_MODE_GEN,
    .itvl_min = BLE_GAP_ADV_ITVL_MS(min_interval_ms),
    .itvl_max = BLE_GAP_ADV_ITVL_MS(max_interval_ms),
  };

#ifdef CONFIG_MINIMED_SAKE
  if (prv_host_unsynced()) {
    return false;
  }
#endif

  // A PLAIN identity address (infer_auto(0) -> this watch's static-random identity). The pump
  // reconnects by identity address regardless of the advertised payload (HW-confirmed on asterix).
  // An RPA is NOT required and breaks on the SF32LB52 external LCPU controller (the link fails at
  // accept with 0x10 accept timeout). This is the default for every advert, phone and pump.
  rc = ble_hs_id_infer_auto(0, &own_addr_type);
  if (rc != 0) {
    PBL_LOG_ERR("Failed to infer own address type (%d)", rc);
    return false;
  }

  rc = ble_gap_adv_start(own_addr_type, nullptr, BLE_HS_FOREVER, &advp, prv_handle_gap_event,
                         nullptr);
  if (rc != 0) {
    // Log once per failure episode, not every scheduler cycle. With both DUAL links up the
    // connection pool is full, NimBLE rejects connectable advertising with 0x0006 (ENOMEM), and
    // the scheduler retries every second -- a line per attempt would flood both the flash log and
    // the 8-line on-watch ring. The retry itself is load-bearing: it is what puts the pump back
    // on air the moment a slot frees.
#ifdef CONFIG_MINIMED_SAKE
    if (s_last_adv_enable_ok) {
      PBL_LOG_ERR("Failed to start advertising (0x%04x)", (uint16_t)rc);
      if (minimed_sake_get_mode() == MinimedSakeModeDual) {
        char line[32];
        snprintf(line, sizeof(line), "adv START FAIL 0x%04x", (uint16_t)rc);
        minimed_sake_log_evt(
            line); // v15 failed here invisibly -- surface the first failure, not the spam
      }
    }
    s_last_adv_enable_ok = false;
#else
    PBL_LOG_ERR("Failed to start advertising (0x%04x)", (uint16_t)rc);
#endif
    return false;
  }

#ifdef CONFIG_MINIMED_SAKE
  if (minimed_sake_get_mode() == MinimedSakeModeDual) {
    // DIAGNOSTIC: what we advertise + which address type. Only on success, so the on-watch ring
    // does not spin with "adv EN" lines while both links are up and advertising is rejected.
    char line[32];
    snprintf(line, sizeof(line), "adv EN t%u %ums", own_addr_type, (unsigned)min_interval_ms);
    minimed_sake_log(line);
  }
  s_last_adv_enable_ok = true;
#endif
  return true;
}
