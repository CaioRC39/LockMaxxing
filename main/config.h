/* =============================================================================
 * main/config.h — Configuração centralizada do firmware
 * =============================================================================
 *
 * Nenhum outro arquivo deve conter números mágicos ou credenciais.
 * Tudo o que é ajustável vive aqui (ou no Kconfig, para credenciais).
 *
 * Organização:
 *   0. Modo de operação (SINGLE_SHOT vs burst)
 *   1. Credenciais e broker MQTT (via Kconfig)
 *   2. Tópicos MQTT
 *   3. Pinagem dos atuadores
 *   4. Pinagem da câmera OV5640
 *   5. Parâmetros da câmera
 *   6. Parâmetros dos atuadores (servo, buzzer)
 *   7. LED WS2812 (pinagem e cores)
 *   8. Protocolo de fragmentação MQTT
 *   9. Timeouts e parâmetros de rede
 *  10. Burst de fotos (parâmetros de comportamento)
 *  11. Tamanhos de stack e prioridades das tasks
 *  12. Constantes de diagnóstico
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef CONFIG_H
#define CONFIG_H

#include <stdint.h>
#include <stdbool.h>

/* =============================================================================
 * 0. MODO DE OPERAÇÃO
 * =============================================================================
 *
 * SINGLE_SHOT definido    → modo single-shot (1 foto por ciclo, DEBUG)
 * SINGLE_SHOT indefinido  → modo burst     (N fotos por ciclo, PRODUÇÃO)
 *
 * Para alternar, descomente ou comente a linha abaixo e recompile.
 * Não há forma de alternar em runtime — a decisão é feita em tempo de
 * compilação para que o compilador descarte o caminho não usado e o
 * firmware final tenha só a lógica do modo escolhido.
 * ========================================================================== */

// #define SINGLE_SHOT

/* =============================================================================
 * 1. CREDENCIAIS E BROKER MQTT
 * =============================================================================
 *
 * Todas as credenciais vêm do Kconfig (menuconfig → LockMaxxing
 * Configuration). A NVS tem prioridade sobre o Kconfig quando populada
 * (via portal ou /admin/config).
 *
 * Estas macros existem para compatibilidade com código legado e como
 * fallback final. Não edite manualmente — use o menuconfig.
 * ========================================================================== */

#define CONFIG_WIFI_SSID                CONFIG_LOCKMAXXING_WIFI_SSID
#define CONFIG_WIFI_PASSWORD            CONFIG_LOCKMAXXING_WIFI_PASSWORD

#define CONFIG_MQTT_BROKER_URI          CONFIG_LOCKMAXXING_FACTORY_BROKER_URI
#define CONFIG_MQTT_USERNAME            CONFIG_LOCKMAXXING_MQTT_USERNAME
#define CONFIG_MQTT_PASSWORD            CONFIG_LOCKMAXXING_MQTT_PASSWORD
#define CONFIG_MQTT_CLIENT_ID           CONFIG_LOCKMAXXING_MQTT_CLIENT_ID

#define CONFIG_WIFI_MAX_RETRY           10
#define CONFIG_WIFI_RETRY_DELAY_MS      3000

/* =============================================================================
 * 2. TÓPICOS MQTT
 * =============================================================================
 *
 * Protocolo de três tópicos:
 *
 *   <base>/image    — ESP32 publica chunks de imagem (binário + header)
 *   <base>/result   — servidor publica o resultado em JSON
 *   <base>/request  — ESP32 publica "vou enviar" (metadados)
 *
 * No modo burst, o campo "burst_id" no JSON do /request correlaciona as
 * N imagens do mesmo burst. O resultado usa "burst_id" em vez de "id".
 * ========================================================================== */

#define CONFIG_MQTT_TOPIC_BASE          "lockmaxxing/camera"
#define CONFIG_MQTT_TOPIC_IMAGE         CONFIG_MQTT_TOPIC_BASE "/image"
#define CONFIG_MQTT_TOPIC_RESULT        CONFIG_MQTT_TOPIC_BASE "/result"
#define CONFIG_MQTT_TOPIC_REQUEST       CONFIG_MQTT_TOPIC_BASE "/request"

