# Boat wind link (Pebble 2 Duo)

The BoatInstruments ESP32 connects to the watch and writes its wind packet once a second. The
firmware (`subsys/bluetooth/boat_link.c`, `CONFIG_BOAT_LINK`) hands each packet to the watchface
in `watchface/` as a local AppMessage. The phone stays connected alongside, as on a stock watch.
MiniMed is off in this build.

## Get the files

Every push to a `boat/**` branch runs `.github/workflows/boat.yml`. Its run page has two
artifacts: `boat-firmware-asterix` (the `.pbz`, plus the ELF and log dictionary for decoding
crashes and flash logs) and `boat-watchface` (the `.pbw`).

## Install

1. Firmware: Pebble app -> Settings -> debug options -> Devices -> the watch -> Firmware Update
   Debug -> Sideload FW -> the `.pbz`. Bad build: PRF recovery mode.
2. Watchface: open the `.pbw` on the phone with the Pebble app, then pick Boat Wind as the
   watchface.
3. ESP32: flash BoatInstruments. It scans for the watch and connects by itself.

Don't accept official firmware updates; they replace this firmware.

## Packet

Key 0, a byte array of little-endian uint16, knots or degrees x100, `0xFFFF` = no reading:
TWS, TWD, TWS 10 min, TWD 10 min, TWS 30 min, TWD 30 min, TWS 60 min, TWD 60 min, heading.
The watchface shows dashes and NO LINK after 5 s without a packet.
