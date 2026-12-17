/*
 * What the two halves of this component say to each other.
 *
 * bitbang_settings.c is the registry, the wire protocol and the dispatch: it
 * knows what a setting is, what a declaration looks like on the wire, and how a
 * value gets from JSON into a setter. persist.c is what happens to a value
 * between boots: which are worth keeping, when they are written out, and what
 * is applied at registration.
 *
 * They were one file, and by the end of a day's work on persistence that file
 * was four concerns and fourteen hundred lines. The seam below is where it came
 * apart cleanly: a handful of functions, each of which is genuinely wanted on
 * the other side, and no shared state at all -- persist.c keeps its own list of the
 * tables it was handed rather than reaching into the registry's.
 *
 * Neither half is reachable from outside the component. bitbang_settings.h is
 * the interface; this is plumbing.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"
#include "esp_err.h"
#include "bitbang_settings.h"

/* -- what persist.c offers ----------------------------------------------- */

/*
 * Take this table's defaults, then put back what was saved for it.
 *
 * Called once per table, from registration, with the table the registry just
 * accepted. The order inside is the point of the function and is described
 * where it is implemented.
 */
void bb_persist_adopt(const bitbang_setting_t *settings, size_t count,
                      bitbang_settings_init_t init);

/*
 * A write succeeded, so the value is worth keeping.
 *
 * Called from the one place every write goes through. Decides for itself
 * whether this setting is one to keep, and batches rather than writing now.
 */
void bb_persist_on_write(const bitbang_setting_t *s);

/*
 * What this setting read as when its table registered, or NULL.
 *
 * Only for a setting that declared no default of its own -- the registry asks
 * this after finding `defval` empty. It is a default like any other from the
 * outside, which is why nothing above this line distinguishes them.
 */
const char *bb_persist_default(const bitbang_setting_t *s);

/* -- what bitbang_settings.c offers -------------------------------------- */

/* Whether a value can be written to this setting at all: the setter exists and
 * the table did not declare it readonly. Persistence needs the same answer --
 * a setting nothing can write is a setting nothing can restore. */
bool bb_setting_writable(const bitbang_setting_t *s);

/* Text as a value of the setting's declared type, or NULL for text that cannot
 * be one. Shared because a reset parses a declared default with it while a
 * restore parses a saved one. */
cJSON *bb_setting_text_as_value(const bitbang_setting_t *s, const char *text);

/* The inverse: a value as the text a setting keeps, "true", "42" or the
 * string, into buf as snprintf would, returning the length it needed. -1 for a
 * value with no such text: not a bool, a whole number or a string. */
int bb_value_text(const cJSON *v, char *buf, size_t n);

/* The setting's current value in its own type, which the caller deletes; NULL
 * when there is nothing to read it with, or for an ACTION. */
cJSON *bb_setting_value(const bitbang_setting_t *s);

/* The one door every write goes through: dispatch to the setter, check the
 * range, bump the revision, keep the value. A restore uses it so that a value
 * out of flash meets exactly what a value out of a POST meets. */
esp_err_t bb_setting_apply(const bitbang_setting_t *s, const cJSON *v,
                           char *err, size_t errlen);

/* The lock that serializes writes against building a declaration. Recursive,
 * so calling it from inside a write is safe -- which a flush does. */
void bb_settings_lock(void);
void bb_settings_unlock(void);
