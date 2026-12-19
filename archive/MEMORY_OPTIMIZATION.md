# RAM savings: done and still to try

Source: jerub's `sram-optimisations` branch on his fork
(https://github.com/jerub/Analog-Redial/commits/sram-optimisations), reviewed 2026-12-18.

Boards run short on heap: electrical and payphone showed about 44 KB free, with a low of
9-10 KB since boot and a largest free block of 14 KB (`GET /api/tasks`).

## Taken (2026-12-18)

- Coin board fire-trace and capture buffers allocated on first use (~5 KB while unused).
- Payphone event log allocated on first event, freed on clear (~3.5 KB while unused).
- Livestream buffers allocated only while the stream is on (~6 KB while off).
- Task stacks, sized from measured `stack_free_min` on electrical and payphone:

  | Task | Was | Now | Most used |
  |---|---|---|---|
  | ag1170 (AG1171 monitor) | 4096 | 2048 | ~320 B |
  | idle_power | 4096 | 3072 | ~1.8 KB |
  | homecall | 4096 | 3584 | 2.3 KB (payphone) |
  | webui_wd | 2560 | 2048 | ~600 B |

Still to check on a running board: `/api/tasks` after a day, look for any of these under ~500 B.

## Not taken yet: test when memory gets tight

In order of risk, lowest first. Each one: build, run on phone.local, compare `heap_free`,
`heap_min_free` and `heap_largest_block` in `/api/tasks` before and after.

1. **Console task stack 4096 → 3072.** Its measured use (~360 B) was only from boards where
   no console command had run. Run a batch of commands over USB (selftest, wifi, coin
   capture, bt commands), then read its `stack_free_min` before cutting.
2. **Compile for size: `CONFIG_COMPILER_OPTIMIZATION_SIZE=y` (-Os instead of -Og).** Frees
   IRAM (shared with DRAM on the C6) and shrinks stack frames; estimated 5-15 KB. Needs
   `-Wno-error=format-truncation` (jerub's branch adds it in `firmware/CMakeLists.txt`).
   Cost: harder step-by-step debugging. Test: a VoIP call, DTMF, tones, a clip, a day of
   running.
3. **`CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=16`** (was 32), matching the RX cap. No saving at
   idle; caps peak use on weak Wi-Fi (up to ~25 KB). Low risk.
4. **Wi-Fi code out of IRAM: `CONFIG_ESP_WIFI_IRAM_OPT`, `_EXTRA_IRAM_OPT`, `_RX_IRAM_OPT`
   all off.** The biggest saving (estimated 30-40 KB) and the riskiest: Wi-Fi code in flash
   can't run while the flash is written, so call audio may break up during a SPIFFS write,
   an answering-machine recording, an audio upload or an OTA. Test a VoIP call while each of
   those happens; keep it only if the audio stays clean.
5. **Log buffer 8 KB → 4 KB** (`LOGBUF_SIZE` in `components/logbuf/logbuf.c`). Halves the
   web UI log history. 6 KB is a middle ground. Only if still short after the rest.

Settings in 2-4 go in `sdkconfig.defaults` **and** the tracked `firmware/sdkconfig`; then
delete the `build.<type>/` folders. `release.py` regenerates its own build folders.

## Pattern worth reusing

Buffers for a feature that's usually off (diagnostics, streams, logs) are allocated when the
feature starts and freed when it stops, not kept as static arrays. Check for a failed
allocation and make readers handle "not allocated yet".
