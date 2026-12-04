/*
 * Who may do what: the permission bits a session holds (bitbang-docs
 * device-access.md, *The mask*).
 *
 * Every session gets a mask at verify, from the code it presented, and
 * everything after asks the mask, never which code it was. Bits are
 * independent permissions, not levels.
 *
 * Bits 0-31 are BitBang's -- core 0-15, modules 16-31 -- and 32-63 are the
 * app's. A mask is a uint64_t on the device and never a number on the wire:
 * JavaScript holds integers exactly only to 2^53, so it travels as names.
 */
#pragma once

#include <stdint.h>

/* -- core, 0-15 -- */
#define BB_ACCESS_APP            (1ull << 0)   /* the app's pages and HTTP, through the bridge */
#define BB_ACCESS_SETTINGS_READ  (1ull << 1)   /* the settings page: values that aren't secret, status */
#define BB_ACCESS_SETTINGS       (1ull << 2)   /* changing the settings that aren't admin-only */
#define BB_ACCESS_CONSOLE        (1ull << 3)   /* reading the console */
#define BB_ACCESS_CONSOLE_INPUT  (1ull << 4)   /* typing into the console */
#define BB_ACCESS_RESTART        (1ull << 5)   /* restarting the device */
#define BB_ACCESS_OTA            (1ull << 6)   /* firmware upload */
#define BB_ACCESS_WIFI           (1ull << 7)   /* Wi-Fi credentials and apply */
#define BB_ACCESS_BACKUP         (1ull << 8)   /* export and import, secrets included */
#define BB_ACCESS_CODES          (1ull << 9)   /* who gets in: the share link, the PIN */
#define BB_ACCESS_RESET          (1ull << 10)  /* factory reset, when there is one */
/* 11-15: core, spare */

/* -- modules, 16-31 -- */
#define BB_ACCESS_CAMERA         (1ull << 16)  /* the camera's video and audio streams */
#define BB_ACCESS_IO             (1ull << 17)  /* driving pins */
#define BB_ACCESS_MODULES        (0xffffull << 16)

/* -- the app's, 32-63: named in the app's config -- */
#define BB_ACCESS_APP_BITS       (0xffffffffull << 32)

/* The owner: every bit, including any a later firmware adds. Nothing
 * computes a mask up to this; a mask that equals it is the owner's. */
#define BB_ACCESS_ALL            UINT64_MAX

/* What a share link may do: use the device, not change or maintain it. The
 * module bits are all of them, present or not -- a module that isn't built
 * in has no door for its bit to open. The app's bits are its own to give. */
#define BB_ACCESS_SHARE          (BB_ACCESS_APP | BB_ACCESS_SETTINGS_READ | BB_ACCESS_MODULES)

/* The device's codes, by role. The owner code is the admin link's; the
 * share code is the one device URLs have always carried. */
typedef enum {
    BB_CODE_OWNER = 0,
    BB_CODE_SHARE = 1,
    BB_CODE_COUNT,
} bb_code_role_t;
