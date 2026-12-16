# SIP calling: review findings and plan

Review of the firmware's SIP calling on `sip-passthrough` (December 2026):
`components/voip/voip.c`, `rtp.c`, `rtp_event.c` and the SIP side of
`components/telephony/telephony.c`. Every finding comes from reading the code.
None has been reproduced on hardware yet unless its phase says so.

Setups built with the project's provisioner (`server/voip-provisioner`) set
`direct_media=no`, `rtp_symmetric=yes` and `dtmf_mode=rfc4733`, which hides
several of these. They show up on hand-configured servers, through SIP
proxies or ITSPs, or on a lossy Wi-Fi link.

## Findings

### A. Reliability

| # | Issue | Where | Effect |
|---|---|---|---|
| A1 | A repeated 200 OK isn't ACKed again: responses are only handled while the call is `CALL_OUTGOING`. | `handle_response` | If our ACK is lost, Asterisk resends the 200 OK and hangs up after about 32 s. |
| A2 | Our 200 OK for an answered call is sent once and never resent; the ACK is ignored. | `voip_answer` | If it's lost, the caller never connects but the board thinks the call is up. |
| A3 | A resent INVITE while ringing is treated as a re-INVITE and answered with 200 OK. | `handle_request`, re-INVITE branch | The server thinks the call was answered while the phone still rings. |
| A4 | Our INVITE is never resent (no Timer A/B). | `send_invite` | One lost INVITE: DISA falls back after 3 s; other calls ring back for 32 s and fail. |
| A5 | Responses are matched by Call-ID only, not CSeq number. | `handle_response` | A late 401 for the first INVITE, after the authenticated retry, drops the call. |
| A6 | The telephony task and the SIP task change `s_l[]` without a lock. | `voip_hangup`, `voip_answer`, `sip_task` | Hanging up as the answer arrives can leave RTP running on a call nobody owns. |

### B. Media (SDP and RTP)

| # | Issue |
|---|---|
| B1 | A re-INVITE's new SDP is ignored; the board re-confirms its old SDP and keeps sending to the old address. With `direct_media=yes` (Asterisk's default), transfers or hold: one-way or no audio. |
| B2 | The answer is always PCMU plus telephone-event 101. PCMU-only is a valid firmware choice (G.711 and the SDP are software; the ES8388 only converts analog audio and plays no part), but an offer without PCMU should get 488 instead of an answer that connects silent, and the answer should reuse the offer's telephone-event number. Optional: A-law, another table in `g711.h`. |
| B3 | `voip_answer` sends 200 OK before checking there's media. A late-offer INVITE (no SDP) is answered, reorder plays locally, and the server leg stays up with no BYE. |
| B4 | The SDP session ID is re-randomised in every answer, including re-INVITE answers (RFC 3264 §8: keep it, bump the version only on change). |
| B5 | RTP: no check of the source, late packets still played out of order, X and P header bits ignored, SSRC change skews statistics. |
| B6 | No RTCP, jitter buffer or loss concealment (best-practice gaps). |

### C. Dialog and methods

| # | Issue |
|---|---|
| C1 | Requests other than INVITE, ACK, BYE, CANCEL and OPTIONS get no response (INFO, UPDATE, NOTIFY, REFER, MESSAGE, SUBSCRIBE): 32 s of resends, an unanswered UPDATE session refresh can drop the call, voicemail NOTIFYs pile up. |
| C2 | A busy phone rejects with 603 Decline instead of 486, so PBX busy handling doesn't run. The 486 sent elsewhere has no To tag (RFC 3261 requires one). |
| C3 | A CANCEL crossing our 200 OK gets 487 and tears the call down; after a final response CANCEL should get only 200. |
| C4 | Only the first Via is echoed; Record-Route/Route are ignored. Fine direct to Asterisk, breaks behind a proxy or ITSP. |
| C5 | Incoming messages go into a 1600-byte buffer with no Content-Length check; a large INVITE quietly loses its SDP. |
| C6 | 183 early media is ignored on outgoing calls. |

### D. Registration and authentication

