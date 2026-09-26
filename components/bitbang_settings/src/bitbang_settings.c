#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include "bitbang_settings.h"
#include "bitbang_identity.h"

static const char *TAG = "bb_config";

/* Tables are kept by reference, so this is a list of tables rather than one
 * flat array. Eight is well past what a device has: BitBang's own, the
 * console's, and whatever the application adds. */
#define MAX_TABLES 8

static struct {
    const bitbang_setting_t *settings;
    size_t count;
} s_tables[MAX_TABLES];
static size_t s_table_count;

esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                  size_t count)
{
    if (settings == NULL || count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_table_count >= MAX_TABLES) {
        ESP_LOGE(TAG, "no room for another settings table");
        return ESP_ERR_NO_MEM;
    }
    s_tables[s_table_count].settings = settings;
    s_tables[s_table_count].count = count;
    s_table_count++;
    return ESP_OK;
}

static const bitbang_setting_t *find(const char *key)
{
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            if (strcmp(s_tables[t].settings[i].key, key) == 0) {
                return &s_tables[t].settings[i];
            }
        }
    }
    return NULL;
}

/* -- the declaration -- */

static bool writable(const bitbang_setting_t *s)
{
    if (s->readonly) {
        return false;
    }
    switch (s->type) {
    case BITBANG_SETTING_BOOL:   return s->set_bool != NULL;
    case BITBANG_SETTING_INT:    return s->set_int  != NULL;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:    return s->set_str  != NULL;
    case BITBANG_SETTING_ACTION: return s->run      != NULL;
    }
    return false;
}

static const char *type_name(bitbang_setting_type_t t)
{
    switch (t) {
    case BITBANG_SETTING_BOOL:   return "bool";
    case BITBANG_SETTING_INT:    return "int";
    case BITBANG_SETTING_ENUM:   return "enum";
    case BITBANG_SETTING_STR:    return "str";
    case BITBANG_SETTING_ACTION: return "action";
    }
    return "str";
}

/* One entry. Only what this setting actually has: a renderer needs every
 * value it uses to be here, and nothing it does not use costs bytes. */
static cJSON *describe(const bitbang_setting_t *s)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(o, "k", s->key);
    cJSON_AddStringToObject(o, "t", type_name(s->type));
    if (s->group != NULL)  cJSON_AddStringToObject(o, "g", s->group);
    if (s->name  != NULL)  cJSON_AddStringToObject(o, "n", s->name);
    if (s->unit  != NULL)  cJSON_AddStringToObject(o, "u", s->unit);
    if (s->render != NULL) cJSON_AddStringToObject(o, "r", s->render);

    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        if (s->get_bool) cJSON_AddBoolToObject(o, "v", s->get_bool());
        break;
    case BITBANG_SETTING_INT:
        if (s->get_int) cJSON_AddNumberToObject(o, "v", (double) s->get_int());
        if (s->min != s->max) {
            cJSON_AddNumberToObject(o, "min", (double) s->min);
            cJSON_AddNumberToObject(o, "max", (double) s->max);
        }
        if (s->step) cJSON_AddNumberToObject(o, "step", (double) s->step);
        break;
    case BITBANG_SETTING_ENUM: {
        if (s->get_str) {
            const char *v = s->get_str();
            if (v) cJSON_AddStringToObject(o, "v", v);
        }
        cJSON *arr = cJSON_AddArrayToObject(o, "o");
        for (const char *const *c = s->choices; c && *c; c++) {
            cJSON_AddItemToArray(arr, cJSON_CreateString(*c));
        }
        break;
    }
    case BITBANG_SETTING_STR:
        if (s->secret) {
            /* Never the value. `set` is the whole state a caller gets, which
             * is what lets a page say "leave blank to keep" rather than show
             * an empty box that reads as unconfigured. */
            cJSON_AddBoolToObject(o, "secret", true);
            const char *v = s->get_str ? s->get_str() : NULL;
            cJSON_AddBoolToObject(o, "set", v != NULL && v[0] != '\0');
        } else if (s->get_str) {
            const char *v = s->get_str();
            if (v) cJSON_AddStringToObject(o, "v", v);
        }
        if (s->maxlen) cJSON_AddNumberToObject(o, "maxlen", s->maxlen);
        break;
    case BITBANG_SETTING_ACTION:
        if (s->confirm) cJSON_AddStringToObject(o, "confirm", s->confirm);
        break;
    }

    if (s->reboot) cJSON_AddBoolToObject(o, "rb", true);
    if (!writable(s)) {
        if (s->ro_reason) cJSON_AddStringToObject(o, "ro", s->ro_reason);
        else              cJSON_AddBoolToObject(o, "ro", true);
    }
    return o;
}

