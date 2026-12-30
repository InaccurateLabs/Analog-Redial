# Translating the web pages

The board's web pages can be shown in another language. French and Italian are the first two, and both are drafts: corrections are welcome, and so are new languages.

You don't need to build firmware or know how to program to fix a translation. A translation is one text file.

## Using a translation

1. Open the board's web page and go to **Settings → General → Language**.
2. Pick the language and press **Get the translation**. The board fetches the file from this project on GitHub, keeps it, and switches to it.
3. Press it again later to pick up corrections.

Text that has no translation yet stays in English. Spoken messages have their own file, the voice pack: see [Spoken messages](#spoken-messages) below.

## How it works

The board always sends its pages in English. When another language is chosen, the page also loads a small script that reads the translation file from the board and swaps each English text for its translation, in your browser. The board itself spends no memory on it.

A translation file is a list of pairs, English on the left and the translation on the right:

```json
{
 "_meta": { "lang": "fr", "name": "Français" },
 "strings": {
  "Save": "Enregistrer",
  "Line {0}": "Ligne {0}",
  "Messages left with dial code {0}. Built-in audio is under <1>Settings</1>.": "Messages laissés avec le code {0}. Les sons intégrés sont dans <1>Réglages</1>."
 }
}
```

The files are in [`firmware/assets/i18n/`](https://github.com/InaccurateLabs/Analog-Redial/tree/main/firmware/assets/i18n): `fr.json` for French, `it.json` for Italian, and so on, named by the two-letter language code.

## Fixing a translation

Found a word that is wrong, or a sentence that reads badly? Either tell us (a message on Discord or a GitHub issue with the English text and your better version is enough), or change it yourself:

1. Open the language's file on GitHub, for example [`fr.json`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/assets/i18n/fr.json), and press the pencil (Edit).
2. Search for the text as it appears on the page, and change the right-hand side only.
3. Press **Commit changes** and then **Create pull request**.

You don't have to review every line. Fix what you notice while using the phone.

### The three rules

Change only the text to the right of the colon, and keep these as they are:

| In the text | What it is | Rule |
|---|---|---|
| `{0}`, `{1}`, `{name}`, `{host}` | A number or a name the board fills in | Keep every one. You may move them and change their order. |
| `<1>…</1>`, `<2>…</2>` | A link or bold text | Keep the tags, translate the words between them. You may move them. |
| `<1/>`, `<br>` | A value, a command or a line break | Keep it, don't put words inside. |

If one of them goes missing, that sentence simply stays in English on the page, so a mistake can't break the board.

Leave the right-hand side empty (`""`) for a text that should stay as it is.

### Trying your change before sending it

Under **Settings → General → Language → For translators**:

- **Try a translation file from this computer** loads a file you saved and edited, without GitHub.
- **List the texts that have no translation while I browse** shows a small button in the corner of every page counting the texts it could not translate. Press it to copy the list.

## Adding a language

1. Copy [`catalog.json`](https://github.com/InaccurateLabs/Analog-Redial/blob/main/firmware/assets/i18n/catalog.json)'s list of English texts into a new file named for your language (`de.json`, `es.json`, `it.json`), in the same format as `fr.json`, with an empty right-hand side for each text. With the repository checked out, `python3 firmware/bringup/i18n_tool.py update de` does this for you.
2. Translate as much as you like. A partly translated file works: the rest stays English.
3. Send a pull request.

The board offers the languages that have a translation (French and Italian so far). German and Spanish are known to the firmware and appear once their file is on the board (`firmware/bringup/upload_i18n.py de <board>` puts a draft there), which is how to start one of those. For any other language, open an issue and we'll add it to the list.

## For developers

`firmware/bringup/i18n_tool.py` keeps the files in step with the firmware:

| Command | What it does |
|---|---|
| `i18n_tool.py collect <board> [more boards]` | Reads every page of running boards and writes the English texts to `catalog.json`. Use boards with different hardware and features switched on, so more of the pages are seen. |
| `i18n_tool.py update fr` | Adds texts that are new in the catalogue to `fr.json`, empty. |
| `i18n_tool.py check fr` | Checks that every translation kept its `{0}` and `<1>` marks. |
| `i18n_tool.py stats` | How much of each language is translated. |

`collect` reads real boards, so it can pick up names from your own setup: a Wi-Fi network, a town, a person. It leaves out the ones it can recognize. Put any others, one per line, in `firmware/assets/i18n/.private-words` (git ignores that file), and read the changes to `catalog.json` before you commit them.

`firmware/bringup/upload_i18n.py fr <board>` puts your local `fr.json` on a board.

In the firmware, a value inside a sentence (a name, an address, a file name) should be wrapped in `<span class="v">` or `<code>`, so the sentence around it stays the same for every board and can be translated. An element with the attribute `data-notr` is never translated. The script is `firmware/components/webui/tr.js`, and its header describes exactly how a text is looked up.

## Spoken messages

The weather report, the speaking clock and the built-in messages (operator, answering machine, timer, alarm, wrong number, payphone coins) are spoken from the voice pack, one file per language. When you change the language, the page asks whether to download its voice pack too; Download again on the Weather report card (Settings → Timer, alarm & weather) does the same later. The board takes the pack in its language if the project has one, and the English one otherwise. The payphone's messages are in it too: "please deposit" with the board's own price, and the thank-yous. Your own recordings always stay. A message a speech server made for you in another language ("Insert 25 cents." in English on a board now in Italian) gives way to the pack's version until you switch back; to hear your own words in the new language, write them in that language in the message's box and generate the audio again.

French (`firmware/assets/weather/weather_fr.pak`, voice `ff_siwis`) and Italian (`weather_it.pak`, voice `if_sara`) are the first two. The sentences are in `firmware/bringup/gen_weather_pack.py`, in the tables `PHRASES_FR` and `PHRASES_IT`: one short text per clip, with the same clip names as English. The board joins clips in a fixed order ("Today," + sky + "with a high of" + number + ...), so write each text to sound right in that order; a clip a language doesn't need can be left empty. To fix a wording, change the text there and open a pull request, or just tell us the better sentence. To add a language, copy the table, pick a [Kokoro voice](https://huggingface.co/hexgrad/Kokoro-82M/blob/main/VOICES.md) for it, add both to `LANGS`, and run `./gen_weather_pack.py --lang <code>`.

Text typed into the web pages (your own operator message, a dial code's spoken text) is spoken by the number server, if you use one, in the board's language when the server has a voice for it.
