/*
 * The memory report: where internal RAM went, once a minute. Diagnostic, off
 * unless BITBANG_MEMORY_REPORT is on (BitBang > Diagnostics).
 *
 * Internal RAM is the pool that runs out first on these parts, and its free
 * total says little on its own: an S3-EYE streaming one viewer had 67 KB free
 * with a low of 30 KB, and which of the hundreds of allocations held the other
 * 230 KB was a guess. So this names them:
 *
 *   - the heaps: internal free, largest free block (fragmentation is what
 *     makes a 32 KB stack fail with 60 KB free), lowest since boot, and PSRAM;
 *   - every task: its stack's size, whether it is internal or PSRAM, and the
 *     most it has used, so oversized stacks and internal ones that could move
 *     are visible;
 *   - the largest internal blocks in use, with the task named where a block
 *     is a stack.
 *
 * Stack sizes come from walking the heaps (heap_caps_walk_all) and matching
 * each task's stack base to the block holding it, because the obvious call,
 * heap_caps_get_allocated_size, asserts on a pointer outside the heap and a
 * stack may be a static array. One that matches no block is reported as
 * static. The walk runs with the heap locked, so its callback only records
 * into arrays allocated beforehand.
 */
#include "sdkconfig.h"

#if CONFIG_BITBANG_MEMORY_REPORT

#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_log.h"
#if CONFIG_HEAP_TRACING_STANDALONE
#include "esp_heap_trace.h"
#endif

static const char *TAG = "bb_memory";

#if CONFIG_HEAP_TRACING_STANDALONE
static void report_traced(void);
#endif

#define MAX_TASKS     48
#define TOP_BLOCKS    10
#define REPORT_MS     60000
#define REPORT_STACK  4096

typedef struct {
    TaskStatus_t *ts;
    UBaseType_t   n;
    uint32_t     *stack_size;           /* per task; 0 = not found in a heap */
    struct { const void *ptr; size_t size; } top[TOP_BLOCKS];
    int           ntop;
} walk_t;

static bool walk_block(walker_heap_into_t heap, walker_block_info_t b, void *user)
{
    (void) heap;
    walk_t *w = user;
    if (!b.used) {
        return true;
    }
    const uint8_t *lo = b.ptr, *hi = lo + b.size;
    for (UBaseType_t i = 0; i < w->n; i++) {
        const uint8_t *base = (const uint8_t *) w->ts[i].pxStackBase;
        if (base >= lo && base < hi) {
            w->stack_size[i] = (uint32_t) b.size;
        }
    }
    if (esp_ptr_internal(b.ptr)) {
        /* Keep the TOP_BLOCKS largest, sorted, by insertion. */
        int at = w->ntop < TOP_BLOCKS ? w->ntop : TOP_BLOCKS;
        while (at > 0 && w->top[at - 1].size < b.size) {
            if (at < TOP_BLOCKS) {
                w->top[at] = w->top[at - 1];
            }
            at--;
        }
        if (at < TOP_BLOCKS) {
            w->top[at].ptr = b.ptr;
            w->top[at].size = b.size;
            if (w->ntop < TOP_BLOCKS) {
                w->ntop++;
            }
        }
    }
    return true;
}

static const char *stack_owner(const walk_t *w, const void *ptr, size_t size)
{
    const uint8_t *lo = ptr, *hi = lo + size;
    for (UBaseType_t i = 0; i < w->n; i++) {
        const uint8_t *base = (const uint8_t *) w->ts[i].pxStackBase;
        if (base >= lo && base < hi) {
            return w->ts[i].pcTaskName;
        }
    }
    return NULL;
}