/* `group` NULL is the whole declaration; otherwise one tab, for a scoped
 * reload. Order is registration order, which is what decides tab order. */
static char *build_declaration(const char *group)
{
    cJSON *doc = cJSON_CreateObject();
    if (doc == NULL) {
        return NULL;
    }
    cJSON *arr = cJSON_AddArrayToObject(doc, "settings");
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            const bitbang_setting_t *s = &s_tables[t].settings[i];
            if (group != NULL &&
                (s->group == NULL || strcmp(s->group, group) != 0)) {
                continue;
            }
            cJSON *e = describe(s);
            if (e != NULL) {
                cJSON_AddItemToArray(arr, e);
            }
        }
    }
    char *out = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    return out;
}

/* -- setting a value -- */

static char *reply(int *status, int code, cJSON *o)
{
    *status = code;
    char *s = (o != NULL) ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    return s;
}

static char *fail(int *status, int code, const char *key, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        *status = 500;
        return NULL;
    }
    if (key) cJSON_AddStringToObject(o, "k", key);
    cJSON_AddStringToObject(o, "error", msg);
    return reply(status, code, o);
}

/* The reply carries the value the device holds now, which is not always the
 * value that was sent: a setter may quantize within the range. A caller
 * displays what comes back rather than what it sent, or the two drift. */
static char *ok_value(int *status, const bitbang_setting_t *s)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        *status = 500;
        return NULL;
    }
    cJSON_AddStringToObject(o, "k", s->key);
    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        if (s->get_bool) cJSON_AddBoolToObject(o, "v", s->get_bool());
        break;
    case BITBANG_SETTING_INT:
        if (s->get_int) cJSON_AddNumberToObject(o, "v", (double) s->get_int());
        break;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:
        if (s->secret) {
            const char *v = s->get_str ? s->get_str() : NULL;
            cJSON_AddBoolToObject(o, "set", v != NULL && v[0] != '\0');
        } else if (s->get_str) {
            const char *v = s->get_str();
            if (v) cJSON_AddStringToObject(o, "v", v);
        }
        break;
    case BITBANG_SETTING_ACTION:
        break;
    }
    if (s->reload_group)  cJSON_AddStringToObject(o, "reload", s->reload_group);
    else if (s->reload)   cJSON_AddBoolToObject(o, "reload", true);
    return reply(status, 200, o);
}

