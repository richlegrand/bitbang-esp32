#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/reent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_rom_caps.h"
#include "esp_rom_sys.h"
#include "esp_vfs.h"
#include "soc/soc_caps.h"
#if SOC_CACHE_WRITEBACK_SUPPORTED
#include "esp_cache.h"
#endif
#include "bitbang_console.h"
#include "bitbang_verify.h"
#include "console_internal.h"

/* The size is defined exactly when BITBANG_CONSOLE is on. Tested rather than
 * BITBANG_CONSOLE itself, which a build configured before that option existed
 * lacks until it reconfigures -- and would then lose its console silently. */
#ifdef CONFIG_BITBANG_CONSOLE_RING_BYTES
#define RING_BYTES CONFIG_BITBANG_CONSOLE_RING_BYTES
#else
#define RING_BYTES 0
#endif

/* The ring and its header live in .ext_ram_noinit: PSRAM that startup never
 * zeroes, so they survive every reset that keeps the chip powered -- a panic, a
 * watchdog, esp_restart -- and the boot after a crash can still read the crashed
 * boot's last output. device-console.md, "Surviving a reboot". */
#if RING_BYTES > 0
#if !CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY
/* Without it EXT_RAM_NOINIT_ATTR quietly falls back to internal RAM, and the
 * ring takes 64 KB of the pool that runs out first. sdkconfig.bitbang sets it;
 * a build folder configured before it did keeps the old value. */
#error "The BitBang console needs CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY=y (Component config > ESP PSRAM > Allow .noinit segment placed in external memory). sdkconfig.bitbang sets it; delete this build's sdkconfig to pick it up."
#endif
#if CONSOLE_CRASH_BYTES > RING_BYTES
#error "BITBANG_CONSOLE_CRASH_BYTES is a copy of the ring's tail, so it cannot be larger than BITBANG_CONSOLE_RING_BYTES"
#endif
#endif

#define HDR_MAGIC   0x42425543u     /* 'BBUC' */
#define HDR_VERSION 1u              /* bump on any change to this layout */

/* What a boot says about itself, for the boot after it. Everything but head is
 * written once per boot and covered by the CRC; head moves on every write, so it
 * is not. head advances only after its bytes are copied in, so a crash in the
 * middle of a write loses at most that write. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t cap;
    uint32_t boot;          /* this boot's number */
    uint32_t in_a_row;      /* abnormal resets in a row, ending at this boot */
    char     app[32];       /* this boot's image */
    char     elf[9];
    uint8_t  pad[3];
    uint32_t crc;
    uint64_t head;          /* absolute byte count; never wraps in practice */
} ring_hdr_t;

#if RING_BYTES > 0
/* One object, so the guard is in front of the ring and not wherever the linker
 * puts separate variables.
 *
 * On the S3, ESP-IDF's flash and PSRAM timing calibration runs at every boot
 * and writes a 64-byte test pattern to PSRAM address 0
 * (MSPI_TIMING_PSRAM_TEST_DATA_ADDR in mspi_timing_tuning_configs.h). The
 * noinit section is the first thing in PSRAM, so whatever starts it loses
 * its first 64 bytes on every reset: measured 2026-11-15, the ring's first
 * line came back as that pattern, and its zero byte cut the crash's text to
 * one character in JSON. 256 bytes also covers the P4's pattern, at 0x80. */
#define NOINIT_GUARD 256
typedef struct {
    uint8_t    guard[NOINIT_GUARD];
    ring_hdr_t hdr;
    uint8_t    ring[RING_BYTES];
} console_noinit_t;
EXT_RAM_NOINIT_ATTR static console_noinit_t s_noinit;
#define s_hdr  (s_noinit.hdr)
#define s_ring (s_noinit.ring)
#else
static ring_hdr_t s_hdr;
#endif

/* Byte-oriented rather than line-oriented, so a partial write never has to be
 * held back waiting for a newline that may never come. */
