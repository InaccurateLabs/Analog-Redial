/* webui_games.inc -- Settings -> Games: phrase lists and the scavenger hunt.
 *
 * Included into webui.c (it uses that file's static page helpers: appendf,
 * html_escape, form_field, redirect_to). Every form posts to /phrases or
 * /hunt with an "op" field, so the whole tab costs two routes. Board-to-board
 * hunt rings use /hunt_ring (no sign-in: another board sends it) and
 * /hunt_audio (the clue's audio, behind a one-time token).
 */

#include "phrases.h"
#include "hunt.h"
#include "speech.h"

static char s_games_msg[220];
static bool s_games_ok;
static int  s_games_at = -1;   /* which card the message belongs to: list 0-3, 10 = hunt */

static void games_note(int at, bool ok, const char *msg)
{
    s_games_at = at;
    s_games_ok = ok;
    snprintf(s_games_msg, sizeof(s_games_msg), "%s", msg);
}

static int append_games_note(char *buf, size_t cap, int off, int at)
{
    if (s_games_at != at || !s_games_msg[0]) return off;
    char e[sizeof(s_games_msg) * 6];
    html_escape(s_games_msg, e, sizeof(e));
    off = appendf(buf, cap, off, "<p class=\"hint\" style=\"color:var(--%s)\">%s</p>",
                  s_games_ok ? "green" : "red", e);
    s_games_msg[0] = '\0';
    return off;
}

/* The running (or last) text-to-speech batch; the page reloads itself while one runs. */
static int append_speech_line(char *buf, size_t cap, int off)
{
    speech_status_t st;
    speech_status(&st);
    if (!st.what[0]) return off;
    char err[sizeof(st.error) * 6];
    html_escape(st.error, err, sizeof(err));
    if (st.running) {
        return appendf(buf, cap, off,
            "<div class=\"card wide\"><p class=\"hint\"><span class=\"pill busy\">Making audio</span> "
            "%s: %d of %d done (%d made, %d already current, %d failed). This page reloads by itself.</p>"
            "<script>setTimeout(function(){location.reload()},4000)</script></div>",
            st.what, st.done, st.total, st.made, st.skipped, st.failed);
    }
    return appendf(buf, cap, off,
        "<div class=\"card wide\"><p class=\"hint\">Audio for %s: %d made, %d already current, %d failed.%s%s</p></div>",
        st.what, st.made, st.skipped, st.failed, st.error[0] ? " Last error: " : "", err);
}

typedef struct { char *buf; size_t cap; int off; int have; } phr_page_t;

static bool phr_textarea_cb(int index, uint16_t id, const char *text, void *ctx)
{
    phr_page_t *p = ctx;
    (void)index;
    char e[PHRASE_TEXT_MAX * 6];
    html_escape(text, e, sizeof(e));
    p->off = appendf(p->buf, p->cap, p->off, "%s\n", e);
    char clip[24];
    size_t sz = 0;
    phrases_clip_name(id, clip, sizeof(clip));
    if (storage_where(clip, &sz) != STORAGE_WHERE_NONE) p->have++;
    return true;
}

static int append_phrase_list_card(char *buf, size_t cap, int off, int list, bool can_speak)
{
    phrases_info_t in;
    phrases_info(list, &in);
    char ename[PHRASES_NAME_MAX * 6];
    html_escape(in.name, ename, sizeof(ename));
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"list%d\"><h2>%s</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Dial</span><span class=\"pill %s\">%s</span></div>",
        list + 1, ename, in.code[0] ? "on" : "off", in.code[0] ? in.code : "no code yet");
    off = append_games_note(buf, cap, off, list);
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/phrases\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"list\"><input type=\"hidden\" name=\"list\" value=\"%d\">"
        "<label>Name<input type=\"text\" name=\"name\" maxlength=\"%d\" value=\"%s\"></label>"
        "<label>Dial code<input type=\"text\" name=\"code\" maxlength=\"10\" inputmode=\"numeric\" "
        "value=\"%s\" placeholder=\"e.g. 2427\"></label>"
        "<label>Order<select name=\"mode\">"
        "<option value=\"0\"%s>In order (loops back to the start)</option>"
        "<option value=\"1\"%s>Random (each phrase once before any repeats)</option>"
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>",
        list, PHRASES_NAME_MAX - 1, ename, in.code, in.random ? "" : " selected", in.random ? " selected" : "");

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/phrases\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"text\"><input type=\"hidden\" name=\"list\" value=\"%d\">"
        "<label>Phrases, one per line<textarea name=\"text\" rows=\"8\" "
        "placeholder=\"Brushing your teeth&#10;Riding a bicycle&#10;Making pancakes\">", list);
    phr_page_t pp = { buf, cap, off, 0 };
    phrases_each(list, phr_textarea_cb, &pp);
    off = pp.off;
    off = appendf(buf, cap, off,
        "</textarea><span class=\"fieldhint\">Up to %d phrases of %d characters. Saving makes the audio "
        "for new and changed lines%s.</span></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save phrases</button></div></form>",
        PHRASES_MAX, PHRASE_TEXT_MAX - 1, can_speak ? "" : " (once text-to-speech is set up)");

    char next[40] = "";
    if (!in.random && in.count > 0) snprintf(next, sizeof(next), " Next up: phrase %d.", in.pos + 1);
    off = appendf(buf, cap, off,
        "<p class=\"hint\">%d phrase%s, %d with audio.%s</p>"
        "<form method=\"POST\" action=\"/phrases\" class=\"toolbar sub\">"
        "<input type=\"hidden\" name=\"list\" value=\"%d\">"
        "<button type=\"submit\" name=\"op\" value=\"speak\"%s>Make missing audio</button>"
        "<button type=\"submit\" name=\"op\" value=\"restart\">Start over</button></form></div>",
        in.count, in.count == 1 ? "" : "s", pp.have, next, list, can_speak ? "" : " disabled");
    return off;
}