static char *apply(const cJSON *req, int *status)
{
    const cJSON *k = cJSON_GetObjectItem(req, "k");
    if (!cJSON_IsString(k)) {
        return fail(status, 400, NULL, "no key");
    }
    const char *key = cJSON_GetStringValue(k);
    const bitbang_setting_t *s = find(key);
    if (s == NULL) {
        return fail(status, 404, key, "unknown");
    }
    /* Re-checked here, never trusted from the caller: the declaration is a
     * rendering hint and the request arrives from whatever asked. */
    if (!writable(s)) {
        return fail(status, 403, key, s->ro_reason ? s->ro_reason : "read-only");
    }

    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    const cJSON *v = cJSON_GetObjectItem(req, "v");
    esp_err_t rc;

    switch (s->type) {
    case BITBANG_SETTING_ACTION:
        rc = s->run(err, sizeof(err));
        break;
    case BITBANG_SETTING_BOOL:
        if (!cJSON_IsBool(v)) return fail(status, 400, key, "expected bool");
        rc = s->set_bool(cJSON_IsTrue(v), err, sizeof(err));
        break;
    case BITBANG_SETTING_INT: {
        if (!cJSON_IsNumber(v)) return fail(status, 400, key, "expected int");
        long n = (long) v->valuedouble;
        if (s->min != s->max && (n < s->min || n > s->max)) {
            cJSON *o = cJSON_CreateObject();
            if (o == NULL) { *status = 500; return NULL; }
            cJSON_AddStringToObject(o, "k", key);
            cJSON_AddStringToObject(o, "error", "out of range");
            cJSON_AddNumberToObject(o, "min", (double) s->min);
            cJSON_AddNumberToObject(o, "max", (double) s->max);
            return reply(status, 400, o);
        }
        rc = s->set_int(n, err, sizeof(err));
        break;
    }
    case BITBANG_SETTING_ENUM: {
        if (!cJSON_IsString(v)) return fail(status, 400, key, "expected a choice");
        const char *sv = cJSON_GetStringValue(v);
        bool found = false;
        for (const char *const *c = s->choices; c && *c; c++) {
            if (strcmp(*c, sv) == 0) { found = true; break; }
        }
        if (!found) return fail(status, 400, key, "not one of the choices");
        rc = s->set_str(sv, err, sizeof(err));
        break;
    }
    case BITBANG_SETTING_STR: {
        if (!cJSON_IsString(v)) return fail(status, 400, key, "expected a string");
        const char *sv = cJSON_GetStringValue(v);
        if (s->maxlen && (int) strlen(sv) > s->maxlen) {
            return fail(status, 400, key, "too long");
        }
        rc = s->set_str(sv, err, sizeof(err));
        break;
    }
    default:
        return fail(status, 500, key, "unhandled type");
    }

    if (rc != ESP_OK) {
        return fail(status, err[0] ? 400 : 500, key, err[0] ? err : "refused");
    }
    ESP_LOGI(TAG, "set %s", key);
    return ok_value(status, s);
}

/* -- the entry point -- */

/* Only ?g= is understood, and only its first value. Anything else is ignored
 * rather than rejected: a query string is not a place to be strict. */
static const char *group_from_query(const char *query, char *buf, size_t len)
{
    if (query == NULL) {
        return NULL;
    }
    const char *p = strstr(query, "g=");
    if (p == NULL || (p != query && p[-1] != '&')) {
        return NULL;
    }
    p += 2;
    size_t i = 0;
    while (*p && *p != '&' && i + 1 < len) {
        /* Tab labels are ordinary text and travel percent-encoded. Only the
         * two escapes a label realistically produces are decoded. */
        if (*p == '+') {
            buf[i++] = ' '; p++;
        } else if (p[0] == '%' && isxdigit((unsigned char) p[1]) &&
                                  isxdigit((unsigned char) p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            buf[i++] = (char) strtol(hex, NULL, 16);
            p += 3;
        } else {
            buf[i++] = *p++;
        }
    }
    buf[i] = '\0';
    return (i > 0) ? buf : NULL;
}

char *bitbang_settings_handle(const char *method, const char *query,
                            const char *body, size_t body_len, int *status)
{
    char gbuf[48];

    if (method != NULL && strcasecmp(method, "POST") == 0) {
        if (body == NULL || body_len == 0) {
            return fail(status, 400, NULL, "no body");
        }
        cJSON *req = cJSON_ParseWithLength(body, body_len);
        if (req == NULL) {
            return fail(status, 400, NULL, "body is not JSON");
        }
        char *out = apply(req, status);
        cJSON_Delete(req);
        return out;
    }

    if (method != NULL && strcasecmp(method, "GET") != 0) {
        return fail(status, 405, NULL, "GET or POST");
    }

    char *doc = build_declaration(group_from_query(query, gbuf, sizeof(gbuf)));
    if (doc == NULL) {
        *status = 500;
        return NULL;
    }
    *status = 200;
    return doc;
}
