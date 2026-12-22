# Internet VoIP server

Config for running Asterisk and the [VoIP provisioner](../voip-provisioner/)
on a small cloud server, so boards in different households can call each
other. Design notes:
[`archive/VOIP_INTERNET_SERVER.md`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/archive/VOIP_INTERNET_SERVER.md).

Tested on Ubuntu 24.04 with 2 GB of RAM (text-to-speech needs most of it;
without it 1 GB is enough). `voip.example.com` stands for your server's
domain name.

## What's open

| Port | Protocol | Who can reach it |
|---|---|---|
| 22 | TCP | Anyone (SSH keys only, fail2ban) |
| 443 | TCP | Anyone: Caddy, proxying `/api/v1/` to the provisioner |
| 5160 | UDP | SIP: allowlisted addresses only |
| 10000–10199 | UDP | Call audio (RTP): allowlisted addresses only |

The cloud provider's firewall (security group) opens all four to anyone, plus
80/TCP if certbot is used, and is never changed again. The server's own
firewall (ufw) does the rest. SIP is on 5160, not 5060, to avoid most scanners.

## Files

| File | Goes to |
|---|---|
| `Caddyfile` | `/etc/caddy/Caddyfile`: HTTPS with a Let's Encrypt certificate obtained on port 443 (TLS-ALPN), so port 80 stays closed |
| `asterisk/pjsip.conf`, `extensions.conf`, `rtp.conf`, `logger.conf` | `/etc/asterisk/` (owner `asterisk`, mode 640). The provisioner's installer adds its `#include` lines |
| `asterisk/modules-noload.txt` | Lines for `/etc/asterisk/modules.conf`, above `[global]`: turns off every channel driver but PJSIP (Asterisk 20 still starts chan_sip on 5060 otherwise) |
| `redial-allowlist` | `/usr/local/sbin/`: manages the `redial-sip` (timed) and `redial-static` (permanent) ipsets |
| `redial-allowlist-names` | `/usr/local/sbin/`: lets in the addresses behind DNS names (a home's dynamic-DNS name), for SIP/RTP and the admin page |
| `systemd/*` | `/etc/systemd/system/`: creates the set before ufw starts, saves it hourly, checks the names every 5 minutes |
| `before.rules.snippet` | Added to `/etc/ufw/before.rules`: SIP and RTP only from the set |
| `fail2ban-asterisk.local` | `/etc/fail2ban/jail.d/asterisk.local` |

Also turn off the manager interface and ARI (`enabled = no` in
`manager.conf` and `ari.conf`).

## Setup

```bash
sudo apt install asterisk ipset python3-venv fail2ban
# Caddy: https://caddyserver.com/docs/install#debian-ubuntu-raspbian
# copy the files above into place, then:
echo "203.0.113.7  # my home" | sudo tee /etc/redial-allowlist/static
sudo systemctl daemon-reload
sudo systemctl enable --now redial-allowlist.service redial-allowlist-save.timer
sudo systemctl enable --now redial-allowlist-names.timer   # writes the Caddyfile's admin-ips.caddy
sudo redial-allowlist-names
sudo ufw allow 22/tcp && sudo ufw allow 443/tcp && sudo ufw enable && sudo ufw reload
sudo systemctl restart asterisk caddy fail2ban
cd ../voip-provisioner
sudo ./install.sh --sip-server voip.example.com --context redial --with-tts --allowlist redial-sip
```

Then in `/etc/redial-provisioner/config.json` set `"listen": "127.0.0.1"`,
`"sip_port": 5160` and `"trust_forwarded_for": true`, and
`sudo systemctl restart redial-provisioner`. Boards use
`https://voip.example.com` as the provisioner address.

## The allowlist

Boards keep themselves on it: registering a number adds the board's address
for 14 days, and each board says hello (a signed request) after Wi-Fi
connects, once a day, and when a line has stopped registering for a few
minutes, which is what happens when a home's address changes. A board that
is already registered also stays reachable on its own: Asterisk pings it
every 25 seconds, and the firewall lets the replies through.


```bash
sudo redial-allowlist list
sudo redial-allowlist add 198.51.100.4        # 14 days
sudo redial-allowlist add 198.51.100.4 0      # forever
sudo redial-allowlist del 198.51.100.4
```

Permanent entries go in `/etc/redial-allowlist/static`. A home whose address
changes goes in `/etc/redial-allowlist/names` as its dynamic-DNS name, one per
line; `redial-allowlist-names` looks them up every 5 minutes, lets the
current address in and drops the old one:

```bash
echo "myhome.ddns.example" | sudo tee /etc/redial-allowlist/names
sudo systemctl enable --now redial-allowlist-names.timer
```

Put your own addresses and names in fail2ban's `ignoreip` too (it takes DNS
names): an Asterisk ban blocks every port, SSH included.

