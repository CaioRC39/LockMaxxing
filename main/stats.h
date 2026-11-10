/* =============================================================================
 * main/stats.h - System counters and metrics
 * =============================================================================
 * Thread-safe via spinlock. Incremented by the modules (camera_task,
 * do_send_chunked, process_comm_msg, check_state_timeouts), read by the
 * /status handler in ota_server.c.
 *
 * All counters reset on reboot. No NVS persistence (avoids flash wear from
 * counters that change every 30 s).
 * ========================================================================== */

#ifndef STATS_H
#define STATS_H

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    STATS_LAST_RESULT_NONE = 0,
    STATS_LAST_RESULT_APPROVED,
    STATS_LAST_RESULT_REJECTED,
} stats_last_result_t;

typedef struct {
    /* Image cycle */
    uint32_t images_captured;           /* valid frames from the camera */
    uint32_t images_sent;               /* images published successfully */
    uint32_t images_rejected_quality;   /* rejected by the quality filter */
    uint32_t images_rejected_network;   /* send failure (MQTT/network) */

    /* Quality filter metrics (running average) */
    float    avg_brightness;            /* 0-255 */
    float    avg_sharpness;             /* variance of the Laplacian */

    /* Last received result */
    stats_last_result_t last_result;

    /* Last error message (short string) */
    char     last_error[64];
} stats_snapshot_t;

void app_stats_init(void);

/* ---- Increments (called by the modules) ---- */
void stats_inc_captured(void);
void stats_inc_sent(void);
void stats_inc_rejected_quality(void);
void stats_inc_rejected_network(void);
void stats_record_quality(float brightness, float sharpness);
void stats_set_last_result(bool approved);
void stats_set_last_error(const char *msg);

/* ---- Snapshot ---- */
void stats_snapshot(stats_snapshot_t *out);

#endif /* STATS_H */