/* QoS: 1 (at-least-once). Duplicatas detectadas por índice no servidor. */
#define CONFIG_MQTT_QOS                 1

#define CONFIG_MQTT_KEEPALIVE_S         60
#define CONFIG_MQTT_RECONNECT_MS        5000
#define CONFIG_MQTT_RESULT_TIMEOUT_MS   10000

/* =============================================================================
 * 3. PINAGEM DOS ATUADORES
 * =============================================================================
 *
 * - Buzzer (ativo): GPIO 3
 * - Servo SG90: GPIO 21 via LEDC timer 1, canal 1
 *   (o timer 0 / canal 0 é reservado pelo driver da câmera para o XCLK)
 *
 * Os LEDs discretos antigos (GPIO 1 e 2) foram removidos. Toda a
 * sinalização visual usa o WS2812 onboard (ver §7).
 * ========================================================================== */

#define CONFIG_GPIO_BUZZER              47

#define CONFIG_GPIO_SERVO               21

/* =============================================================================
 * 4. PINAGEM DA CÂMERA OV5640 (ESP32-S3 CAM N16R8)
 * =============================================================================
 *
 * Padrão CAMERA_MODEL_ESP32S3_EYE. PWDN e RESET não conectados na N16R8.
 * ========================================================================== */

#define CONFIG_CAM_PIN_PWDN             -1
#define CONFIG_CAM_PIN_RESET            -1
#define CONFIG_CAM_PIN_XCLK             15
#define CONFIG_CAM_PIN_SIOD             4
#define CONFIG_CAM_PIN_SIOC             5

#define CONFIG_CAM_PIN_D7               16
#define CONFIG_CAM_PIN_D6               17
#define CONFIG_CAM_PIN_D5               18
#define CONFIG_CAM_PIN_D4               12
#define CONFIG_CAM_PIN_D3               10
#define CONFIG_CAM_PIN_D2               8
#define CONFIG_CAM_PIN_D1               9
#define CONFIG_CAM_PIN_D0               11

#define CONFIG_CAM_PIN_VSYNC            6
#define CONFIG_CAM_PIN_HREF             7
#define CONFIG_CAM_PIN_PCLK             13

/* =============================================================================
 * 5. PARÂMETROS DA CÂMERA
 * =============================================================================
 *
 * Resolução VGA (640×480) com JPEG qualidade 12 e grayscale no sensor
 * (set_special_effect(2)). Tamanho típico: 15–30 KB por imagem.
 *
 * XCLK 10 MHz (não 20 MHz) por integridade de sinal — a placa tem skew
 * no barramento DVP que causa gradiente horizontal em 20 MHz.
 * ========================================================================== */

#define CONFIG_CAM_XCLK_FREQ_HZ         10000000
#define CONFIG_CAM_FRAMESIZE            FRAMESIZE_VGA
#define CONFIG_CAM_JPEG_QUALITY         12
#define CONFIG_CAM_FB_COUNT             2
#define CONFIG_CAM_GRAB_MODE            CAMERA_GRAB_LATEST
#define CONFIG_CAM_PIXEL_FORMAT         PIXFORMAT_JPEG

/* =============================================================================
 * 6. PARÂMETROS DOS ATUADORES
 * ============================================================================= */

/* --- Servo SG90 --- */
#define CONFIG_SERVO_FREQ_HZ            50
#define CONFIG_SERVO_TIMER_RES          13
#define CONFIG_SERVO_TIMER              1
#define CONFIG_SERVO_CHANNEL            1
#define CONFIG_SERVO_DUTY_MIN           205      /* ~0°   */
#define CONFIG_SERVO_DUTY_MAX           983      /* ~180° */
#define CONFIG_SERVO_DUTY_APPROVED      983      /* posição de aprovação */
#define CONFIG_SERVO_HOLD_MS            1500
#define CONFIG_SERVO_RETURN_MS          800

