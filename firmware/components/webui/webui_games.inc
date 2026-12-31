/* webui_games.inc -- Settings -> Phrase lists and Scavenger hunt (two tabs).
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
static int  s_games_at = -1;   /* which card the message belongs to: list 0-3, 10 = hunt, 11 = its steps */

/* Steps a "Save all" refused: what was typed comes back in the same box, with the reason beside it.
 * Allocated only when something was refused, freed once the page has shown them. */
typedef struct draft {
    struct draft *next;
    int  i;              /* the step's index, -1 the new-step box */
    hunt_clue_t c;       /* phone, ring, code, delay_s, rings, answer as typed */
    bool question;
    char text[HUNT_TEXT_MAX], right[HUNT_TEXT_MAX], msg[160];
} draft_t;
static draft_t *s_drafts;

static const draft_t *find_draft(int i)
{
    for (const draft_t *d = s_drafts; d; d = d->next) if (d->i == i) return d;
    return NULL;
}

static void free_drafts(void)
{
    while (s_drafts) { draft_t *n = s_drafts->next; free(s_drafts); s_drafts = n; }
}

static int append_draft_note(char *buf, size_t cap, int off, const draft_t *d)
{
    if (!d) return off;
    char e[sizeof(d->msg) * 6];
    html_escape(d->msg, e, sizeof(e));
    return appendf(buf, cap, off, "<p class=\"hint\" style=\"color:var(--red)\"><b>Not saved:</b> %s</p>", e);
}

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
    bool builtin = phrases_is_builtin(list);
    off = appendf(buf, cap, off,
        "<div class=\"card\" id=\"list%d\"><h2>List %d "
        "<details class=\"info\"><summary title=\"How to use this list\" aria-label=\"How to use this list\">&#9432;</summary>"
        "<div class=\"info-body\"><p>%s</p>"
        "<p>Dial the list's code and the phone speaks its next phrase. Type one phrase per line. "
        "<b>In order</b> goes down the list and starts again; <b>Random</b> plays every phrase once before any repeats.</p>"
        "<p>Ideas: fortunes, a magic 8-ball (ask a yes/no question, dial, hear the answer), charades, compliments, "
        "words of encouragement, jokes, &ldquo;would you rather&rdquo; questions, conversation starters, "
        "who does the dishes tonight, wake-up or bedtime messages, quiz questions to answer at the table.</p></div></details></h2>"
        "<div class=\"statusrow\"><span class=\"label\">Dial</span><span class=\"pill %s\">%s</span></div>",
        list + 1, list + 1,
        list == 0 ? "Starts with the magic 8-ball's twenty answers, played at random: dial, ask a question, hear the answer."
                  : "Starts with three sample fortunes. Replace them with your own.",
        in.code[0] ? "on" : "off", in.code[0] ? in.code : "no code yet");
    off = append_games_note(buf, cap, off, list);
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/phrases\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"list\"><input type=\"hidden\" name=\"list\" value=\"%d\">"
        "<label>Dial code<input type=\"text\" name=\"code\" maxlength=\"10\" inputmode=\"numeric\" "
        "value=\"%s\" placeholder=\"e.g. 2427\"></label>"
        "<label>Order<select name=\"mode\">"
        "<option value=\"0\"%s>In order (loops back to the start)</option>"
        "<option value=\"1\"%s>Random (each phrase once before any repeats)</option>"
        "</select></label>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save</button></div></form>",
        list, in.code, in.random ? "" : " selected", in.random ? " selected" : "");

    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/phrases\" class=\"settings-form\">"
        "<input type=\"hidden\" name=\"op\" value=\"text\"><input type=\"hidden\" name=\"list\" value=\"%d\">"
        "<label>Phrases, one per line<textarea name=\"text\" id=\"phr%d\" rows=\"8\"%s "
        "placeholder=\"Brushing your teeth&#10;Riding a bicycle&#10;Making pancakes\">", list, list,
        builtin ? " data-trv=\"lines\"" : "");   /* unchanged: the page shows it in its own language */
    phr_page_t pp = { buf, cap, off, 0 };
    phrases_each(list, phr_textarea_cb, &pp);
    off = pp.off;
    off = appendf(buf, cap, off,
        "</textarea><span class=\"fieldhint\">Up to %d phrases of %d characters. Saving makes the audio "
        "for new and changed lines%s.</span></label>"
        "<p class=\"hint\" id=\"phn%d\" hidden>These are the built-in phrases in your language. Press Save phrases to use them.</p>"
        "<div class=\"toolbar sub\"><button type=\"submit\" class=\"primary\">Save phrases</button>"
        "<button type=\"button\" title=\"Puts the list this board came with in the box above, in the language of this page. "
        "Nothing changes until you save.\" onclick=\"document.getElementById('phr%d').value=document.getElementById('phd%d').value\">"
        "Built-in phrases</button></div>"
        "<textarea id=\"phd%d\" data-trv=\"lines\" hidden>%s</textarea></form>",
        PHRASES_MAX, PHRASE_TEXT_MAX - 1, can_speak ? "" : " (once text-to-speech is set up)", list, list, list, list,
        phrases_builtin(list));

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

/* A step's "wait before it rings": a number and seconds or minutes. Blank = HUNT_RING_WAIT_DEFAULT. */
static int append_delay_field(char *buf, size_t cap, int off, const char *pre, unsigned delay_s)
{
    char val[16] = "";
    bool mins = false;
    if (delay_s != HUNT_DELAY_DEFAULT) {
        mins = delay_s > 0 && delay_s % 60 == 0;
        snprintf(val, sizeof(val), "%u", mins ? delay_s / 60 : delay_s);
    }
    return appendf(buf, cap, off,
        "<label>Wait<span style=\"display:flex;gap:8px\">"
        "<input type=\"number\" name=\"%sdval\" min=\"0\" step=\"any\" value=\"%s\" placeholder=\"%u\" style=\"width:7.5em\">"
        "<select name=\"%sdunit\" style=\"width:auto\"><option value=\"s\"%s>seconds</option><option value=\"m\"%s>minutes</option></select>"
        "</span></label>",
        pre, val, (unsigned)HUNT_RING_WAIT_DEFAULT, pre, mins ? "" : " selected", mins ? " selected" : "");
}

