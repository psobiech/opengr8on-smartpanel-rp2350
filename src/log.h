#pragma once
// Log lines in the ESP-IDF format the ESP32 CLU (clu-esp32) prints, so both logs read alike:
//   I (1815) tfbus: ADDR_ASSIGN: address 7
//   <level> (<ms since boot>) <tag>: <message>
// Levels: I(nfo), W(arning), E(rror).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "pico/time.h"

#define LOG_INFO(tag, ...) log_line('I', (uint32_t)(time_us_64() / 1000), tag, __VA_ARGS__)
#define LOG_WARNING(tag, ...) log_line('W', (uint32_t)(time_us_64() / 1000), tag, __VA_ARGS__)
#define LOG_ERROR(tag, ...) log_line('E', (uint32_t)(time_us_64() / 1000), tag, __VA_ARGS__)

static inline void log_line(char level, uint32_t time_ms, const char *tag, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

// time_ms: when it happened (a line queued from an IRQ is printed later)
static inline void log_line(char level, uint32_t time_ms, const char *tag, const char *format, ...)
{
    printf("%c (%lu) %s: ", level, (unsigned long)time_ms, tag);
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
}
