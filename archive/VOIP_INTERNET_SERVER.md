# VoIP server on the internet: design notes

Status: design notes for a future step. Nothing here is built yet.

Goal: one Asterisk server on the internet that boards in different households
can register with, so friends can call each other. Setup should be as easy as
it is on a home network today, and the server must not be open to strangers.
On a server with many users, each household should see and reach only the
people it has chosen.

## 1. What already exists

The provisioner (`server/voip-provisioner/`) already does most of the setup and
security work:

- **Setup on a board:** Settings → VOIP → Automatic setup takes a server
  address and an enrollment key. You pick a number and press Register, and the
  provisioner creates the SIP account and sends the credentials back. Nobody
  edits Asterisk config by hand.
- **Each board has its own identity:** it gets its own token on its first
  registration. The enrollment key is only needed to add a board, so deleting
  a key doesn't affect boards already set up.
- **Requests are safe to send over the internet:** every request is
  HMAC-SHA256 signed and carries a timestamp and nonce, so captured requests
  can't be replayed. The service also has rate limits, lockouts after bad
  signatures, and random SIP passwords.
- **One key per household,** each with its own number range and a limit on
  how many boards can use it.
- **Its README already covers running it on the internet:** HTTPS reverse
  proxy, no `--permit`, fail2ban, toll fraud.

## 2. What the board's SIP client supports today

From `firmware/components/voip/voip.c`:

| | Today | What it means for an internet server |
|---|---|---|
| Transport | UDP only | No TLS: call setup (signalling) is in the clear. The password never crosses the network, because digest authentication only sends a hash of it |
| Media | RTP, G.711 µ-law (PCMU) only, no SRTP | Call audio is not encrypted on the internet. About 87 kbps each way per call |
| Server port | Fixed at 5060 (`SIP_PORT`) | Needs a firmware change before SIP can move to another port |
| Addresses | Contact and SDP carry the board's LAN IP; Via has `rport` | Asterisk has to handle NAT (§4.2) |
| Registration | 120 s expiry, refreshed at half | Often enough for most routers; Asterisk's keepalives cover the rest |
| Server address | Looked up once, and again when the board's own IP changes | A server whose IP changes needs a re-lookup on registration failure |

## 3. Where to run it

| Option | For | Against |
|---|---|---|
| Home server, port-forwarded | Free, plenty of RAM, Asterisk may already be there | If Asterisk is broken into, the attacker is inside the home LAN; exposes the home IP; depends on the home connection |
| Separate machine at home (own VLAN or guest network) | Contains a break-in | Still the home IP; VLAN setup; consumer routers isolate poorly |
| Small cloud server (§7) | Isolated from home; fixed IP; reachable from anywhere | One more machine to keep patched; a few dollars a month |

**Recommendation:** a small cloud server running only Asterisk and the
provisioner. The home Asterisk, if there is one, stays the LAN phone system and
can later be linked to the cloud server with a trunk.

## 4. Security

### 4.1 Keeping strangers off the server

The main risk on the internet is not eavesdropping but scanners trying to
register or make calls (toll fraud).

- **Move SIP off 5060.** Scanners such as SIPVicious hit 5060 all day, and an
  unusual port removes almost all of that noise. This needs a firmware change:
  accept `host:port` and let the provisioner return the port with the
  credentials.
- **No PSTN trunk at first,** so there is nothing to defraud. If one is added
  later: an outbound allowlist, a spending cap with the provider, and a
  separate context.
- **fail2ban** on Asterisk's security log (failed REGISTERs and unknown
  endpoints) and on the provisioner (it already locks out bad signatures).
- **Firewall:** allow only the SIP port (UDP), the RTP range (e.g. 10000–10199
  UDP, set in `rtp.conf`), 443 (TCP) and SSH (keys only, ideally limited to
  known IPs). Everything else closed.
