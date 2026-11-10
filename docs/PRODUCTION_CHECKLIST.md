# Checklist de Produção - LockMaxxing

Este documento lista todos os passos necessários para transformar o projeto
de "desenvolvimento" em "pronto para produção". Está organizado em ordem
executável: cada seção depende da anterior.

**Escopo:** "produção" aqui significa **demonstração em bancada com configuração
final, segura e reproduzível** - não certificação comercial (ver §8 para o que
falta para produção real).

---

## 1. Roteiro de teste completo (pós-configuração)

Este é o teste de aceitação. Rodar **na ordem**, marcando cada item. Se algo
falhar, o problema está isolado na seção correspondente.

### 1.1. Boot inicial (modo provisionamento, porque NVS foi apagada)

**Esperado no log:**

```
APP_CFG: NVS vazia - primeiro boot
WIFI_PROV: === Modo provisionamento ===
WIFI_PROV: SoftAP 'LockMaxxing-Setup' ativo
```

- [ ] Modo portal ativo
- [ ] LED WS2812 azul piscando

### 1.2. Provisionamento

- [ ] Celular/PC conecta no `LockMaxxing-Setup`
- [ ] Portal abre (ou `192.168.4.1` funciona)
- [ ] Formulário aceita SSID + senha
- [ ] Após salvar, placa reinicia em ~2 s

### 1.3. Boot operacional

**Esperado no log:**

```
APP_CFG: Config final: ssid='...', uri='mqtts://192.168.15.5:8883', provisioned=1
WIFI: IP obtido: 192.168.15.7
MQTT: TLS: broker verificado contra CA embutido
MQTT: mTLS: client cert, key
MQTT: Conectado ao broker
OTA_COMMON: Firmware confirmado como válido
OTA_SRV: Servidor HTTPS ativo em https://192.168.15.7:8443
```

- [ ] Wi-Fi conecta
- [ ] MQTT conecta via mTLS
- [ ] Servidor HTTPS sobe na 8443
- [ ] LED WS2812 verde fixo (IDLE)

**No terminal do Mosquitto (`mosquitto.exe -v`):**

```
New client connected from 192.168.15.7:XXXXX as esp32-camera-01 (p2, c1, k60).
```

- [ ] Cliente reconhecido pelo broker

### 1.4. Ciclo completo (aguardar 30 s)

**Esperado no log:**

```
STATE: TRANSITION: IDLE --[TRIGGER_CAPTURE]--> CAPTURING
QUALITY: Análise: 160x120, brilho=142.5, nitidez=380.2 → OK
TASKS: Frame aprovado: 22481 bytes
STATE: TRANSITION: CAPTURING --[CAPTURE_OK]--> SENDING
MQTT: Request publicado: id=1, size=22481, chunks=11, assinado
MQTT: Chunk 1/11 enviado
...
STATE: TRANSITION: SENDING --[SEND_OK]--> WAITING
MQTT: Resultado recebido: id=1, APROVADO
STATE: TRANSITION: WAITING --[RESULT_APPROVED]--> APPLYING
ACTUATOR: APROVADO: servo sweep
STATE: TRANSITION: APPLYING --[APPLY_DONE]--> IDLE
```

**No terminal do Python (`mqtt_test_server.py`):**

```
[REQUEST] id=1: HMAC recebido
[FINALIZE] id=1: HMAC válido
[FINALIZE] id=1: 22481B → received_images/...
[RESULT] id=1 → aprovado
```

- [ ] Ciclo completo sem erro
- [ ] HMAC valida no servidor
- [ ] LED WS2812 sequência: azul → amarelo → ciano → verde
- [ ] Imagem salva em `received_images/` abre no visualizador
- [ ] Servo gira (ou buzzer toca, se reprovado)

### 1.5. Filtro de qualidade - testes manuais

| Cenário | Resultado esperado | Verificado |
|---------|-------------------|------------|
| Câmera em foco | `QUALITY: → OK` | - [ ] |
| Câmera desfocada | `QUALITY: Rejeitado: TOO_BLURRY` | - [ ] |
| Lente coberta | `QUALITY: Rejeitado: TOO_DARK` | - [ ] |
| Estado após rejeição | `CAPTURING → IDLE` (não ERROR) | - [ ] |