| # | Issue |
|---|---|
| D1 | REGISTER borrows the current call's Call-ID and From tag (dialing overwrites them). RFC 3261 §10.2: keep one Call-ID for registrations. |
| D2 | The granted expiry is ignored (always 120 s, refresh at 60 s); no 423 Min-Expires handling; 403/404 retried every 5-20 s forever. |
| D3 | Every refresh starts unauthenticated (two round trips); never unregisters (`Expires: 0`). |
| D4 | Digest auth doesn't echo `opaque`, ignores `algorithm` and `stale`, and truncates nonces over 127 characters. |

### E. Telephony layer

| # | Issue |
|---|---|
| E1 | In-call digits dropped on answered calls and on calls placed in server-numbers mode; only DISA calls sent them. |
| E2 | A failed server-numbers call, or the far end hanging up, gives dial tone; DISA plays reorder. The caller never hears busy. |
| E3 | Local ringback starts before any 100 or 180 arrives. |
| E4 | VoIP events are queued with a zero timeout; a full queue loses CLOSED and the line gets stuck. |

### F. Code that does nothing

- `line_t.enabled` is always true and never exposed.
- `voip_is_stub()` always returns false.
- The To-tag branch in `send_cancel` can never run.

## Plan

1. **In-call digits (E1).** Done. On any connected SIP call a dialed digit
   goes to the server as RFC 4733 (in-band if no telephone-event was agreed).
   With voice effects on, an effect key also switches the effect; with them
   off (the default) every key only goes to the server. DISA calls are
   unchanged: every key goes to the server and none switches effects.
   **Open:** digits after the far end answers were also reported lost on a
   DISA call. They take the same board path as the dialed number, which
   arrived. Suspect the connected-line re-INVITE Asterisk sends when the far
   end answers (B1, B4). Needs a capture of a DISA call; DISA digits now log
   when sent.
2. **Reliability (A1-A6, C3).** Done on branch `sip-reliability` (built, not
   yet tested on hardware). Our INVITE resends until any response (Timer A;
   `invite_deadline_us` is Timer B). Our final answer to an INVITE or re-INVITE
   (200, 603, 487) resends until its ACK (Timer G) and is kept 32 s, so a
   repeated INVITE gets the same answer instead of ringing again; a 200 never
   ACKed ends the call with a BYE (Timer H). Each repeated 2xx gets our ACK
   again. A repeated INVITE while ringing gets 180, not 200; a re-INVITE
   before the call is up gets 491. INVITE and REGISTER responses must match
   the current CSeq. A CANCEL after we've answered gets only its 200, and the
   487 keeps our To tag. A BYE or CANCEL for an ended call gets 481. One
   recursive mutex covers the SIP task and the public API. Costs about 8 KB of
   static RAM. CANCEL resends too (follow-up on `sip-proxy`).
3. **Methods and answering (B3, C1, C2, C5).** Done on branch
   `sip-answering`, stacked on `sip-reliability` (built, not yet tested on
   hardware). Mid-call INFO gets 200; UPDATE gets 200, with our existing SDP
   when it carries an offer; NOTIFY gets 200 inside a call or for unasked
   voicemail (message-summary), otherwise 481; REFER, MESSAGE, SUBSCRIBE,
   PUBLISH and PRACK get 405; unknown methods 501. These answers are built
   from the request's own headers, so the INVITE headers saved for our 200 OK
   aren't overwritten. Every final response, and our INVITE, carries `Allow`
   (so Asterisk may now send connected-line updates as UPDATE instead of a
   re-INVITE). A phone in use turns a call away with 486 (`voip_busy()`), and
   a 486 or 488 sent without a call gets a To tag made from the Call-ID. An
   INVITE with no usable SDP, or without PCMU, gets 488 before anything
   rings; an answer to our INVITE without PCMU ends the call. Answering starts
   RTP before sending 200 OK, and sends 500 if it can't. Messages are received
   into a 3 KB buffer; one that fills it or is shorter than its
   Content-Length is dropped and logged, and a request from the server gets
   513.