static uint8_t *s_buf;
static size_t   s_cap;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* Push what was just written out of the cache into PSRAM.
 *
 * PSRAM sits behind a write-back data cache, and a reset does not write the
 * cache back: whatever the last boot wrote that had not yet been evicted is
 * lost, and the boot after it reads what was in PSRAM before. Measured on an
 * S3 on 2026-11-15: after a `panic`, the saved crash was the boot's early
 * lines followed by fragments of an older camera build's log, and nothing of
 * the seconds before the crash, the part it exists to keep. So every write
 * goes through to PSRAM as it is made, and the header with it, since head says
 * where the ring ends. A log line is a few cache lines; this costs
 * microseconds.
 *
 * esp_cache_msync rather than the HAL: it holds the lock that keeps two cores'
 * cache operations apart. Called outside s_lock, since it may take a mutex;
 * two writers each flushing their own range is still complete. Its only
 * logging is at debug level or for bad arguments, which these are not, and
 * goes to the ROM console, not back through here.
 *
 * The original ESP32 has no per-address write-back (no
 * SOC_CACHE_WRITEBACK_SUPPORTED), so there the ring keeps only what the cache
 * had already evicted when it crashed. */
static void ring_flush(void *p, size_t n)
{
#if SOC_CACHE_WRITEBACK_SUPPORTED
    if (n > 0) {
        (void) esp_cache_msync(p, n, ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                     ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                                     ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
#else
    (void) p;
    (void) n;
#endif
}

void bitbang_console_write(const void *data, size_t len)
{
    if (s_buf == NULL || len == 0) {
        return;
    }
    const uint8_t *p = data;

    /* A write larger than the ring can only leave its tail, and copying the
     * part that is about to be overwritten is wasted work under the lock. */
    if (len > s_cap) {
        p   += len - s_cap;
        len  = s_cap;
    }

    /* Critical section around the copy and nothing else: no allocation, no
     * logging, no calls that might. The writer here is application code and
     * stalling it to serve a viewer is the wrong trade. */
    portENTER_CRITICAL(&s_lock);
    size_t off = (size_t) (s_hdr.head % s_cap);
    size_t first = s_cap - off;
    if (first > len) {
        first = len;
    }
    memcpy(s_buf + off, p, first);
    if (len > first) {
        memcpy(s_buf, p + first, len - first);
    }
    s_hdr.head += len;
    portEXIT_CRITICAL(&s_lock);

    ring_flush(s_buf + off, first);
    ring_flush(s_buf, len - first);
    ring_flush(&s_hdr.head, sizeof(s_hdr.head));
}

uint64_t bitbang_console_head(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_hdr.head;
    portEXIT_CRITICAL(&s_lock);
    return h;
}

uint64_t bitbang_console_first(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_hdr.head;
    portEXIT_CRITICAL(&s_lock);
    return (h > s_cap) ? h - s_cap : 0;
}

size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped)
{
    if (dropped) {
        *dropped = 0;
    }
    if (s_buf == NULL || out == NULL || max == 0 || cursor == NULL) {
        return 0;
    }

    portENTER_CRITICAL(&s_lock);
    uint64_t head = s_hdr.head;
    uint64_t first = (head > s_cap) ? head - s_cap : 0;

    /* Behind the oldest surviving byte: the gap is real and is reported
     * rather than papered over, because a viewer showing a stream with a
     * silent hole in it is worse than one that admits the hole. */
    if (*cursor < first) {
        if (dropped) {
            *dropped = first - *cursor;
        }
        *cursor = first;
    } else if (*cursor > head) {
        /* Only reachable if the ring was reinitialized under a live reader. */
        *cursor = head;
    }

    size_t avail = (size_t) (head - *cursor);
    size_t n = (avail < max) ? avail : max;
    if (n > 0) {
        size_t off = (size_t) (*cursor % s_cap);
        size_t firstrun = s_cap - off;
        if (firstrun > n) {
            firstrun = n;
        }
        memcpy(out, s_buf + off, firstrun);
        if (n > firstrun) {
            memcpy((uint8_t *) out + firstrun, s_buf, n - firstrun);
        }
        *cursor += n;
    }
    portEXIT_CRITICAL(&s_lock);
    return n;
}

/* Capture is at stdout: a VFS device that stdout and stderr are reopened onto,
 * whose write puts the bytes in the ring and passes them on to the console
 * they were going to. device-console.md, "Capture at stdout".
 *
 * It replaces a hook on ESP_LOG's output function. ESP_LOG writes through
 * vprintf to stdout anyway, so this sees every log line with no hook -- and
 * printf and puts as well, which the hook never did -- and it gives the console
 * a real file descriptor, which linenoise's raw writes need.
 *
 * Nothing in here may log: write runs inside a write to stdout, holding its
 * lock. */
#define CONSOLE_DEV "/dev/bbconsole"

/* The console stdout pointed at before the redirect, so the serial port keeps
 * seeing exactly what it did. Through its VFS rather than the driver, so this
 * does not care which driver it is or whether a REPL has installed one. */
static int s_out_fd = -1;

/* Viewers' and the bench's keystrokes; created by bitbang_console_input_enable.
 * See "input" below. */
static QueueHandle_t s_in;

void console_serial_write(const char *p, size_t n)
{
    while (s_out_fd >= 0 && n > 0) {
        ssize_t w = write(s_out_fd, p, n);
        if (w <= 0) {
            break;
        }
        p += w;
        n -= (size_t) w;
    }
}

void bitbang_console_serial_only(const char *text, size_t len)
{
    /* Whatever stdout holds goes first, so this lands after it, not inside
     * a line still in the buffer. */
    fflush(stdout);
    if (s_out_fd >= 0) {
        console_serial_write(text, len);
    } else {
        fwrite(text, 1, len, stdout);
        fflush(stdout);
    }
}

/* Into the ring, and on to the serial port. */
static void emit_out(const char *p, size_t size)
{
    if (size == 0) {
        return;
    }
    bitbang_console_write(p, size);
    if (s_out_fd >= 0) {
        size_t left = size;
        while (left > 0) {
            ssize_t n = write(s_out_fd, p, left);
            if (n <= 0) {
                break;          /* the serial side is best effort */
            }
            p += n;
            left -= (size_t) n;
        }
    }
}

/* -- answering for the terminal --
 *
 * linenoise in its full mode measures the terminal at the start of every line:
 * it asks where the cursor is (ESC[6n), sends it far right (ESC[999C), asks
 * again -- the answer is the width -- and moves it back (ESC[nD). And it waits,
 * blocking on stdin, for each answer.
 *
 * This console has no one terminal to ask. Every viewer sees the same stream,
 * so if each answered, the extra answers would land in stdin as typing; and the
 * serial monitor at the bench would answer too. So the device answers, and the
 * whole measurement is taken out of what goes to the serial port and the ring:
 * no terminal ever sees a question, none answers, and nothing has to be
 * filtered out of the input. The width is a constant, wide enough that
 * linenoise's horizontal scrolling only starts on a very long line. */
#define TERM_COLS 256
static bool s_width_probe;          /* between the ESC[999C and the ESC[nD */

/* Ahead of anything already queued -- a key typed a moment ago would otherwise
 * be read as the answer -- so last byte first, to the front. */
static void answer(const char *reply)
{
    for (int i = (int) strlen(reply) - 1; i >= 0; i--) {
        xQueueSendToFront(s_in, &reply[i], 0);
    }
}

/* Of the bytes at `p`, which start with ESC, how many form a sequence this
 * device answers or hides; 0 for anything else, which passes through. */
static size_t intercept(const char *p, size_t n)
{
    if (n < 3 || p[1] != '[') {
        return 0;
    }
    size_t i = 2;
    int num = 0;
    bool have = false;
    while (i < n && p[i] >= '0' && p[i] <= '9' && num < 100000) {
        num = num * 10 + (p[i] - '0');
        have = true;
        i++;
    }
    if (i >= n) {
        return 0;
    }
    char final = p[i];
    size_t len = i + 1;
    /* linenoise writes sizeof() of its commands, NUL and all. */
    if (len < n && p[len] == '\0') {
        len++;
    }
    if (final == 'n' && have && num == 6) {
        char reply[16];
        snprintf(reply, sizeof(reply), "\x1b[1;%dR", s_width_probe ? TERM_COLS : 1);
        answer(reply);
        return len;
    }
    if (final == 'C' && num == 999) {
        s_width_probe = true;
        return len;
    }
    if (final == 'D' && s_width_probe) {
        s_width_probe = false;
        return len;
    }
    return 0;
}

static ssize_t dev_write(int fd, const void *data, size_t size)
{
    (void) fd;
    const char *p = data;

    /* Only once input is on, since only then can anything be waiting for an
     * answer -- and a write with no ESC in it, which is nearly all of them,
     * goes straight through either way. */
    if (s_in != NULL && memchr(p, 0x1b, size) != NULL) {
        size_t start = 0;
        size_t i = 0;
        while (i < size) {
            size_t k = (p[i] == 0x1b) ? intercept(p + i, size - i) : 0;
            if (k > 0) {
                emit_out(p + start, i - start);
                i += k;
                start = i;
            } else {
                i++;
            }
        }
        emit_out(p + start, size - start);
    } else {
        emit_out(p, size);
    }
    /* All of it, whatever the serial side did: the bytes are in the ring, and
     * a short count would have stdio retry them into the ring twice. */
    return (ssize_t) size;
}

/* Each open gets a descriptor of its own, because the flags are per descriptor:
 * linenoise switches stdin to non-blocking to probe the terminal, and stdout
 * must not follow it. Four is stdin, stdout, stderr and one spare. */
#define DEV_FDS 4
static bool s_fd_used[DEV_FDS];
static bool s_fd_nonblock[DEV_FDS];

static int dev_open(const char *path, int flags, int mode)
{
    (void) path;
    (void) mode;
    for (int fd = 0; fd < DEV_FDS; fd++) {
        if (!s_fd_used[fd]) {
            s_fd_used[fd] = true;
            s_fd_nonblock[fd] = (flags & O_NONBLOCK) != 0;
            return fd;
        }
    }
    errno = ENFILE;
    return -1;
}

static int dev_close(int fd)
{
    if (fd < 0 || fd >= DEV_FDS) {
        errno = EBADF;
        return -1;
    }
    s_fd_used[fd] = false;
    return 0;
}

/* -- input --
 *
 * One queue of bytes, fed by viewers (bitbang_console_input_push, from the
 * thread that receives every packet) and by the local serial console (a small
 * task of our own). A queue rather than a stream buffer because there are two
 * writers, and a FreeRTOS queue is safe for any number of them. */
#define INPUT_QUEUE_BYTES 512
static uint32_t s_in_dropped;

static ssize_t dev_read(int fd, void *dst, size_t size)
{
    if (s_in == NULL) {
        errno = EIO;            /* stdin is only ours once input is enabled */
        return -1;
    }
    if (size == 0) {
        return 0;
    }
    uint8_t *out = dst;
    bool nonblock = (fd >= 0 && fd < DEV_FDS) && s_fd_nonblock[fd];

    /* Block for the first byte unless asked not to, then take whatever else is
     * already waiting -- a read returns what there is, it does not wait for
     * `size`. */
    if (xQueueReceive(s_in, &out[0], nonblock ? 0 : portMAX_DELAY) != pdTRUE) {
        errno = EAGAIN;
        return -1;
    }
    size_t n = 1;
    while (n < size && xQueueReceive(s_in, &out[n], 0) == pdTRUE) {
        n++;
    }
    return (ssize_t) n;
}

/* A character device, so stdio treats it as a terminal and line-buffers it,
 * as it did the console. */
static int dev_fstat(int fd, struct stat *st)
{
    (void) fd;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR;
    return 0;
}

/* esp_console's REPL constructors set and read the descriptor's flags, and
 * linenoise sets O_NONBLOCK on stdin while it probes. That is the only flag
 * kept. */
static int dev_fcntl(int fd, int cmd, int arg)
{
    if (fd < 0 || fd >= DEV_FDS) {
        errno = EBADF;
        return -1;
    }
    if (cmd == F_GETFL) {
        return O_RDWR | (s_fd_nonblock[fd] ? O_NONBLOCK : 0);
    }
    if (cmd == F_SETFL) {
        s_fd_nonblock[fd] = (arg & O_NONBLOCK) != 0;
        return 0;
    }
    errno = ENOSYS;
    return -1;
}

static int dev_fsync(int fd)
{
    (void) fd;
    if (s_out_fd >= 0) {
        fsync(s_out_fd);
    }
    return 0;
}

static const esp_vfs_t s_dev = {
    .flags = ESP_VFS_FLAG_DEFAULT,
    .write = dev_write,
    .read  = dev_read,
    .open  = dev_open,
    .close = dev_close,
    .fstat = dev_fstat,
    .fcntl = dev_fcntl,
    .fsync = dev_fsync,
};

/* Reopen one standard stream onto the device, in place: every task's stream
 * pointers are copies of the global ones (newlib/src/reent_init.c), so every
 * task follows, including those already running. */
static esp_err_t redirect(FILE *stream, const char *how, int mode)
{
    if (freopen(CONSOLE_DEV, how, stream) == NULL) {
        return ESP_FAIL;
    }
    setvbuf(stream, NULL, mode, 0);
#if ESP_ROM_NEEDS_SWSETUP_WORKAROUND
    /* As IDF does for the streams it opens (newlib_init.c): the ROM's printf
     * uses a 32-bit time_t and would set the stream up itself on first use,
     * which crashes. Done here, with the toolchain's version, first. */
    extern int __swsetup_r(struct _reent *, FILE *);
    __swsetup_r(_GLOBAL_REENT, stream);
#endif
    return ESP_OK;
}

static uint32_t hdr_crc(const ring_hdr_t *h)
{
    return esp_rom_crc32_le(0, (const uint8_t *) h, offsetof(ring_hdr_t, crc));
}

/* The last boot's header, if it is one: magic, version and size all this
 * build's, and the CRC good. Version and size matter as much as the magic,
 * because an update that changes the layout leaves a valid magic in front of a
 * differently shaped buffer. */
static bool hdr_valid(void)
{
    return s_hdr.magic == HDR_MAGIC && s_hdr.version == HDR_VERSION &&
           s_hdr.cap == RING_BYTES && s_hdr.crc == hdr_crc(&s_hdr);
}

/* Resets that keep the chip powered, after which PSRAM still holds the ring.
 * Power-on loses it; a brownout may leave plausible garbage, which a console
 * replaying corrupted history would be worse for than one admitting the loss. */
static bool ring_survives(esp_reset_reason_t why)
{
    switch (why) {
    case ESP_RST_SW:
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_CPU_LOCKUP:
        return true;
    default:
        return false;
    }
}

esp_err_t bitbang_console_init(void)
{
    if (s_buf != NULL || RING_BYTES == 0) {
        return ESP_OK;
    }

#if RING_BYTES > 0
    /* Adopt the last boot's ring, or start over. On a crash, keep the crashed
     * boot's tail in NVS before anything new is logged on top of it. */
    esp_reset_reason_t why = esp_reset_reason();
    bool adopted = ring_survives(why) && hdr_valid();
    bool abnormal = ring_survives(why) && why != ESP_RST_SW;

    console_prev_t prev = { 0 };
    if (adopted) {
        prev.boot = s_hdr.boot;
        prev.in_a_row = s_hdr.in_a_row;
        memcpy(prev.app, s_hdr.app, sizeof(prev.app));
        memcpy(prev.elf, s_hdr.elf, sizeof(prev.elf));
    }

    /* PSRAM: internal RAM is the scarce pool on this part, and a 64 KB ring
     * there would not fit at all. */
    s_buf = s_ring;
    s_cap = RING_BYTES;
    if (!adopted) {
        s_hdr.head = 0;
    }

    uint32_t boot = console_boot_next();
    uint32_t in_a_row = !abnormal ? 0 : (adopted ? prev.in_a_row + 1 : 1);
    if (adopted && abnormal) {
        console_coredump_note(&prev, why);
    }
    bool saved = adopted && abnormal && console_crash_save(&prev, why, in_a_row);

    const esp_app_desc_t *app = esp_app_get_description();
    s_hdr.magic = HDR_MAGIC;
    s_hdr.version = HDR_VERSION;
    s_hdr.cap = RING_BYTES;
    s_hdr.boot = boot;
    s_hdr.in_a_row = in_a_row;
    memset(s_hdr.app, 0, sizeof(s_hdr.app));
    memcpy(s_hdr.app, app->version, strnlen(app->version, sizeof(s_hdr.app) - 1));
    esp_app_get_elf_sha256(s_hdr.elf, sizeof(s_hdr.elf));
    memset(s_hdr.pad, 0, sizeof(s_hdr.pad));
    s_hdr.crc = hdr_crc(&s_hdr);
    ring_flush(&s_hdr, sizeof(s_hdr));

    console_crash_load();
#endif

    /* The way back to the serial port, opened before stdout stops being it.
     * Without it the redirect would capture the log by taking it off the
     * serial port, which is worse than not capturing it, so no way back means
     * no redirect. */
    s_out_fd = open("/dev/console", O_WRONLY);
    if (s_out_fd < 0) {
        ESP_LOGE("bb_console", "cannot open /dev/console (errno %d); not capturing",
                 errno);
        return ESP_FAIL;
    }

    esp_err_t err = esp_vfs_register(CONSOLE_DEV, &s_dev, NULL);
    if (err != ESP_OK) {
        ESP_LOGE("bb_console", "cannot register %s (%s); the console will be empty",
                 CONSOLE_DEV, esp_err_to_name(err));
        return err;
    }

    fflush(stdout);
    fflush(stderr);
    if (redirect(stdout, "w", _IOLBF) != ESP_OK ||
        redirect(stderr, "w", _IONBF) != ESP_OK) {
        /* Past this point stdout may be closed, so the complaint goes out the
         * way the bootloader's do. */
        esp_rom_printf("bb_console: cannot reopen stdout onto %s\n", CONSOLE_DEV);
        return ESP_FAIL;
    }
    /* Only now, with a ring to serve from: a build with the console off, or
     * one that found no PSRAM for it, does not claim a stream type it would
     * answer with nothing. And only to a session that may read it. */
    bitbang_swsp_advertise("console", BB_ACCESS_CONSOLE);
    ESP_LOGI("bb_console", "capturing into a %u byte ring", (unsigned) s_cap);

#if RING_BYTES > 0
    /* The boundary, into the ring and to the serial port: where the last boot
     * ended and this one begins, and why. A viewer resuming across the reset
     * reads the old boot's tail, then this, then the new boot. */
    char row[24] = "";
    if (in_a_row > 1) {
        snprintf(row, sizeof(row), " (%u in a row)", (unsigned) in_a_row);
    }
    printf("--- boot #%u: %s%s | app %s (%s)%s ---\n", (unsigned) boot,
           bitbang_console_reason_name(why), row, s_hdr.app, s_hdr.elf,
           adopted ? "" : " | log starts here");
    fflush(stdout);
    console_crash_announce(saved, boot);
#endif
    return ESP_OK;
}

void bitbang_console_input_push(const void *data, size_t len)
{
    if (s_in == NULL) {
        return;
    }
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = p[i];
        /* The same translation the serial console applies to what is typed at
         * the bench, so Enter means one thing whichever end it came from. A
         * terminal sends CR for it; a program reading stdin expects LF. */
#if CONFIG_LIBC_STDIN_LINE_ENDING_CR
        if (c == '\r') {
            c = '\n';
        }
#elif CONFIG_LIBC_STDIN_LINE_ENDING_CRLF
        if (c == '\r') {
            continue;
        }
#endif
        if (xQueueSend(s_in, &c, 0) != pdTRUE) {
            s_in_dropped++;     /* typed faster than anything is reading */
        }
    }
}