/* The phones a clue can name: this board's lines and the boards found on the network. */
typedef struct { char num[12]; char label[72]; bool self; } phone_opt_t;
#define PHONE_OPTS_MAX (2 + HOMECALL_PEERS_MAX * 2)

static int phone_options(phone_opt_t *o, int max)
{
    int n = 0, lines = board_hw_config_get().num_lines;
    bool two = lines > 1 && homecall_number(0)[0] && homecall_number(1)[0];
    for (int l = 0; l < lines && l < 2 && n < max; l++) {
        if (!homecall_number(l)[0]) continue;
        snprintf(o[n].num, sizeof(o[n].num), "%s", homecall_number(l));
        if (two) snprintf(o[n].label, sizeof(o[n].label), "This phone, line %d (%s)", l + 1, homecall_number(l));
        else snprintf(o[n].label, sizeof(o[n].label), "This phone (%s)", homecall_number(l));
        o[n++].self = true;
    }
    homecall_peer_t peers[HOMECALL_PEERS_MAX];
    size_t np = homecall_peers(peers, HOMECALL_PEERS_MAX);
    for (size_t i = 0; i < np; i++) {
        bool both = peers[i].number[0][0] && peers[i].number[1][0];
        for (int l = 0; l < 2 && n < max; l++) {
            if (!peers[i].number[l][0]) continue;
            snprintf(o[n].num, sizeof(o[n].num), "%s", peers[i].number[l]);
            if (both) snprintf(o[n].label, sizeof(o[n].label), "%.32s, line %d (%s)", peers[i].name, l + 1, peers[i].number[l]);
            else snprintf(o[n].label, sizeof(o[n].label), "%.32s (%s)", peers[i].name, peers[i].number[l]);
            o[n++].self = false;
        }
    }
    return n;
}

/* A clue's "Dial it on" (ring = false) or "Then ring" (ring = true) menu. */
static int append_phone_select(char *buf, size_t cap, int off, const char *name, const char *cur, bool ring,
                               const phone_opt_t *o, int n)
{
    off = appendf(buf, cap, off, "<select name=\"%s\">", name);
    bool found = false;
    if (ring) {
        off = appendf(buf, cap, off, "<option value=\"\"%s>Nobody</option>", cur[0] ? "" : " selected");
        found = !cur[0];
    } else {
        bool sel = !cur[0];
        found = sel;
        off = appendf(buf, cap, off, "<option value=\"\"%s>This phone</option>", sel ? " selected" : "");
    }
    for (int i = 0; i < n; i++) {
        if (!ring && o[i].self) continue;   /* "This phone" above */
        bool sel = strcmp(cur, o[i].num) == 0;
        found |= sel;
        char e[sizeof(o[i].label) * 6];
        html_escape(o[i].label, e, sizeof(e));
        off = appendf(buf, cap, off, "<option value=\"%s\"%s>%s</option>", o[i].num, sel ? " selected" : "", e);
    }
    if (!ring) {
        bool sel = strcmp(cur, "*") == 0;
        found |= sel;
        off = appendf(buf, cap, off, "<option value=\"*\"%s>Any phone in the hunt</option>", sel ? " selected" : "");
    }
    if (!found)
        off = appendf(buf, cap, off, "<option value=\"%s\" selected>%s (not on the network now)</option>", cur, cur);
    return appendf(buf, cap, off, "</select>");
}

/* The label for a number in the clue list ("garage"), or the number itself. */
static void phone_name(const char *num, const phone_opt_t *o, int n, char *out, size_t len)
{
    if (!num[0]) { snprintf(out, len, "this phone"); return; }
    if (strcmp(num, "*") == 0) { snprintf(out, len, "any phone"); return; }
    for (int i = 0; i < n; i++) {
        if (strcmp(o[i].num, num) != 0) continue;
        if (o[i].self) { snprintf(out, len, "this phone"); return; }
        snprintf(out, len, "%s", o[i].label);
        char *paren = strstr(out, " (");
        if (paren) *paren = '\0';
        return;
    }
    snprintf(out, len, "phone %s", num);
}

