# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

set(excludes)
if(NOT CONFIG_BT_ID_ADDR_SF32LB52_EFUSE)
  list(APPEND excludes id_addr_sf32lb52.c)
endif()
if(NOT CONFIG_BT_ID_ADDR_STORAGE)
  list(APPEND excludes id_addr_storage.c)
endif()
if(NOT CONFIG_MINIMED_SAKE)
  list(APPEND excludes minimed_fake_pump.c minimed_sake_service.c minimed_transport_nimble.c)
elseif(CONFIG_BT_HCI_FAKE)
  # No radio (QEMU): a stand-in link drives the MiniMed task instead of the NimBLE transport.
  list(APPEND excludes minimed_transport_nimble.c)
else()
  list(APPEND excludes minimed_fake_pump.c)
endif()
if(NOT CONFIG_BOAT_LINK)
  list(APPEND excludes boat_link.c)
endif()
file(GLOB sources CONFIGURE_DEPENDS *.c)
pbl_filter_sources(sources EXCLUDE ${excludes})
pbl_library()
pbl_library_sources(${sources})

add_subdirectory(services)
