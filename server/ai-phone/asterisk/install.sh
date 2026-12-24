#!/bin/sh
# Adds the AI phone to the local Asterisk: a LAN-only endpoint and one extension per persona.
#
#   sudo ./install.sh 192.168.1.0/24          # the address(es) or subnet(s) your boards are on
#   sudo ./install.sh --remove                # takes it out again
#
# It adds two files next to pjsip.conf and extensions.conf and one #include line to each (after copying them to
# *.bak-<date>), then reloads. Nothing else in Asterisk is touched. Needs the AudioSocket modules (installed with the
# Debian/Ubuntu asterisk-modules package).
set -e
AST=/etc/asterisk
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "Run this with sudo."; exit 1; }
[ -d "$AST" ] || { echo "No $AST here."; exit 1; }

if [ "$1" = "--remove" ]; then
    stamp=$(date +%Y%m%d-%H%M%S)
    for f in pjsip.conf extensions.conf; do
        cp -p "$AST/$f" "$AST/$f.bak-$stamp"
        grep -v "^#include ai-phone-" "$AST/$f.bak-$stamp" > "$AST/$f"
    done
    rm -f "$AST/ai-phone-pjsip.conf" "$AST/ai-phone-extensions.conf"
    asterisk -rx "module reload res_pjsip.so" >/dev/null
    asterisk -rx "dialplan reload" >/dev/null
    echo "AI phone removed from Asterisk (backups: $AST/*.bak-$stamp)."
    exit 0
fi

[ $# -ge 1 ] || { echo "usage: sudo $0 <address or subnet your boards are on, e.g. 192.168.1.0/24> [more...]"; exit 1; }
MATCH=$(echo "$@" | tr ' ' ',')
asterisk -rx "module show like app_audiosocket" | grep -q app_audiosocket || {
    echo "Asterisk's AudioSocket isn't loaded. Try: asterisk -rx 'module load app_audiosocket.so' (and res_audiosocket.so, chan_audiosocket.so)"; exit 1; }
asterisk -rx "core show function UUID" | grep -q UUID || { echo "Asterisk has no UUID() function (func_uuid.so)."; exit 1; }

echo "Endpoints already identified by address, to check nothing overlaps with $MATCH:"
asterisk -rx "pjsip show identifies" | head -20

stamp=$(date +%Y%m%d-%H%M%S)
for f in pjsip.conf extensions.conf; do cp -p "$AST/$f" "$AST/$f.bak-$stamp"; done
sed "s|@MATCH@|$MATCH|" "$HERE/ai-phone-pjsip.conf" > "$AST/ai-phone-pjsip.conf"
cp "$HERE/ai-phone-extensions.conf" "$AST/ai-phone-extensions.conf"
chown asterisk:asterisk "$AST/ai-phone-pjsip.conf" "$AST/ai-phone-extensions.conf"
grep -q "^#include ai-phone-pjsip.conf" "$AST/pjsip.conf" || printf '\n#include ai-phone-pjsip.conf\n' >> "$AST/pjsip.conf"
grep -q "^#include ai-phone-extensions.conf" "$AST/extensions.conf" || printf '\n#include ai-phone-extensions.conf\n' >> "$AST/extensions.conf"
asterisk -rx "module reload res_pjsip.so" >/dev/null
asterisk -rx "dialplan reload" >/dev/null
echo
asterisk -rx "pjsip show identifies" | grep -E "Identify:|Match:"
asterisk -rx "dialplan show ai-phone" | head -14
echo
echo "Done. Backups: $AST/pjsip.conf.bak-$stamp and $AST/extensions.conf.bak-$stamp."
echo "Test from a board: Settings -> VOIP -> Local call targets: address = this machine, extension 4000."
