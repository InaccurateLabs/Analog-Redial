# BM64 notes

Bring-up notes from building the BM64 carrier (audio setup, EEPROM protocol, audio debugging).
The BM64 is the older Bluetooth option; the BT401 board is the current one (v7 has no BM64 support).

The firmware's low-level BM64 console commands these notes mention (`bm64_test`, `bm64_addr`,
`bm64_snoop`, `bm64_raw`, `bm64_ibdk`, `bm64_eeprom`, `bm64_mmi`, `bm64_cmd`, `bm64_findwire`,
`bm64_pin`) were removed in December 2026. The last commit that still has them is `fed14a4`
(`git show fed14a4:firmware/components/bringup/bringup.c`). `bm64_config`, `bm64_diagpins`
and `bm64_pair` remain, and the module's EEPROM setup still runs by itself the first time.
