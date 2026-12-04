/*
 * The permission bits' names, and what each role's code grants
 * (bitbang-docs device-access.md, *The mask*). Portable C, so the settings
 * host tests can link it.
 */
#include <stdio.h>
#include "bitbang_access.h"

/* Names for people, bits for the device. In bit order, so a mask's names come
 * out in the same order every time. */
static const struct {
    uint64_t    bit;
    const char *name;
} NAMES[] = {
    { BB_ACCESS_APP,           "app" },
    { BB_ACCESS_SETTINGS_READ, "settings.read" },
    { BB_ACCESS_SETTINGS,      "settings" },
    { BB_ACCESS_CONSOLE,       "console" },
    { BB_ACCESS_CONSOLE_INPUT, "console.input" },
    { BB_ACCESS_RESTART,       "restart" },
    { BB_ACCESS_OTA,           "ota" },
    { BB_ACCESS_WIFI,          "wifi" },
    { BB_ACCESS_BACKUP,        "backup" },
    { BB_ACCESS_CODES,         "codes" },
    { BB_ACCESS_RESET,         "reset" },
    { BB_ACCESS_SETTINGS_ADMIN, "settings.admin" },
    { BB_ACCESS_CAMERA,        "camera" },
    { BB_ACCESS_IO,            "io" },
};

uint64_t bb_access_for_role(int role)
{
    switch (role) {
    case BB_CODE_OWNER: return BB_ACCESS_ALL;
    case BB_CODE_SHARE: return BB_ACCESS_SHARE;
    default:            return 0;
    }
}

size_t bb_access_names(uint64_t mask, char *buf, size_t cap)
{
    size_t len = 0;
    if (cap > 0) {
        buf[0] = '\0';
    }
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        if (!(mask & NAMES[i].bit)) {
            continue;
        }
        size_t room = len < cap ? cap - len : 0;
        int n = snprintf(room ? buf + len : NULL, room, "%s%s",
                         len ? "," : "", NAMES[i].name);
        if (n > 0) {
            len += (size_t) n;
        }
    }
    return len;
}
