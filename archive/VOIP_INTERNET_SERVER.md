# VoIP server on the internet: design notes

Status: design notes for a future step. Nothing here is built yet.

Decided so far:

- **An external (cloud) server,** not one at home.
- **DreamHost DreamCompute** as the provider (§7).
- **Unencrypted call audio is fine for the first version** (§4.4).
- **The cloud firewall is set once and never changed;** per-household access is
  handled on the server itself, automatically (§4.2).
- **Text-to-speech offered from the cloud** for everyone, so nobody has to run
  their own server for it (§6.1).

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
| Addresses | Contact and SDP carry the board's LAN IP; Via has `rport` | Asterisk has to handle NAT (§4.3) |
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
- **Firewall:** in two layers, described in §4.2.
- **Provisioner behind HTTPS** (Caddy with Let's Encrypt), with
  `trust_forwarded_for` on. Port 8077 is reachable from localhost only.
- **Anonymous calls rejected:** no `anonymous` endpoint in PJSIP, so callers
  without an account get nothing.
- **Unattended upgrades** for the operating system; keep Asterisk on an LTS
  branch.

### 4.2 Firewall: open to all, or a port per household?

Opening the firewall by hand for each household doesn't work well:

- **Home IP addresses change.** Most ISPs hand out dynamic addresses, so a
  household's entry goes stale without warning and its phone stops working
  until someone edits the firewall again.
- **Editing DreamCompute security groups by hand is slow and fiddly,** and it
  would be needed for every new household and every address change.

Leaving the SIP and RTP ports open to everyone, protected only by passwords,
does work: digest authentication with long random passwords can't realistically
be guessed, and fail2ban slows down anyone who tries. What it leaves is noise
(scanners hammering the port, filling logs and using CPU) and exposure: any
future Asterisk bug that can be reached *before* login would be reachable from
the whole internet.

**Design: two layers, neither edited by hand.**

1. **The DreamCompute security group is set once at setup and never changed:**

   | Port | Protocol | From |
   |---|---|---|
   | 443 | TCP | Anywhere (provisioner over HTTPS) |
   | 80 | TCP | Anywhere, but the server's own firewall (ufw) keeps it closed except during a certificate renewal |
   | SIP port (not 5060) | UDP | Anywhere |
   | RTP range, e.g. 10000–10199 | UDP | Anywhere |
   | 22 | TCP | Anywhere, keys only (or the home IP when it's stable) |

   **Certificate renewals and port 80.** Let's Encrypt's HTTP-01 challenge
   needs port 80 reachable from anywhere for a minute or so. certbot (standalone)
   runs `/etc/letsencrypt/renewal-hooks/pre/open-port-80.sh` (`ufw allow
   80/tcp`) before a renewal that is due, and `post/close-port-80.sh` (`ufw
   delete allow 80/tcp`) after it, success or failure. If Caddy replaces certbot,
   it can use the TLS-ALPN-01 challenge on 443 instead and port 80 is never
   needed.

2. **A firewall on the server itself (nftables) only lets SIP and RTP in from
   addresses of known boards.** It keeps a set of allowed addresses, each entry
   expiring after, say, 14 days. Everything else is dropped silently, so a
   scanner sees nothing there at all.

**How the set gets filled:** the provisioner, on 443, is the only thing open to
everyone, and every request to it is signed. When a board makes a signed
request, the provisioner adds the address the request came from to the set.
The board doesn't need to know its own public address.

- **A new `POST /api/v1/hello` call** (board-signed, empty body) does just
  this. The board sends it at boot, when a SIP registration fails, and once a
  day.
- **When a household's IP changes:** registration fails, the board says hello
  from its new address, it is added within a second, and the retry registers.
  Nobody does anything.
- **An expired entry** (a board unplugged for two weeks) is re-added by the
  hello at its next boot.
- **Revoking a board** (`revoke-board`) also removes its address from the set.

**Permissions:** the provisioner runs as the `asterisk` user with a read-only
view of the system. To change the nftables set it needs either
`AmbientCapabilities=CAP_NET_ADMIN` in its systemd unit (allowing only
`nft add element` / `delete element` on the one set), or a tiny root helper that
takes "add <ip>" / "del <ip>" on a local socket and does nothing else. The
helper is easier to audit.

**Fallback:** if the allowlist ever misbehaves, deleting the nftables rule
leaves the server in the "open to all, passwords and fail2ban" state, which is
still safe.

### 4.3 NAT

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

### 4.4 Encryption (later)

**Decided: none in the first version.** The docs say plainly that calls are
about as private as an ordinary phone line, not encrypted end to end. The
password itself is still never sent (digest authentication), and provisioning
(which carries the SIP password) is over HTTPS.

Options for later, roughly in order of effort:

1. **None,** as above.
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

- **CPU:** 1 vCPU for calls. Relaying G.711 needs no transcoding; dozens of
  calls at once are still light.
- **RAM:** Asterisk plus the provisioner fit in 512 MB; 1 GB leaves headroom for
  fail2ban, Caddy and updates. Text-to-speech needs more (§6.1).
- **Disk:** 10–25 GB (plus about 350 MB for the TTS model).
- **Bandwidth:** with media relayed, one call-hour is about 80 MB out of the
  server (two legs at about 39 MB each) and the same in. 1 TB a month is about
  12,000 call-hours, far more than a group of friends will use.
- **Network:** a fixed public IPv4 address; the security group of §4.2.
- **Location:** a data centre on the same side of the country as most users,
  for lower latency. It matters little for voice under about 150 ms.
- **OS:** Ubuntu LTS or Debian, Asterisk from packages, Python 3.8+.

### 6.1 Text-to-speech in the cloud

Offering TTS from the cloud server means nobody has to run their own server to
get spoken prompts (operator message, answering-machine greeting, record
prompt). It's the existing `redial-tts` service (`install.sh --with-tts`),
unchanged: Kokoro through `kokoro-onnx`, listening on localhost only, reached
through the provisioner's signed API.

**What it needs, measured on a home install (December 2026):** the service
peaked at about **870 MB** of memory with the full-size model loaded. Idle
between requests it uses almost nothing, but the peak is what counts. CPU only
matters while a prompt renders; on one vCPU a sentence or two takes a few
seconds, and the result is cached, so the same text again costs nothing.

So with TTS:

- **1 GB is not enough** (Asterisk, the provisioner and an 870 MB peak).
  It might squeeze in with the smaller int8 Kokoro model and a swap file, but
  that's untested and would be slow.
- **2 GB is the minimum, 4 GB is comfortable,** and 2 vCPUs keep a prompt
  render from slowing calls down.

**Abuse limits** matter more once anyone with a board can use it:
`tts_max_chars` (500 per request) exists already; add a per-board daily limit
(e.g. 20 renders a day) so one board can't keep the CPU busy.

**A cheaper alternative:** keep the cloud server at 1 GB and render TTS on a
home server instead. The home server opens an outgoing tunnel to the cloud
(WireGuard or an SSH reverse tunnel), and the cloud provisioner forwards TTS
requests through it. Nothing is opened at home, and the cloud server stays
cheap. The cost: TTS only works while the home server and its internet
connection are up. Since prompts are rendered once and saved on the board, that
is usually acceptable.

## 7. Providers compared

Prices found December 2026; check each provider's page before signing up.

| Provider | Plan | vCPU / RAM / disk | Transfer | Price / month | Notes |
|---|---|---|---|---|---|
| DreamHost DreamCompute | gp1.subsonic | 1 / 1 GB / see note* | No limit at present | $6 (billed $0.01/h, capped at 600 h) | Calls only, no TTS |
| DreamHost DreamCompute | gp1.supersonic | 1 / 2 GB | No limit at present | $12 ($0.02/h) | TTS fits; one third-party site lists this flavor as deprecated, so check it can still be ordered |
| DreamHost DreamCompute | gp1.lightspeed | 2 / 4 GB | No limit at present | $24 ($0.04/h) | Comfortable with TTS |
| DigitalOcean | Basic 512 MB | 1 / 0.5 GB / 10 GB | 500 GB | $4 | Calls only |
| DigitalOcean | Basic 1 GB | 1 / 1 GB / 25 GB | 1 TB | $6 | Calls only; cloud firewall included |
| DigitalOcean | Basic 2 GB | 1 / 2 GB / 50 GB | 2 TB | $12 | TTS fits |
| Vultr | Cloud Compute 1 GB | 1 / 1 GB / 25 GB | 1–2 TB (sources differ) | $5 | Calls only |
| Akamai (Linode) | Nanode 1 GB | 1 / 1 GB / 25 GB | 1 TB | $5 | Calls only; cloud firewall included |
| Hetzner (US) | CPX02 | 1 / 1 GB / 20 GB | 1 TB in the US | $6.59 | Calls only |
| Hetzner (US) | CPX12 | 1 / 2 GB / 40 GB | 1 TB in the US | $11.59 | TTS fits |
| Hetzner (US) | CPX22 | 2 / 4 GB / 80 GB | 1 TB in the US | $20.09 | Comfortable with TTS. US prices are well above Hetzner's European ones; read from Hetzner's US Cloud Console in December 2026 |
| Amazon Lightsail | Nano / Micro | 0.5 GB / 1 GB RAM | 1–2 TB | $5 / $7 | Calls only; 750 free hours to try it |

\* DreamCompute's root disk size wasn't in the sources found; check the
flavor list when creating the instance. Every DreamCompute account includes
100 GB of block storage.

**DreamCompute notes (the chosen provider):**

- **It's OpenStack:** the firewall is a security group. Changing one by hand
  is what made earlier setups painful; the design in §4.2 sets it up once.
  The `openstack` command-line client can also create the security group from a
  script, so the setup can be repeated exactly.
- **Billing is hourly with a cap,** so a test instance for a weekend costs
  cents. Resizing to a bigger flavor later is possible, so starting at 1 GB and
  moving up for TTS is an option.
- **Run it on its own instance,** not alongside other services such as a DNS
  server, so memory problems elsewhere can't take the phones down.

**Monthly cost on DreamCompute:**

| Setup | Flavor | Per month |
|---|---|---|
| Calls only | gp1.subsonic, 1 GB | $6 |
| Calls + TTS in the cloud | gp1.supersonic, 2 GB (if still offered) | $12 |
| Calls + TTS, comfortable | gp1.lightspeed, 4 GB, 2 vCPU | $24 |
| Calls in the cloud, TTS at home through a tunnel | gp1.subsonic, 1 GB | $6 |

For comparison, Hetzner's US plans cost about the same as DreamCompute's
(1 GB $6.59, 2 GB $11.59, 4 GB with 2 vCPU $20.09 a month), so there's no
reason to add a second provider account.

Other running costs: a domain or subdomain (already owned, or about $12 a
year), and optional snapshots or backups. Let's Encrypt certificates are free.

## 8. Order of work

1. **Server, no new code:** create the DreamCompute instance and its security
   group (§4.2), harden SSH, install Asterisk with fail2ban, the provisioner,
   Caddy for HTTPS and (if chosen) TTS. Test with two boards from two
   different networks.
2. **Firmware:** `host:port` for the SIP server; look the server up again on
   registration failure; the `hello` call at boot, on registration failure and
   daily.
3. **Provisioner:** `hello` and the nftables allowlist with its helper; NAT
   settings in generated endpoints; a context per board; circles, invite codes,
   invite codes as enrollment; random numbers; a per-board daily TTS limit.
4. **Board web UI:** contacts card, "Join with invite code".
5. **Later:** SIP TLS and SRTP; a trunk to a home Asterisk; voicemail on the
   server.

## 9. Open questions

- **TTS:** in the cloud on a bigger instance ($12–24 a month), or rendered at
  home through a tunnel and the cloud server kept at $6? (§6.1)
- Friends only, or eventually a service offered to everyone with a board? A
  public service needs signup, abuse handling, support and terms of use.
- Number length and format: 6 or 7 random digits? Keep 0 for the operator, as
  the provisioner does now.
