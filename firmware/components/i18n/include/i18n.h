/*
 * i18n.h -- UI strings.
 *
 * The board sends every page in English. Translation happens in the browser:
 * webui/tr.js fetches the chosen language's dictionary (English text ->
 * translated text, stored on the board as i18n_<lang>.json, plain or gzipped)
 * and swaps the text in place. See docs/translating.md. The board spends no
 * memory on it. An earlier design looked strings up here, from a table held in
 * RAM (up to 96 KB), which a board in a call doesn't have.
 *
 * i18n_str() is kept so call sites keep their keys; it returns `fallback`,
 * which must be the real English text.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Returns `fallback` (see above). */
const char *i18n_str(const char *key, const char *fallback);

/* Does nothing now; kept for callers. */
void i18n_invalidate_cache(void);

#ifdef __cplusplus
}
#endif
