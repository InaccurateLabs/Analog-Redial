# VoIP provisioner

A small service that runs next to your Asterisk server and lets each Analog Redial board claim its own phone number from its web interface: enter the provisioner's address and an enrollment key once, type a number, press **Register**. The service creates the SIP account in Asterisk and hands the credentials back to the board. Nobody edits Asterisk config by hand.

One Python file, standard library only. It needs Python 3.8 or later, Asterisk with PJSIP, and systemd.

## Install

On the Asterisk host, from a copy of this folder:

```bash
sudo ./install.sh --sip-server pbx.local
```

`--sip-server` is the name or IP address boards should register with. The installer:

- puts the service in `/opt/redial-provisioner`, its config in `/etc/redial-provisioner/config.json` and its records in `/var/lib/redial-provisioner`
- writes the generated SIP accounts and dialplan to `/etc/asterisk/redial/`, and adds `#include` lines for them to `pjsip.conf` and `extensions.conf` (backing both up first)
- puts each board's number into the dialplan context you choose (default `[rotary]`), so phones in that context can call the boards and the boards' own calls land there
- advertises the service on the network (mDNS), so a board's **Find on network** button can locate it
- starts the `redial-provisioner` systemd service on port 8077
- prints your first **enrollment key**

Options:

| Option | Default | |
|--------|---------|---|
| `--context <name>` | `rotary` | Dialplan context the boards join. Use the one your other phones are in (e.g. `internal`) so they can call each other. The numbers are added to that context directly, so they work even if it ends with a catch-all like `exten => _X.,1,Hangup()` |
| `--permit <cidr>` | anywhere | Only accept SIP registrations from this network, e.g. `--permit 192.168.0.0/24`. Repeatable |
| `--port <n>` | 8077 | Port the service listens on |

Re-running the installer is safe: it keeps your config and keys, and never adds an include line twice.

If a firewall is running, allow the port from your LAN only:

```bash
sudo ufw allow from 192.168.0.0/24 to any port 8077 proto tcp
```

## On each board

Settings → VOIP → **Automatic setup**:

1. **Find on network**, or type the address, e.g. `http://pbx.local:8077`.
2. Paste the enrollment key and press **Save**.
3. Type the number you'd like, press **Check**, then **Register**. The board restarts and connects with the new number.

**Release** gives the number back. Registering a different number on the same line releases the old one automatically.

## Spoken prompts (optional text-to-speech)

Install with `--with-tts` (on a re-run, repeat your other options too):

```bash
sudo ./install.sh --sip-server pbx.local --with-tts
```

It adds `redial-tts`, a second service that only listens on `127.0.0.1:8078`, in its own Python environment with the Kokoro voice model (about 350 MB, downloaded once). No new port is opened: boards ask the provisioner on its usual port, and the provisioner forwards to it. One English voice serves every board (`af_sarah`; pick another with `--tts-voice`). A board set to another language asks for speech in it: French (`ff_siwis`), Spanish (`ef_dora`) and Italian (`if_sara`) are built in, and `--voices fr=…,es=…` on `redial-tts` changes or adds one (any Kokoro voice; its first letter is its language).

On a board, each spoken-prompt box (operator message, record prompt, answering-machine greeting) then has a **Generate on server** button. The audio comes back as 8 kHz mu-law WAV, trimmed and levelled, and is saved on the board.

One limit, in `config.json`: `tts_max_chars` (500 characters per request). There's no cap on how many a board makes. The same text again is served from a cache.

## Managing it

Run these on the server. The service picks up changes immediately.

```bash
P="sudo -u asterisk python3 /opt/redial-provisioner/redial_provisioner.py"
C=--config=/etc/redial-provisioner/config.json

$P list $C                       # keys, boards and their numbers
$P release $C 1005               # free a number
$P revoke-board $C a1b2c3d4e5f6  # forget a board and free its numbers
$P regenerate $C                 # rewrite the Asterisk files and reload
sudo python3 /opt/redial-provisioner/redial_provisioner.py add-key $C friends --min 2000 --max 2099
```