/* --- Buzzer --- */
//#define CONFIG_BUZZER_DURATION_MS       3000

/* --- Buzzer passivo --- */
#define CONFIG_BUZZER_TIMER         LEDC_TIMER_2
#define CONFIG_BUZZER_CHANNEL       LEDC_CHANNEL_2
#define CONFIG_BUZZER_DUTY_RES      LEDC_TIMER_10_BIT
#define CONFIG_BUZZER_FREQ_HZ       2000            // Frequência padrão (modo on/off legado)
#define CONFIG_BUZZER_DUTY_ON       256             // 25% de 1023 (volume)
#define CONFIG_BUZZER_NOTE_GAP_MS   20              // Pausa staccato entre notas

/* --- Buzzer passivo — notas musicais (Hz) ---
 *
 * Usadas pelo mecanismo de melodia em actuators.c: a frequência do
 * timer LEDC é ajustada por nota (ledc_set_freq) e a sequência é
 * reproduzida como em zelda.c. A melodia do Zelda NÃO é usada — cada
 * evento tem sua própria sequência definida em actuators.c.
 */
#define CONFIG_NOTE_C4              262
#define CONFIG_NOTE_D4              294
#define CONFIG_NOTE_E4              330
#define CONFIG_NOTE_F4              349
#define CONFIG_NOTE_G4              392
#define CONFIG_NOTE_A4              440
#define CONFIG_NOTE_B4              494
#define CONFIG_NOTE_C5              523
#define CONFIG_NOTE_D5              587
#define CONFIG_NOTE_E5              659
#define CONFIG_NOTE_F5              698
#define CONFIG_NOTE_G5              784
#define CONFIG_NOTE_A5              880
#define CONFIG_NOTE_B5              988
#define CONFIG_NOTE_C6              1047

/* --- LEDs discretos (LEGADO — não usados) --- */
/* As constantes abaixo existem apenas para compatibilidade com código
 * legado em actuators.c que ainda referenciava os pinos antigos.
 * Serão removidas quando actuators.c for limpo. */
#define CONFIG_LED_APPROVED_MS          2000
#define CONFIG_LED_REJECTED_MS          3000

/* =============================================================================
 * 7. LED WS2812 (pinagem e cores)
 * =============================================================================
 *
 * LED RGB endereçável onboard em GPIO 48, controlado via RMT.
 * Ordem de cor: GRB (padrão WS2812).
 *
 * Todas as cores são definidas aqui para facilitar ajustes visuais
 * em um único lugar. Brilho global aplicado em led_status.c via
 * CONFIG_LOCKMAXXING_LED_BRIGHTNESS.
 * ========================================================================== */

#define CONFIG_LED_WS2812_GPIO          48
#define CONFIG_LED_WS2812_COUNT         1

/* Cores base (0-255 por canal; escala global aplicada em runtime). */
#define CONFIG_LED_COLOR_OFF            {0,   0,   0}
#define CONFIG_LED_COLOR_GREEN          {0,   180, 0}
#define CONFIG_LED_COLOR_BLUE           {0,   0,   180}
#define CONFIG_LED_COLOR_YELLOW         {180, 180, 0}
#define CONFIG_LED_COLOR_CYAN           {0,   180, 180}
#define CONFIG_LED_COLOR_RED            {180, 0,   0}
#define CONFIG_LED_COLOR_PURPLE         {120, 0,   180}
#define CONFIG_LED_COLOR_WHITE          {180, 180, 180}

/* Cores específicas do modo burst.
 *
 * W (WAIT)  = branco — LED aceso enquanto aguarda a foto N.
 * C (FLASH) = laranja — cor das 2 piscadas após captura bem-sucedida.
 * FAILED    = vermelho — cor das 6 piscadas na falha do burst.
 *
 * O laranja foi escolhido por ser visualmente distinto de todas as
 * outras cores usadas na máquina de estados (azul, verde, amarelo,
 * ciano, roxo) e de vermelho (usado em ERROR). */
