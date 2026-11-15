/* Between bitbang_console.c (the ring) and console_crash.c (the boot counter
 * and the saved crash). Not public: see bitbang_console.h for that. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_system.h"

/* The crash excerpt: the last this many bytes of the ring at the boot after a
 * crash. Part of the ring, not beside it -- it is a copy of the ring's tail, so
 * it can never be larger (checked in bitbang_console.c). A build configured
 * before the option existed lacks it until it reconfigures. */
#ifdef CONFIG_BITBANG_CONSOLE_CRASH_BYTES
#define CONSOLE_CRASH_BYTES CONFIG_BITBANG_CONSOLE_CRASH_BYTES
#else
#define CONSOLE_CRASH_BYTES 8192
#endif

/* What the boot that crashed said about itself, from the ring's header. */
typedef struct {
    uint32_t boot;
    uint32_t in_a_row;
    char     app[32];
    char     elf[9];
} console_prev_t;

/* This boot's number: the counter in NVS, incremented. 0 when NVS is not
 * available, which only costs the "n boots ago" arithmetic. */
uint32_t console_boot_next(void);

/* The boot after a crash: copy the ring's tail to NVS with what dates it.
 * Called once the ring has been adopted and before anything new is logged.
 * Returns true when a crash was saved. */
bool console_crash_save(const console_prev_t *prev, esp_reset_reason_t why,
                        uint32_t in_a_row);

/* The boot after a crash, before console_crash_save: when the project writes
 * core dumps to flash, put the dump's summary -- reason, task, PC, backtrace
 * -- into the ring at the end of the crashed boot's output, so the saved
 * crash carries it. Nothing without core dumps configured. */
void console_coredump_note(const console_prev_t *prev, esp_reset_reason_t why);

/* Read the saved crash's description from NVS, for every later boot. */
void console_crash_load(void);

/* Say so on the serial port: the whole excerpt on the boot after the crash,
 * one line on later boots while nobody has looked at it. */
void console_crash_announce(bool saved_now, uint32_t this_boot);

/* To the serial port only, not the ring: the excerpt printed at boot is already
 * the ring's own history, and writing it in again would put the crash in the
 * log twice. */
void console_serial_write(const char *p, size_t n);
