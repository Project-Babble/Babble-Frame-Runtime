/* The definitions that all Babble plugin headers share. Include the header of your plugin kind, not this one. */
#ifndef BABBLE_PLUGIN_COMMON_H
#define BABBLE_PLUGIN_COMMON_H

#include <stdint.h>

/* Log levels for the log function of each host table. */
enum { BABBLE_LOG_DEBUG = 0, BABBLE_LOG_INFO = 1, BABBLE_LOG_WARN = 2, BABBLE_LOG_ERROR = 3 };

#if defined(__GNUC__)
#define BABBLE_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define BABBLE_PLUGIN_EXPORT
#endif

/* A view of an 8-bit grayscale image. It does not own the pixels. */
typedef struct babble_image_v1 {
    const uint8_t *data;    /* The first pixel of the top row, or NULL for no image. */
    uint32_t width, height; /* The size in pixels. */
    uint32_t stride;        /* The bytes from one row to the next, which can be more than width. */
} babble_image_v1;

#endif