- [ ] Todos os 4 cenários corretos

### 1.6. MQTT queda + reconexão

**Ação:** parar o Mosquitto (`Stop-Service mosquitto`).

- [ ] Log: `MQTT: Desconectado do broker`
- [ ] Log: `TASKS: Rede DOWN (wifi=1, mqtt=0)`
- [ ] Próximo ciclo: `CAPTURING → ERROR` (falha no envio)
- [ ] LED WS2812 vermelho piscando

**Ação:** reiniciar o Mosquitto (`Start-Service mosquitto`).

- [ ] Log: `MQTT: Conectado ao broker`
- [ ] Log: `TASKS: Rede UP`
- [ ] Próximo ciclo funciona normalmente
- [ ] LED volta a verde

### 1.7. Observabilidade (`/status`)

```powershell
curl.exe -k https://192.168.15.7:8443/status
```

- [ ] `state` reflete o estado atual
- [ ] `uptime_ms` coerente
- [ ] `wifi_connected: true`
- [ ] `mqtt_connected: true`
- [ ] `images_captured` incrementa
- [ ] `images_sent` incrementa
- [ ] `last_result` aparece após 1 ciclo
- [ ] `hmac_enabled: true`
- [ ] `quality_filter_enabled: true`

**Poller contínuo:**

```powershell
python tools\status_poll.py --device 192.168.15.7 --compact
```

- [ ] Métricas consistentes ao longo de 5 min
- [ ] `uptime_ms` cresce sem reiniciar (sem crash)

### 1.8. Rate limiting

