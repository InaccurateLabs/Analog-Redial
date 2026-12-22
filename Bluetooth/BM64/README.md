# BM64 notes

Bring-up notes from building the BM64 carrier (audio setup, EEPROM protocol, audio debugging).
The BM64 is the older Bluetooth option; the BT401 board is the current one, and v7 has no BM64
support. Boards already built with a BM64 keep working, and the firmware still sets up the
module's EEPROM from the web page (Settings, Bluetooth, **Check and repair module configuration**).

The firmware's BM64 console commands these notes mention (`bm64_test`, `bm64_addr`,
`bm64_snoop`, `bm64_raw`, `bm64_ibdk`, `bm64_eeprom`, `bm64_mmi`, `bm64_cmd`, `bm64_findwire`,
`bm64_pin`, `bm64_config`, `bm64_diagpins`) were removed in December 2026, and `bm64_pair` became
`bt_pair`. The last commit that still has all of them is `fcec174`:
`git show fcec174:firmware/components/bringup/bringup.c`.
