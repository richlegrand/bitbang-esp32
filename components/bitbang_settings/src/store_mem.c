/* The host half of settings_store.h: a table in memory, for the linux target.
 *
 * Not a stub that answers false. The restore path -- a saved value going back
 * through the same range check and the same setter a POST would meet, and being
 * refused by name when a later build narrowed its declaration -- is the part of
 * this worth a test, and it cannot be reached without a store that gives
 * something back. So the host gets one that lasts as long as the process.
 *
 * Which also makes the policy testable both ways round: register a table, write
 * a value, register it again and see the value come back; or narrow a range
 * between the two and see the value refused.
 */
#include "settings_store.h"

#include <stdio.h>
#include <string.h>

/* Bigger than any table plus the builtins, and a test that outgrows it should
 * hear about it rather than start losing values. */
#define SLOTS 64

static struct {
    char key[BB_SETTING_KEY_MAX];
    char text[BB_STORE_VALUE_MAX];
    bool used;
} s_slots[SLOTS];

static int slot_of(const char *key, bool make)
{
    int free_slot = -1;

    for (int i = 0; i < SLOTS; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].key, key) == 0) {
            return i;
        }
        if (!s_slots[i].used && free_slot < 0) {
            free_slot = i;
        }
    }
    if (!make || free_slot < 0) {
        if (make) {
            fprintf(stderr, "bb_store: out of slots at \"%s\"; raise SLOTS\n",
                    key);
        }
        return -1;
    }
    snprintf(s_slots[free_slot].key, sizeof(s_slots[free_slot].key), "%s", key);
    s_slots[free_slot].used = true;
    return free_slot;
}

bool bb_store_put(const char *key, const char *text)
{
    int i = slot_of(key, true);
    if (i < 0) {
        return false;
    }
    snprintf(s_slots[i].text, sizeof(s_slots[i].text), "%s", text);
    return true;
}

bool bb_store_get(const char *key, char *buf, size_t n)
{
    int i = slot_of(key, false);
    if (i < 0 || strlen(s_slots[i].text) >= n) {
        return false;
    }
    snprintf(buf, n, "%s", s_slots[i].text);
    return true;
}

/* True, and then nothing happens.
 *
 * Which is the useful answer here rather than a lazy one. Returning false would
 * make the caller write through, and then there would be no pending state for a
 * test to observe and batching would be the one thing this store exists to make
 * testable that it could not test. Returning true and never firing leaves the
 * pending set exactly where it is until something calls
 * bitbang_settings_flush -- so a test asserts "written, but not in the store
 * yet", flushes, and asserts again, with no clock in the assertion.
 *
 * A real program on this target would therefore never persist anything by
 * itself. There are no real programs on this target.
 */
bool bb_store_defer(void (*fn)(void), unsigned ms)
{
    (void) fn;
    (void) ms;
    return true;
}

/* Test support, declared where the tests can see it rather than in the header:
 * on a device there is no such thing as forgetting everything at once, and an
 * API that exists on one target only should not look like part of the contract.
 */
void bb_store_clear_for_test(void);

void bb_store_clear_for_test(void)
{
    memset(s_slots, 0, sizeof(s_slots));
}
