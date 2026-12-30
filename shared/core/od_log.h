/* od_log.h -- allocation-free, complete-record application logging. */

#ifndef OD_LOG_H
#define OD_LOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OD_LOG_ERROR 0
#define OD_LOG_WARN  1
#define OD_LOG_INFO  2
#define OD_LOG_DEBUG 3

#ifndef OD_CAP_LOG
#define OD_CAP_LOG 1
#endif

#ifndef OD_LOG_LEVEL
#define OD_LOG_LEVEL OD_LOG_INFO
#endif

#if OD_CAP_LOG
#define OD_LOG_EFFECTIVE_LEVEL OD_LOG_LEVEL
#else
#define OD_LOG_EFFECTIVE_LEVEL (-1)
#endif

#if defined(OD_SLIDE_TIMING) && OD_SLIDE_TIMING && OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG
#define OD_SLIDE_DEBUG 1
#define OD_SLIDE(call) od_slide_##call
#define OD_SLIDE_IF(condition, call) do { if (condition) OD_SLIDE(call); } while (0)
typedef enum {
    SLIDE_IDLE, SLIDE_SCAN, SLIDE_FIND, SLIDE_SNAPSHOT, SLIDE_OPEN, SLIDE_LOAD,
    SLIDE_RECHECK, SLIDE_CARDWAIT, SLIDE_POWER, SLIDE_INIT, SLIDE_SEND, SLIDE_REFRESH,
    SLIDE_BUS, SLIDE_CARD_INIT, SLIDE_IDENTITY, SLIDE_FS
} od_slide_stage_t;
void od_slide_button(uint32_t edge);
void od_slide_action(uint8_t trigger);
void od_slide_begin(uint8_t effect);
void od_slide_host(void);
void od_slide_source(uint8_t store);
void od_slide_queue(int accepted);
void od_slide_drop(void);
void od_slide_flush(void);
void od_slide_service(void);
void od_slide_finish(void);
void od_slide_stage(od_slide_stage_t stage);
void od_slide_refreshed(int ok);
void od_slide_probe(int running);
void od_slide_mount(od_slide_stage_t stage);
void od_slide_header(void);
void od_slide_payload(uint32_t bytes);
void od_slide_inserted(int present);
#else
#define OD_SLIDE_DEBUG 0
#define OD_SLIDE(call) ((void)0)
#define OD_SLIDE_IF(condition, call) ((void)0)
#endif

/* Keep the test inside the macro: disabled arguments still compile, but are not evaluated. */
#define od_log_error(fmt, ...) do { if (OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_ERROR) \
    _od_log(OD_LOG_ERROR, fmt, ##__VA_ARGS__); } while (0)
#define od_log_warn(fmt, ...)  do { if (OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_WARN) \
    _od_log(OD_LOG_WARN, fmt, ##__VA_ARGS__); } while (0)
#define od_log_info(fmt, ...)  do { if (OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_INFO) \
    _od_log(OD_LOG_INFO, fmt, ##__VA_ARGS__); } while (0)
#define od_log_debug(fmt, ...) do { if (OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG) \
    _od_log(OD_LOG_DEBUG, fmt, ##__VA_ARGS__); } while (0)

void od_log_init(void);
void _od_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void od_log_raw(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void od_log_flush(void);

/* The target transports do not expose comparable delivery accounting. */
uint32_t od_log_dropped_total(void);

void od_log_hex_line(char *buf, size_t buf_size, const char *label,
                     const uint8_t *data, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif
