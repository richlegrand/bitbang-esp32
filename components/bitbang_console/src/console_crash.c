/*
 * The boot counter and the saved crash. device-console.md, "Keeping the crash
 * across a power cycle".
 *
 * The ring survives a reset that keeps the chip powered, so the boot after a
 * crash still has the crashed boot's last output. It copies the tail to NVS,
 * where it outlives a power cycle too, and every later boot can show it. One
 * slot: a new crash replaces the old one, and a crash loop leaves the latest
 * with a count.
 *
 * Written only on the boot after an abnormal reset -- a panic, a watchdog, a
 * CPU lockup. Not on every boot: the next uneventful boot would overwrite the
 * one slot with an uneventful tail, which loses the crash it exists to keep.
 *
 * The boot counter belongs to the console too, so with the console off nothing
 * here runs and nothing is written to NVS. One 32-byte entry per boot is not a
 * wear concern: NVS spreads it over its whole partition.
 *
 * NVS namespace bb_crash, apart from the settings' bb_<protocol> namespaces.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "bitbang_console.h"
#include "console_internal.h"

/* Core dumps are the project's choice, not the console's: with them written
 * to flash in ELF form, the boot after a crash adds the dump's summary to the
 * crash (console_coredump_note); without, nothing here is compiled. The
 * summary's layout is per architecture, and both our chips are Xtensa. */
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF && \
    CONFIG_IDF_TARGET_ARCH_XTENSA
#define HAVE_COREDUMP 1
#include "esp_core_dump.h"
#include "esp_flash.h"
#endif

static const char *TAG = "bb_console";

#define NS           "bb_crash"
#define KEY_BOOT     "boot"
#define KEY_TEXT     "text"
#define KEY_META     "meta"
#define KEY_DUMP     "dump"         /* the last core dump attached, by its tail */
#define META_VERSION 1

/* As stored. Versioned, so a layout change reads as "no crash" rather than as
 * a misread one. */
typedef struct {
    uint32_t version;
    uint32_t boot;          /* the boot that crashed */
    uint32_t reason;        /* esp_reset_reason_t of the reset after it */
    uint32_t uptime_ms;     /* how long it had run; 0 if unknown */
    uint32_t in_a_row;      /* abnormal resets in a row, this one included */
    uint8_t  seen;
    char     app[32];
    char     elf[9];
} meta_t;

static uint32_t s_boot;
static bool     s_have;
static meta_t   s_meta;

uint32_t console_boot_next(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return 0;
    }
    uint32_t n = 0;
    nvs_get_u32(h, KEY_BOOT, &n);       /* absent on the first boot: 0 */
    n++;
    if (nvs_set_u32(h, KEY_BOOT, n) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    s_boot = n;
    return n;
}

/* The crashed boot's uptime, from the last log line in its output: the "1234"
 * of "I (1234) tag: ...". Backwards from the end; 0 when there is no such line
 * (a sketch that only printf'd). */
static uint32_t uptime_of(const char *t, size_t n)
{
    for (size_t i = n; i-- > 2;) {
        if (t[i] != '(' || t[i - 1] != ' ' || strchr("IWEDV", t[i - 2]) == NULL ||
            t[i - 2] == '\0') {
            continue;
        }
        uint32_t v = 0;
        size_t j = i + 1;
        while (j < n && t[j] >= '0' && t[j] <= '9' && v < 400000000u) {
            v = v * 10 + (uint32_t) (t[j] - '0');
            j++;
        }
        if (j > i + 1 && j < n && t[j] == ')') {
            return v;
        }
    }
    return 0;
}

bool console_crash_save(const console_prev_t *prev, esp_reset_reason_t why,
                        uint32_t in_a_row)
{
    uint64_t head = bitbang_console_head();
    uint64_t first = bitbang_console_first();
    size_t n = CONSOLE_CRASH_BYTES;
    if (head - first < n) {
        n = (size_t) (head - first);
    }
    if (n == 0) {
        return false;
    }
    char *buf = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return false;
    }
    uint64_t cursor = head - n;
    size_t got = bitbang_console_read(&cursor, buf, n, NULL);

    meta_t m = {
        .version   = META_VERSION,
        .boot      = prev->boot,
        .reason    = (uint32_t) why,
        .uptime_ms = uptime_of(buf, got),
        .in_a_row  = in_a_row,
        .seen      = 0,
    };
    memcpy(m.app, prev->app, sizeof(m.app));
    memcpy(m.elf, prev->elf, sizeof(m.elf));
    m.app[sizeof(m.app) - 1] = '\0';
    m.elf[sizeof(m.elf) - 1] = '\0';

    bool ok = false;
    nvs_handle_t h;
    if (got > 0 && nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        ok = nvs_set_blob(h, KEY_TEXT, buf, got) == ESP_OK &&
             nvs_set_blob(h, KEY_META, &m, sizeof(m)) == ESP_OK &&
             nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    heap_caps_free(buf);
    if (ok) {
        s_meta = m;
        s_have = true;
    }
    return ok;
}

