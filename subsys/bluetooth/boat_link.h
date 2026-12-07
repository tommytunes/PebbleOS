/* SPDX-FileCopyrightText: 2026 Thomas Staples */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <host/ble_gap.h>

#include <stdbool.h>
#include <stdint.h>

//! Boat wind link: the BoatInstruments ESP32 connects to the watch as central and writes its
//! wind packet to one open GATT characteristic about once a second. Each write is handed to the
//! boat watchface as a local AppMessage (key 0, the raw packet), as if the phone had sent it.
//! The ESP32 link is kept out of the Pebble connection stack, so the phone link is untouched.

//! Register the GATT service. BT host init, before the host starts.
int boat_link_service_init(void);

//! Schedule the boat advert job and open the watchface session. After gap_le_init().
void boat_link_bt_started(void);

//! On connect: true if this is the boat, which must then not reach the Pebble stack.
bool boat_link_claim(const struct ble_gap_conn_desc *desc);

//! True if `conn_handle` is a boat link.
bool boat_link_owns(uint16_t conn_handle);

//! On disconnect: true if it was a boat link (and must not reach the Pebble stack).
bool boat_link_release(uint16_t conn_handle);
