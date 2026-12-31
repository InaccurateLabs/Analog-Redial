# RAM savings: done and still to try

Source: jerub's `sram-optimisations` branch on his fork (https://github.com/jerub/Analog-Redial/commits/sram-optimisations), reviewed 2026-12-18.

Boards run short on heap: electrical and payphone showed about 44 KB free, with a low of 9-10 KB since boot and a largest free block of 14 KB (`GET /api/tasks`).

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

In order of risk, lowest first. Each one: build, run on phone.local, compare `heap_free`, `heap_min_free` and `heap_largest_block` in `/api/tasks` before and after.

1. **Console task.** Done another way (2026-12-25): the console task (4 KB stack) starts only once a computer is on the USB port, and ESP-IDF's own unused console task (about 1.9 KB) is deleted. Its stack must stay at 4096: measured on testboard (v6, -Os, about 35 commands), `flashbench` leaves 732 bytes and `weather` 1,404, so 3072 would overflow.
2. **Compile for size: `CONFIG_COMPILER_OPTIMIZATION_SIZE=y` (-Os instead of -Og).** In `sdkconfig.defaults` and the tracked `sdkconfig` since 2026-12-25. On v4: IRAM 9.5 KB smaller, the image 188 KB smaller. Cost: harder step-by-step debugging. Still to test: a VoIP call, DTMF, tones, a clip, a day of running.
3. **`CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=16`** (was 32). **Done:** in the tracked config.
4. **Wi-Fi code out of IRAM: `CONFIG_ESP_WIFI_IRAM_OPT`, `_EXTRA_IRAM_OPT`, `_RX_IRAM_OPT` all off.** The biggest saving (estimated 30-40 KB) and the riskiest: Wi-Fi code in flash can't run while the flash is written, so call audio may break up during a SPIFFS write, an answering-machine recording, an audio upload or an OTA. Test a VoIP call while each of those happens; keep it only if the audio stays clean.
5. **Log buffer 8 KB → 4 KB** (`LOGBUF_SIZE` in `components/logbuf/logbuf.c`). Halves the web UI log history. 6 KB is a middle ground. Only if still short after the rest.

Settings in 2-4 go in `sdkconfig.defaults` **and** the tracked `firmware/sdkconfig`; then delete the `build.<type>/` folders. `release.py` regenerates its own build folders.

### Voice effects: robot's buffers only for robot (user asked for this, after v1.6.0)

An effect costs about 9 KB of heap per line while it is on: three streams (`fx_down`, `fx_up`, `fx_up8` in `audio.c`), each from `voice_fx_create()`. Half of a stream is robot's own (`rb_in` 512 bytes and `rb_out` 1 KB), allocated for chipmunk, Dalek and tremolo too. Allocating those two only when the effect is robot saves about 4.6 KB per line for the others. Two things to get right: `voice_fx_process()` runs on the audio task, so allocate before the effect is switched on, not inside it; and switching from another effect to robot in the middle of a call has to add them (and refuse the switch, leaving the old effect on, if there is no memory). `reset()` clears both buffers, so it has to allow for them being absent.

## Pattern worth reusing

Buffers for a feature that's usually off (diagnostics, streams, logs) are allocated when the feature starts and freed when it stops, not kept as static arrays. Check for a failed allocation and make readers handle "not allocated yet".

## Watching memory on a running board

`GET /api/tasks` has `heap_lows`: the lowest free RAM of each of the last 24 hours, with the largest block and the last log line before it. SIP keep-alives and registration refreshes are at debug level, so the 8 KB log reaches back hours instead of ten minutes. It costs 1.4 KB of static RAM; lower `HEAP_LOW_HOURS` in `logbuf.h` to save it.

## Short dips: what they were (measured 2026-12-26 on electrical, two lines)

Idle, electrical has about 66 KB free. The dips to 1.5-10 KB lasted a fraction of a second. A diagnostic build with `CONFIG_HEAP_USE_HOOKS` listed who held memory at each new low:

| Cause | Took | Now |
|---|---|---|
| `/api/status`, asked for every second or two by each open page: a cJSON tree of small pieces, then a print buffer that doubles | about 16 KB for a 2.2 KB answer | written straight into one buffer, about 3 KB |
| A settings page and a TLS connection (speech, check-in) at the same moment | 35-45 KB each | they take turns while memory is short: `mem_tls_begin()` in `aec.h`, `page_wait_for_memory()` in `webui.c` |
| Closed web connections kept for two minutes | about 300 bytes each | 10 s (`CONFIG_LWIP_TCP_MSL=5000`) |

Lowest free memory, before and after: recording a 211 message with a status page open 9.6 -> 24.9 KB; fourteen settings tabs in a row 24.8 -> 36.9 KB; settings tabs opened nonstop during a speech download 6.1 -> 8.4-11.2 KB (the page can take several seconds then).

Still to try: the other cJSON answers in `webui.c`, which are asked for less often.