/* -- the core dump's summary ---------------------------------------------
 *
 * The panic handler writes the reason, registers and backtrace straight to
 * the UART, past stdout, so none of it reaches the ring. With core dumps to
 * flash, the same facts are in the dump, and the boot after reads them back.
 * They go into the ring as the last lines of the crashed boot, where they
 * happened, so the excerpt saved next has them, a viewer's backlog shows
 * them, and the serial excerpt prints them. The backtrace is a line of code
 * addresses, which `idf.py monitor` turns into function names as it prints
 * it; the browser shows them raw, to decode against the crashed image's ELF.
 *
 * A dump stays in flash until the next one replaces it, so a crash whose dump
 * was never written would otherwise be handed the one before. Two guards:
 * only a reset that writes one (a panic, either watchdog through the panic
 * handler) looks at all, and the dump must not be one already attached, known
 * by its last 16 bytes (the checksum's end), kept in NVS. The dump's image
 * must also be the crashed boot's, by ELF SHA; another image's addresses
 * would decode to the wrong functions. The dump itself is left in flash for
 * `idf.py coredump-info`. */
#if HAVE_COREDUMP
static void ring_line(const char *s)
{
    bitbang_console_write(s, strlen(s));
}

/* EXCCAUSE by name, as ESP-IDF's panic handler names it (panic_arch.c). Only
 * meaningful for an exception: an abort() or an assert leaves whatever the
 * register held, so it is printed as a register, beside the reason text,
 * never in place of it. */
static const char *exc_cause_name(uint32_t cause)
{
    static const char *const names[] = {
        "IllegalInstruction", "Syscall", "InstructionFetchError", "LoadStoreError",
        "Level1Interrupt", "Alloca", "IntegerDivideByZero", "PCValue",
        "Privileged", "LoadStoreAlignment", NULL, NULL,
        "InstrPDAddrError", "LoadStorePIFDataError", "InstrPIFAddrError", "LoadStorePIFAddrError",
        "InstTLBMiss", "InstTLBMultiHit", "InstFetchPrivilege", NULL,
        "InstrFetchProhibited", NULL, NULL, NULL,
        "LoadStoreTLBMiss", "LoadStoreTLBMultihit", "LoadStorePrivilege", NULL,
        "LoadProhibited", "StoreProhibited", NULL, NULL,
        "Cp0Dis", "Cp1Dis", "Cp2Dis", "Cp3Dis", "Cp4Dis", "Cp5Dis", "Cp6Dis", "Cp7Dis",
    };
    if (cause < sizeof(names) / sizeof(names[0]) && names[cause] != NULL) {
        return names[cause];
    }
    return "?";
}
#endif

