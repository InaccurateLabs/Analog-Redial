#include "i18n.h"

/* The pages are translated in the browser (webui/tr.js), from a dictionary the
 * board only stores and serves. Loading a table here cost up to 96 KB of RAM,
 * which a board in a call doesn't have. i18n_str() stays so call sites keep
 * their keys, and always gives the English text. */
const char *i18n_str(const char *key, const char *fallback)
{
    (void)key;
    return fallback;
}

void i18n_invalidate_cache(void) { }
