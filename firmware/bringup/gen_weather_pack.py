#!/usr/bin/env python3
"""Builds the voice pack: every word and phrase the weather report (dial 1212) and the
speaking clock string together, spoken once, in one file the board downloads. A pack
in another language also carries that language's version of the clips built into the
firmware (the operator, the wrong-number message, the digits...), which the board
then plays in place of the English ones.

  ./gen_weather_pack.py                     # English, default voice (Kokoro af_sarah)
  ./gen_weather_pack.py --lang fr           # French (Kokoro ff_siwis) -> weather_fr.pak
  ./gen_weather_pack.py --lang it           # Italian (Kokoro if_sara) -> weather_it.pak
  ./gen_weather_pack.py --kokoro-voice bf_emma
  ./gen_weather_pack.py --upload phone.local   # also put it straight on a board
  ./gen_weather_pack.py --keep-existing        # speak only the clips the current pack lacks

Writes firmware/assets/weather/weather_<lang>.pak and .json. The pack is one
ordinary WAV (8 kHz mono 8-bit mu-law) holding every clip back to back, plus a
"wxix" chunk that says where each clip starts and how long it is:

    AR-WX 1
    #lang fr                        (other languages only)
    <name> <offset> <length>        (one line per clip, bytes from the start of "data")

Clip names are the same in every language: a language changes what a clip says, not
when it is played, so its texts are written to make a sentence in the board's fixed
order (clk_local, then clk_time; a clip a language doesn't need is "", a short silence).
"n1f" (and "n21f"...) is the feminine form the clock says before hour, minute and second, and "f_<name>"
replaces the board's prompt <name>.wav (unless the user recorded their own, or made one in this language).
"coin_dep" and "coin_cents" go around the payphone's price.
A text can begin with a pause in ms ("[250]and then"), and "/.../" is phonemes instead of spelling;
"|" joins parts spoken separately.

so the board stores a single file (its file lists stop at 100 entries) and plays
pieces of it. weather_en.json gives the pack's size and SHA-256; the board checks
both after downloading. Run it again whenever a clip's text changes, then commit
both files: boards fetch them from the main branch on GitHub.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import gen_prompt

OUT = Path(__file__).resolve().parent.parent / "assets" / "weather"
PACK_VERSION = 1
PEAK_DB = -1.0
TRIM = ("silenceremove=start_periods=1:start_threshold=-50dB,"
        "areverse,silenceremove=start_periods=1:start_threshold=-50dB,areverse")

ONES = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten",
        "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen",
        "nineteen"]
TENS = ["", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"]


def number_words(n: int) -> str:
    if n < 20:
        return ONES[n]
    if n < 100:
        return TENS[n // 10] + ("-" + ONES[n % 10] if n % 10 else "")
    return "one hundred" + (" " + number_words(n - 100) if n > 100 else "")


# name -> text. Names must match weather.c. Trailing punctuation shapes how each
# piece is said, so the joins sound like one sentence.
PHRASES = {
    "intro": "Here's the weather.",
    "now": "Right now,",
    "and": "and",
    "degrees": "degrees.",
    "today": "Today,",
    "tonight": "Tonight,",
    "tomorrow": "Tomorrow,",
    "high": "with a high of",
    "low": "and a low of",
    "low_only": "a low of",
    "pct_rain": "percent chance of rain.",
    "pct_snow": "percent chance of snow.",
    "minus": "minus",
    "unavailable": "Sorry, the weather report isn't available right now. Please try again in a few minutes.",
    # The speaking clock (dial 6478 and 863, firmware/components/timeclock/clk_sched.c); numbers come from n0-n59.
    "clk_at_tone": "At the tone,",
    "clk_will_be": "the time will be",
    "clk_hour": "hour,",
    "clk_hours": "hours,",
    "clk_minute": "minute,",
    "clk_minutes": "minutes,",
    "clk_second": "second,",
    "clk_seconds": "seconds,",
    "clk_exactly": "exactly,",
    "clk_utc": "Coordinated Universal Time.",
    "clk_local": "local",
    "clk_time": "time.",
    "clk_standard": "standard",
    "clk_daylight": "daylight",
    "clk_pacific": "Pacific",
    "clk_mountain": "Mountain",
    "clk_central": "Central",
    "clk_eastern": "Eastern",
    "clk_alaska": "Alaska",
    "clk_hawaii": "Hawaii",
    # Sky and precipitation, one per group of Open-Meteo's WMO weather codes (weather.c).
    "c_clear": "clear skies,",
    "c_mostly_clear": "mostly clear,",
    "c_partly_cloudy": "partly cloudy,",
    "c_cloudy": "cloudy,",
    "c_fog": "foggy,",
    "c_drizzle": "drizzle,",
    "c_freezing_drizzle": "freezing drizzle,",
    "c_light_rain": "light rain,",
    "c_rain": "rain,",
    "c_heavy_rain": "heavy rain,",
    "c_freezing_rain": "freezing rain,",
    "c_light_snow": "light snow,",
    "c_snow": "snow,",
    "c_heavy_snow": "heavy snow,",
    "c_showers": "rain showers,",
    "c_heavy_showers": "heavy rain showers,",
    "c_snow_showers": "snow showers,",
    "c_thunder": "thunderstorms,",
    "c_thunder_hail": "thunderstorms with hail,",
}
NUMBERS = {f"n{i}": number_words(i) for i in range(0, 111)}

# ---- French ----
PHRASES_FR = {
    "intro": "Voici la météo.",
    "now": "En ce moment,",
    "and": "",                              # "ciel dégagé, trois degrés": no "et" before a temperature
    "degrees": "degrés.",
    "today": "Aujourd'hui,",
    "tonight": "Cette nuit,",
    "tomorrow": "Demain,",
    "high": "avec un maximum de",
    "low": "[250]et un minimum de",
    "low_only": "un minimum de",
    "pct_rain": "pour cent de risque de pluie.",
    "pct_snow": "pour cent de risque de neige.",
    "minus": "moins",
    "unavailable": "Désolé, le bulletin météo n'est pas disponible pour le moment. Veuillez réessayer dans quelques minutes.",
    # "Au top, il sera quatorze heures, cinq minutes, et vingt secondes, heure locale."
    "clk_at_tone": "Au top,",
    "clk_will_be": "il sera",
    "clk_hour": "heure,",
    "clk_hours": "heures,",
    "clk_minute": "minute,",
    "clk_minutes": "minutes,",
    "clk_second": "seconde,",
    "clk_seconds": "secondes,",
    "clk_exactly": "exactement,",
    "clk_utc": "temps universel coordonné.",
    "clk_local": "heure locale.",
    "clk_time": "",                       # English ends on "time."; French has said "heure" already
    "clk_standard": "heure normale.",
    "clk_daylight": "heure d'été.",
    "clk_pacific": "heure du Pacifique,",
    "clk_mountain": "heure des Rocheuses,",
    "clk_central": "heure du Centre,",
    "clk_eastern": "heure de l'Est,",
    "clk_alaska": "heure de l'Alaska,",
    "clk_hawaii": "heure d'Hawaï,",
    "n1f": "une",
    **{f"n{t}1f": w + " et une" for t, w in ((2, "vingt"), (3, "trente"), (4, "quarante"), (5, "cinquante"))},
    "c_clear": "ciel dégagé,",
    "c_mostly_clear": "ciel peu nuageux,",
    "c_partly_cloudy": "partiellement nuageux,",
    "c_cloudy": "nuageux,",
    "c_fog": "brouillard,",
    "c_drizzle": "bruine,",
    "c_freezing_drizzle": "bruine verglaçante,",
    "c_light_rain": "pluie faible,",
    "c_rain": "pluie,",
    "c_heavy_rain": "forte pluie,",
    "c_freezing_rain": "pluie verglaçante,",
    "c_light_snow": "neige faible,",
    "c_snow": "neige,",
    "c_heavy_snow": "fortes chutes de neige,",
    "c_showers": "averses,",
    "c_heavy_showers": "fortes averses,",
    "c_snow_showers": "averses de neige,",
    "c_thunder": "orages,",
    "c_thunder_hail": "orages avec grêle,",
    # The clips built into the firmware (gen_bundled_audio.py has the English), by file name.
    "f_operator": "Ici le standard. Pour laisser un message, composez le deux, un, un. Ou composez le huit, cinq, deux "
                  "pour un minuteur. Pour les autres fonctions et réglages, consultez phone point local.",
    "f_operator_2line": "Ici le standard. Pour appeler l'autre téléphone, composez le trois, deux, un. Pour laisser un message, "
                        "composez le deux, un, un. Ou composez le huit, cinq, deux pour un minuteur. "
                        "Pour les autres fonctions et réglages, consultez phone point local.",
    "f_record_prompt": "Enregistrez votre message après le bip, puis raccrochez.",
    "f_am_greeting": "Laissez un message après le bip.",
    "f_wrong_number": "Le numéro que vous avez demandé n'est pas attribué. Veuillez raccrocher et réessayer.",
    "f_timer_prompt": "Combien de minutes pour le minuteur ?",
    "f_timer_done": "Votre minuteur est terminé.",
    "f_alarm_prompt": "À quelle heure le réveil doit-il sonner ? Composez quatre chiffres : l'heure, puis les minutes, "
                      "sur vingt-quatre heures.",
    "f_alarm_done": "C'est l'heure de votre réveil.",
    "f_msg_none": "Vous n'avez pas de nouveau message.",
    "f_msg_menu": "Pour réécouter ce message, composez le un. Pour le supprimer, composez le trois. "
                  "Pour le message suivant, composez le cinq.",
    "f_msg_next": "Message suivant.",
    "f_msg_menu_last": "Pour réécouter ce message, composez le un. Pour le supprimer, composez le trois.",
    "f_jenny": "Si vous cherchez à joindre Jenny, elle n'est pas là pour le moment. Veuillez rappeler plus tard.",
    "f_wifi_setup": "Configuration Wi-Fi. Le téléphone redémarre avec son propre réseau Wi-Fi. Rejoignez-le depuis un "
                    "téléphone ou un ordinateur, puis ouvrez cent quatre-vingt-douze, point, cent soixante-huit, "
                    "point, quatre, point, un, dans un navigateur.",
    # The payphone: "coin_dep" <the price> "coin_cents", or f_coin_deposit for a price past the numbers.
    "coin_dep": "Veuillez insérer",
    "coin_cents": "centimes.",
    "f_coin_deposit": "Veuillez insérer des pièces.",
    "f_coin_thanks": "Merci.",
    "f_coin_nickel": "J'ai faim !",
    "f_coin_dime": "Miam miam.",
    "f_coin_quarter": "Merci.",
    "f_point": "point",
    **{f"f_{i}": w for i, w in enumerate(
        ["zéro", "un", "deux", "trois", "quatre", "cinq", "six", "sept", "huit", "neuf"])},
}
def number_fr(n: int) -> str:
    """0-199 in French words (France's forms: soixante-dix, quatre-vingts), so the voice can't misread digits."""
    small = ["zéro", "un", "deux", "trois", "quatre", "cinq", "six", "sept", "huit", "neuf", "dix", "onze", "douze",
             "treize", "quatorze", "quinze", "seize", "dix-sept", "dix-huit", "dix-neuf"]
    tens = {20: "vingt", 30: "trente", 40: "quarante", 50: "cinquante", 60: "soixante"}
    if n >= 100:
        return "cent" if n == 100 else "cent " + number_fr(n - 100)
    if n < 20:
        return small[n]
    if n < 70:
        t, u = n - n % 10, n % 10
        return tens[t] if u == 0 else f"{tens[t]} et un" if u == 1 else f"{tens[t]}-{small[u]}"
    if n < 80:
        return "soixante et onze" if n == 71 else "soixante-" + small[n - 60]
    return "quatre-vingts" if n == 80 else "quatre-vingt-" + small[n - 80]


NUMBERS_FR = {f"n{i}": number_fr(i) for i in range(0, 111)}
# The speech engine sounds the "t" of quatre-vingt-un to -neuf and -onze, which is silent, so these are given in phonemes.
NUMBERS_FR.update({f"n{80 + i}": f"/katʁəvɛ̃{u}/" for i, u in enumerate(
    ["", "ˈœ̃", "dˈø", "tʁwˈa", "kˈatʁ", "sˈɛ̃k", "sˈis", "sˈɛt", "yˈit", "nˈœf", "dˈis", "ˈɔ̃z", "dˈuz", "tʁˈɛz",
     "katˈɔʁz", "kˈɛ̃z", "sˈɛz", "disˈɛt", "dizyˈit", "diznˈœf"])})
NUMBERS_FR["n80"] = "/katʁəvˈɛ̃/"
NUMBERS_FR["n101"] = "cent|un"        # the voice can't say it in one go

# ---- Italian ----
PHRASES_IT = {
    "intro": "Ecco il meteo.",
    "now": "Al momento,",
    "and": "e",
    "degrees": "gradi.",
    "today": "Oggi,",
    "tonight": "Stasera,",
    "tomorrow": "Domani,",
    "high": "con una massima di",
    "low": "e una minima di",
    "low_only": "una minima di",
    "pct_rain": "per cento di probabilità di pioggia.",
    "pct_snow": "per cento di probabilità di neve.",
    "minus": "meno",
    "unavailable": "Spiacenti, il bollettino meteo non è disponibile in questo momento. Riprovate tra qualche minuto.",
    # "Al segnale orario, l'ora sarà: quattordici ore, cinque minuti, e venti secondi, ora locale."
    "clk_at_tone": "Al segnale orario,",
    "clk_will_be": "l'ora sarà:",
    "clk_hour": "ora,",
    "clk_hours": "ore,",
    "clk_minute": "minuto,",
    "clk_minutes": "minuti,",
    "clk_second": "secondo,",
    "clk_seconds": "secondi,",
    "clk_exactly": "in punto,",
    "clk_utc": "tempo coordinato universale.",
    "clk_local": "ora locale.",
    "clk_time": "",                       # Italian has said "ora" already
    "clk_standard": "ora solare.",
    "clk_daylight": "ora legale.",
    "clk_pacific": "ora del Pacifico,",
    "clk_mountain": "ora delle Montagne Rocciose,",
    "clk_central": "ora centrale,",
    "clk_eastern": "ora della costa orientale,",
    "clk_alaska": "ora dell'Alaska,",
    "clk_hawaii": "ora delle Hawaii,",
    "n1f": "un",                          # the clock's one: un'ora, un minuto, un secondo (the weather's is "uno")
    "c_clear": "cielo sereno,",
    "c_mostly_clear": "cielo poco nuvoloso,",
    "c_partly_cloudy": "parzialmente nuvoloso,",
    "c_cloudy": "nuvoloso,",
    "c_fog": "nebbia,",
    "c_drizzle": "pioviggine,",
    "c_freezing_drizzle": "pioviggine gelata,",
    "c_light_rain": "pioggia debole,",
    "c_rain": "pioggia,",
    "c_heavy_rain": "pioggia forte,",
    "c_freezing_rain": "pioggia gelata,",
    "c_light_snow": "neve debole,",
    "c_snow": "neve,",
    "c_heavy_snow": "forti nevicate,",
    "c_showers": "rovesci,",
    "c_heavy_showers": "forti rovesci,",
    "c_snow_showers": "rovesci di neve,",
    "c_thunder": "temporali,",
    "c_thunder_hail": "temporali con grandine,",
    # The clips built into the firmware (gen_bundled_audio.py has the English), by file name.
    "f_operator": "Operatore. Per lasciare un messaggio, componete il due, uno, uno. Oppure componete l'otto, cinque, due "
                  "per un timer. Per le altre funzioni e impostazioni, consultate phone punto local.",
    "f_operator_2line": "Operatore. Per chiamare l'altro telefono, componete il tre, due, uno. Per lasciare un messaggio, "
                        "componete il due, uno, uno. Oppure componete l'otto, cinque, due per un timer. "
                        "Per le altre funzioni e impostazioni, consultate phone punto local.",
    "f_record_prompt": "Registrate il vostro messaggio dopo il segnale acustico, poi riagganciate.",
    "f_am_greeting": "Lasciate un messaggio dopo il segnale acustico.",
    "f_wrong_number": "Il numero da lei selezionato è inesistente. La preghiamo di riagganciare e riprovare.",
    "f_timer_prompt": "Per quanti minuti imposto il timer?",
    "f_timer_done": "Il timer è scaduto.",
    "f_alarm_prompt": "A che ora deve suonare la sveglia? Componete quattro cifre: l'ora, poi i minuti, "
                      "nel formato a ventiquattro ore.",
    "f_alarm_done": "È l'ora della sveglia.",
    "f_msg_none": "Non ci sono nuovi messaggi.",
    "f_msg_menu": "Per riascoltare questo messaggio, componete l'uno. Per cancellarlo, componete il tre. "
                  "Per il messaggio successivo, componete il cinque.",
    "f_msg_next": "Messaggio successivo.",
    "f_msg_menu_last": "Per riascoltare questo messaggio, componete l'uno. Per cancellarlo, componete il tre.",
    "f_jenny": "Se state cercando Jenny, in questo momento non è in casa. Richiamate più tardi, per favore.",
    "f_wifi_setup": "Configurazione Wi-Fi. Il telefono si riavvia con una propria rete Wi-Fi. Collegatevi a quella rete "
                    "da un telefono o da un computer, poi aprite centonovantadue, punto, centosessantotto, "
                    "punto, quattro, punto, uno, in un browser.",
    # The payphone: "coin_dep" <the price> "coin_cents", or f_coin_deposit for a price past the numbers.
    "coin_dep": "Inserite",
    "coin_cents": "centesimi.",
    "f_coin_deposit": "Inserite le monete, per favore.",
    "f_coin_thanks": "Grazie.",
    "f_coin_nickel": "Ho fame!",
    "f_coin_dime": "Gnam gnam.",
    "f_coin_quarter": "Grazie.",
    "f_point": "punto",
    **{f"f_{i}": w for i, w in enumerate(
        ["zero", "uno", "due", "tre", "quattro", "cinque", "sei", "sette", "otto", "nove"])},
}


def number_it(n: int) -> str:
    """0-199 in Italian words."""
    small = ["zero", "uno", "due", "tre", "quattro", "cinque", "sei", "sette", "otto", "nove", "dieci", "undici",
             "dodici", "tredici", "quattordici", "quindici", "sedici", "diciassette", "diciotto", "diciannove"]
    tens = {20: "venti", 30: "trenta", 40: "quaranta", 50: "cinquanta", 60: "sessanta", 70: "settanta",
            80: "ottanta", 90: "novanta"}
    if n >= 100:
        return "cento" if n == 100 else "cento" + number_it(n - 100)
    if n < 20:
        return small[n]
    t, u = n - n % 10, n % 10
    if u == 0:
        return tens[t]
    if u in (1, 8):
        return tens[t][:-1] + small[u]        # ventuno, ventotto
    return tens[t] + ("tré" if u == 3 else small[u])


NUMBERS_IT = {f"n{i}": number_it(i) for i in range(0, 111)}

# language -> (default Kokoro voice, phrases, numbers)
LANGS = {
    "en": (gen_prompt.DEFAULT_KOKORO_VOICE, PHRASES, NUMBERS),
    "fr": ("ff_siwis", PHRASES_FR, NUMBERS_FR),
    "it": ("if_sara", PHRASES_IT, NUMBERS_IT),
}
SILENCE = b"\xff" * 320    # 40 ms of mu-law silence, for a clip a language leaves empty


def ffmpeg(args: list[str]) -> str:
    r = subprocess.run(["ffmpeg", "-hide_banner", "-nostats", "-y", *args], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"ffmpeg failed: {r.stderr[-400:]}")
    return r.stderr


def render(text: str, voice: str, engine: str, td: Path) -> bytes:
    """One clip as raw 8 kHz mu-law bytes, silence trimmed, peak just under full scale."""
    pause = re.match(r"\[(\d+)\]", text)
    if pause:
        return b"\xff" * (8 * int(pause.group(1))) + render(text[pause.end():], voice, engine, td)
    if "|" in text:
        return (b"\xff" * 240).join(render(part, voice, engine, td) for part in text.split("|"))
    raw = gen_prompt.synthesize(text, engine, None, "en-us", "Samantha", td / "raw.wav", True, voice)
    filters = "aresample=8000," + TRIM
    out = ffmpeg(["-i", str(raw), "-af", filters + ",volumedetect", "-f", "null", "-"])
    m = re.search(r"max_volume:\s*(-?[\d.]+) dB", out)
    gain = PEAK_DB - float(m.group(1)) if m else 0.0
    dst = td / "clip.raw"
    ffmpeg(["-i", str(raw), "-af", f"{filters},volume={gain:.2f}dB", "-ac", "1", "-ar", "8000",
            "-c:a", "pcm_mulaw", "-f", "mulaw", str(dst)])
    return dst.read_bytes()


def read_pack(path: Path) -> dict[str, bytes]:
    """The clips of an existing pack (empty if there is none), so a run can keep them as they are."""
    if not path.exists():
        return {}
    b = path.read_bytes()
    pos, index, data = 12, "", b""
    while pos + 8 <= len(b):
        tag, size = b[pos:pos + 4], struct.unpack("<I", b[pos + 4:pos + 8])[0]
        body = b[pos + 8:pos + 8 + size]
        if tag == b"wxix":
            index = body.decode()
        elif tag == b"data":
            data = body
        pos += 8 + size + (size & 1)
    clips = {}
    for line in index.splitlines()[1:]:
        if line.startswith("#"):
            continue
        name, off, length = line.split()
        clips[name] = data[int(off):int(off) + int(length)]
    return clips


def chunk(tag: bytes, body: bytes) -> bytes:
    return tag + struct.pack("<I", len(body)) + body + (b"\0" if len(body) & 1 else b"")


# IMA ADPCM, 4 bits a sample: what the half-size pack for 8 MB boards is stored as. The same tables and
# steps as components/audio_convert's ima_adpcm.h, which plays it. Each clip starts from zero, low nibble first.
IMA_STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
            107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
            876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
            5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
            27086, 29794, 32767]
IMA_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8]
SMALL_FORMAT = 0xAD04      # the fmt chunk's format tag: ours alone, since standard IMA WAVs are cut into blocks


def ulaw_to_pcm(b: int) -> int:
    b = ~b & 0xFF
    v = (((b & 0x0F) << 3) + 0x84) << (b >> 4 & 7)
    return 0x84 - v if b & 0x80 else v - 0x84


def ima_encode_all(clips: list[bytes], beam: int = 16) -> list[bytes]:
    """mu-law clips as 4-bit IMA ADPCM. Choosing each sample's nearest code leaves audible noise, so this keeps
    the `beam` best code sequences at every sample and takes the best one at the end of the clip: several dB
    less noise from the same decoder. Clips of similar length are done together, which is what makes it quick."""
    import numpy as np
    pcm = np.array([ulaw_to_pcm(b) for b in range(256)], np.int64)
    steps, moves = np.array(IMA_STEP, np.int64), np.array(IMA_INDEX * 2, np.int64)
    codes = np.arange(16)
    sign = np.where(codes & 8, -1, 1)
    out: list[bytes] = [b""] * len(clips)
    order = sorted(range(len(clips)), key=lambda k: len(clips[k]))
    for g in range(0, len(order), 24):
        group = order[g:g + 24]
        n, t_max = len(group), max(len(clips[k]) for k in group)
        want = np.zeros((n, t_max), np.int64)
        for r, k in enumerate(group):
            want[r, :len(clips[k])] = pcm[np.frombuffer(clips[k], np.uint8)]
        rows = np.arange(n)[:, None]
        pred, index = np.zeros((n, beam), np.int64), np.zeros((n, beam), np.int64)
        cost = np.full((n, beam), np.inf)
        cost[:, 0] = 0
        path = np.zeros((t_max, n, beam), np.uint8)     # the code taken (low nibble) and the state it came from (high)
        for t in range(t_max):
            step = steps[index][:, :, None]
            delta = (step >> 3) + (step * (codes >> 2 & 1)) + ((step >> 1) * (codes >> 1 & 1)) + ((step >> 2) * (codes & 1))
            p = np.clip(pred[:, :, None] + sign * delta, -32768, 32767)
            total = (cost[:, :, None] + (p - want[:, t, None, None]) ** 2.0).reshape(n, -1)
            # The same decoder state reached twice is one state: keep the cheaper, or copies would fill the beam.
            state = (p * 128 + np.clip(index[:, :, None] + moves, 0, 88)).reshape(n, -1)
            by = np.lexsort((total, state))
            ordered = np.take_along_axis(state, by, 1)
            again = np.zeros_like(ordered, bool)
            again[:, 1:] = ordered[:, 1:] == ordered[:, :-1]
            np.put_along_axis(total, by, np.where(again, np.inf, np.take_along_axis(total, by, 1)), 1)
            pick = np.argpartition(total, beam - 1, 1)[:, :beam]
            cost, chosen = total[rows, pick], state[rows, pick]
            pred, index = chosen >> 7, chosen & 127
            path[t] = pick                              # = came_from * 16 + code
            for r in np.nonzero([len(clips[k]) == t + 1 for k in group])[0]:
                k, b = group[r], int(np.argmin(cost[r]))
                seq = np.zeros(t + 1 + (t + 1 & 1), np.uint8)
                for u in range(t, -1, -1):
                    v = int(path[u, r, b])
                    seq[u], b = v & 15, v >> 4
                out[k] = (seq[0::2] | seq[1::2] << 4).tobytes()
    return out


def build_pack(clips: dict[str, bytes], lang: str = "en", small: bool = False) -> bytes:
    data, index = bytearray(), [f"AR-WX {PACK_VERSION}"]
    if lang != "en":
        index.append(f"#lang {lang}")
    if small:
        index.append("#codec ima4")
        clips = dict(zip(clips, ima_encode_all(list(clips.values()))))
    for name, audio in clips.items():
        index.append(f"{name} {len(data)} {len(audio)}")
        data += audio
    fmt = struct.pack("<HHIIHH", 7, 1, 8000, 8000, 1, 8)   # mu-law, mono, 8 kHz, 8 bits
    if small:
        fmt = struct.pack("<HHIIHH", SMALL_FORMAT, 1, 8000, 4000, 1, 4)
    body = b"WAVE" + chunk(b"fmt ", fmt) + chunk(b"wxix", ("\n".join(index) + "\n").encode()) + chunk(b"data", bytes(data))
    return b"RIFF" + struct.pack("<I", len(body)) + body


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", default="kokoro", choices=("auto", "kokoro", "piper"))
    ap.add_argument("--lang", default="en", choices=sorted(LANGS))
    ap.add_argument("--kokoro-voice", help="default: the language's own voice (af_sarah, ff_siwis, if_sara)")
    ap.add_argument("--keep-existing", action="store_true",
                    help="keep the clips already in the pack as they are and speak only the new ones")
    ap.add_argument("--redo", metavar="NAMES", default="",
                    help="with --keep-existing: speak these clips again too (comma-separated; n80-n99 is a range)")
    ap.add_argument("--upload", metavar="HOST", help="also upload the pack to this board")
    args = ap.parse_args()

    clips: dict[str, bytes] = {}
    voice, phrases, numbers = LANGS[args.lang]
    args.kokoro_voice = args.kokoro_voice or voice
    missing = set(PHRASES) - set(phrases)
    if missing:
        sys.exit(f"{args.lang} has no text for: {', '.join(sorted(missing))}")
    jobs = {**phrases, **numbers}
    pak = OUT / f"weather_{args.lang}.pak"
    have = read_pack(pak) if args.keep_existing else {}
    for name in filter(None, args.redo.split(",")):
        r = re.fullmatch(r"n(\d+)-n(\d+)", name)
        for n in ([f"n{i}" for i in range(int(r[1]), int(r[2]) + 1)] if r else [name]):
            if n not in jobs:
                sys.exit(f"--redo: no clip called {n}")
            have.pop(n, None)
    with tempfile.TemporaryDirectory() as td:
        for i, (name, text) in enumerate(jobs.items(), 1):
            if name in have:
                clips[name] = have[name]
                continue
            clips[name] = render(text, args.kokoro_voice, args.engine, Path(td)) if text else SILENCE
            print(f"[{i}/{len(jobs)}] {name}: {text!r} ({len(clips[name])} bytes)", flush=True)

    OUT.mkdir(parents=True, exist_ok=True)
    # Two sizes: the full pack, and "_small" at half the size for boards with 8 MB of flash and no microSD card.
    # English has no built-in messages in its pack, so its full size (1 MB) fits those boards as it is.
    for suffix in ("",) if args.lang == "en" else ("", "_small"):
        pack = build_pack(clips, args.lang, small=bool(suffix))
        name = f"weather_{args.lang}{suffix}"
        (OUT / f"{name}.pak").write_bytes(pack)
        manifest = {"version": PACK_VERSION, "lang": args.lang, "clips": len(clips), "size": len(pack),
                    "sha256": hashlib.sha256(pack).hexdigest(), "voice": args.kokoro_voice}
        (OUT / f"{name}.json").write_text(json.dumps(manifest, indent=1) + "\n")
        print(f"wrote {OUT / name}.pak ({len(pack)} bytes, {sum(map(len, clips.values())) / 8000:.0f} s of speech) and {name}.json")
    if args.upload:
        gen_prompt.upload(pak, args.upload, "weather_en.pak")   # the one name a board keeps its pack under


if __name__ == "__main__":
    main()