void console_coredump_note(const console_prev_t *prev, esp_reset_reason_t why)
{
#if HAVE_COREDUMP
    if (why != ESP_RST_PANIC && why != ESP_RST_INT_WDT && why != ESP_RST_TASK_WDT) {
        return;
    }
    if (esp_core_dump_image_check() != ESP_OK) {
        ring_line("\n--- core dump: none in flash for this crash ---\n");
        return;
    }
    size_t addr = 0, size = 0;
    uint8_t tail[16];
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size < sizeof(tail) ||
        esp_flash_read(NULL, tail, addr + size - sizeof(tail), sizeof(tail)) != ESP_OK) {
        return;
    }
    nvs_handle_t h;
    bool have_nvs = nvs_open(NS, NVS_READWRITE, &h) == ESP_OK;
    if (have_nvs) {
        uint8_t last[sizeof(tail)];
        size_t len = sizeof(last);
        if (nvs_get_blob(h, KEY_DUMP, last, &len) == ESP_OK && len == sizeof(last) &&
            memcmp(last, tail, sizeof(tail)) == 0) {
            ring_line("\n--- core dump: the one in flash is from an earlier crash; "
                      "none was written for this one ---\n");
            nvs_close(h);
            return;
        }
    }

    esp_core_dump_summary_t *s = calloc(1, sizeof(*s));
    char *line = malloc(256);
    if (s == NULL || line == NULL || esp_core_dump_get_summary(s) != ESP_OK) {
        goto out;
    }
    s->exc_task[sizeof(s->exc_task) - 1] = '\0';
    if (strncmp((const char *) s->app_elf_sha256, prev->elf, strlen(prev->elf)) != 0) {
        snprintf(line, 256, "\n--- core dump: from another image (elf %.8s), not attached ---\n",
                 (const char *) s->app_elf_sha256);
        ring_line(line);
        goto out;
    }

    char reason[128] = "";
    if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) != ESP_OK) {
        strlcpy(reason, "panic", sizeof(reason));
    }
    snprintf(line, 256, "\n--- core dump: %s | task %s | PC 0x%08x ---\n",
             reason, s->exc_task[0] ? s->exc_task : "?", (unsigned) s->exc_pc);
    ring_line(line);

    /* The crashed task's registers, laid out as the panic handler's own dump
     * is: what someone with the ELF needs on a hard fault (a bad pointer in
     * A-something, the faulting address in EXCVADDR), and nothing a remote
     * viewer had before, since the panic dump goes to the UART alone. */
    snprintf(line, 256, "EXCCAUSE 0x%08x (%s)  EXCVADDR 0x%08x\n",
             (unsigned) s->ex_info.exc_cause, exc_cause_name(s->ex_info.exc_cause),
             (unsigned) s->ex_info.exc_vaddr);
    ring_line(line);
    for (int row = 0; row < 16; row += 4) {
        size_t n = 0;
        for (int i = row; i < row + 4; i++) {
            n += (size_t) snprintf(line + n, 256 - n, "%sA%-2d 0x%08x", i == row ? "" : "  ", i,
                                   (unsigned) s->ex_info.exc_a[i]);
        }
        snprintf(line + n, 256 - n, "\n");
        ring_line(line);
    }
    {
        size_t n = 0;
        line[0] = '\0';
        for (int i = 0; i < EPCx_REGISTER_COUNT; i++) {
            if (s->ex_info.epcx_reg_bits & (1u << i)) {
                n += (size_t) snprintf(line + n, 256 - n, "%sEPC%d 0x%08x", n ? "  " : "", i + 1,
                                       (unsigned) s->ex_info.epcx[i]);
            }
        }
        if (n > 0) {
            snprintf(line + n, 256 - n, "\n");
            ring_line(line);
        }
    }

    size_t used = (size_t) snprintf(line, 256, "Backtrace:");
    uint32_t depth = s->exc_bt_info.depth;
    if (depth > sizeof(s->exc_bt_info.bt) / sizeof(s->exc_bt_info.bt[0])) {
        depth = sizeof(s->exc_bt_info.bt) / sizeof(s->exc_bt_info.bt[0]);
    }
    for (uint32_t i = 0; i < depth && used + 12 < 256; i++) {
        used += (size_t) snprintf(line + used, 256 - used, " 0x%08x",
                                  (unsigned) s->exc_bt_info.bt[i]);
    }
    snprintf(line + used, 256 - used, "%s\n", s->exc_bt_info.corrupted ? " |<-CORRUPTED" : "");
    ring_line(line);

    if (have_nvs && nvs_set_blob(h, KEY_DUMP, tail, sizeof(tail)) == ESP_OK) {
        nvs_commit(h);
    }

out:
    free(line);
    free(s);
    if (have_nvs) {
        nvs_close(h);
    }
#else
    (void) prev;
    (void) why;
#endif
}