static void report(void)
{
    walk_t w = { 0 };
    w.ts = heap_caps_calloc(MAX_TASKS, sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    w.stack_size = heap_caps_calloc(MAX_TASKS, sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (w.ts == NULL || w.stack_size == NULL) {
        ESP_LOGW(TAG, "no memory for the report");
        goto out;
    }
    w.n = uxTaskGetSystemState(w.ts, MAX_TASKS, NULL);
    if (w.n == 0) {
        ESP_LOGW(TAG, "more than %d tasks; raise MAX_TASKS", MAX_TASKS);
        goto out;
    }
    heap_caps_walk_all(walk_block, &w);

    ESP_LOGI(TAG, "internal: %u of %u free, largest free block %u, lowest free %u | "
                  "DMA-capable free %u | psram: %u of %u free, largest %u",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

    uint32_t in_total = 0, ps_total = 0;
    int in_n = 0, ps_n = 0, static_n = 0;
    ESP_LOGI(TAG, "%-16s %4s %7s %-8s %7s", "task", "prio", "stack", "where", "peak");
    for (UBaseType_t i = 0; i < w.n; i++) {
        const TaskStatus_t *t = &w.ts[i];
        bool ext = esp_ptr_external_ram(t->pxStackBase);
        uint32_t size = w.stack_size[i];
        const char *where = ext ? "psram" : "internal";
        char sz[12], peak[12];
        if (size == 0) {
            snprintf(sz, sizeof(sz), "static");
            snprintf(peak, sizeof(peak), "-");
            static_n++;
        } else {
            snprintf(sz, sizeof(sz), "%u", (unsigned) size);
            /* ESP-IDF's StackType_t is a byte, so the high-water mark is in
             * bytes: what was never touched. */
            uint32_t hw = t->usStackHighWaterMark;
            snprintf(peak, sizeof(peak), "%u", (unsigned) (size > hw ? size - hw : 0));
            if (ext) {
                ps_total += size;
                ps_n++;
            } else {
                in_total += size;
                in_n++;
            }
        }
        ESP_LOGI(TAG, "%-16s %4u %7s %-8s %7s", t->pcTaskName,
                 (unsigned) t->uxCurrentPriority, sz, where, peak);
    }
    ESP_LOGI(TAG, "stacks: %u bytes internal in %d tasks, %u in psram in %d, %d static",
             (unsigned) in_total, in_n, (unsigned) ps_total, ps_n, static_n);

    char line[256];
    size_t used = 0;
    line[0] = '\0';
    for (int i = 0; i < w.ntop && used + 40 < sizeof(line); i++) {
        const char *owner = stack_owner(&w, w.top[i].ptr, w.top[i].size);
        used += snprintf(line + used, sizeof(line) - used, "%s%u%s%s%s",
                         i ? ", " : "", (unsigned) w.top[i].size,
                         owner ? " (" : "", owner ? owner : "", owner ? ")" : "");
    }
    ESP_LOGI(TAG, "largest internal blocks in use: %s", line);
#if CONFIG_HEAP_TRACING_STANDALONE
    report_traced();
#endif

out:
    heap_caps_free(w.ts);
    heap_caps_free(w.stack_size);
}

#if CONFIG_HEAP_TRACING_STANDALONE
/* Who holds the big internal blocks, when ESP-IDF's standalone heap tracing
 * is on (Component config > Heap memory debugging). Tracing starts at the top
 * of bitbang_init in leak mode, which keeps a record only for allocations
 * still alive, so what is left at report time is what is using memory now,
 * each with the call chain that made it. The idf monitor turns those
 * addresses into function names as it prints them.
 *
 * The records are in PSRAM, which ESP-IDF allows at the cost of not seeing
 * allocations made from interrupts. 4000 is room for every live allocation a
 * streaming camera has; the summary says if it ever overflowed. */
#define TRACE_RECORDS   4000
#define TRACE_MIN_BYTES 4096

void bb_memory_trace_start(void)
{
    heap_trace_record_t *rec = heap_caps_calloc(TRACE_RECORDS, sizeof(*rec),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rec == NULL || heap_trace_init_standalone(rec, TRACE_RECORDS) != ESP_OK ||
        heap_trace_start(HEAP_TRACE_LEAKS) != ESP_OK) {
        ESP_LOGW(TAG, "could not start heap tracing");
        return;
    }
    ESP_LOGW(TAG, "heap tracing on: live allocations, %d records, %d-deep call chains",
             TRACE_RECORDS, CONFIG_HEAP_TRACING_STACK_DEPTH);
}

static void report_traced(void)
{
    heap_trace_summary_t sum;
    if (heap_trace_summary(&sum) != ESP_OK) {
        return;
    }
    ESP_LOGI(TAG, "traced: %u live allocations of %u made, buffer %u of %u%s",
             (unsigned) sum.count, (unsigned) sum.total_allocations,
             (unsigned) sum.high_water_mark, (unsigned) sum.capacity,
             sum.has_overflowed ? ", OVERFLOWED: some are missing" : "");
    size_t n = heap_trace_get_count();
    for (size_t i = 0; i < n; i++) {
        heap_trace_record_t r;
        if (heap_trace_get(i, &r) != ESP_OK || r.address == NULL ||
            r.size < TRACE_MIN_BYTES || !esp_ptr_internal(r.address)) {
            continue;
        }
        char chain[16 * CONFIG_HEAP_TRACING_STACK_DEPTH + 1];
        size_t used = 0;
        chain[0] = '\0';
        for (int d = 0; d < CONFIG_HEAP_TRACING_STACK_DEPTH && r.alloced_by[d] != NULL; d++) {
            used += snprintf(chain + used, sizeof(chain) - used, " %p", r.alloced_by[d]);
        }
        ESP_LOGI(TAG, "internal %6u bytes at %p, allocated by%s",
                 (unsigned) r.size, r.address, chain);
    }
}
#endif

static void memory_task(void *arg)
{
    (void) arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(REPORT_MS));
        report();
    }
}

void bb_memory_report_start(void)
{
    /* Its stack in PSRAM, so the report does not change the thing it
     * measures by much: only the TCB is internal. Nothing here touches flash
     * with the cache off. */
    static StaticTask_t tcb;
    StackType_t *stack = heap_caps_malloc(REPORT_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (stack == NULL ||
        xTaskCreateStatic(memory_task, "bb_memory", REPORT_STACK, NULL, 1, stack, &tcb) == NULL) {
        ESP_LOGW(TAG, "could not start the memory report");
        return;
    }
    ESP_LOGW(TAG, "memory report on: every %d s", REPORT_MS / 1000);
}

#endif /* CONFIG_BITBANG_MEMORY_REPORT */