/* The phones a clue can name: this board's lines and the boards found on the network. */
typedef struct { char num[12]; char label[72]; bool self; } phone_opt_t;
#define PHONE_OPTS_MAX (2 + HOMECALL_PEERS_MAX * 2)

/* Everything on the hunt page that has a big local buffer is NOINLINE: the size-optimized build otherwise merges them
 * all into one 9 KB stack frame, on top of the Settings page's own 5.6 KB. That overflowed the web server's 16 KB
 * stack and restarted the board whenever the page was opened (v1.6.0-beta.5, 2026-12-26). */
#define NOINLINE __attribute__((noinline))

static NOINLINE int phone_options(phone_opt_t *o, int max)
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
static NOINLINE int append_phone_select(char *buf, size_t cap, int off, const char *name, const char *cur, bool ring,
                               const phone_opt_t *o, int n)
{
    off = appendf(buf, cap, off, "<select name=\"%s\">", name);
    bool found = false;
    if (ring) {
        off = appendf(buf, cap, off, "<option value=\"\"%s>Nobody</option>", cur[0] ? "" : " selected");
        found = !cur[0];
    } else {
        bool sel = !cur[0];
        found |= sel;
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
static NOINLINE int append_hunt_follower(char *buf, size_t cap, int off, const char *owner, const char *owner_ip)
{
    hunt_cfg_t cfg;
    hunt_get_cfg(&cfg);
    int n = hunt_count(), prog = hunt_progress();
    char eo[32 * 6];
    html_escape(owner, eo, sizeof(eo));
    off = appendf(buf, cap, off,
        "<div class=\"card wide\" id=\"hunt\"><h2>Scavenger hunt <span class=\"pill busy\">Beta</span></h2>"
        "<div class=\"statusrow\"><span class=\"label\">Hunt</span><span class=\"pill %s\">%s</span></div>"
        "<div class=\"statusrow\"><span class=\"label\">Found so far</span><span>%s%d of %d</span></div>",
        cfg.enabled ? "on" : "off", cfg.enabled ? "On" : "Off", prog < 0 ? "not started, " : "clue ", prog + 1, n);
    off = append_games_note(buf, cap, off, 10);
    off = appendf(buf, cap, off,
        "<p class=\"hint\">This phone is part of a scavenger hunt set up on <b>%s</b>. To change the hunt, "
        "<a href=\"http://%s/settings?tab=hunt#hunt\">open it on %s</a>, then press <b>Send to the other "
        "phones</b> there.</p><ul class=\"dial-summary-list\">", eo, owner_ip, eo);
    int shown = 0;
    for (int i = 0; i < n; i++) {
        hunt_clue_t c;
        if (!hunt_clue(i, &c) || !hunt_clue_here(i)) continue;
        if (c.follow) off = appendf(buf, cap, off, "<li>Step %d: here, right after step %d%s</li>", i + 1, i, c.answer[0] ? ", a question" : "");
        else if (c.ring) off = appendf(buf, cap, off, "<li>Step %d: this phone rings%s</li>", i + 1, c.answer[0] ? ", with a question" : "");
        else off = appendf(buf, cap, off, "<li>Step %d: dial <code>%s</code> here%s</li>", i + 1, c.code,
                           c.answer[0] ? ", for a question" : "");
        shown++;
    }
    if (!shown) off = appendf(buf, cap, off, "<li>No step happens on this phone.</li>");
    return appendf(buf, cap, off,
        "</ul><form method=\"POST\" action=\"/hunt\" class=\"toolbar sub\">"
        "<button type=\"submit\" name=\"op\" value=\"reset\">Start over now (every phone)</button>"
        "<button type=\"submit\" name=\"op\" value=\"clear\" onclick=\"return confirm('Leave the hunt from %s? "
        "This phone forgets it until it is sent again.')\">Leave this hunt</button></form></div>", eo);
}

/* Which phones are in the hunt, and the button that sends it to them. */
static NOINLINE int append_hunt_phones_card(char *buf, size_t cap, int off)
{
    hunt_peer_t p[HUNT_PEERS_MAX];
    int n = hunt_peers(p, HUNT_PEERS_MAX);
    off = appendf(buf, cap, off, "<div class=\"settings-form\" id=\"huntphones\"><h3 style=\"margin-top:10px\">Phones in this hunt</h3>");
    if (n == 0) {
        return appendf(buf, cap, off,
            "<p class=\"hint\">Just this one. To spread the hunt over several phones, pick another phone as a "
            "step's <b>Phone</b>, then send the hunt to it from here. Every phone "
            "needs firmware with the scavenger hunt and must be on the same network.</p></div>");
    }
    off = appendf(buf, cap, off, "<table class=\"variant-table\"><tr><th>Phone</th><th>Last send</th></tr>");
    for (int i = 0; i < n; i++) {
        char en[32 * 6], em[sizeof(p[i].msg) * 6];
        html_escape(p[i].name[0] ? p[i].name : p[i].number, en, sizeof(en));
        html_escape(p[i].msg, em, sizeof(em));
        const char *color = p[i].state == HUNT_PEER_OK ? "green" : p[i].state == HUNT_PEER_FAILED ? "red" : "muted";
        if (p[i].ip[0])
            off = appendf(buf, cap, off, "<tr><td><a href=\"http://%s/settings?tab=hunt#hunt\">%s</a> (%s)</td>",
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
        "<a class=\"button\" href=\"/settings?tab=hunt#huntphones\">Refresh</a></form>"
        "<p class=\"hint\">Each phone gets the whole hunt and the audio of the clues it plays. Progress is "
        "shared from then on: a clue found on one phone counts on all of them, and turning the hunt on or "
        "off here does the same there. Change clues here only, then send again.</p></div>",
        unsent ? "<p class=\"hint\" style=\"color:var(--amber)\">Changed since it was last sent.</p>" : "");
}

/* The text buffers of the hunt page, on the heap while it is built (about 5 KB). */
typedef struct {
    char text[HUNT_TEXT_MAX], right[HUNT_TEXT_MAX], legend[200];
    char et[HUNT_TEXT_MAX * 6], er[HUNT_TEXT_MAX * 6], el[200 * 6];
} hunt_page_text_t;
_Static_assert(HUNT_TEXT_MAX >= 200, "the settings card keeps its 200-byte texts in text/right");

static NOINLINE int append_hunt_settings_card(char *buf, size_t cap, int off, bool can_speak, int n, hunt_page_text_t *b)
{
    hunt_cfg_t cfg;
    hunt_get_cfg(&cfg);
    hunt_repeat_text(b->right, 200);
    html_escape(b->right, b->er, sizeof(b->er));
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
        "<div class=\"card wide\" id=\"hunt\"><h2>Scavenger hunt <span class=\"pill busy\">Beta</span></h2>"
        "<form method=\"POST\" action=\"/hunt\" class=\"huntswitch%s\"><input type=\"hidden\" name=\"op\" value=\"power\">"
        "<label><input type=\"checkbox\" name=\"enabled\" value=\"1\"%s onchange=\"this.form.submit()\"> "
        "<b>Hunt on</b></label><span class=\"pill %s\">%s</span>"
        "<span class=\"huntfound\">Found so far: <b>%s</b></span>"
        "<span class=\"fieldhint\">Its numbers answer only while it's on. Turning it on starts from the first step.</span>"
        "<noscript><button type=\"submit\">Save</button></noscript></form>",
        cfg.enabled ? "" : " off", cfg.enabled ? " checked" : "",
        cfg.enabled ? "on" : "off", cfg.enabled ? "On" : "Off", progress);
    off = append_games_note(buf, cap, off, 10);
    hunt_wrong_text(b->text, 200);
    html_escape(b->text, b->et, sizeof(b->et));
    off = appendf(buf, cap, off,
        "<form method=\"POST\" action=\"/hunt\" id=\"huntcfg\"><input type=\"hidden\" name=\"op\" value=\"cfg\"></form>"
        "<div class=\"grid2\"><div class=\"settings-form\">"
        "<label><input form=\"huntcfg\" type=\"checkbox\" name=\"order\" value=\"1\"%s> Clues in order: a clue's number only works "
        "once the one before it has been heard</label>"
        "<label>Start over after this many hours without a new clue (0 = never)"
        "<input form=\"huntcfg\" type=\"number\" name=\"timeout\" min=\"0\" max=\"720\" value=\"%u\"></label>"
        "<label>What a wrong number says while the hunt is on"
        "<textarea form=\"huntcfg\" name=\"wrongtext\" rows=\"3\" maxlength=\"199\" placeholder=\"That's not it. Think again, and dial "
        "your answer.\">%s</textarea><span class=\"fieldhint\">Blank: the usual wrong-number message. Also "
        "plays when a clue's number is dialled before its turn.</span></label>"
        "<label><input form=\"huntcfg\" type=\"checkbox\" name=\"repeat\" value=\"1\"%s> Offer a repeat: each clue ends with "
        "the sentence below, and dialling 2 within 5 seconds plays the clue again</label>"
        "<label>Repeat sentence<input form=\"huntcfg\" type=\"text\" name=\"reptext\" maxlength=\"199\" value=\"%s\"></label>"
        "<label>Number to hear the last clue again, any time (optional)<input form=\"huntcfg\" type=\"text\" name=\"replay\" "
        "maxlength=\"10\" inputmode=\"numeric\" value=\"%s\" placeholder=\"e.g. 737\"></label>"
        "<div class=\"toolbar sub\"><button form=\"huntcfg\" type=\"submit\" class=\"primary\">Save</button></div>"
        "</div><div>",
        cfg.in_order ? " checked" : "",
        (unsigned)cfg.timeout_h, b->et,
        cfg.repeat_offer ? " checked" : "", b->er, cfg.replay_code);
    off = append_hunt_phones_card(buf, cap, off);
    return appendf(buf, cap, off, "</div></div>"
        "<form method=\"POST\" action=\"/hunt\" class=\"toolbar sub\">"
        "<button type=\"submit\" name=\"op\" value=\"reset\">Start over now</button>"
        "<button type=\"submit\" name=\"op\" value=\"speak\"%s>Make missing audio</button>"
        "<button type=\"submit\" name=\"op\" value=\"clear\" onclick=\"return confirm('Delete every clue?')\">"
        "Delete all clues</button></form>"
        "<p class=\"hint\">How to set one up, with examples: "
        "<a href=\"https://github.com/InaccurateLabs/Analog-Redial/blob/main/docs/scavenger-hunt.md\" "
        "target=\"_blank\" rel=\"noopener\">the scavenger hunt guide</a>.</p></div>",
        can_speak ? "" : " disabled");
}

static NOINLINE int append_hunt_cards(char *buf, size_t cap, int off, bool can_speak)
{
    char owner[32], owner_ip[16];
    if (hunt_follower(owner, sizeof(owner), owner_ip, sizeof(owner_ip)))
        return append_hunt_follower(buf, cap, off, owner, owner_ip);
    hunt_page_text_t *b = malloc(sizeof(*b));
    if (!b) return appendf(buf, cap, off, "<div class=\"card wide\"><p>Not enough memory to show the hunt right now. "
                                          "Try again in a moment.</p></div>");
    char *text = b->text, *right = b->right, *legend = b->legend;
    const size_t legend_len = sizeof(b->legend);
    int n = hunt_count();
    off = append_hunt_settings_card(buf, cap, off, can_speak, n, b);

    phone_opt_t *po = malloc(sizeof(phone_opt_t) * PHONE_OPTS_MAX);
    int npo = po ? phone_options(po, PHONE_OPTS_MAX) : 0;
    off = appendf(buf, cap, off, "<div class=\"card wide\" id=\"steps\"><h2>Steps</h2>"
        "<p class=\"hint\">Everything in a step happens on one phone. It starts by ringing that phone, or by someone "
        "dialling a number on it; then the phone says something. If it's a question, the phone waits for the answer "
        "in the same call: a wrong one gets the wrong-answer message and the question again, the right one gets "
        "<b>When right</b>, and the next step can start. Without a question, the step is a clue: done once spoken. "
        "The first step starts with a number, usually 0 (the operator). <b>Save all</b> saves every step at once; "
        "Move and Delete save your other edits too.</p>");
    off = append_games_note(buf, cap, off, 11);
    off = appendf(buf, cap, off, "<form method=\"POST\" action=\"/hunt_steps\">"
        /* Enter in a field submits with the form's first button: make that "save", not step 1's Move down. */
        "<button type=\"submit\" name=\"act\" value=\"save\" tabindex=\"-1\" aria-hidden=\"true\" "
        "style=\"position:absolute;left:-9999px\">Save all</button>"
        "<script>function huntShow(f){var r=f.querySelector('input[value=ring]:checked'),w=f.querySelector('input[value=follow]:checked'),"
        "q=f.querySelector('.qbox input[type=checkbox]');"
        "f.querySelectorAll('.when-ring').forEach(function(e){e.hidden=!r;});"
        "f.querySelectorAll('.when-follow').forEach(function(e){e.hidden=!w;});"
        "f.querySelectorAll('.when-dial').forEach(function(e){e.hidden=!!(r||w);});"
        "f.querySelectorAll('.when-q').forEach(function(e){e.hidden=!(q&&q.checked);});}</script>");
    for (int i = 0; i <= n && i < HUNT_CLUES_MAX; i++) {
        bool fresh = i == n;   /* the empty box for a new step */
        hunt_clue_t c = { .delay_s = HUNT_DELAY_DEFAULT, .rings = HUNT_RINGS_DEFAULT };
        text[0] = right[0] = '\0';
        if (!fresh && (!hunt_clue(i, &c) || !hunt_clue_text(i, text, sizeof(b->text)))) continue;
        if (!fresh) hunt_clue_right(i, right, sizeof(b->right));
        bool question = c.answer[0] != '\0';
        char pre[8];
        if (fresh) snprintf(pre, sizeof(pre), "n_");
        else snprintf(pre, sizeof(pre), "c%d_", i);
        /* The title: where, how it starts, what it asks for. */
        char nm[48];
        phone_name(c.phone, po, npo, nm, sizeof(nm));
        int l = snprintf(legend, legend_len, fresh ? "New step %d" : "Step %d", i + 1);
        if (!fresh) {
            if (c.follow) l += snprintf(legend + l, legend_len - (size_t)l, ": %s, straight after step %d", nm, i);
            else if (c.ring) l += snprintf(legend + l, legend_len - (size_t)l, ": %s rings", nm);
            else l += snprintf(legend + l, legend_len - (size_t)l, ": dial %s on %s", c.code, nm);
            if (l < (int)legend_len)
                l += snprintf(legend + l, legend_len - (size_t)l, question ? ", a question (answer %s)" : ", a clue", c.answer);
            if (i == n - 1 && l < (int)legend_len) l += snprintf(legend + l, legend_len - (size_t)l, " (the end)");
            char clip[24];
            size_t sz = 0;
            hunt_clip_name(c.id, clip, sizeof(clip));
            bool audio = storage_where(clip, &sz) != STORAGE_WHERE_NONE;
            if (question && right[0]) { hunt_right_clip_name(c.id, clip, sizeof(clip)); audio = audio && storage_where(clip, &sz) != STORAGE_WHERE_NONE; }
            if (!audio && l < (int)legend_len) snprintf(legend + l, legend_len - (size_t)l, " (no audio yet)");
        }
        const draft_t *d = find_draft(fresh ? -1 : i);
        if (d) {
            uint16_t id = c.id;
            c = d->c;
            c.id = id;
            question = d->question;
            strlcpy(text, d->text, sizeof(b->text));
            strlcpy(right, d->right, sizeof(b->right));
        }
        if (i == 0) { c.ring = false; c.follow = false; }
        html_escape(legend, b->el, sizeof(b->el));
        html_escape(text, b->et, sizeof(b->et));
        html_escape(right, b->er, sizeof(b->er));
        char fid[12];
        if (fresh) snprintf(fid, sizeof(fid), "newclue");
        else snprintf(fid, sizeof(fid), "clue%d", i);
        off = appendf(buf, cap, off, "<fieldset class=\"settings-form step\" id=\"%s\" onchange=\"huntShow(this)\"><legend>%s</legend>",
                      fid, b->el);
        off = append_draft_note(buf, cap, off, d);
        char fld[16];
        snprintf(fld, sizeof(fld), "%sphone", pre);
        off = appendf(buf, cap, off, "<label>Phone");
        off = append_phone_select(buf, cap, off, fld, c.phone, false, po, npo);
        off = appendf(buf, cap, off, "</label><div class=\"ringbox\">");
        if (i == 0) {
            off = appendf(buf, cap, off, "<input type=\"hidden\" name=\"%show\" value=\"dial\">"
                          "<div class=\"startrow\"><span class=\"starthow\">Starts by dialling</span>", pre);
        } else {
            off = appendf(buf, cap, off,
                "<div class=\"startrow\"><label class=\"radio\"><input type=\"radio\" name=\"%show\" value=\"ring\"%s> Starts by ringing it</label>"
                "<span class=\"when-ring\"%s>", pre, c.ring ? " checked" : "", c.ring ? "" : " hidden");
            off = append_delay_field(buf, cap, off, pre, c.delay_s);
            off = appendf(buf, cap, off, "<label>Rings up to<select name=\"%srings\" style=\"width:auto\">", pre);
            for (int k = 1; k <= HUNT_RINGS_MAX; k++)
                off = appendf(buf, cap, off, "<option value=\"%d\"%s>%d time%s</option>", k,
                              (c.rings ? c.rings : HUNT_RINGS_DEFAULT) == k ? " selected" : "", k, k == 1 ? "" : "s");
            off = appendf(buf, cap, off, "</select></label></span></div>"
                "<div class=\"startrow\"><label class=\"radio\"><input type=\"radio\" name=\"%show\" value=\"follow\"%s> "
                "Starts right after step %d, in the same call</label><span class=\"fieldhint when-follow\"%s>Only when step %d "
                "is on the same phone.</span></div>"
                "<div class=\"startrow\"><label class=\"radio\"><input type=\"radio\" name=\"%show\" value=\"dial\"%s> Starts by dialling</label>",
                pre, c.follow ? " checked" : "", i, c.follow ? "" : " hidden", i,
                pre, c.ring || c.follow ? "" : " checked");
        }
        off = appendf(buf, cap, off,
            "<span class=\"when-dial\"%s><input type=\"text\" name=\"%scode\" maxlength=\"10\" inputmode=\"numeric\" "
            "value=\"%s\" placeholder=\"%s\" style=\"width:9em\"> on it</span></div>",
            c.ring || c.follow ? " hidden" : "", pre, c.code, i == 0 ? "0" : "the number");
        if (i > 0)
            off = appendf(buf, cap, off, "<span class=\"fieldhint when-ring\"%s>The wait starts when step %d is done. "
                          "Blank: %d seconds.</span>", c.ring ? "" : " hidden", i, HUNT_RING_WAIT_DEFAULT);
        off = appendf(buf, cap, off, "</div>"
            "<label>It says<textarea name=\"%stext\" rows=\"2\" maxlength=\"%d\" placeholder=\"%s\">%s</textarea></label>"
            "<div class=\"qbox\"><label><input type=\"checkbox\" name=\"%sq\" value=\"1\"%s> It's a question</label>"
            "<div class=\"when-q\"%s><div class=\"grid2\"><label>Answer<input type=\"text\" name=\"%sanswer\" maxlength=\"10\" "
            "inputmode=\"numeric\" value=\"%s\"></label><span class=\"fieldhint\">A wrong answer hears the wrong-answer "
            "message, then the question again.</span></div>"
            "<label>When right<textarea name=\"%sright\" rows=\"2\" maxlength=\"%d\" placeholder=\"Correct.\">%s</textarea></label>"
            "</div></div>",
            pre, HUNT_TEXT_MAX - 1,
            i == 0 ? "This is the operator. Your first question: in what year did Elvis Presley die? Dial the year." :
                     "Go to the phone you have to pay to use, and wait for it to ring.",
            b->et, pre, question ? " checked" : "", question ? "" : " hidden", pre, c.answer, pre, HUNT_TEXT_MAX - 1, b->er);
        if (!fresh) {
            off = appendf(buf, cap, off,
                "<div class=\"toolbar sub\">"
                "<button type=\"submit\" name=\"act\" value=\"up:%d\"%s>Move up</button>"
                "<button type=\"submit\" name=\"act\" value=\"down:%d\"%s>Move down</button>"
                "<button type=\"submit\" name=\"act\" value=\"del:%d\" onclick=\"return confirm('Delete step %d?')\">Delete</button>"
                "</div>",
                i, i == 0 ? " disabled" : "", i, i == n - 1 ? " disabled" : "", i, i + 1);
        } else {
            off = appendf(buf, cap, off, "<p class=\"hint\">Fill this in to add step %d. Leave it empty when the "
                          "hunt is complete.</p>", n + 1);
        }
        off = appendf(buf, cap, off, "</fieldset>");
    }
    free_drafts();
    free(po);
    free(b);
    return appendf(buf, cap, off,
        "<div class=\"toolbar sticky-save\"><button type=\"submit\" name=\"act\" value=\"save\" class=\"primary\">"
        "Save all</button></div></form></div>");
}

/* Making the audio on a computer instead of on the VoIP server: the same gen_prompt.py --sync command
 * as the prompts have (it reads /api/prompt_requests, which lists the phrases and hunt clues too). */
static NOINLINE int append_laptop_audio_card(char *buf, size_t cap, int off, const char *what)
{
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><h2>Make the audio on your computer</h2>"
        "<p class=\"hint\">No VoIP server needed: a script on a laptop turns %s into speech with an open voice "
        "(Kokoro, installed by the script the first time) and uploads each clip to this phone. Save the text above first, "
        "then run this from the project folder on a computer on the same network. It only makes the clips that are missing; "
        "the same command also does the spoken prompts.</p>", what);
    const char *pw = voip_setup_password();
    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    if (pw[0] && !s_viewer_signed_in) {
        return appendf(buf, cap, off,
            "<p class=\"hint\"><a href=\"/login?then=/settings\">Sign in</a> to see the ready-to-paste command.</p></div>");
    }
    char cmd[200], ecmd[200 * 6];
    if (pw[0]) snprintf(cmd, sizeof(cmd), "python3 firmware/bringup/gen_prompt.py --sync %s --secret \"%s\"", ip, pw);
    else snprintf(cmd, sizeof(cmd), "python3 firmware/bringup/gen_prompt.py --sync %s", ip);
    html_escape(cmd, ecmd, sizeof(ecmd));
    return appendf(buf, cap, off,
        "<pre class=\"cmd\" style=\"user-select:all\">%s</pre>"
        "<p class=\"hint\">One clip only: add <code>--only ph_12.wav</code> (a phrase) or <code>--only hunt_3.wav</code> "
        "(step 3); the clip names are in the audio list under Settings &rarr; Storage. Works on macOS, Linux and Windows.</p>"
        "<p class=\"hint\">Have your own VoIP server? With the <a href=\"https://github.com/InaccurateLabs/Analog-Redial/blob/main/"
        "server/voip-provisioner/README.md\" target=\"_blank\" rel=\"noopener\">VoIP provisioner</a> installed with "
        "text-to-speech and set up on the VOIP tab, the audio is made by itself whenever you save, no command needed.</p></div>",
        ecmd);
}

static int append_games_tab(char *buf, size_t cap, int off)
{
    bool can_speak = speech_available(NULL, 0);
    off = appendf(buf, cap, off,
        "<div class=\"card wide\"><p class=\"hint\">Two lists of phrases: dial a list's code and hear its next "
        "phrase. The phone speaks them in your VoIP server's voice, or in the voice of a script on your computer "
        "(below). Press the &#9432; on a list for ideas.</p>");
    off = appendf(buf, cap, off, "</div>");
    off = append_speech_line(buf, cap, off);
    for (int l = 0; l < PHRASES_LISTS; l++) off = append_phrase_list_card(buf, cap, off, l, can_speak);
    return append_laptop_audio_card(buf, cap, off, "the phrases");
}

static int append_hunt_tab(char *buf, size_t cap, int off)
{
    bool can_speak = speech_available(NULL, 0);
    off = append_speech_line(buf, cap, off);
    off = append_hunt_cards(buf, cap, off, can_speak);
    if (hunt_follower(NULL, 0, NULL, 0)) return off;   /* its audio comes from the phone the hunt is set up on */
    return append_laptop_audio_card(buf, cap, off, "the clues");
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

/* POST /hunt -- op = cfg | power | wrong | speak | reset | send | clear (the steps: POST /hunt_steps). */
static esp_err_t hunt_handler(httpd_req_t *req)
{
    char *body = read_big_form(req, 4096);
    if (!body) return ESP_OK;
    char op[12] = {0}, msg[160] = "Saved";
    form_field(body, "op", op, sizeof(op));
    bool ok = true;
    char owner[32];
    if (hunt_follower(owner, sizeof(owner), NULL, 0) && strcmp(op, "reset") != 0 && strcmp(op, "clear") != 0) {
        snprintf(msg, sizeof(msg), "This hunt is set up on %s: change it there", owner);
        ok = false;
        op[0] = '\0';
    }
    if (strcmp(op, "cfg") == 0) {
        char order[4] = {0}, tmo[8] = {0}, rp[4] = {0}, reptext[200] = {0};
        hunt_cfg_t cur;
        hunt_get_cfg(&cur);
        form_field(body, "order", order, sizeof(order));
        form_field(body, "timeout", tmo, sizeof(tmo));
        form_field(body, "repeat", rp, sizeof(rp));
        form_field(body, "reptext", reptext, sizeof(reptext));
        hunt_cfg_t c = { .enabled = cur.enabled, .in_order = order[0] == '1',
                         .timeout_h = (uint16_t)atoi(tmo), .ring_delay_s = cur.ring_delay_s,
                         .repeat_offer = rp[0] == '1' };
        form_field(body, "replay", c.replay_code, sizeof(c.replay_code));
        char wrongtxt[200] = {0}, wrong_old[200];
        form_field(body, "wrongtext", wrongtxt, sizeof(wrongtxt));
        hunt_wrong_text(wrong_old, sizeof(wrong_old));
        hunt_cfg_t before;
        hunt_get_cfg(&before);
        char old_rep[200];
        hunt_repeat_text(old_rep, sizeof(old_rep));
        ok = hunt_set_cfg(&c, msg, sizeof(msg)) == ESP_OK;
        if (ok) {
            hunt_set_repeat_text(reptext);
            hunt_set_wrong_text(wrongtxt);
            char now_rep[200];
            hunt_repeat_text(now_rep, sizeof(now_rep));
            /* The repeat sentence is part of every clue's audio: remake it when it changes. The wrong-number message too. */
            bool remake = before.repeat_offer != c.repeat_offer || strcmp(old_rep, now_rep) != 0;
            if ((remake && hunt_count() > 0) || (wrongtxt[0] && strcmp(wrongtxt, wrong_old) != 0)) {
                if (speech_available(NULL, 0) && hunt_speak() == ESP_OK) strlcat(msg, ": remaking the audio", sizeof(msg));
            }
        }
    } else if (strcmp(op, "power") == 0) {
        char en[4] = {0};
        form_field(body, "enabled", en, sizeof(en));
        hunt_cfg_t c;
        hunt_get_cfg(&c);
        bool was = c.enabled;
        c.enabled = en[0] == '1';
        ok = hunt_set_cfg(&c, msg, sizeof(msg)) == ESP_OK;
        if (ok) snprintf(msg, sizeof(msg), "%s", c.enabled == was ? (was ? "Hunt already on" : "Hunt already off")
                         : c.enabled ? "Hunt on: starting from the first step" : "Hunt off");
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
        return redirect_to(req, "/settings?tab=hunt#huntphones");
    } else if (strcmp(op, "clear") == 0) {
        bool was_follower = hunt_follower(NULL, 0, NULL, 0);
        hunt_clear();
        snprintf(msg, sizeof(msg), was_follower ? "Left the hunt" : "Every clue deleted");
    }
    free(body);
    games_note(10, ok, msg);
    return redirect_to(req, "/settings?tab=hunt#hunt");
}

/* ---- POST /hunt_steps: every step in one form ----
 * A full hunt is up to 30 steps of two 240-character texts, which the browser
 * sends %-encoded: far more than the heap can hold at once. So the body is
 * read in small pieces and decoded field by field. The browser sends fields in
 * page order, so each step's fields arrive together ("c3_code", "c3_text", ...,
 * then "n_..." for the new-step box): a step is saved when the next one starts. */

#define STEP_VAL_MAX (3 * HUNT_TEXT_MAX)   /* decoded UTF-8: up to 3 bytes a character */

typedef struct {
    int  idx;            /* -2 nothing yet, -1 the new-step box, else the step */
    char phone[16], how[8], code[16], dval[16], dunit[4], rings[4], q[4], answer[16];
    char text[STEP_VAL_MAX], right[STEP_VAL_MAX];
} step_in_t;

typedef struct {
    step_in_t st;
    char      act[16];
    int       saved, failed, first_fail;
    bool      oom;
} steps_ctx_t;

static draft_t *new_draft(steps_ctx_t *x, int i)
{
    draft_t *d = calloc(1, sizeof(*d));
    if (!d) { x->oom = true; return NULL; }
    d->i = i;
    d->next = s_drafts;
    s_drafts = d;
    return d;
}

static void step_flush(steps_ctx_t *x)
{
    step_in_t *st = &x->st;
    if (st->idx == -2) return;
    int i = st->idx;
    st->idx = -2;
    int delay = -1;   /* blank: HUNT_RING_WAIT_DEFAULT */
    bool bad_delay = false;
    if (st->dval[0]) {
        double dv = atof(st->dval) * (st->dunit[0] == 'm' ? 60.0 : 1.0);
        if (dv < 0 || dv > HUNT_DELAY_MAX) bad_delay = true;
        else delay = (int)(dv + 0.5);
    }
    int rings = st->rings[0] ? atoi(st->rings) : HUNT_RINGS_DEFAULT;
    bool ring = strcmp(st->how, "ring") == 0, follow = strcmp(st->how, "follow") == 0;
    int start = ring ? HUNT_START_RING : follow ? HUNT_START_FOLLOW : HUNT_START_DIAL;
    bool question = st->q[0] == '1';
    const char *answer = question ? st->answer : "";
    char msg[160];
    if (i < 0) {
        if (!st->code[0] && !st->text[0] && !st->answer[0]) return;   /* the empty new-step box */
    } else {
        /* Unchanged: leave it alone (no rewrite, no "changed since sent"). */
        hunt_clue_t c;
        char t[HUNT_TEXT_MAX], rt[HUNT_TEXT_MAX];
        if (hunt_clue(i, &c) && hunt_clue_text(i, t, sizeof(t))) {
            hunt_clue_right(i, rt, sizeof(rt));
            char code[16], ans[16];
            snprintf(code, sizeof(code), "%s", st->code); dialplan_code_normalize(code);
            snprintf(ans, sizeof(ans), "%s", answer); dialplan_code_normalize(ans);
            bool mine = strcmp(st->phone, homecall_number(0)) == 0 || strcmp(st->phone, homecall_number(1)) == 0;
            bool same_phone = strcmp(st->phone, c.phone) == 0 || (!c.phone[0] && mine);
            int cur_delay = c.delay_s == HUNT_DELAY_DEFAULT ? -1 : c.delay_s;
            int cur_rings = c.rings >= 1 && c.rings <= HUNT_RINGS_MAX ? c.rings : HUNT_RINGS_DEFAULT;
            bool same_start = ring == c.ring && follow == c.follow &&
                              (ring ? (delay == cur_delay && rings == cur_rings) : follow || strcmp(code, c.code) == 0);
            bool same_q = strcmp(ans, c.answer) == 0 && (!ans[0] || strcmp(st->right[0] ? st->right : "Correct.", rt) == 0);
            if (!bad_delay && same_phone && same_start && same_q && strcmp(st->text, t) == 0) return;
        }
    }
    bool ok;
    if (bad_delay) { ok = false; snprintf(msg, sizeof(msg), "The wait can be 0 to 60 minutes (3600 seconds)"); }
    else if (question && !st->answer[0]) { ok = false; snprintf(msg, sizeof(msg), "Type the question's answer"); }
    else ok = hunt_set_clue(i, st->phone, start, st->code, delay, rings, st->text, answer, st->right, msg, sizeof(msg)) == ESP_OK;
    if (ok) { x->saved++; return; }
    x->failed++;
    if (x->first_fail == -2) x->first_fail = i;
    draft_t *d = new_draft(x, i);
    if (!d) return;
    strlcpy(d->c.phone, st->phone, sizeof(d->c.phone));
    d->c.ring = ring;
    d->c.follow = follow;
    strlcpy(d->c.code, st->code, sizeof(d->c.code));
    d->c.delay_s = bad_delay || delay < 0 ? HUNT_DELAY_DEFAULT : (uint16_t)delay;
    d->c.rings = (uint8_t)rings;
    strlcpy(d->c.answer, st->answer, sizeof(d->c.answer));
    d->question = question;
    strlcpy(d->text, st->text, sizeof(d->text));
    strlcpy(d->right, st->right, sizeof(d->right));
    strlcpy(d->msg, msg, sizeof(d->msg));
}

/* One decoded field. */
static void step_field(steps_ctx_t *x, const char *key, const char *val)
{
    if (strcmp(key, "act") == 0) { snprintf(x->act, sizeof(x->act), "%s", val); return; }
    int idx;
    const char *f;
    if (strncmp(key, "n_", 2) == 0) { idx = -1; f = key + 2; }
    else if (key[0] == 'c' && isdigit((unsigned char)key[1])) {
        idx = atoi(key + 1);
        f = strchr(key, '_');
        if (!f) return;
        f++;
    } else return;
    if (idx != x->st.idx) {
        step_flush(x);
        memset(&x->st, 0, sizeof(x->st));
        x->st.idx = idx;
    }
    step_in_t *st = &x->st;
    if (!strcmp(f, "code")) strlcpy(st->code, val, sizeof(st->code));
    else if (!strcmp(f, "phone")) strlcpy(st->phone, val, sizeof(st->phone));
    else if (!strcmp(f, "how")) strlcpy(st->how, val, sizeof(st->how));
    else if (!strcmp(f, "q")) strlcpy(st->q, val, sizeof(st->q));
    else if (!strcmp(f, "answer")) strlcpy(st->answer, val, sizeof(st->answer));
    else if (!strcmp(f, "right")) strlcpy(st->right, val, sizeof(st->right));
    else if (!strcmp(f, "dval")) strlcpy(st->dval, val, sizeof(st->dval));
    else if (!strcmp(f, "dunit")) strlcpy(st->dunit, val, sizeof(st->dunit));
    else if (!strcmp(f, "rings")) strlcpy(st->rings, val, sizeof(st->rings));
    else if (!strcmp(f, "text")) strlcpy(st->text, val, sizeof(st->text));
}

static int hexval(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

static esp_err_t hunt_steps_handler(httpd_req_t *req)
{
    char owner[32];
    if (hunt_follower(owner, sizeof(owner), NULL, 0)) {
        char m[96];
        snprintf(m, sizeof(m), "This hunt is set up on %s: change it there", owner);
        games_note(10, false, m);
        return redirect_to(req, "/settings?tab=hunt#hunt");
    }
    if (req->content_len > 128 * 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Too much text");
        return ESP_OK;
    }
    steps_ctx_t *x = calloc(1, sizeof(*x));
    char *chunk = malloc(512);
    char *val = malloc(STEP_VAL_MAX + 1);
    if (!x || !chunk || !val) {
        free(x); free(chunk); free(val);
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    free_drafts();
    x->st.idx = -2;
    x->first_fail = -2;
    char key[24];
    size_t kl = 0, vl = 0;
    bool in_val = false;
    int pct = 0, hex = 0;   /* inside a %XX escape: digits seen so far, and their value */
    size_t left = req->content_len;
    while (left > 0) {
        int r = httpd_req_recv(req, chunk, left < 512 ? left : 512);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        left -= (size_t)r;
        for (int k = 0; k < r; k++) {
            char ch = chunk[k];
            if (ch == '&') {
                if (in_val) { val[vl] = '\0'; key[kl] = '\0'; step_field(x, key, val); }
                kl = vl = 0; in_val = false; pct = 0;
                continue;
            }
            if (!in_val) {
                if (ch == '=') { in_val = true; continue; }
                if (kl < sizeof(key) - 1) key[kl++] = ch;
                continue;
            }
            char out;
            if (pct) {
                if (!isxdigit((unsigned char)ch)) { pct = 0; continue; }
                hex = hex * 16 + hexval(ch);
                if (++pct < 3) continue;
                pct = 0;
                out = (char)hex;
            } else if (ch == '%') { pct = 1; hex = 0; continue; }
            else out = ch == '+' ? ' ' : ch;
            if (vl < STEP_VAL_MAX) val[vl++] = out;
        }
    }
    if (in_val) { val[vl] = '\0'; key[kl] = '\0'; step_field(x, key, val); }
    step_flush(x);
    free(chunk);
    free(val);

    char msg[160];
    bool ok = x->failed == 0;
    if (!ok) {
        snprintf(msg, sizeof(msg), "%d step%s not saved: see %s below%s", x->failed, x->failed == 1 ? "" : "s",
                 x->failed == 1 ? "it" : "them", x->saved ? " (the others were)" : "");
    } else {
        /* Move or delete only when everything saved: the step numbers in the form are still right. */
        int i = -1;
        const char *colon = strchr(x->act, ':');
        if (colon) i = atoi(colon + 1);
        if (!strncmp(x->act, "up:", 3) || !strncmp(x->act, "down:", 5)) {
            ok = hunt_move_clue(i, x->act[0] == 'u' ? -1 : 1) == ESP_OK;
            snprintf(msg, sizeof(msg), ok ? "Moved" : "Can't move that step");
        } else if (!strncmp(x->act, "del:", 4)) {
            ok = hunt_delete_clue(i) == ESP_OK;
            snprintf(msg, sizeof(msg), ok ? "Step %d deleted" : "No such step", i + 1);
        } else {
            snprintf(msg, sizeof(msg), x->saved ? "Saved %d step%s" : "Nothing changed", x->saved, x->saved == 1 ? "" : "s");
        }
    }
    if (x->saved && speech_available(NULL, 0) && hunt_speak() == ESP_OK) strlcat(msg, ": making the audio", sizeof(msg));
    if (x->oom) strlcat(msg, " (out of memory: some typing was lost)", sizeof(msg));
    games_note(11, ok, msg);
    char where[48];
    if (x->first_fail == -1) snprintf(where, sizeof(where), "/settings?tab=hunt#newclue");
    else if (x->first_fail >= 0) snprintf(where, sizeof(where), "/settings?tab=hunt#clue%d", x->first_fail);
    else snprintf(where, sizeof(where), "/settings?tab=hunt#steps");
    free(x);
    return redirect_to(req, where);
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
    char body[200], n[16] = {0}, d[8] = {0}, t[24] = {0}, sz[12] = {0}, r[4] = {0}, ip[16];
    char c[4] = {0}, h[16] = {0}, k[8] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "r", r, sizeof(r));
    form_field(body, "c", c, sizeof(c));
    form_field(body, "h", h, sizeof(h));
    form_field(body, "k", k, sizeof(k));
    form_field(body, "n", n, sizeof(n));
    form_field(body, "d", d, sizeof(d));
    form_field(body, "t", t, sizeof(t));
    form_field(body, "s", sz, sizeof(sz));
    for (char *p = t; *p; p++) if (!isxdigit((unsigned char)*p)) { *t = '\0'; break; }
    if (!t[0] || !peer_ipv4_str(req, ip, sizeof(ip))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
        return ESP_OK;
    }
    esp_err_t e = hunt_accept_ring(ip, t, n, atoi(d), (size_t)strtoul(sz, NULL, 10), r[0] == '1',
                                   atoi(c), (uint32_t)strtoul(h, NULL, 10), k[0] ? atoi(k) : -1);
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

/* POST /number_pause -- seconds=2..10. */
static esp_err_t number_pause_handler(httpd_req_t *req)
{
    char body[64], sec[8] = {0};
    READ_FORM_OR_RETURN(req, body);
    form_field(body, "seconds", sec, sizeof(sec));
    board_number_pause_set((uint8_t)atoi(sec));
    return redirect_to(req, "/settings?tab=phone#numpause");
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