/* A board whose hunt was sent from another one: what happens here, read-only. */
static int append_hunt_follower(char *buf, size_t cap, int off, const char *owner, const char *owner_ip)
{
    hunt_cfg_t cfg;
    hunt_get_cfg(&cfg);
    int n = hunt_count(), prog = hunt_progress();
    char eo[32 * 6];
    html_escape(owner, eo, sizeof(eo));
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"hunt\"><h2>Scavenger hunt</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Hunt</span><span class=\"pill %s\">%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">Found so far</span><span>%s%d of %d</span></div>",
        cfg.enabled ? "on" : "off", cfg.enabled ? "On" : "Off", prog < 0 ? "not started, " : "clue ", prog + 1, n);
    off = append_games_note(buf, cap, off, 10);
    off = appendf(buf, cap, off,
        "<p class=\"hint\">This phone is part of a scavenger hunt set up on <b>%s</b>. To change the hunt, "
        "<a href=\"http://%s/settings?tab=games#hunt\">open it on %s</a>, then press <b>Send to the other "
        "phones</b> there.</p><ul class=\"dial-summary-list\">", eo, owner_ip, eo);
    int shown = 0;
    for (int i = 0; i < n; i++) {
        hunt_clue_t c, prev = { 0 };
        if (!hunt_clue(i, &c)) continue;
        bool rung = i > 0 && hunt_clue(i - 1, &prev) && prev.ring[0] &&
                    (strcmp(prev.ring, homecall_number(0)) == 0 || strcmp(prev.ring, homecall_number(1)) == 0);
        if (hunt_clue_here(i) && c.code[0]) {
            off = appendf(buf, cap, off, "<li>Clue %d: dial <code>%s</code> here</li>", i + 1, c.code);
            shown++;
        }
        if (rung) {
            off = appendf(buf, cap, off, "<li>Clue %d: this phone rings with it, after clue %d</li>", i + 1, i);
            shown++;
        }
    }
    if (!shown) off = appendf(buf, cap, off, "<li>No clue is dialled on, or rings, this phone.</li>");
    return appendf(buf, cap, off,
        "</ul><form method=\"POST\" action=\"/hunt\" class=\"toolbar sub\">"
        "<button type=\"submit\" name=\"op\" value=\"reset\">Start over now (every phone)</button>"
        "<button type=\"submit\" name=\"op\" value=\"clear\" onclick=\"return confirm('Leave the hunt from %s? "
        "This phone forgets it until it is sent again.')\">Leave this hunt</button></form></div>", eo);
}

/* Which phones are in the hunt, and the button that sends it to them. */
static int append_hunt_phones_card(char *buf, size_t cap, int off)
{
    hunt_peer_t p[HUNT_PEERS_MAX];
    int n = hunt_peers(p, HUNT_PEERS_MAX);
    off = appendf(buf, cap, off, "<div class=\"card\" id=\"huntphones\"><h2>Phones in this hunt</h2>");
    if (n == 0) {
        return appendf(buf, cap, off,
            "<p class=\"hint\">Just this one. To spread the hunt over several phones, pick another phone under "
            "<b>Dial it on</b> or <b>Then ring</b> in a clue, then send the hunt to it from here. Every phone "
            "needs firmware with the scavenger hunt and must be on the same network.</p></div>");
    }
    off = appendf(buf, cap, off, "<table class=\"variant-table\"><tr><th>Phone</th><th>Last send</th></tr>");
    for (int i = 0; i < n; i++) {
        char en[32 * 6], em[sizeof(p[i].msg) * 6];
        html_escape(p[i].name[0] ? p[i].name : p[i].number, en, sizeof(en));
        html_escape(p[i].msg, em, sizeof(em));
        const char *color = p[i].state == HUNT_PEER_OK ? "green" : p[i].state == HUNT_PEER_FAILED ? "red" : "muted";
        if (p[i].ip[0])
            off = appendf(buf, cap, off, "<tr><td><a href=\"http://%s/settings?tab=games#hunt\">%s</a> (%s)</td>",
                          p[i].ip, en, p[i].number);
        else
            off = appendf(buf, cap, off, "<tr><td>%s (%s)</td>", en, p[i].number);
        off = appendf(buf, cap, off, "<td style=\"color:var(--%s)\">%s</td></tr>", color,
                      p[i].state == HUNT_PEER_NONE ? (p[i].ip[0] ? "not sent yet" : "not found on the network") : em);
    }
    bool unsent = hunt_unsent();
    return appendf(buf, cap, off,
        "</table>%s"
        "<form method=\"POST\" action=\"/hunt\" class=\"toolbar sub\">"
        "<button type=\"submit\" name=\"op\" value=\"send\" class=\"primary\">Send to the other phones</button>"
        "<a class=\"button\" href=\"/settings?tab=games#huntphones\">Refresh</a></form>"
        "<p class=\"hint\">Each phone gets the whole hunt and the audio of the clues it plays. Progress is "
        "shared from then on: a clue found on one phone counts on all of them, and turning the hunt on or "
        "off here does the same there. Change clues here only, then send again.</p></div>",
        unsent ? "<p class=\"hint\" style=\"color:var(--amber)\">Changed since it was last sent.</p>" : "");
}

