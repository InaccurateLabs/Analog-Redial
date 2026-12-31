#!/bin/sh
# Builds and runs the host-side tests (no ESP-IDF needed). Any C compiler.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
BT="$HERE/../../components/bt_companion"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/redial_host_tests.XXXXXX")"
trap 'rm -rf "$OUT"' EXIT
# Built from a copy in a scratch directory: on the machine this was written
# on, a binary compiled straight from the repo tree hung at launch (stuck
# exiting, no output) while a byte-identical-source build from a scratch copy
# ran fine. Cause not found; this sidesteps it.
DT="$HERE/../../components/dtmf"
cp "$BT/include/bt401_proto.h" "$BT/bt401_proto.c" "$HERE"/test_*.c "$OUT/"
cp -r "$HERE/shim" "$OUT/"
cp -r "$HERE/shim_aec" "$OUT/"
cp "$DT/dtmf.c" "$DT/dtmf_test.c" "$DT/include/dtmf.h" "$DT/include/dtmf_test.h" "$HERE/../../components/tones/include/tones.h" "$OUT/"
cd "$OUT"
for t in test_bt401_proto; do
    cc -std=c11 -Wall -Wextra -Werror -O1 -I. "$t.c" bt401_proto.c -o "run_$t"
    "./run_$t"
done
cc -std=gnu11 -Wall -Wextra -O1 -Ishim -I. test_dtmf.c dtmf.c -lm -o run_test_dtmf
./run_test_dtmf
cc -std=gnu11 -Wall -Wextra -O1 -Ishim -I. test_dtmf_test.c dtmf_test.c dtmf.c -lm -o run_test_dtmf_test
./run_test_dtmf_test
PP="$HERE/../../components/payphone"
cp "$PP/coin_tone.c" "$PP/include/coin_tone.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -O1 -I. test_coin_tone.c coin_tone.c -lm -o run_test_coin_tone
./run_test_coin_tone
cp "$PP/coin_bell.c" "$PP/include/coin_bell.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_coin_bell.c coin_bell.c -lm -o run_test_coin_bell
./run_test_coin_bell
cp "$PP/payphone_types.c" "$PP/include/payphone_types.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_payphone_types.c payphone_types.c -o run_test_payphone_types
./run_test_payphone_types
EX="$HERE/../../components/ag1170"
cp "$EX/line_expander.c" "$EX/include/line_expander.h" "$OUT/"
cp -r "$HERE/shim_line_expander" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -Ishim_line_expander -I. \
   test_line_expander.c -o run_test_line_expander
./run_test_line_expander
cc -std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -DTEST_V7 -Ishim_line_expander -I. \
   test_line_expander.c -o run_test_line_expander_v7
./run_test_line_expander_v7
cp "$EX/pulse_test.c" "$EX/include/pulse_test.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_pulse_test.c pulse_test.c -o run_test_pulse_test
./run_test_pulse_test
CB="$HERE/../../components/coinboard"
cp "$CB"/coin_inputs.c "$CB"/coin_fire.c "$CB"/coinboard.c "$CB"/include/*.h "$OUT/"
cp -r "$HERE/shim_coinboard" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_coin_inputs.c coin_inputs.c -o run_test_coin_inputs
./run_test_coin_inputs
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_coin_fire.c coin_fire.c -o run_test_coin_fire
./run_test_coin_fire
cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -Wno-unused-variable -O1 \
   -Ishim_coinboard -I. test_coinboard.c coin_inputs.c coin_fire.c -o run_test_coinboard
./run_test_coinboard
VO="$HERE/../../components/voip"
cp "$VO/rtp_event.c" "$VO/include/rtp_event.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_rtp_event.c rtp_event.c -o run_test_rtp_event
./run_test_rtp_event
cp "$VO/sip_util.c" "$VO/include/sip_util.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_sip_util.c sip_util.c -o run_test_sip_util
./run_test_sip_util
cp "$VO/jitbuf.c" "$VO/include/jitbuf.h" "$HERE/../../components/audio_convert/include/g711.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_jitbuf.c jitbuf.c -lm -o run_test_jitbuf
./run_test_jitbuf
TP="$HERE/../../components/telephony"
cp "$TP/pt_escape.c" "$TP/include/pt_escape.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_pt_escape.c pt_escape.c -o run_test_pt_escape
./run_test_pt_escape
AE="$HERE/../../components/aec"
cp "$AE/aec.c" "$AE/include/aec.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O2 -Ishim_aec -I. test_aec.c aec.c -lm -o run_test_aec
./run_test_aec
TC="$HERE/../../components/timeclock"
cp "$TC/clk_sched.c" "$TC/include/clk_sched.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_clk_sched.c clk_sched.c -o run_test_clk_sched
./run_test_clk_sched
LC="$HERE/../../components/localcall"
cp "$LC/localcall_check.c" "$LC/include/localcall.h" "$OUT/"
cp -r "$HERE/shim_localcall" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -Ishim_localcall -I. test_localcall.c localcall_check.c -o run_test_localcall
./run_test_localcall
ST="$HERE/../../components/storage"
cp "$ST/include/storage.h" "$OUT/"
sed 's|^#define MOUNT_POINT "/assets".*|#define MOUNT_POINT "assets_t"|' "$ST/storage.c" > "$OUT/storage_under_test.c"
cp -r "$HERE/shim_storage" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-format-truncation -O1 -Ishim_storage -I. \
   test_storage.c -o run_test_storage
./run_test_storage
W="$HERE/../../assets/weather"
cp "$HERE/../../components/audio_convert/include/ima_adpcm.h" "$OUT/"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -I. test_ima_pack.c -lm -o run_test_ima_pack
./run_test_ima_pack "$W/weather_fr.pak" "$W/weather_fr_small.pak" "$W/weather_it.pak" "$W/weather_it_small.pak"
