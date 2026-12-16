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
| `systemd/*` | `/etc/systemd/system/`: creates the set before ufw starts, saves it hourly |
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

Permanent entries go in `/etc/redial-allowlist/static`. Put your own address
in fail2ban's `ignoreip` too: an Asterisk ban blocks every port, SSH included.

## Not done yet

- Firmware: the SIP port is fixed at 5060 on the board, so boards can't
  register with this server until that changes.
- Circles (who can call whom).