4. **Media (B1, B2, B4, B5).** Done on branch `sip-media`, stacked on
   `sip-answering` (built, not yet tested on hardware). One SDP builder for
   offers and answers (`sdp_build()` in `rtp_event.c`): an answer uses the
   offer's telephone-event number, or leaves it out if none was offered. The
   session ID stays the same for the whole call; the version goes up only
   when what we say changes. A re-INVITE or UPDATE offer is applied: a new
   address moves our RTP there (`rtp_set_remote()`), and `sendonly`,
   `recvonly`, `inactive` or `c=0.0.0.0` hold is answered with the matching
   direction and stops sending, receiving or both (`rtp_set_direction()`).
   An offer without PCMU gets 488 and the call carries on. RTP receive takes
   packets from the SDP's address, or from another source only after ours
   has been silent for 1 s (NAT, moved media); others are counted as stray
   and dropped. Late and duplicate packets are dropped instead of played;
   CSRCs, the X extension and P padding are honoured; an SSRC change or a
   sequence jump restarts the loss and jitter tracking. The answer to our
   offer in a re-INVITE without SDP, which comes in the ACK, is applied too
   (follow-up on `sip-proxy`). Not done: A-law (optional).
5. **Registration (D1-D4).** Done on branch `sip-registration`, stacked on
   `sip-media` (built, not yet tested on hardware). REGISTER has its own
   Call-ID and From tag per line, kept for the account's life. The granted
   time is read from our Contact's `expires` (else the first Contact's, else
   `Expires`), and the refresh comes at half of it, never later than half of
   what we asked (NAT). 423 raises the request to Min-Expires. Failures back
   off 5, 10, 20... s up to 5 min, at least 2 min for 403, 404 and a wrong
   password, and never sooner than Retry-After. Digest: challenges parsed
   properly (`sip_util.c`, host-tested; quoted commas, escapes); `opaque`
   echoed; MD5 and MD5-sess answered, others logged and refused; nonces up to
   191 characters; the registrar's challenge reused on refreshes with `nc`
   counting up, and `stale=true` answered without counting as a wrong
   password. A 401 to an INVITE is now always ACKed. Changing a line's user or
   server, releasing it, or turning VoIP off unregisters the old account
   (Expires: 0, sent by the SIP task); the new account registers at once
   (the server is looked up again if it changed). An unregister resends
   until answered, like BYE (follow-up on `sip-proxy`). Not done: SHA-256
   digest.
6. **Call progress (E2-E4, C6).** Done on branch `sip-progress`, stacked on
   `sip-registration` (built, not yet tested on hardware). An outbound VoIP
   call (server or board to board) is quiet until 180 (local ringback) or
   18x with SDP (early media: RTP starts listen-only and the far end's audio
   plays; the 2xx then moves it if its address differs and turns sending
   on). Local ringback starts anyway after 4 s of neither. The dial-tone
   hotline ignores early media. A call that's never answered plays busy for
   486, 600 or 603 and reorder (with the off-hook alert after it) for the
   rest, instead of dial tone. On a server-numbers line, the far end hanging
   up plays reorder until hang-up, as on a DISA line (local-mode VoIP calls
   keep dial tone). VoIP events wait up to 200 ms for room in the FSM queue
   (not from the FSM's own task) and log if one is lost.
7. **Proxies and RTCP (C4, B6).** Done on branch `sip-proxy`, stacked on
   `sip-progress` (built, not yet tested on hardware). Responses echo every
   Via in order, the top one stamped with `received` and a filled-in
   `rport` (RFC 3581). The INVITE's Record-Route is echoed in our 18x and
   2xx, and each dialog keeps its route set (reversed for calls we place):
   our BYE and 2xx ACK carry Route headers, with strict routers handled
   (RFC 3261 12.2.1.1). Requests still go to the server's address (it acts
   as the outbound proxy) or the other board. RTCP on RTP's port + 1: an SR
   or RR with a report block every 5 s on average, SDES CNAME, BYE at the
   end; the far end's reports give how our audio arrives there and the
   round trip, logged when the call ends. Parsing and building are in
   `sip_util.c` and `rtp_event.c`, host-tested. Costs: about 12 KB more
   static RAM (longer saved headers, a shared 2 KB send buffer, 2 KB
   messages), 4 KB more SIP task stack, and lwIP sockets raised 16 -> 20.
   Not done: a jitter buffer and loss concealment (B6), `a=rtcp` and
   rtcp-mux, DNS SRV/NAPTR, TCP or TLS.

### Testing

- Move SIP parsing and the transaction timers into plain C (as `rtp_event.c`
  and `pt_escape.c` are) so `firmware/test/host` can cover them.
- SIPp scenarios against the board: drop the ACK, the 200 OK and the INVITE;
  send a re-INVITE that moves the media.
- Repeat the Asterisk IVR test, then again with `direct_media=yes` for B1.