## The admin page

The provisioner serves an admin page on `127.0.0.1:8079`: households and
their keys, each board's lines (online or not, round-trip time, last heard
from, firmware), calls and talk time over 30 days, circles, and server memory
and load. From it you make a household's key and its invite message (to copy,
or open in email or Messages, plus a QR code), add and remove boards from
circles, and remove boards or keys.

Set its password once on the server:

```bash
sudo python3 /opt/redial-provisioner/redial_provisioner.py set-admin-password \
    --config=/etc/redial-provisioner/config.json
```

Then reach it either way:

- **SSH tunnel** (nothing exposed): add to `~/.ssh/config` on your computer

  ```
  Host voip-admin
      HostName voip.example.com
      User ubuntu
      LocalForward 8079 127.0.0.1:8079
      SessionType none
  ```

  run `ssh voip-admin` and open http://localhost:8079/admin.
- **From your own addresses**: everything in `/etc/redial-allowlist/static`
  and `/etc/redial-allowlist/names` may open `https://voip.example.com/admin`
  (`redial-allowlist-names` keeps `/etc/caddy/admin-ips.caddy` up to date).
  Everyone else gets "not found".

It locks out an address for 15 minutes after 5 wrong passwords. Needs
`qrencode` for the QR code (`sudo apt install qrencode`).

## Adding a household

Each household gets its own enrollment key, so its boards can call each
other and nobody else until they share a circle.

1. **Check their firmware.** Their board needs a release with circles and
   the SIP port setting (v1.5.1 or later). An older board can't register on
   port 5160.
2. **Make their key** on the server, and send it to them privately (a
   message app, not email):

   ```bash
   sudo python3 /opt/redial-provisioner/redial_provisioner.py add-key \
       --config=/etc/redial-provisioner/config.json smiths --label "The Smiths"
   ```

   It prints `smiths.<secret>`. That key can enroll up to 10 boards
   (`--max-boards`). Removing it from `config.json` stops new boards but
   leaves the ones already set up working.
3. **They set up their board:** Settings → VOIP → Automatic setup:
   provisioner address `https://voip.example.com`, the key, **Save**; then a
   number for each line, **Check**, **Register**. Registering lets their
   address through the firewall; their board keeps it there from then on.
4. **They test it:** dial **555** + the echo-test number. They hear a prompt,
   then their own voice.
5. **Connect the households:** on your board, Settings → VOIP → Circles: make
   a circle (or use one you have), press **Invite** and send them the code.
   They type it under **Join** on their board. Now you can call each other
   with 555 + the number. Give each line a name next to its number (e.g. *Max*)
   so the others know whose phone it is; it's also the caller ID. Untick
   **Show this board's numbers** in a circle to stay out of its list.
6. **Check on the server** if something doesn't work:

   ```bash
   P="sudo -u asterisk python3 /opt/redial-provisioner/redial_provisioner.py"
   C=--config=/etc/redial-provisioner/config.json
   $P list $C                                     # keys, boards, numbers, circles
   sudo asterisk -rx "pjsip show contacts"        # who is registered right now
   sudo redial-allowlist list                     # addresses let through
   sudo fail2ban-client status asterisk           # anyone banned
   ```

**Their router** needs no changes: no port forwarding. If calls connect but
have no sound, turn off "SIP ALG" in the router. Echo cancellation (Settings
→ Hardware) should be on at both ends: the echo you hear comes from the other
phone.

**Removing someone:** `revoke-board` frees a board's numbers and takes it out
of its circles; delete their key from `config.json` too.