static int append_hunt_cards(char *buf, size_t cap, int off, bool can_speak)
{
    char owner[32], owner_ip[16];
    if (hunt_follower(owner, sizeof(owner), owner_ip, sizeof(owner_ip)))
        return append_hunt_follower(buf, cap, off, owner, owner_ip);
    hunt_cfg_t cfg;
    hunt_get_cfg(&cfg);
    int n = hunt_count();
    char rep[200], erep[200 * 6];
    hunt_repeat_text(rep, sizeof(rep));
    html_escape(rep, erep, sizeof(erep));
    int prog = hunt_progress();

    char progress[96];
    if (prog < 0) snprintf(progress, sizeof(progress), "not started");
    else {
        int64_t ts = hunt_progress_time();
        long mins = ts > 0 && time(NULL) > 1700000000 ? (long)((time(NULL) - ts) / 60) : -1;
        if (mins >= 0 && mins < 120) snprintf(progress, sizeof(progress), "clue %d of %d, %ld min ago", prog + 1, n, mins);
        else if (mins >= 0) snprintf(progress, sizeof(progress), "clue %d of %d, %ld h ago", prog + 1, n, mins / 60);
        else snprintf(progress, sizeof(progress), "clue %d of %d", prog + 1, n);
    }

    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"hunt\"><h2>Scavenger hunt</h2>"
        "<div class=\"statusrow\"><span class=\"label\">Hunt</span><span class=\"pill %s\">%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">Found so far</span><span>%s</span></div>",
        cfg.enabled ? "on" : "off", cfg.enabled ? "On" : "Off", progress);
    off = append_games_note(buf, cap, off, 10);
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/hunt\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"cfg\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s> Hunt on (its numbers answer while it's on)</label>"
        "<label><input type=\"checkbox\" name=\"order\" value=\"1\"%s> Clues in order: a clue's number only works "
        "once the one before it has been heard</label>"
        "<label>Start over after this many hours without a new clue (0 = never)"
        "<input type=\"number\" name=\"timeout\" min=\"0\" max=\"720\" value=\"%u\"></label>"
        "<label>Seconds before a phone rings with the next clue"
        "<input type=\"number\" name=\"delay\" min=\"0\" max=\"3600\" value=\"%u\"></label>"
        "<label><input type=\"checkbox\" name=\"repeat\" value=\"1\"%s> Offer a repeat: each clue ends with "
        "the sentence below, and dialling 2 within 5 seconds plays the clue again</label>"
        "<label>Repeat sentence<input type=\"text\" name=\"reptext\" maxlength=\"199\" value=\"%s\"></label>"
        "<label>Number to hear the last clue again, any time (optional)<input type=\"text\" name=\"replay\" "
        "maxlength=\"10\" inputmode=\"numeric\" value=\"%s\" placeholder=\"e.g. 737\"></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>"
        "<form method=\"POST\" action=\"/hunt\" class=\"toolbar sub\">"
        "<button type=\"submit\" name=\"op\" value=\"reset\">Start over now</button>"
        "<button type=\"submit\" name=\"op\" value=\"speak\"%s>Make missing audio</button>"
        "<button type=\"submit\" name=\"op\" value=\"clear\" onclick=\"return confirm('Delete every clue?')\">"
        "Delete all clues</button></form>"
        "<p class=\"hint\">How to set one up, with examples: "
        "<a href=\"https://github.com/InaccurateLabs/Analog-Redial/blob/main/docs/scavenger-hunt.md\" "
        "target=\"_blank\" rel=\"noopener\">the scavenger hunt guide</a>.</p></div>",
        cfg.enabled ? " checked" : "", cfg.in_order ? " checked" : "",
        (unsigned)cfg.timeout_h, (unsigned)cfg.ring_delay_s,
        cfg.repeat_offer ? " checked" : "", erep, cfg.replay_code, can_speak ? "" : " disabled");

    char wrong[200], ew[200 * 6];
    hunt_wrong_text(wrong, sizeof(wrong));
    html_escape(wrong, ew, sizeof(ew));
    off = appendf(buf, cap, off,
        "<div class=\"card\"><h2>Wrong answer</h2>"
        "<form method=\"POST\" action=\"/hunt\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"wrong\">"
        "<label>What a wrong number says while the hunt is on"
        "<textarea name=\"text\" rows=\"3\" maxlength=\"199\" placeholder=\"That's not it. Think again, and dial "
        "your answer.\">%s</textarea><span class=\"fieldhint\">Blank: the usual wrong-number message. Also "
        "plays when a clue's number is dialled before its turn.</span></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form></div>", ew);

    off = append_hunt_phones_card(buf, cap, off);
    phone_opt_t *po = malloc(sizeof(phone_opt_t) * PHONE_OPTS_MAX);
    int npo = po ? phone_options(po, PHONE_OPTS_MAX) : 0;
    off = appendf(buf, cap, off, "<div class=\"card wide\"><h2>Clues</h2>"
        "<p class=\"hint\">Each clue is reached by dialling its number on the phone picked under <b>Dial it "
        "on</b>, or by a phone ringing after the clue before it (pick that phone under <b>Then ring</b> on that "
        "one). Use 0 as the first clue's number to take over the operator while the hunt is on.</p>");
    for (int i = 0; i < n; i++) {
        hunt_clue_t c;
        char text[HUNT_TEXT_MAX], et[HUNT_TEXT_MAX * 6];
        if (!hunt_clue(i, &c) || !hunt_clue_text(i, text, sizeof(text))) continue;
        html_escape(text, et, sizeof(et));
        hunt_clue_t prev = { 0 };
        bool by_ring = i > 0 && hunt_clue(i - 1, &prev) && prev.ring[0];
        char how[160], where[48], rung[48];
        phone_name(c.at, po, npo, where, sizeof(where));
        phone_name(prev.ring, po, npo, rung, sizeof(rung));
        if (c.code[0] && by_ring) snprintf(how, sizeof(how), "dial %s on %s, or %s rings after clue %d", c.code, where, rung, i);
        else if (c.code[0]) snprintf(how, sizeof(how), "dial %s on %s", c.code, where);
        else if (by_ring) snprintf(how, sizeof(how), "%s rings after clue %d", rung, i);
        else snprintf(how, sizeof(how), "can't be reached: give it a number");
        char clip[24];
        size_t sz = 0;
        hunt_clip_name(c.id, clip, sizeof(clip));
        bool audio = storage_where(clip, &sz) != STORAGE_WHERE_NONE;
        char eh[sizeof(how) * 6];
        html_escape(how, eh, sizeof(eh));
        off = appendf(buf, cap, off,
            "<fieldset class=\"settings-form\" style=\"margin:10px 0\"><legend>Clue %d: %s%s</legend>"
            "<form method=\"POST\" action=\"/hunt\">"
            "<input type=\"hidden\" name=\"i\" value=\"%d\">"
            "<div class=\"grid2\"><label>Number to dial (optional)<input type=\"text\" name=\"code\" maxlength=\"10\" "
            "inputmode=\"numeric\" value=\"%s\"></label><label>Dial it on",
            i + 1, eh, audio ? "" : " (no audio yet)", i, c.code);
        off = append_phone_select(buf, cap, off, "at", c.at, false, po, npo);
        off = appendf(buf, cap, off, "</label></div><label>Then ring this phone with clue %d (optional)", i + 2);
        off = append_phone_select(buf, cap, off, "ring", c.ring, true, po, npo);
        off = appendf(buf, cap, off, "</label>"
            "<label>The clue says<textarea name=\"text\" rows=\"3\" maxlength=\"%d\">%s</textarea></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" name=\"op\" value=\"clue\" class=\"primary\">Save</button>"
            "<button type=\"submit\" name=\"op\" value=\"up\"%s>Move up</button>"
            "<button type=\"submit\" name=\"op\" value=\"down\"%s>Move down</button>"
            "<button type=\"submit\" name=\"op\" value=\"del\" onclick=\"return confirm('Delete clue %d?')\">Delete</button>"
            "</div></form></fieldset>",
            HUNT_TEXT_MAX - 1, et, i == 0 ? " disabled" : "", i == n - 1 ? " disabled" : "", i + 1);
    }
    if (n < HUNT_CLUES_MAX) {
        off = appendf(buf, cap, off,
            "<fieldset class=\"settings-form\" style=\"margin:10px 0\"><legend>New clue %d</legend>"
            "<form method=\"POST\" action=\"/hunt\">"
            "<input type=\"hidden\" name=\"op\" value=\"clue\"><input type=\"hidden\" name=\"i\" value=\"-1\">"
            "<div class=\"grid2\"><label>Number to dial (optional)<input type=\"text\" name=\"code\" maxlength=\"10\" inputmode=\"numeric\" "
            "placeholder=\"%s\"></label><label>Dial it on",
            n + 1, n == 0 ? "0" : "the answer to the clue before");
        off = append_phone_select(buf, cap, off, "at", "", false, po, npo);
        off = appendf(buf, cap, off, "</label></div><label>Then ring this phone with the next clue (optional)");
        off = append_phone_select(buf, cap, off, "ring", "", true, po, npo);
        off = appendf(buf, cap, off, "</label>"
            "<label>The clue says<textarea name=\"text\" rows=\"3\" maxlength=\"%d\" placeholder=\"%s\"></textarea></label>"
            "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Add clue</button></div></form></fieldset>",
            HUNT_TEXT_MAX - 1, n == 0 ? "This is the operator. For your first clue: what year did Elvis Presley die? "
                                        "Dial the year." : "");
    }
    free(po);
    return appendf(buf, cap, off, "</div>");
}