#define CONFIG_LED_COLOR_BURST_WAIT     {180, 180, 180}  /* W = branco */
#define CONFIG_LED_COLOR_BURST_FLASH    {180, 100, 0}    /* C = laranja */
#define CONFIG_LED_COLOR_BURST_FAILED   {180, 0,   0}    /* vermelho */

/* =============================================================================
 * 8. PROTOCOLO DE FRAGMENTAÇÃO MQTT
 * =============================================================================
 *
 * Formato de cada chunk publicado em <base>/image (big-endian):
 *
 *   [0..3]  image_id      uint32
 *   [4..5]  chunk_index   uint16
 *   [6..7]  total_chunks  uint16
 *   [8..N]  payload       bytes do JPEG
 *
 * Tamanho total: 8 + CONFIG_MQTT_CHUNK_SIZE = 2056 bytes.
 *
 * No modo burst, cada foto tem seu image_id individual. O burst_id
 * viaja só no JSON do /request, não nos chunks.
 * ========================================================================== */

#define CONFIG_MQTT_CHUNK_SIZE          2048
#define CONFIG_MQTT_CHUNK_HEADER_SIZE   8

#define CONFIG_IMAGE_MAX_SIZE           (200 * 1024)

/* =============================================================================
 * 9. TIMEOUTS E PARÂMETROS DE REDE
 * ============================================================================= */

#define CONFIG_WIFI_CONNECT_TIMEOUT_MS      20000
#define CONFIG_MQTT_CONNECT_TIMEOUT_MS      15000
#define CONFIG_CAMERA_CAPTURE_TIMEOUT_MS    5000

#define CONFIG_CAPTURE_INTERVAL_MS          CONFIG_LOCKMAXXING_CAPTURE_INTERVAL_MS

/* =============================================================================
 * 10. BURST DE FOTOS
 * =============================================================================
 *
 * Parâmetros de comportamento do modo burst. Todos os tempos são
 * configuráveis via Kconfig (menuconfig → LockMaxxing Configuration).
 *
 * Fluxo resumido:
 *   1. IDLE detecta timer ou trigger → BURST_CAPTURING (LED = W)
 *   2. camera_task captura → filtro aprova → LED pisca em C + beep
 *      → BURST_INTERVAL aguarda 3 s (end-to-start)
 *   3. Repete até N fotos aceitas
 *   4. SENDING publica as N fotos → WAITING
 *   5. Servidor responde com burst_id → APPLYING (servo 1×) → IDLE
 *
 * Falha (filtro esgota tentativas, timeout global, captura falha):
 *   BURST_FAILED → beep longo + 6 piscadas vermelhas → IDLE
 *
 * No modo SINGLE_SHOT (macro no §0), os parâmetros abaixo são ignorados
 * e o firmware usa o caminho de captura única.
 * ========================================================================== */

#define CONFIG_BURST_COUNT                    CONFIG_LOCKMAXXING_BURST_COUNT
#define CONFIG_BURST_INTERVAL_MS              CONFIG_LOCKMAXXING_BURST_INTERVAL_MS
#define CONFIG_BURST_RETRY_INTERVAL_MS        CONFIG_LOCKMAXXING_BURST_RETRY_INTERVAL_MS
#define CONFIG_BURST_MAX_ATTEMPTS_PER_PHOTO   CONFIG_LOCKMAXXING_BURST_MAX_ATTEMPTS_PER_PHOTO
#define CONFIG_BURST_TIMEOUT_MS               CONFIG_LOCKMAXXING_BURST_TIMEOUT_MS

