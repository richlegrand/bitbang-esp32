/*
 * Where a setting's value sits between boots.
 *
 * Two lines of it, so that everything interesting stays portable. Which values
 * are worth keeping, what they look like as text, when they are read back and
 * in what order relative to taking defaults -- all of that is policy, it is all
 * in bitbang_settings.c, and it all runs on the linux target under Unity. What
 * is left here is a key and a string going to flash and coming back, which is
 * the only part that needs a device.
 *
 * That is the same line CMakeLists.txt draws through this component for
 * builtins.c, and for the same reason: the half that is protocol should be
 * testable without hardware, and the half that is this board should be small
 * enough to see at a glance.
 *
 * The linux implementation keeps values in memory for the life of the process.
 * Not a stub returning false -- a store that never returns anything makes the
 * restore path untestable, which is most of what there is to get wrong.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* The longest key NVS will take, NUL included -- and the longest namespace
 * name, which is the same limit. Stated here so the portable half can check a
 * key without including nvs.h. */
#define BB_STORE_KEY_MAX 16

/* A component's keys are `<protocol>.<key>`, and the protocol becomes the
 * namespace: `console.log_level` is kept as `log_level` in `bb_console`. So the
 * protocol can be as long as a namespace name less the "bb_" in front of it,
 * and the part after the dot as long as an NVS key. */
#define BB_STORE_PREFIX_MAX (BB_STORE_KEY_MAX - 1 - 3)

/* The longest setting key, NUL included: a protocol, a dot, and an NVS key. */
#define BB_SETTING_KEY_MAX (BB_STORE_PREFIX_MAX + 1 + BB_STORE_KEY_MAX)

/* Where an application's settings are kept: keys with no dot. */
#define BB_STORE_APP_NAMESPACE "bb_settings"

/*
 * Where a setting's value is kept: the namespace in `ns`, and in `*nvs_key` a
 * pointer into `key` at the name it is kept under.
 *
 * Portable, and in persist.c rather than in the NVS half, so the host tests can
 * see which namespace a key lands in -- the one fact about storage that a wrong
 * answer would hide until a device lost a value.
 *
 * False for a key that has no place: a name too long for NVS, an empty or
 * over-long protocol, more than one dot, or a protocol of "settings", whose
 * namespace is the application's.
 */
bool bb_store_locate(const char *key, char ns[BB_STORE_KEY_MAX],
                     const char **nvs_key);

/* And the longest value, NUL included. Here rather than in either half,
 * because it is the one number both of them have to agree about: a store with
 * a smaller buffer than the caller formats into would refuse values for a
 * reason the caller could not see.
 *
 * Thirty-two covers what the tables hold -- "Grayscale" is the widest choice,
 * an IP address is fifteen. A device name could outgrow it and declares a
 * default of its own. Too long is reported and skipped, never truncated: a
 * truncated value is one the setting would refuse, and refusing it later says
 * nothing about where it came from. */
#define BB_STORE_VALUE_MAX 32

/* True when the value is now kept. False is not fatal anywhere: a device that
 * cannot write flash should go on working with the settings it has. */
bool bb_store_put(const char *key, const char *text);

/* True when `key` had a value and it fits in `n`. False for never saved, saved
 * as some other type, too long, or no store at all. */
bool bb_store_get(const char *key, char *buf, size_t n);

/*
 * Ask for `fn` about `ms` from now, replacing any request already outstanding.
 *
 * Here because a clock is a platform facility in the same way flash is -- the
 * linux target has esp_timer's header and not its implementation, which is a
 * fair hint that a portable file should not be calling it. What is portable is
 * everything above this line: which settings are pending, how long to wait, and
 * what to do when the wait is over. That all stays in bitbang_settings.c.
 *
 * False means no callback is coming and the caller should write straight
 * through -- losing the batching, which is a cost, rather than the value, which
 * would be a defect.
 *
 * The host implementation returns true and never calls back, so a test holds
 * the pending state as long as it likes and flushes when it wants to look. That
 * is the only way to assert batching without asserting on a clock.
 */
bool bb_store_defer(void (*fn)(void), unsigned ms);