static int append_games_tab(char *buf, size_t cap, int off)
{
    char why[200];
    bool can_speak = speech_available(why, sizeof(why));
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><p class=\"hint\">Phrase lists: dial a list's code and hear its next phrase "
        "(charades, fortunes, compliments). The scavenger hunt: clues that lead from one number, or one phone, "
        "to the next. The phone speaks everything in your VoIP server's voice.</p>");
    if (!can_speak) {
        char e[sizeof(why) * 6];
        html_escape(why, e, sizeof(e));
        off = appendf(buf, cap, off, "<p class=\"hint\" style=\"color:var(--red)\">%s</p>", e);
    }
    off = appendf(buf, cap, off, "</div>");
    off = append_speech_line(buf, cap, off);
    for (int l = 0; l < PHRASES_LISTS; l++) off = append_phrase_list_card(buf, cap, off, l, can_speak);
    off = append_hunt_cards(buf, cap, off, can_speak);
    return off;
}

/* ---- handlers ---- */

/* Reads a form body of up to `max` bytes into a fresh allocation (NULL: answered already). */
static char *read_big_form(httpd_req_t *req, size_t max)
{
    if (req->content_len == 0 || req->content_len > max) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, req->content_len ? "Too much text for one list" : "Empty form");
        return NULL;
    }
    char *body = malloc(req->content_len + 1);
    if (!body) { httpd_resp_send_500(req); return NULL; }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) { free(body); httpd_resp_send_500(req); return NULL; }
        got += (size_t)r;
    }
    body[got] = '\0';
    return body;
}