```powershell
# 7 requisições rápidas ao /admin/config
1..7 | ForEach-Object {
    curl.exe -k -X POST https://192.168.15.7:8443/admin/config `
      -H "X-Admin-Token: <TOKEN>" -d '{}' -o NUL -s -w "%{http_code}`n"
}
```

- [ ] Primeiras 5 retornam 400 (payload vazio) ou 200
- [ ] Últimas 2 retornam 429 (rate limited)

### 1.9. OTA push (opcional, mas validar)

```powershell
python tools\ota_test_server.py push build\LockMaxxing.bin --device 192.168.15.7
```

- [ ] HTTP 200 OK em <15 s
- [ ] Placa reinicia
- [ ] Boot da `ota_1` (log)
- [ ] `Firmware confirmado como válido`
- [ ] Sistema volta a funcionar em IDLE

### 1.10. Reset de fábrica (botão físico)

**Ação:** segurar BOOT por 5 segundos durante operação normal.

- [ ] Log: `BTN_RESET: RESET DE FÁBRICA ACIONADO`
- [ ] Placa reinicia
- [ ] Portal abre novamente
- [ ] NVS foi apagada (`provisioned=0`)

---

## 2. Ensaio para apresentação

### 2.1. Setup de bancada (antes de começar)

- [ ] ESP32-CAM conectada via USB
- [ ] Servo conectado em fonte externa 5V/2A
- [ ] GND comum entre fonte e placa
- [ ] LED WS2812 onboard visível
- [ ] Buzzer conectado (ou desconsiderar se ausente)
- [ ] Broker Mosquitto rodando no PC
- [ ] `mqtt_test_server.py` rodando com `--hmac-secret` correto
- [ ] PC e placa na mesma rede Wi-Fi
- [ ] Monitor serial aberto (COM correto)
- [ ] Terminal do Mosquitto aberto com `-v`
- [ ] `status_poll.py --compact` rodando em outro terminal

### 2.2. Roteiro de apresentação (15 min)

**Min 1-2 - Visão geral (verbal, sem demo):**
- O que é o projeto
- Os 3 pilares implementados (filtro, segurança, multitarefa)
- O que foi deixado como trabalho futuro

**Min 3-5 - Boot e self-test (ao vivo):**
- Placa liga, LED azul pisca
- Self-test: LEDs (via WS2812) + buzzer + servo sweep
- Câmera inicializa: `Sensor detectado: OV5640`
- Wi-Fi conecta, MQTT conecta via mTLS

**Min 5-7 - Ciclo completo (ao vivo, aguardar 30 s):**
- `IDLE → CAPTURING → SENDING → WAITING → APPLYING → IDLE`
- Imagem chega no servidor Python
- `[FINALIZE] HMAC válido` no terminal Python
- Servo gira (aprovado) ou buzzer toca (reprovado)

**Min 7-9 - Filtro de qualidade (ao vivo):**
- Cobrir a lente → próximo ciclo rejeitado como `TOO_DARK`
- Log: `QUALITY: Rejeitado: TOO_DARK (brilho=8.2, nitidez=12.5)`
- Sistema volta a IDLE sem erro

**Min 9-10 - Observabilidade (ao vivo):**
- `curl /status` mostra todas as métricas
- `status_poll.py` mostra RSSI, contadores, brilho/nitidez médios

**Min 10-11 - Segurança (explicação verbal + evidência):**
- mTLS: mostrar log do Mosquitto (`New client connected...`)
- HMAC: mostrar log do Python (`HMAC válido`)
- Contraste: rodar `mqtt_test_server.py --hmac-secret ffff...` e ver rejeição

**Min 11-13 - OTA (opcional, se der tempo):**
- Push OTA (~10 s)
- Placa reinicia, boota da partição `ota_1`
- `Firmware confirmado como válido`

**Min 13-15 - Perguntas e arquitetura:**
- Diagrama da máquina de estados
- 4 tasks + prioridades
- Buffer estático (sem malloc no app)
- 78 host tests

### 2.3. Perguntas previstas (prepare respostas)

| Pergunta | Resposta resumida |
|----------|------------------|
| Por que FreeRTOS e não superloop? | Wi-Fi/MQTT/TLS do IDF são tasks; superloop reinventaria o scheduler |
| Por que grayscale? | Sensor converte no hardware (~40% menor); análise direta no canal Y |
| Por que 10 MHz de XCLK? | Skew DVP em 20 MHz causa gradiente horizontal; 10 MHz dá margem |
| Por que não tem offline queue? | Trabalho futuro planejado (README §20.3); trade-off vs prazo |
| Quais são os limites de produção? | Sem Secure Boot (eFuse irreversível); HMAC global; backend Python simulado (README §8) |
| Por que mTLS além de HMAC? | mTLS autentica o canal; HMAC autentica a mensagem; camadas diferentes |
| Qual o tempo de OTA? | ~10 s para 1 MB (medido); antes era 66 s sem `WIFI_PS_NONE` |
| Onde você encontrou os 2 bugs? | Host tests (loop infinito JSON + aceitação de truncado) |

---

## 3. O que **NÃO** é produção comercial (transparência)

Este projeto é **acadêmico/portfólio**, não produto comercializável. Diferenças:

| Item | Status atual | O que seria em produção |
|------|--------------|------------------------|
| **Secure Boot V2** | ❌ Ausente | Assinatura de firmware por eFuse (irreversível) |
| **Flash Encryption** | ❌ Ausente | Cifrar conteúdo da flash (eFuse) |
| **HMAC secret** | Global (via Kconfig) | Único por dispositivo (provisionado em fábrica) |
| **Certificados TLS** | Auto-assinados (CA local) | CA pública (Let's Encrypt) para o MQTT e o HTTPS |
| **Backend** | Python simulado | IA real + banco de dados + dashboard |
| **Escala** | 1 placa testada | Fleet management para 100+ |
| **Hardware** | Placa de dev (N16R8) | Placa própria: ESP32-S3-WROOM + regulador 3.3 V + RTC externo |
| **Certificação** | Ausente | ANATEL / FCC (câmara anecoica) |
| **Case** | Ausente | IP54/IP65 para uso externo |
| **Suporte** | N/A | SLA + canais de atendimento |

Cada item é justificado no README §20.3 como **trabalho futuro com plano
documentado** - a decisão de não implementar é consciente, não esquecimento.