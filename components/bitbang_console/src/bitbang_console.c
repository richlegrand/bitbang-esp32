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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_caps.h"
#include "esp_rom_sys.h"
#include "esp_vfs.h"
#include "bitbang_console.h"
#include "bitbang_verify.h"

/* Byte-oriented rather than line-oriented, so a partial write never has to be
 * held back waiting for a newline that may never come. */
static uint8_t *s_buf;
static size_t   s_cap;
static uint64_t s_head;            /* absolute, never wraps in practice */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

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
    size_t off = (size_t) (s_head % s_cap);
    size_t first = s_cap - off;
    if (first > len) {
        first = len;
    }
    memcpy(s_buf + off, p, first);
    if (len > first) {
        memcpy(s_buf, p + first, len - first);
    }
    s_head += len;
    portEXIT_CRITICAL(&s_lock);
}

uint64_t bitbang_console_head(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_head;
    portEXIT_CRITICAL(&s_lock);
    return h;
}

uint64_t bitbang_console_first(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_head;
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
    uint64_t head = s_head;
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

/* The size is defined exactly when BITBANG_CONSOLE is on. Tested rather than
 * BITBANG_CONSOLE itself, which a build configured before that option existed
 * lacks until it reconfigures -- and would then lose its console silently. */
#ifdef CONFIG_BITBANG_CONSOLE_RING_BYTES
#define RING_BYTES CONFIG_BITBANG_CONSOLE_RING_BYTES
#else
#define RING_BYTES 0
#endif

esp_err_t bitbang_console_init(void)
{
    if (s_buf != NULL || RING_BYTES == 0) {
        return ESP_OK;
    }

    /* PSRAM explicitly. Internal RAM is the scarce pool on this part -- the
     * camera example runs with about 37 KB of internal headroom at its
     * tightest, and a 64 KB ring there would not fit at all. */
    s_buf = heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
    if (s_buf == NULL) {
        ESP_LOGE("bb_console", "no PSRAM for a %d byte ring",
                 RING_BYTES);
        return ESP_ERR_NO_MEM;
    }
    s_cap = RING_BYTES;
    s_head = 0;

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
     * answer with nothing. */
    bitbang_swsp_advertise("console");
    ESP_LOGI("bb_console", "capturing into a %u byte ring", (unsigned) s_cap);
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

/* What is typed at the bench, into the same queue. Through the /dev/console
 * VFS, which has already turned CR into LF, and not the serial driver: a REPL
 * may install that driver, and two readers of it would split the bytes.
 *
 * Without a driver a read returns at once with nothing, so this polls; once a
 * REPL installs one, reads block and the poll stops by itself. */
static void local_input_task(void *arg)
{
    int fd = (int) (intptr_t) arg;
    uint8_t buf[32];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (xQueueSend(s_in, &buf[i], pdMS_TO_TICKS(100)) != pdTRUE) {
                s_in_dropped++;
            }
        }
    }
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

    /* The bench keeps its keyboard. Without it only viewers can type, which
     * is worth saying but not worth refusing input over. */
    int in_fd = open("/dev/console", O_RDONLY);
    if (in_fd < 0 ||
        xTaskCreate(local_input_task, "bb_con_in", 2560, (void *) (intptr_t) in_fd,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        if (in_fd >= 0) {
            close(in_fd);
        }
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