#define PHRASES_FORM_MAX (24 * 1024)

/* POST /phrases -- op = list (name, code, mode) | text | speak | restart; list = 0-3. */
static esp_err_t phrases_handler(httpd_req_t *req)
{
    char *body = read_big_form(req, PHRASES_FORM_MAX);
    if (!body) return ESP_OK;
    char op[12] = {0}, ls[4] = {0}, msg[160];
    form_field(body, "op", op, sizeof(op));
    form_field(body, "list", ls, sizeof(ls));
    int list = atoi(ls);
    if (list < 0 || list >= PHRASES_LISTS) list = 0;
    if (strcmp(op, "list") == 0) {
        char name[PHRASES_NAME_MAX] = {0}, code[16] = {0}, mode[4] = {0};
        form_field(body, "name", name, sizeof(name));
        form_field(body, "code", code, sizeof(code));
        form_field(body, "mode", mode, sizeof(mode));
        esp_err_t e = phrases_set_list(list, name, code, mode[0] == '1', msg, sizeof(msg));
        games_note(list, e == ESP_OK, msg);
    } else if (strcmp(op, "text") == 0) {
        size_t tl = strlen(body) + 1;
        char *text = malloc(tl);
        if (text) {
            form_field(body, "text", text, tl);
            esp_err_t e = phrases_set_text(list, text, msg, sizeof(msg));
            free(text);
            if (e == ESP_OK && speech_available(NULL, 0) && phrases_speak(list) == ESP_OK)
                strlcat(msg, ": making the audio", sizeof(msg));
            games_note(list, e == ESP_OK, msg);
        } else {
            games_note(list, false, "Out of memory");
        }
    } else if (strcmp(op, "speak") == 0) {
        esp_err_t e = phrases_speak(list);
        games_note(list, e == ESP_OK, e == ESP_OK ? "Making the audio"
                   : e == ESP_ERR_INVALID_STATE ? "Already making audio: try again when it's done"
                   : e == ESP_ERR_NOT_FOUND ? "No phrases yet" : "Couldn't start");
    } else if (strcmp(op, "restart") == 0) {
        phrases_restart(list);
        games_note(list, true, "Back to the start");
    }
    free(body);
    char loc[48];
    snprintf(loc, sizeof(loc), "/settings?tab=games#list%d", list + 1);
    return redirect_to(req, loc);
}

