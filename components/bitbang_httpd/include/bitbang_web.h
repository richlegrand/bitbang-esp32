/*
 * The lookup web_embed.py generates for a folder of web files, one per
 * bitbang_embed_web call, as <prefix>_web_find. Its own header because both
 * sides of it use it: bitbang_httpd serves bitBang's own files through one,
 * and an app sends its pages through one with bitbang_send_web (bitbang.h).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Finds a file by its path under the folder: its stored bytes, its
 * Content-Type, and whether the bytes are gzipped. */
typedef bool (*bitbang_web_fn)(const char *name, size_t name_len,
                               const uint8_t **data, size_t *data_len,
                               const char **type, bool *gzipped);