/* Feedback de captura bem-sucedida (beep curto + 2 piscadas em C). */
#define CONFIG_BURST_QUICK_BEEP_MS            CONFIG_LOCKMAXXING_BURST_QUICK_BEEP_MS
#define CONFIG_BURST_FLASH_ON_MS              CONFIG_LOCKMAXXING_BURST_FLASH_ON_MS
#define CONFIG_BURST_FLASH_OFF_MS             CONFIG_LOCKMAXXING_BURST_FLASH_OFF_MS
#define CONFIG_BURST_FLASH_COUNT              CONFIG_LOCKMAXXING_BURST_FLASH_COUNT

/* Feedback de falha do burst (beep longo + N piscadas vermelhas). */
#define CONFIG_BURST_FAILED_BEEP_MS           CONFIG_LOCKMAXXING_BURST_FAILED_BEEP_MS
#define CONFIG_BURST_FAILED_FLASH_ON_MS       CONFIG_LOCKMAXXING_BURST_FAILED_FLASH_ON_MS
#define CONFIG_BURST_FAILED_FLASH_OFF_MS      CONFIG_LOCKMAXXING_BURST_FAILED_FLASH_OFF_MS
#define CONFIG_BURST_FAILED_FLASH_COUNT       CONFIG_LOCKMAXXING_BURST_FAILED_FLASH_COUNT

#define CONFIG_BURST_REJECT_BEEP_MS           CONFIG_LOCKMAXXING_BURST_REJECT_BEEP_MS
#define CONFIG_BURST_REJECT_FLASH_ON_MS       CONFIG_LOCKMAXXING_BURST_REJECT_FLASH_ON_MS
#define CONFIG_BURST_REJECT_FLASH_OFF_MS      CONFIG_LOCKMAXXING_BURST_REJECT_FLASH_OFF_MS
#define CONFIG_BURST_REJECT_FLASH_COUNT       CONFIG_LOCKMAXXING_BURST_REJECT_FLASH_COUNT

#define CONFIG_BURST_FRAME_MAX_BYTES          (CONFIG_LOCKMAXXING_BURST_FRAME_MAX_KB * 1024)

/* Sanity: no modo burst, COUNT deve ser >= 1 (o Kconfig já limita). */
#if !defined(SINGLE_SHOT) && (CONFIG_BURST_COUNT < 1)
#error "CONFIG_BURST_COUNT deve ser >= 1 no modo burst"
#endif

/* =============================================================================
 * 11. STACKS E PRIORIDADES DAS TASKS
 * =============================================================================
 *
 * Prioridades (maior = mais urgente):
 *   5: wifi_mqtt_task
 *   4: camera_task
 *   3: comm_task
 *   2: actuator_task
 *   1: led_status, btn_reset
 * ========================================================================== */

#define CONFIG_TASK_WIFI_MQTT_PRIO      5
#define CONFIG_TASK_WIFI_MQTT_STACK     4096

#define CONFIG_TASK_CAMERA_PRIO         4
#define CONFIG_TASK_CAMERA_STACK        6144

#define CONFIG_TASK_COMM_PRIO           3
#define CONFIG_TASK_COMM_STACK          6144

#define CONFIG_TASK_ACTUATOR_PRIO       2
#define CONFIG_TASK_ACTUATOR_STACK      3072

#define CONFIG_TASK_WIFI_MQTT_CORE      0
#define CONFIG_TASK_COMM_CORE           0
#define CONFIG_TASK_CAMERA_CORE         1
#define CONFIG_TASK_ACTUATOR_CORE       1

/* =============================================================================
 * 12. CONSTANTES DE DIAGNÓSTICO
 * ========================================================================== */

#define CONFIG_LOG_TAG_MAIN             "APP"
#define CONFIG_LOG_TAG_CAMERA           "CAMERA"
#define CONFIG_LOG_TAG_WIFI             "WIFI"
#define CONFIG_LOG_TAG_MQTT             "MQTT"
#define CONFIG_LOG_TAG_ACTUATOR         "ACTUATOR"
#define CONFIG_LOG_TAG_STATE            "STATE"
#define CONFIG_LOG_TAG_TASKS            "TASKS"

#endif /* CONFIG_H */