/* POST /hunt -- op = cfg | clue | up | down | del | wrong | speak | reset. */
static esp_err_t hunt_handler(httpd_req_t *req)
{
    char *body = read_big_form(req, 4096);
    if (!body) return ESP_OK;
    char op[12] = {0}, is[8] = {0}, msg[160] = "Saved";
    form_field(body, "op", op, sizeof(op));
    form_field(body, "i", is, sizeof(is));
    int i = atoi(is);
    bool ok = true;
    char owner[32];
    if (hunt_follower(owner, sizeof(owner), NULL, 0) && strcmp(op, "reset") != 0 && strcmp(op, "clear") != 0) {
        snprintf(msg, sizeof(msg), "This hunt is set up on %s: change it there", owner);
        ok = false;
        op[0] = '\0';
    }
    if (strcmp(op, "cfg") == 0) {
        char en[4] = {0}, order[4] = {0}, tmo[8] = {0}, delay[8] = {0}, rp[4] = {0}, reptext[200] = {0};
        form_field(body, "enabled", en, sizeof(en));
        form_field(body, "order", order, sizeof(order));
        form_field(body, "timeout", tmo, sizeof(tmo));
        form_field(body, "delay", delay, sizeof(delay));
        form_field(body, "repeat", rp, sizeof(rp));
        form_field(body, "reptext", reptext, sizeof(reptext));
        hunt_cfg_t c = { .enabled = en[0] == '1', .in_order = order[0] == '1',
                         .timeout_h = (uint16_t)atoi(tmo), .ring_delay_s = (uint16_t)atoi(delay),
                         .repeat_offer = rp[0] == '1' };
        form_field(body, "replay", c.replay_code, sizeof(c.replay_code));
        hunt_cfg_t before;
        hunt_get_cfg(&before);
        char old_rep[200];
        hunt_repeat_text(old_rep, sizeof(old_rep));
        ok = hunt_set_cfg(&c, msg, sizeof(msg)) == ESP_OK;
        if (ok) {
            hunt_set_repeat_text(reptext);
            char now_rep[200];
            hunt_repeat_text(now_rep, sizeof(now_rep));
            /* The repeat sentence is part of every clue's audio: remake it when it changes. */
            if ((before.repeat_offer != c.repeat_offer || strcmp(old_rep, now_rep) != 0) &&
                hunt_count() > 0 && speech_available(NULL, 0) && hunt_speak() == ESP_OK)
                strlcat(msg, ": remaking the clues' audio", sizeof(msg));
        }
    } else if (strcmp(op, "clue") == 0) {
        char code[16] = {0}, ring[16] = {0}, at[16] = {0}, text[HUNT_TEXT_MAX] = {0};
        form_field(body, "code", code, sizeof(code));
        form_field(body, "ring", ring, sizeof(ring));
        form_field(body, "at", at, sizeof(at));
        form_field(body, "text", text, sizeof(text));
        ok = hunt_set_clue(i, code, ring, at, text, msg, sizeof(msg)) == ESP_OK;
        if (ok && speech_available(NULL, 0) && hunt_speak() == ESP_OK) strlcat(msg, ": making the audio", sizeof(msg));
    } else if (strcmp(op, "up") == 0 || strcmp(op, "down") == 0) {
        ok = hunt_move_clue(i, op[0] == 'u' ? -1 : 1) == ESP_OK;
        snprintf(msg, sizeof(msg), ok ? "Moved" : "Can't move that clue");
    } else if (strcmp(op, "del") == 0) {
        ok = hunt_delete_clue(i) == ESP_OK;
        snprintf(msg, sizeof(msg), ok ? "Deleted" : "No such clue");
    } else if (strcmp(op, "wrong") == 0) {
        char text[200] = {0};
        form_field(body, "text", text, sizeof(text));
        hunt_set_wrong_text(text);
        if (text[0] && speech_available(NULL, 0) && hunt_speak() == ESP_OK) strlcat(msg, ": making the audio", sizeof(msg));
    } else if (strcmp(op, "speak") == 0) {
        esp_err_t e = hunt_speak();
        ok = e == ESP_OK;
        snprintf(msg, sizeof(msg), ok ? "Making the audio" : e == ESP_ERR_INVALID_STATE
                 ? "Already making audio: try again when it's done" : "Couldn't start");
    } else if (strcmp(op, "reset") == 0) {
        hunt_reset();
        snprintf(msg, sizeof(msg), "Back to the first clue");
    } else if (strcmp(op, "send") == 0) {
        ok = hunt_send(msg, sizeof(msg)) == ESP_OK;
        free(body);
        games_note(10, ok, msg);
        return redirect_to(req, "/settings?tab=games#huntphones");
    } else if (strcmp(op, "clear") == 0) {
        bool was_follower = hunt_follower(NULL, 0, NULL, 0);
        hunt_clear();
        snprintf(msg, sizeof(msg), was_follower ? "Left the hunt" : "Every clue deleted");
    }
    free(body);
    games_note(10, ok, msg);
    return redirect_to(req, "/settings?tab=games#hunt");
}

/* The IPv4 address a request came from ("" if it isn't one). */
static bool peer_ipv4_str(httpd_req_t *req, char *out, size_t len)
{
    out[0] = '\0';
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_in6 peer = {0};
    socklen_t pl = sizeof(peer);
    if (fd < 0 || getpeername(fd, (struct sockaddr *)&peer, &pl) != 0 || peer.sin6_family != AF_INET6) return false;
    const uint8_t *b = peer.sin6_addr.s6_addr;
    static const uint8_t v4map[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    if (memcmp(b, v4map, sizeof(v4map)) != 0) return false;
    snprintf(out, len, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
    return true;
}

/* POST /hunt_ring -- from another board: n = this board's number, d = delay, t = token.
 * No sign-in (boards trust the local network, as for board-to-board calls). */
static esp_err_t hunt_ring_handler(httpd_req_t *req)
{
    char body[160], n[16] = {0}, d[8] = {0}, t[24] = {0}, sz[12] = {0}, r[4] = {0}, ip[16];
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "r", r, sizeof(r));
    form_field(body, "n", n, sizeof(n));
    form_field(body, "d", d, sizeof(d));
    form_field(body, "t", t, sizeof(t));
    form_field(body, "s", sz, sizeof(sz));
    for (char *p = t; *p; p++) if (!isxdigit((unsigned char)*p)) { *t = '\0'; break; }
    if (!t[0] || !peer_ipv4_str(req, ip, sizeof(ip))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
        return ESP_OK;
    }
    esp_err_t e = hunt_accept_ring(ip, t, n, atoi(d), (size_t)strtoul(sz, NULL, 10), r[0] == '1');
    if (e == ESP_ERR_NOT_FOUND) { httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no line has that number"); return ESP_OK; }
    if (e != ESP_OK) { httpd_resp_send_500(req); return ESP_OK; }
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* GET /hunt_audio?t=token -- the clue another board was asked to ring with. */
static esp_err_t hunt_audio_handler(httpd_req_t *req)
{
    char q[64] = {0}, t[24] = {0}, clip[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "t", t, sizeof(t)) != ESP_OK || !hunt_token_clip(t, clip, sizeof(clip))) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "unknown or expired");
        return ESP_OK;
    }
    storage_reader_t r;
    if (storage_read_open(clip, &r) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no audio for that clue yet");
        return ESP_OK;
    }
    size_t size = storage_read_size(&r);
    char *chunk = malloc(2048);
    if (!chunk) { storage_read_close(&r); httpd_resp_send_500(req); return ESP_OK; }
    (void)size;   /* sent chunked: the asking board was told the size with the ring request */
    httpd_resp_set_type(req, "audio/wav");
    size_t n;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && (n = storage_read_chunk(&r, chunk, 2048)) > 0) {
        err = httpd_resp_send_chunk(req, chunk, n);
        g_webui_progress++;
    }
    if (err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    storage_read_close(&r);
    free(chunk);
    return ESP_OK;
}