void console_crash_load(void)
{
    if (s_have) {
        return;                         /* saved this boot */
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    meta_t m;
    size_t len = sizeof(m);
    if (nvs_get_blob(h, KEY_META, &m, &len) == ESP_OK && len == sizeof(m) &&
        m.version == META_VERSION) {
        m.app[sizeof(m.app) - 1] = '\0';
        m.elf[sizeof(m.elf) - 1] = '\0';
        s_meta = m;
        s_have = true;
    }
    nvs_close(h);
}

static void serial_line(const char *s)
{
    console_serial_write(s, strlen(s));
}

void console_crash_announce(bool saved_now, uint32_t this_boot)
{
    if (!s_have) {
        return;
    }
    if (saved_now) {
        /* The whole excerpt, once, to whoever is at the serial port. */
        char line[160];
        snprintf(line, sizeof(line),
                 "\n--- crash in boot #%u (%s, %.1f min up) | app %s (%s) ---\n",
                 (unsigned) s_meta.boot, bitbang_console_reason_name(s_meta.reason),
                 s_meta.uptime_ms / 60000.0, s_meta.app, s_meta.elf);
        serial_line(line);
        size_t len = 0;
        char *text = bitbang_console_crash_text(&len);
        if (text != NULL) {
            console_serial_write(text, len);
            free(text);
        }
        serial_line("\n--- end of crash ---\n\n");
        return;
    }
    if (!s_meta.seen) {
        /* Into the ring as well as the serial port: a viewer arriving later is
         * the person it is for. */
        uint32_t ago = (this_boot > s_meta.boot) ? this_boot - s_meta.boot : 0;
        if (ago == 1) {
            ESP_LOGW(TAG, "a crash in the previous boot (boot #%u, %s); open the console "
                          "page, or GET /__bitbang/console/crash",
                     (unsigned) s_meta.boot, bitbang_console_reason_name(s_meta.reason));
        } else {
            ESP_LOGW(TAG, "a crash %u boots ago (boot #%u, %s); open the console page, "
                          "or GET /__bitbang/console/crash",
                     (unsigned) ago, (unsigned) s_meta.boot,
                     bitbang_console_reason_name(s_meta.reason));
        }
    }
}

/* -- public, bitbang_console.h -- */

uint32_t bitbang_console_boot(void)
{
    return s_boot;
}

bool bitbang_console_crash(bitbang_console_crash_t *out)
{
    if (!s_have) {
        return false;
    }
    if (out != NULL) {
        out->boot      = s_meta.boot;
        out->reason    = s_meta.reason;
        out->uptime_ms = s_meta.uptime_ms;
        out->in_a_row  = s_meta.in_a_row;
        out->seen      = s_meta.seen != 0;
        memcpy(out->app, s_meta.app, sizeof(out->app));
        memcpy(out->elf, s_meta.elf, sizeof(out->elf));
    }
    return true;
}

char *bitbang_console_crash_text(size_t *len)
{
    if (len != NULL) {
        *len = 0;
    }
    if (!s_have) {
        return NULL;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    size_t n = 0;
    char *text = NULL;
    if (nvs_get_blob(h, KEY_TEXT, NULL, &n) == ESP_OK && n > 0) {
        text = malloc(n + 1);
        if (text != NULL && nvs_get_blob(h, KEY_TEXT, text, &n) == ESP_OK) {
            text[n] = '\0';
            if (len != NULL) {
                *len = n;
            }
        } else {
            free(text);
            text = NULL;
        }
    }
    nvs_close(h);
    return text;
}

esp_err_t bitbang_console_crash_seen(void)
{
    if (!s_have) {
        return ESP_ERR_NOT_FOUND;
    }
    if (s_meta.seen) {
        return ESP_OK;
    }
    meta_t m = s_meta;
    m.seen = 1;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, KEY_META, &m, sizeof(m));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        s_meta.seen = 1;
    }
    return err;
}

cJSON *bitbang_console_crash_json(bool full)
{
    bitbang_console_crash_t c;
    if (!bitbang_console_crash(&c)) {
        return NULL;
    }
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(o, "boot", c.boot);
    if (full) {
        cJSON_AddNumberToObject(o, "this_boot", bitbang_console_boot());
    }
    cJSON_AddStringToObject(o, "reason", bitbang_console_reason_name(c.reason));
    cJSON_AddNumberToObject(o, "uptime_ms", c.uptime_ms);
    cJSON_AddNumberToObject(o, "in_a_row", c.in_a_row);
    cJSON_AddBoolToObject(o, "seen", c.seen);
    if (!full) {
        return o;
    }
    cJSON_AddStringToObject(o, "app", c.app);
    cJSON_AddStringToObject(o, "elf", c.elf);
    size_t len = 0;
    char *text = bitbang_console_crash_text(&len);
    /* JSON takes a C string, so a zero byte in the log -- a binary write, a
       corrupted line -- would end the text there. Replaced with '?', so
       everything after it is not lost. */
    for (size_t i = 0; text != NULL && i < len; i++) {
        if (text[i] == '\0') {
            text[i] = '?';
        }
    }
    cJSON_AddStringToObject(o, "text", text ? text : "");
    free(text);
    return o;
}

const char *bitbang_console_reason_name(uint32_t reason)
{
    switch ((esp_reset_reason_t) reason) {
    case ESP_RST_POWERON:    return "power-on";
    case ESP_RST_EXT:        return "external reset";
    case ESP_RST_SW:         return "restart";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "interrupt watchdog";
    case ESP_RST_TASK_WDT:   return "task watchdog";
    case ESP_RST_WDT:        return "watchdog";
    case ESP_RST_DEEPSLEEP:  return "deep sleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu lockup";
    default:                 return "unknown";
    }
}
