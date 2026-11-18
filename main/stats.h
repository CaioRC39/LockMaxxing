/* =============================================================================
 * main/stats.h — Contadores e métricas do sistema
 * =============================================================================
 * Thread-safe via spinlock. Incrementado pelos módulos (camera_task,
 * do_send_pending, do_send_burst, process_comm_msg, on_enter_state),
 * lido pelo /status handler em ota_server.c.
 *
 * Todos os contadores resetam em reboot. Sem persistência em NVS
 * (evita desgaste de flash por contadores que mudam a cada 30 s).
 *
 * Nome app_stats_init (e não stats_init) por conflito com o símbolo
 * lwIP stats_init(), definido quando LWIP_STATS está habilitado.
 * ========================================================================== */

#ifndef STATS_H
#define STATS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STATS_LAST_RESULT_NONE = 0,
    STATS_LAST_RESULT_APPROVED,
    STATS_LAST_RESULT_REJECTED,
} stats_last_result_t;

typedef struct {
    /* Ciclo de imagens (por foto, não por ciclo) */
    uint32_t images_captured;           /* frames válidos da câmera */
    uint32_t images_sent;               /* imagens publicadas com sucesso */
    uint32_t images_rejected_quality;   /* rejeitadas pelo filtro */
    uint32_t images_rejected_network;   /* falha ao enviar (MQTT/rede) */

    /* Bursts (por ciclo, não por foto) */
    uint32_t bursts_completed;          /* bursts concluídos (resultado recebido) */
    uint32_t bursts_failed;             /* bursts abortados (filtro, timeout, etc.) */

    /* Métricas do filtro de qualidade (running average) */
    float    avg_brightness;            /* 0-255 */
    float    avg_sharpness;             /* variância do Laplaciano */

    /* Último resultado recebido */
    stats_last_result_t last_result;

    /* Última mensagem de erro (string curta) */
    char     last_error[64];
} stats_snapshot_t;

void app_stats_init(void);

/* ---- Incrementos por foto ---- */
void stats_inc_captured(void);
void stats_inc_sent(void);
void stats_inc_rejected_quality(void);
void stats_inc_rejected_network(void);

/* ---- Incrementos por burst ---- */
void stats_inc_burst_completed(void);
void stats_inc_burst_failed(void);

/* ---- Métricas e resultado ---- */
void stats_record_quality(float brightness, float sharpness);
void stats_set_last_result(bool approved);
void stats_set_last_error(const char *msg);

/* ---- Snapshot ---- */
void stats_snapshot(stats_snapshot_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STATS_H */