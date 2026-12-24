# AI phone: talk to a voice assistant on your own server

Pick up the phone, dial **275**, and talk to an assistant that runs on a computer in your house. Dial **276** and a
1925 switchboard operator answers instead. Nothing goes to a cloud service and nothing costs per call. The
assistant can also switch lights and other things through [Home Assistant](home-assistant.md).

It takes three parts, and the board only needs a setting:

```
phone ─ board ──(SIP call on your network)── Asterisk ──(AudioSocket)── agent ─┬─ speech to text (Whisper)
        dial 275                              on the server                    ├─ language model (Ollama)
                                                                               └─ voice (Kokoro)
```

## What you need

- A Linux server on the same network as the board, with **Docker** and **Docker Compose**. A graphics card with 8 GB
  of memory (NVIDIA, with the NVIDIA container runtime) makes the 8B model answer in about two seconds. With no GPU
  use a small model such as `qwen3:4b-instruct` and expect slower answers.
- **Asterisk** (version 22 or newer) on that server, with the AudioSocket modules (the Debian and Ubuntu `asterisk`
  and `asterisk-modules` packages have them). If you don't have one, `sudo apt install asterisk` is enough; the
  script in step 3 does the rest.
- About 15 GB of disk for the models.
- A board with firmware **v1.6** or newer.

## 1. Start the assistant (a script, or by hand)

On the server, from a copy of this repository:

```sh
git clone https://github.com/InaccurateLabs/Analog-Redial.git && cd Analog-Redial
server/ai-phone/setup.sh                       # or: server/ai-phone/setup.sh qwen3:4b-instruct
```

The script starts three Docker containers under `~/docker/` (Ollama, the speech-to-text service and the agent),
downloads the language model and the voice files, and can be run again safely. The first run takes a while: the
downloads are several gigabytes. To do it by hand instead, the same steps are listed under *Set it up* in
[server/ai-phone/README.md](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/ai-phone/README.md).

## 2. Tell Asterisk about it (needs root)

```sh
sudo server/ai-phone/asterisk/install.sh 192.168.1.0/24
```

Use the address range your boards are on (the first three numbers of the board's address, then `.0/24`). The script
adds a login-free extension that answers only calls from that range, one extension per persona (**4000** the assistant,
**4001** Mabel), and reloads Asterisk. It keeps backups of the files it edits, and `sudo server/ai-phone/asterisk/install.sh --remove`
takes it out again.

## 3. Set the dial codes on the board

Open the board's web page, **Settings → VOIP**, and find **Dial codes for a SIP server on your network**. Fill two rows:

| Name | SIP server address | Port | SIP extension | Dial code |
|---|---|---|---|---|
| Assistant | your server's address, e.g. `192.168.1.20` | (empty) | `4000` | `275` |
| Mabel | the same address | (empty) | `4001` | `276` |

Save. Each row means: *when I dial this code, call this extension on that server.* The address can be an IP address
or a name such as `server.local`. The code is digits only, and can't start with 9 or 555 (those are Bluetooth
dial-out and board-to-board calls); the page tells you if a code clashes with another.

## 4. Call it

Pick up and dial **275**. You hear a greeting, then talk normally and pause when you are done.

- **Talk over it** to interrupt.
- **#** hangs up the call, **\*** starts the conversation over. Works on a rotary phone too (dial the digit; `#` and `*` need a keypad).
- On a **payphone** a local call counts as a call, so it needs a coin unless coins are turned off.
- Calls end after 10 minutes. One call runs at a time; a second caller hears a busy message.

If nothing happens: on the server, `docker logs -f ai-phone-agent` shows each call as it arrives. If the log stays
silent, Asterisk never got the call: check the address range in step 2 and that the board's address is inside it.

## Make it yours

- **Another character:** copy a file in `~/docker/ai-phone/agent/personas/`, change the name, voice and prompt, give it
  a new `port`, add an extension for that port in `/etc/asterisk/ai-phone-extensions.conf`, add a row on the board,
  then `docker compose up -d --build` in the agent folder.
- **A different model:** `docker exec ollama ollama pull <name>`, then set `model` in the persona file.
- **House control through Home Assistant:** create a long-lived access token and save it as
  `~/docker/ai-phone/agent/secrets/ha_token`; see *Home Assistant* in the
  [server README](https://github.com/InaccurateLabs/Analog-Redial/blob/main/server/ai-phone/README.md).

The same dial-code card works for anything that answers SIP calls without a login: a different Asterisk extension, an
intercom, a softphone on your computer.