/* POST /hunt_peer -- from another board in the hunt (no sign-in, like /hunt_ring):
 *   op=sync&t=token              that board is sending its hunt: fetch it
 *   op=progress&h=&e=&p=&en=     how far the hunt has got
 *   op=synced&ok=&m=             a board this one sent the hunt to says how it went */
static esp_err_t hunt_peer_handler(httpd_req_t *req)
{
    char body[200], op[12] = {0}, ip[16];
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "op", op, sizeof(op));
    if (!peer_ipv4_str(req, ip, sizeof(ip))) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "IPv4 only"); return ESP_OK; }
    if (strcmp(op, "sync") == 0) {
        char t[24] = {0};
        form_field(body, "t", t, sizeof(t));
        for (char *p = t; *p; p++) if (!isxdigit((unsigned char)*p)) { *t = '\0'; break; }
        if (!t[0]) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no token"); return ESP_OK; }
        esp_err_t e = hunt_accept_sync(ip, t);
        if (e == ESP_ERR_INVALID_STATE) {
            httpd_resp_set_status(req, "409 Conflict");
            httpd_resp_sendstr(req, "this phone has a hunt of its own\n");
            return ESP_OK;
        }
        if (e != ESP_OK) { httpd_resp_send_500(req); return ESP_OK; }
    } else if (strcmp(op, "progress") == 0) {
        char h[12] = {0}, e[12] = {0}, pr[8] = {0}, en[4] = {0};
        form_field(body, "h", h, sizeof(h));
        form_field(body, "e", e, sizeof(e));
        form_field(body, "p", pr, sizeof(pr));
        form_field(body, "en", en, sizeof(en));
        if (hunt_peer_progress(ip, strtoul(h, NULL, 10), strtoul(e, NULL, 10), atoi(pr), en[0] == '1') != ESP_OK) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not in that hunt");
            return ESP_OK;
        }
    } else if (strcmp(op, "synced") == 0) {
        char ok[4] = {0}, m[80] = {0};
        form_field(body, "ok", ok, sizeof(ok));
        form_field(body, "m", m, sizeof(m));
        hunt_sync_report(ip, ok[0] == '1', m);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown op");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "ok\n");
    return ESP_OK;
}

/* GET /hunt_export?t=token[&id=N] -- the hunt as text, or one clue's audio
 * (id 0: the wrong-answer message), for a board this one is sending it to. */
static esp_err_t hunt_export_handler(httpd_req_t *req)
{
    char q[80] = {0}, t[24] = {0}, id[8] = {0}, what[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "t", t, sizeof(t)) != ESP_OK || !hunt_token_clip(t, what, sizeof(what)) ||
        strcmp(what, "*") != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "unknown or expired");
        return ESP_OK;
    }
    char *chunk = malloc(2048);
    if (!chunk) { httpd_resp_send_500(req); return ESP_OK; }
    esp_err_t err = ESP_OK;
    if (httpd_query_key_value(q, "id", id, sizeof(id)) != ESP_OK) {
        httpd_resp_set_type(req, "text/plain");
        for (int k = 0; err == ESP_OK && hunt_export_line(k, chunk, 2048); k++)
            err = httpd_resp_send_chunk(req, chunk, strlen(chunk));
    } else {
        char clip[32];
        storage_reader_t r;
        if (!hunt_export_clip((unsigned)atoi(id), clip, sizeof(clip)) || storage_read_open(clip, &r) != ESP_OK) {
            free(chunk);
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such clue");
            return ESP_OK;
        }
        httpd_resp_set_type(req, "audio/wav");
        size_t n;
        while (err == ESP_OK && (n = storage_read_chunk(&r, chunk, 2048)) > 0) {
            err = httpd_resp_send_chunk(req, chunk, n);
            g_webui_progress++;
        }
        storage_read_close(&r);
    }
    if (err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    free(chunk);
    return ESP_OK;
}

/* POST /nowifi_tone -- enabled=1 or nothing. */
static esp_err_t nowifi_tone_handler(httpd_req_t *req)
{
    char body[64], en[4] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "enabled", en, sizeof(en));
    board_nowifi_tone_set(en[0] == '1');
    return redirect_to(req, "/settings?tab=phone");
}

/* POST /wifi_ap_lock -- enabled=1: stay on the access point in use now (wifi.h). */
static esp_err_t wifi_ap_lock_handler(httpd_req_t *req)
{
    char body[64], en[4] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "enabled", en, sizeof(en));
    esp_err_t e = wifi_ap_lock_set(en[0] == '1');
    if (e == ESP_OK) activity_log(en[0] == '1' ? "Wi-Fi: staying on this access point" : "Wi-Fi: any access point again");
    return redirect_to(req, "/settings?tab=general");
}