/* -- the serial port's reader --
 *
 * One task reads what is typed at the bench, for two customers: lines that
 * start with the tap's prefix go to the tap (the serial setup, bb_serial.c),
 * and everything else goes to the input queue once input is enabled, or
 * nowhere. One reader because there is one port: two would split the bytes
 * between them. Through the /dev/console VFS, not the serial driver, which a
 * REPL may install -- and must be able to, so this never does.
 *
 * Without a driver a read returns at once with nothing, so this polls; once a
 * REPL installs one, reads block and the poll stops by itself. The poll is
 * fast while bytes are arriving: a UART with no driver holds only its 128-byte
 * FIFO, under 12 ms at 115200 baud. */
#define TAP_PREFIX_MAX 8
#define TAP_LINE_MAX   512
#define HELD_FLUSH_MS  1000

static const char *s_tap_prefix;
static size_t s_tap_len;
static void (*s_tap_fn)(char *line, void *user);
static void *s_tap_user;
static bool s_reader_up;

static void forward(uint8_t c)
{
    QueueHandle_t q = s_in;
    if (q != NULL && xQueueSend(q, &c, pdMS_TO_TICKS(100)) != pdTRUE) {
        s_in_dropped++;
    }
}

static void serial_reader_task(void *arg)
{
    int fd = (int) (intptr_t) arg;
    static char line[TAP_LINE_MAX];
    uint8_t held[TAP_PREFIX_MAX];
    size_t hn = 0, ln = 0;
    bool col0 = true;           /* at the start of a line */
    bool capturing = false;     /* inside a tapped line */
    bool overflow = false;      /* ...that is too long, and will be dropped */
    bool ended_cr = false;      /* a tapped line just ended on CR */
    TickType_t last = 0;
    uint8_t buf[32];

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            TickType_t idle = xTaskGetTickCount() - last;
            /* A held "b" at the start of a line is typing, not a prefix, if
             * nothing follows it: let it through rather than keep it back. */
            if (hn > 0 && idle > pdMS_TO_TICKS(HELD_FLUSH_MS)) {
                for (size_t i = 0; i < hn; i++) {
                    forward(held[i]);
                }
                hn = 0;
                col0 = false;
            }
            vTaskDelay(pdMS_TO_TICKS(idle < pdMS_TO_TICKS(50) ? 2 : 20));
            continue;
        }
        last = xTaskGetTickCount();
        for (ssize_t i = 0; i < n; i++) {
            uint8_t c = buf[i];
            if (capturing) {
                if (c == '\n' || c == '\r') {
                    line[ln] = '\0';
                    capturing = false;
                    col0 = true;
                    ended_cr = (c == '\r');
                    if (!overflow) {
                        s_tap_fn(line, s_tap_user);
                    }
                } else if (ln < sizeof(line) - 1) {
                    line[ln++] = (char) c;
                } else {
                    overflow = true;
                }
                continue;
            }
            /* CRLF after a tapped line: the LF belongs to it, not to stdin. */
            if (c == '\n' && ended_cr) {
                ended_cr = false;
                continue;
            }
            ended_cr = false;
            if (s_tap_fn != NULL && col0 && hn < s_tap_len && c == (uint8_t) s_tap_prefix[hn]) {
                held[hn++] = c;
                if (hn == s_tap_len) {
                    capturing = true;
                    overflow = false;
                    ln = 0;
                    hn = 0;
                }
                continue;
            }
            for (size_t k = 0; k < hn; k++) {
                forward(held[k]);
            }
            hn = 0;
            forward(c);
            col0 = (c == '\n' || c == '\r');
        }
    }
}