**Keys.** Each enrollment key has its own number range (1000 to 9999 unless you set `--min` and `--max`; numbers can't start with 0, because 0 is the operator) and a limit on how many boards can use it (10 by default). To widen an existing key's range, edit `number_min` and `number_max` for it in `config.json`; the service picks it up immediately. Give each person or household their own key: you can then delete one key from `config.json` without affecting anyone else. A board keeps the key it enrolled with and can't be moved to another key without `revoke-board`.

**SIP pass-through (DISA).** For boards with a line set to **Server dial tone (DISA)** (Settings → VOIP → Dialing mode), add the dial-tone extension to the generated dial plan. Lines set to **Server numbers first** need nothing here: the board sends whole numbers.

```bash
$P regenerate $C --passthrough                     # extension "dialtone"
$P regenerate $C --passthrough --hotline tone      # another name
$P regenerate $C --passthrough --digit-timeout 6   # DISA waits 6 s after a digit (default 4)
```

To keep it on, set `"passthrough": true` (and optionally `"passthrough_hotline"` and `"passthrough_digit_timeout"`, 2-15 s) in `config.json`, or start `serve` with the same options: the service rewrites the files whenever a number changes. It adds an extension that answers with `DISA()`, a `<context>-out` context DISA dials into, and a `redial-status` context that plays busy or congestion to pass-through callers. Trunk patterns you add to `<context>-out` can be dialed from every pass-through phone, so limit them. For a server set up without the provisioner, see the hand-edit version in [VoIP setup](../../docs/voip-setup.md#how-dialed-numbers-reach-the-server).

## How it stays secure

- **Secrets never cross the network.** Every request is signed with HMAC-SHA256 over the method, path, a timestamp, a random nonce and the body. The service rejects bad signatures, timestamps more than five minutes off and reused nonces, so a captured request can't be replayed.
- **Each board gets its own token** on its first registration and uses it from then on. The enrollment key is only needed to add a board, so you can change or delete it without breaking boards already set up.
- **It can do very little.** Numbers must be digits within the key's range. A board can hold at most two (one per line), and only its own. Requests are rate-limited, and repeated bad signatures lock that address out for a few minutes. The only commands it runs are Asterisk's fixed `pjsip show endpoint` and reload commands. It runs as the `asterisk` user with a read-only view of the system apart from its own folders.
- **It won't take a number Asterisk already has.** Before creating an account it asks Asterisk, so numbers set up by hand or by the older setup script show as taken.
- **SIP passwords are random** and generated by the service.

## Running it on the internet

The protocol is designed for this, with three extra steps:

1. **Put it behind HTTPS.** The register response carries a SIP password, so over the internet it must be encrypted. Run a reverse proxy such as Caddy or nginx with a Let's Encrypt certificate in front of port 8077, set `"trust_forwarded_for": true` in `config.json` so rate limits see real client addresses, and give boards the `https://` address. Boards check the certificate against their built-in root list.
2. **Leave `--permit` off**, since boards will register from anywhere, and protect the SIP port with fail2ban or similar.
3. **One key per user**, each with its own number range.
4. **Keep SIP and RTP behind an allowlist.** `--allowlist <ipset>` adds each board's address to an ipset when it signs a request; see [`../internet-server/`](../internet-server/) for the firewall side.

If the Asterisk server also has a trunk to the phone network, read up on **toll fraud** first: limit outbound dialing to the destinations you mean to pay for, and set a spending cap with your provider.

## Circles (servers shared by several households)

With `"circles": true` in `config.json`, a board can call only:

- its **household**: the boards enrolled with the same key;
- the members of its **circles**: named groups whose members can all call each other;
- the numbers in the shared context (`--context`, e.g. test numbers).

Anything else plays "not in service". On a board, Settings → VOIP → Circles makes a circle, makes a one-time invite code (8 characters, valid for 7 days) to send to a friend, joins with a code, and shows who's in each circle. Numbers the dialplan uses itself go in `"reserved"` so nobody can register them.

```bash
$P list $C                              # also lists circles and unused codes
$P circle-remove $C c1a2b3c4d a1b2c3d4e5f6   # take a board out of a circle
$P circle-delete $C c1a2b3c4d                # delete a circle
```

## Protocol

All bodies are JSON. Every POST carries `Authorization: Redial-HMAC id="key:<id>"|"board:<board_id>", ts="<unix>", nonce="<hex>", sig="<hex>"`, with `sig = HMAC-SHA256(secret, METHOD\nPATH\nts\nnonce\nhex(SHA-256(body)))`.

| Request | Auth | Returns |
|---------|------|---------|
| `GET /api/v1/info` | none | service name, SIP server and port, `server_time` (for boards with no clock) |
| `POST /api/v1/check` `{number}` | key or board | `{available, reason: free / taken / yours}`, plus the number range |
| `POST /api/v1/register` `{board_id, board_name, line, number}` | key or board | SIP `username`, `password`, `sip_server`; plus `board_token` when signed with a key |
| `POST /api/v1/release` `{line}` | board | numbers released |
| `POST /api/v1/status` `{}` | key or board | the key's number range (`number_min`, `number_max`), and for a board the numbers it holds; `tts` says whether text-to-speech is set up; with circles on, also `household` and `circles` (members by name and number) |
| `POST /api/v1/hello` `{}` | key or board | `{ip, allowed}`: adds the caller's address to the server's firewall allowlist (only with `--allowlist`; boards send it at boot, when registration fails and once a day). A successful `register` does the same |
| `POST /api/v1/circle/create` `{name}` | board | `{id, name}`: a new circle with this board in it |
| `POST /api/v1/circle/invite` `{circle}` | board (member) | `{code, expires}`: a one-time code |
| `POST /api/v1/circle/join` `{code}` | board | `{id, name}`; a wrong code counts as a failed sign-in |
| `POST /api/v1/circle/leave` `{circle}` | board | an empty circle is deleted |
| `POST /api/v1/circle/rename` `{circle, name}` | board (member) | `{id, name}` |
| `POST /api/v1/circle/member` `{circle, listed}` | board (member) | `{id, name, listed}`: whether the others in the circle see this board in their list (default yes; unlisted boards can still call and be called) |
| `POST /api/v1/label` `{line, label}` | board | `{number, line, label}`: names the number on that line (up to 24 characters, e.g. `Max`). The household and circles see it next to the number, and it's the caller ID. `register` also takes `label` |
| `POST /api/v1/tts` `{text}`, optionally `lang`, `start`, `length` | key or board | `audio/wav` (8 kHz mono mu-law), or a JSON error (`tts_unavailable`, `tts_failed`, `bad_text`, `bad_lang`, `bad_range`). `lang` is a two-letter code (default `en`); `/api/v1/info` lists the languages the server speaks in `tts_voices`. With `start`/`length` (up to 256 KB), just those bytes of the clip; the RIFF header gives the clip's size. Boards fetch long clips in 24 KB parts, each on a new connection, so TLS records stay small enough for their memory |

Errors come back as `{"error": "<code>", "message": "<readable text>"}`.

`redial_provisioner.py client` speaks this protocol for testing:

```bash
./redial_provisioner.py client --url http://pbx.local:8077 --key home.XXXX check 1005
```

## Tests

```bash
python3 -m unittest test_redial_provisioner.py
python3 -m unittest test_redial_tts.py      # skipped without numpy
```