- **Provisioner behind HTTPS** (Caddy with Let's Encrypt), with
  `trust_forwarded_for` on. Port 8077 is reachable from localhost only.
- **Anonymous calls rejected:** no `anonymous` endpoint in PJSIP, so callers
  without an account get nothing.
- **Unattended upgrades** for the operating system; keep Asterisk on an LTS
  branch.

### 4.2 NAT

Every board is behind a home router. Settings the provisioner should write
into each generated endpoint:

```
rewrite_contact=yes
force_rport=yes
rtp_symmetric=yes
direct_media=no
qualify_frequency=25
```

`direct_media=no` keeps audio flowing through the server. That costs server
bandwidth (§6) but means two boards behind two different NATs can always hear
each other.

### 4.3 Encryption (later)

Options, roughly in order of effort:

1. **None at first,** said plainly in the docs: calls between friends are
   about as private as an ordinary phone line, not end-to-end encrypted.
2. **SIP over TLS and SRTP (SDES)** in the firmware. mbedTLS is already
   linked in; the work is a TCP/TLS transport in `voip.c` and SRTP in
   `rtp.c`. Watch heap use (see the C6 heap notes) and the OTA slot's spare
   space.
3. **WireGuard on the board** (e.g. an esp_wireguard port). It would cover
   SIP and RTP at once, but costs more RAM and adds key management.

## 5. Circles: who can call whom

On a server with many households, each one sees and reaches only the people it
has chosen.

- **A dialplan context per board.** Each board's endpoint gets its own
  context. That context contains only the numbers in the board's circles, plus
  service codes. Anything else answers "number not in service". A stranger
  can't ring a board, and dialing every number on the server finds nothing.
- **Circles, not single friendships.** A circle is a named group whose members
  can all call each other ("family", "phone club"). Two friends are a circle of
  two, and a household can be in several circles.
- **Joining by invite code.** A circle member asks the provisioner for a short
  code and sends it to a friend by text or email; the friend enters it on their
  board. Codes expire and have a use limit (default: one use, 7 days). Joining
  is always opt-in on the joining side, and anyone in a circle can leave it.
- **An invite code doubles as an enrollment key.** A new board that enters a
  friend's code is enrolled, gets a number and joins that friend's circle in
  one step. This is the easiest setup for a newcomer: one code from a friend,
  nothing else.
- **Random numbers** (6 or 7 digits, not handed out in order), so numbers
  don't reveal how many users there are and can't be walked through.
- **A contacts card on the board** (Settings → VOIP), showing circle members by
  board name with their numbers, and maybe speed-dial slots. The provisioner's
  `status` call grows a `circles` field.
- **Ringing a whole circle** is possible later (a `Dial()` to several
  endpoints), e.g. "call the family".

New provisioner API, sketched:

| Request | Auth | Does |
|---|---|---|
| `POST /api/v1/circle/create` `{name}` | board | New circle with this board as its first member |
| `POST /api/v1/circle/invite` `{circle}` | board (member) | Returns `{code, expires}` |
| `POST /api/v1/circle/join` `{code}` | board, or no board yet (code acts as an enrollment key) | Joins; enrolls first if needed |
| `POST /api/v1/circle/leave` `{circle}` | board | Leaves; the circle disappears when it has no members |
| `POST /api/v1/status` | board | Adds `circles: [{name, members: [{name, number}]}]` |

The generated `/etc/asterisk/redial/` files then hold one context per board,
regenerated whenever circle membership changes (as numbers are today).

## 6. What the server needs

- **CPU:** 1 vCPU. Relaying G.711 needs no transcoding; dozens of calls at once
  are still light.
- **RAM:** Asterisk plus the provisioner fit in 512 MB; 1 GB leaves headroom for
  fail2ban, Caddy and updates. The Kokoro text-to-speech add-on needs about
  1–2 GB more: keep TTS on a home server or skip it on the cloud server.
- **Disk:** 10–25 GB.
- **Bandwidth:** with media relayed, one call-hour is about 80 MB out of the
  server (two legs at about 39 MB each) and the same in. 1 TB a month is about
  12,000 call-hours, far more than a group of friends will use.
- **Network:** a fixed public IPv4 address, UDP allowed through the provider's
  firewall (security groups) for SIP and the RTP range.
- **Location:** a data centre on the same side of the country as most users,
  for lower latency. It matters little for voice under about 150 ms.
- **OS:** Ubuntu LTS or Debian, Asterisk from packages, Python 3.8+.

## 7. Providers compared

Prices found December 2026; check each provider's page before signing up.

| Provider | Plan | vCPU / RAM / disk | Transfer | Price / month | Notes |
|---|---|---|---|---|---|
| DreamHost DreamCompute | gp1.subsonic | 1 / 1 GB / see note* | No limit at present | $6.00 (billed $0.01/h, capped at 600 h) | OpenStack; security groups for the firewall; 100 GB block storage included per account. Fine for Asterisk alone on its own instance |
| DigitalOcean | Basic 512 MB | 1 / 0.5 GB / 10 GB | 500 GB | $4 | Enough for Asterisk and the provisioner only |
| DigitalOcean | Basic 1 GB | 1 / 1 GB / 25 GB | 1 TB | $6 | The comfortable size; cloud firewall included |
| Vultr | Cloud Compute 1 GB | 1 / 1 GB / 25 GB | 1–2 TB (sources differ) | $5 | Many US locations |
| Akamai (Linode) | Nanode 1 GB | 1 / 1 GB / 25 GB | 1 TB | $5 | Cloud firewall included |
| Hetzner | CAX11 (US: Ashburn, Hillsboro) | 2 / 4 GB / 40 GB | 1 TB in the US | About $5–7.50 | The most memory for the money; US prices about 20% above EU |
| Amazon Lightsail | Nano / Micro | 0.5 GB / 1 GB RAM | 1–2 TB | $5 / $7 | 750 free hours to try it; AWS account and billing |

\* DreamCompute's root disk size wasn't in the sources found; check the
flavor list when creating the instance.

**Choosing:**

- **Cheapest workable:** DigitalOcean $4 or Lightsail $5 (512 MB), Asterisk
  and the provisioner only.
- **Recommended:** a 1 GB plan at $5–6 (Vultr, Linode, DigitalOcean or
  DreamCompute). DreamCompute has no setup cost if the account already exists;
  run this on its own instance, not alongside other services.
- **Most headroom:** Hetzner, if running TTS in the cloud is wanted later.

Running costs beyond the server: a domain or subdomain (already owned, or about
$12 a year), and optionally snapshots or backups (about 20% of the server
price at most providers). Nothing else: Let's Encrypt certificates are free.

## 8. Order of work

1. **Server, no new code:** create the instance, harden SSH, install Asterisk
   with a firewall and fail2ban, the provisioner, and Caddy for HTTPS. Test with
   two boards from two different networks.
2. **Firmware:** `host:port` for the SIP server; look the server up again on
   registration failure.
3. **Provisioner:** NAT settings in generated endpoints; a context per board;
   circles, invite codes, invite codes as enrollment; random numbers.
4. **Board web UI:** contacts card, "Join with invite code".
5. **Later:** SIP TLS and SRTP; a trunk to a home Asterisk; voicemail on the
   server.

## 9. Open questions

- Which provider? (§7)
- Is unencrypted call audio acceptable for the first version? (§4.3)
- Friends only, or eventually a service offered to everyone with a board? A
  public service needs signup, abuse handling, support and terms of use.
- Number length and format: 6 or 7 random digits? Keep 0 for the operator, as
  the provisioner does now.