static esp_err_t reader_start(void)
{
    if (s_reader_up) {
        return ESP_OK;
    }
    int fd = open("/dev/console", O_RDONLY);
    if (fd < 0) {
        return ESP_FAIL;
    }
    /* 4 KB: a tap runs on this task, and the serial setup parses JSON. */
    if (xTaskCreate(serial_reader_task, "bb_con_in", 4096, (void *) (intptr_t) fd,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        close(fd);
        return ESP_ERR_NO_MEM;
    }
    s_reader_up = true;
    return ESP_OK;
}

esp_err_t bitbang_console_serial_tap(const char *prefix,
                                     void (*fn)(char *line, void *user), void *user)
{
    size_t len = prefix ? strlen(prefix) : 0;
    if (fn == NULL || len == 0 || len > TAP_PREFIX_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_tap_fn != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_tap_prefix = prefix;
    s_tap_len = len;
    s_tap_user = user;
    s_tap_fn = fn;
    return reader_start();
}

esp_err_t bitbang_console_input_enable(void)
{
    if (s_in != NULL) {
        return ESP_OK;
    }
    if (s_buf == NULL) {
        /* No console device to read from: init failed or never ran. */
        return ESP_ERR_INVALID_STATE;
    }
    s_in = xQueueCreate(INPUT_QUEUE_BYTES, 1);
    if (s_in == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* The bench keeps its keyboard, through the one reader -- already running
     * if the serial setup started it. Without it only viewers can type, which
     * is worth saying but not worth refusing input over. */
    if (reader_start() != ESP_OK) {
        ESP_LOGW("bb_console", "local serial input unavailable; only viewers can type");
    }

    /* Unbuffered, as esp_console sets it anyway: a keystroke is wanted now. */
    if (redirect(stdin, "r", _IONBF) != ESP_OK) {
        ESP_LOGE("bb_console", "cannot reopen stdin onto %s", CONSOLE_DEV);
        return ESP_FAIL;
    }
    ESP_LOGW("bb_console", "input enabled: anyone with this device's access code "
                           "can type into its console");
    return ESP_OK;
}

bool bitbang_console_input_enabled(void)
{
    return s_in != NULL;
}
