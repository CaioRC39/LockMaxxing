#!/usr/bin/env python3
# =============================================================================
# tools/mqtt_test_server.py — Servidor MQTT de teste (análise simulada)
# =============================================================================
#
# Faz o papel do "sistema de análise":
#   - Assina REQUEST (metadados) e IMAGE (chunks binários)
#   - Reconstrói JPEGs dos chunks
#   - Salva em disco
#   - Em single-shot: decide e publica {"id": N, "resultado": "..."}
#   - Em burst: agrupa por burst_id, decide uma vez por burst quando todas
#     as N imagens (N = --burst-count) forem recebidas e validadas, e
#     publica {"burst_id": N, "resultado": "..."}
#
# Pré-requisitos:
#   pip install paho-mqtt
#
# Uso:
#   python tools/mqtt_test_server.py \
#     --broker localhost --port 8883 \
#     --ca-cert tools/certs/ca.crt \
#     --client-cert tools/certs/client.crt \
#     --client-key tools/certs/client.key \
#     --hmac-secret <64-hex> \
#     --burst-count 3
#
# Protocolo do chunk (definido em main/config.h):
#   [0..3]  image_id     uint32 BE
#   [4..5]  chunk_index  uint16 BE
#   [6..7]  total_chunks uint16 BE
#   [8..N]  payload      bytes do JPEG
#
# Compatível com paho-mqtt 1.x e 2.x.
# =============================================================================

import argparse
import hashlib
import hmac as hmac_lib
import json
import os
import signal
import ssl
import struct
import sys
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime
from typing import Optional

try:
    import paho.mqtt.client as mqtt
except ImportError:
    print("ERRO: paho-mqtt não instalado.", file=sys.stderr)
    print("Instale com: pip install paho-mqtt", file=sys.stderr)
    sys.exit(1)


# =============================================================================
# Constantes
# =============================================================================

CHUNK_HEADER_SIZE = 8
MAX_IMAGE_SIZE    = 200 * 1024
IMAGE_TIMEOUT_S   = 30.0
MAX_CHUNKS        = 1000


# =============================================================================
# Estado por imagem
# =============================================================================

@dataclass
class PendingImage:
    image_id:     int
    total_chunks: int
    total_size:   int
    received_at:  float
    burst_id:     Optional[int] = None
    position:     Optional[int] = None
    chunks:       dict = field(default_factory=dict)

    def add_chunk(self, idx: int, data: bytes) -> None:
        self.chunks[idx] = data

    def is_complete(self) -> bool:
        if len(self.chunks) != self.total_chunks:
            return False
        return all(i in self.chunks for i in range(self.total_chunks))

    def reconstruct(self) -> bytes:
        return b"".join(self.chunks[i] for i in range(self.total_chunks))


# =============================================================================
# Compatibilidade paho-mqtt 1.x / 2.x
# =============================================================================

def _make_mqtt_client(client_id: str) -> "mqtt.Client":
    try:
        from paho.mqtt.client import CallbackAPIVersion
        return mqtt.Client(
            callback_api_version=CallbackAPIVersion.VERSION1,
            client_id=client_id,
            clean_session=True,
        )
    except (ImportError, TypeError):
        return mqtt.Client(client_id=client_id, clean_session=True)


# =============================================================================
# Analisador
# =============================================================================

class ImageAnalyzer:

    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.lock = threading.Lock()
        self.running = True

        # --- Estado principal ---
        # pending_images[image_id] = PendingImage (recebendo chunks)
        # pending_bursts[burst_id] = { position: PendingImage_finalizada }
        #   (a imagem sai de pending_images quando finaliza,
        #    mas o registro fica em pending_bursts até o burst completar)
        self.pending_images: "dict[int, PendingImage]" = {}
        self.pending_bursts: "dict[int, dict[int, PendingImage]]" = {}
        self.burst_started_at: "dict[int, float]" = {}

        # HMAC esperado por image_id
        self.expected_hmac: "dict[int, str]" = {}

        # Estatísticas
        self.stats = {
            "requests":           0,
            "images_complete":    0,
            "images_timeout":     0,
            "images_duplicate":   0,
            "chunks_total":       0,
            "bytes_received":     0,
            "approved":           0,
            "rejected":           0,
            "hmac_rejected":      0,
            "bursts_completed":   0,
            "bursts_failed":      0,
            "bursts_timeout":     0,
        }

        # HMAC secret
        self.hmac_secret = (bytes.fromhex(args.hmac_secret)
                            if args.hmac_secret else None)
        if self.hmac_secret:
            print(f"[INIT] HMAC ativo (chave de {len(self.hmac_secret)} bytes)")

        # Cliente MQTT
        self.client = _make_mqtt_client(client_id="mqtt-test-server")
        if args.username:
            self.client.username_pw_set(args.username, args.password or "")
        self.client.on_connect    = self.on_connect
        self.client.on_disconnect = self.on_disconnect
        self.client.on_message    = self.on_message

        # TLS / mTLS
        if args.ca_cert:
            try:
                self.client.tls_set(
                    ca_certs=args.ca_cert,
                    certfile=args.client_cert or None,
                    keyfile=args.client_key or None,
                )
                if args.insecure:
                    self.client.tls_insecure_set(True)
                    print("[TLS] ATENÇÃO: verificação de hostname desabilitada")
                else:
                    print(f"[TLS] CA: {args.ca_cert}")
                    if args.client_cert:
                        print(f"[TLS] Cliente cert: {args.client_cert}")
            except Exception as exc:
                print(f"[TLS] Erro ao configurar: {exc}", file=sys.stderr)
                raise

        os.makedirs(args.output_dir, exist_ok=True)

    # -------------------------------------------------------------------------
    # Callbacks MQTT
    # -------------------------------------------------------------------------

    def on_connect(self, client, userdata, flags, rc) -> None:
        if rc == 0:
            print(f"[MQTT] Conectado a {self.args.broker}:{self.args.port}")
            client.subscribe(self.args.topic_request, qos=1)
            client.subscribe(self.args.topic_image,   qos=1)
            print(f"[MQTT] Assinado: {self.args.topic_request}")
            print(f"[MQTT] Assinado: {self.args.topic_image}")
            print(f"[INIT] Modo burst: esperando {self.args.burst_count} "
                  f"fotos por burst_id")
        else:
            print(f"[MQTT] Falha na conexão, rc={rc}")

    def on_disconnect(self, client, userdata, rc) -> None:
        if rc != 0 and self.running:
            print(f"[MQTT] Desconectado inesperadamente, rc={rc}")

    def on_message(self, client, userdata, msg) -> None:
        try:
            if msg.topic == self.args.topic_request:
                self.handle_request(msg.payload)
            elif msg.topic == self.args.topic_image:
                self.handle_chunk(msg.payload)
        except Exception as exc:
            print(f"[ERRO] on_message: {exc}")

    # -------------------------------------------------------------------------
    # Recepção
    # -------------------------------------------------------------------------

    def handle_request(self, payload: bytes) -> None:
        try:
            data = json.loads(payload.decode("utf-8"))
        except (json.JSONDecodeError, UnicodeDecodeError) as exc:
            print(f"[REQUEST] JSON inválido: {exc}")
            return

        image_id     = data.get("id")
        total_size   = data.get("size", 0)
        total_chunks = data.get("chunks", 0)
        hmac_hex     = data.get("hmac", None)
        burst_id     = data.get("burst_id", None)
        position     = data.get("position", None)

        # Validações básicas
        if not isinstance(image_id, int) or image_id <= 0:
            print(f"[REQUEST] id inválido: {image_id!r}")
            return
        if not isinstance(total_size, int) or total_size <= 0 \
           or total_size > MAX_IMAGE_SIZE:
            print(f"[REQUEST] size inválido: {total_size!r}")
            return
        if not isinstance(total_chunks, int) or total_chunks <= 0 \
           or total_chunks > MAX_CHUNKS:
            print(f"[REQUEST] chunks inválido: {total_chunks!r}")
            return

        # Validação de burst (opcional)
        if burst_id is not None and (not isinstance(burst_id, int) or burst_id <= 0):
            print(f"[REQUEST] burst_id inválido: {burst_id!r}")
            return
        if position is not None:
            if not isinstance(position, int) or position < 0:
                print(f"[REQUEST] position inválido: {position!r}")
                return
            if burst_id is None:
                print(f"[REQUEST] position sem burst_id — ignorando position")
                position = None
            elif position >= self.args.burst_count:
                print(f"[REQUEST] position={position} >= burst_count="
                      f"{self.args.burst_count} — rejeitando request")
                return

        # HMAC (obrigatório se servidor tem segredo)
        if self.hmac_secret is not None:
            if not isinstance(hmac_hex, str) or len(hmac_hex) != 64:
                print(f"[REQUEST] id={image_id}: HMAC ausente ou malformado "
                      f"(servidor exige assinatura) — rejeitando")
                self.stats["hmac_rejected"] += 1
                return
            self.expected_hmac[image_id] = hmac_hex.lower()

        with self.lock:
            if image_id in self.pending_images:
                print(f"[REQUEST] id={image_id} já pendente — sobrescrevendo")
                self.stats["images_duplicate"] += 1

            self.pending_images[image_id] = PendingImage(
                image_id=image_id,
                total_chunks=total_chunks,
                total_size=total_size,
                received_at=time.time(),
                burst_id=burst_id,
                position=position,
            )
            self.stats["requests"] += 1

        if burst_id is not None:
            print(f"[REQUEST] id={image_id} (burst_id={burst_id}, "
                  f"position={position}), size={total_size}B, "
                  f"chunks={total_chunks}")
        else:
            print(f"[REQUEST] id={image_id}, size={total_size}B, "
                  f"chunks={total_chunks}")

    def handle_chunk(self, payload: bytes) -> None:
        if len(payload) < CHUNK_HEADER_SIZE:
            print(f"[CHUNK] payload curto demais ({len(payload)}B)")
            return

        image_id     = struct.unpack(">I", payload[0:4])[0]
        chunk_idx    = struct.unpack(">H", payload[4:6])[0]
        total_chunks = struct.unpack(">H", payload[6:8])[0]
        data         = payload[CHUNK_HEADER_SIZE:]

        img_to_finalize: "Optional[PendingImage]" = None

        with self.lock:
            img = self.pending_images.get(image_id)
            if img is None:
                print(f"[CHUNK] id={image_id} sem request prévio — descarta")
                return

            if img.total_chunks != total_chunks:
                print(f"[CHUNK] id={image_id}: total_chunks inconsistente "
                      f"(request={img.total_chunks}, chunk={total_chunks})")
                return

            if chunk_idx >= total_chunks:
                print(f"[CHUNK] id={image_id}: idx={chunk_idx} >= "
                      f"total={total_chunks}")
                return

            img.add_chunk(chunk_idx, data)
            self.stats["chunks_total"]   += 1
            self.stats["bytes_received"] += len(data)

            if img.is_complete():
                del self.pending_images[image_id]
                img_to_finalize = img

        # Fora do lock: finalize_image e complete_burst adquirem o lock
        # internamente. Chamá-las dentro do `with` causaria deadlock
        # (threading.Lock não é reentrante).
        if img_to_finalize is not None:
            self.finalize_image(img_to_finalize)

    # -------------------------------------------------------------------------
    # Finalização de imagem
    # -------------------------------------------------------------------------

    def finalize_image(self, img: PendingImage) -> None:
        try:
            data = img.reconstruct()
        except (KeyError, ValueError) as exc:
            print(f"[FINALIZE] id={img.image_id}: erro na reconstrução: {exc}")
            return

        self.stats["images_complete"] += 1

        if len(data) != img.total_size:
            print(f"[FINALIZE] id={img.image_id}: tamanho divergente "
                  f"(esperado {img.total_size}B, obtido {len(data)}B)")

        if not (data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9"):
            print(f"[FINALIZE] id={img.image_id}: header/footer JPEG inválido")

        # HMAC verification
        if self.hmac_secret is not None:
            expected = self.expected_hmac.pop(img.image_id, None)
            if expected is None:
                print(f"[FINALIZE] id={img.image_id}: sem HMAC esperado "
                      f"— rejeitando")
                self.stats["hmac_rejected"] += 1
                return

            metadata = struct.pack(">IIH", img.image_id,
                                   img.total_size, img.total_chunks)
            computed = hmac_lib.new(self.hmac_secret,
                                    metadata + data,
                                    hashlib.sha256).hexdigest()

            if not hmac_lib.compare_digest(computed, expected):
                print(f"[FINALIZE] id={img.image_id}: HMAC INVÁLIDO "
                      f"— rejeitando")
                print(f"  esperado:  {expected}")
                print(f"  calculado: {computed}")
                self.stats["hmac_rejected"] += 1
                return

            print(f"[FINALIZE] id={img.image_id}: HMAC válido")

        # Salvar em disco com nome distinto por modo
        ts = datetime.now().strftime("%Y%m%d_%H%M%S")
        if img.burst_id is not None:
            fname = f"img_{ts}_b{img.burst_id:04d}_p{img.position}_id{img.image_id:08d}.jpg"
        else:
            fname = f"img_{ts}_id{img.image_id:08d}.jpg"
        fpath = os.path.join(self.args.output_dir, fname)
        try:
            with open(fpath, "wb") as fh:
                fh.write(data)
        except IOError as exc:
            print(f"[FINALIZE] id={img.image_id}: erro ao salvar: {exc}")
            return

        print(f"[FINALIZE] id={img.image_id}: {len(data)}B → {fpath}")

        # Fluxo single-shot: publica resultado individual imediatamente
        if img.burst_id is None:
            resultado = self.decide_result(img.image_id)
            self.publish_result_async(img.image_id, resultado,
                                      id_kind="id")
            return

        # Fluxo burst: agrega e checa completude
        with self.lock:
            if img.burst_id not in self.pending_bursts:
                self.pending_bursts[img.burst_id] = {}
                self.burst_started_at[img.burst_id] = time.time()

            self.pending_bursts[img.burst_id][img.position] = img
            count = len(self.pending_bursts[img.burst_id])

        print(f"[BURST] burst_id={img.burst_id}: "
              f"{count}/{self.args.burst_count} fotos recebidas")

        if count >= self.args.burst_count:
            self.complete_burst(img.burst_id)

    # -------------------------------------------------------------------------
    # Conclusão de burst
    # -------------------------------------------------------------------------

    def complete_burst(self, burst_id: int) -> None:
        with self.lock:
            positions = self.pending_bursts.pop(burst_id, {})
            self.burst_started_at.pop(burst_id, None)

        if len(positions) != self.args.burst_count:
            # Não deveria acontecer (só chamado quando count >= burst_count),
            # mas defensivo.
            print(f"[BURST] burst_id={burst_id}: completude inconsistente "
                  f"({len(positions)} fotos) — descartando")
            self.stats["bursts_failed"] += 1
            return

        self.stats["bursts_completed"] += 1
        print(f"[BURST] burst_id={burst_id}: completo com "
              f"{len(positions)} fotos — decidindo resultado")

        # Decisão agregada, publicada com burst_id
        resultado = self.decide_result(burst_id)
        self.publish_result_async(burst_id, resultado, id_kind="burst_id")

    # -------------------------------------------------------------------------
    # Decisão
    # -------------------------------------------------------------------------

    def decide_result(self, seed: int) -> str:
        """Decide o resultado. `seed` é image_id (single-shot) ou
        burst_id (burst)."""
        if self.args.mode == "always-approve":
            return "aprovado"
        if self.args.mode == "always-reject":
            return "reprovado"
        if self.args.mode == "alternate":
            return "aprovado" if seed % 2 == 0 else "reprovado"
        if self.args.mode == "random":
            return "aprovado" if int(time.time() * 1000) % 2 == 0 else "reprovado"
        return "aprovado"

    # -------------------------------------------------------------------------
    # Publicação
    # -------------------------------------------------------------------------

    def publish_result_async(self, id_value: int, resultado: str,
                             id_kind: str) -> None:
        """`id_kind` é "id" (single-shot) ou "burst_id" (burst)."""
        delay = self.args.analysis_delay

        def _worker() -> None:
            if delay > 0:
                time.sleep(delay)
            self.publish_result(id_value, resultado, id_kind)

        if delay > 0:
            threading.Thread(target=_worker, daemon=True).start()
        else:
            self.publish_result(id_value, resultado, id_kind)

    def publish_result(self, id_value: int, resultado: str,
                       id_kind: str) -> None:
        # JSON do resultado: {"burst_id": N, "resultado": "..."} em burst
        #                     {"id": N,       "resultado": "..."} em single
        payload = json.dumps({id_kind: id_value, "resultado": resultado})
        info = self.client.publish(self.args.topic_result, payload, qos=1)

        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            print(f"[RESULT] erro ao publicar {id_kind}={id_value}: rc={info.rc}")
            return

        if resultado == "aprovado":
            self.stats["approved"] += 1
        else:
            self.stats["rejected"] += 1

        print(f"[RESULT] {id_kind}={id_value} → {resultado}")

    # -------------------------------------------------------------------------
    # Timeouts
    # -------------------------------------------------------------------------

    def check_timeouts(self) -> None:
        now = time.time()
        expired_images = []
        expired_bursts = []

        with self.lock:
            # Imagens individuais (chunks faltando)
            for image_id, img in list(self.pending_images.items()):
                if now - img.received_at > IMAGE_TIMEOUT_S:
                    expired_images.append(img)
                    del self.pending_images[image_id]

            # Bursts incompletos (fotos não chegaram em tempo)
            # Damos o dobro do timeout individual para o burst inteiro,
            # porque as fotos são sequenciais e podem levar 3 s de intervalo.
            burst_timeout = IMAGE_TIMEOUT_S * 2
            for burst_id, positions in list(self.pending_bursts.items()):
                started = self.burst_started_at.get(burst_id, now)
                if now - started > burst_timeout:
                    expired_bursts.append((burst_id, dict(positions)))
                    del self.pending_bursts[burst_id]
                    self.burst_started_at.pop(burst_id, None)

        for img in expired_images:
            missing = [i for i in range(img.total_chunks) if i not in img.chunks]
            preview = missing[:5]
            suffix  = "..." if len(missing) > 5 else ""
            print(f"[TIMEOUT] id={img.image_id}: faltam {len(missing)} chunks "
                  f"{preview}{suffix}")
            self.stats["images_timeout"] += 1

        for burst_id, positions in expired_bursts:
            received = sorted(positions.keys())
            missing  = [p for p in range(self.args.burst_count)
                        if p not in positions]
            print(f"[TIMEOUT] burst_id={burst_id}: incompleto. "
                  f"Recebidas: {received}, faltando: {missing}. "
                  f"Descartando (firmware vai dar RESULT_TIMEOUT).")
            self.stats["bursts_timeout"] += 1

    def cleanup_loop(self) -> None:
        while self.running:
            time.sleep(2.0)
            if self.running:
                self.check_timeouts()

    # -------------------------------------------------------------------------
    # Loop principal
    # -------------------------------------------------------------------------

    def print_stats(self) -> None:
        print()
        print("=" * 60)
        print(" ESTATÍSTICAS")
        print("=" * 60)
        for key, val in self.stats.items():
            print(f"  {key:22s}: {val}")
        print("=" * 60)
        print()

    def run(self) -> int:
        print(f"[INIT] Modo: {self.args.mode}")
        print(f"[INIT] Burst count: {self.args.burst_count}")
        print(f"[INIT] Output: {os.path.abspath(self.args.output_dir)}")
        print(f"[INIT] Timeout de imagem: {IMAGE_TIMEOUT_S}s")
        if self.args.analysis_delay > 0:
            print(f"[INIT] Delay de análise: {self.args.analysis_delay}s")

        try:
            self.client.connect(self.args.broker,
                                self.args.port,
                                keepalive=60)
        except Exception as exc:
            print(f"[ERRO] Falha ao conectar em "
                  f"{self.args.broker}:{self.args.port}: {exc}")
            return 1

        cleanup_thread = threading.Thread(target=self.cleanup_loop,
                                          daemon=True)
        cleanup_thread.start()

        def _sig_handler(signum, frame):
            print("\n[SIGNAL] Encerrando...")
            self.running = False
            self.client.disconnect()

        signal.signal(signal.SIGINT,  _sig_handler)
        signal.signal(signal.SIGTERM, _sig_handler)

        try:
            self.client.loop_forever()
        except KeyboardInterrupt:
            pass
        finally:
            self.running = False

        self.print_stats()
        return 0


# =============================================================================
# CLI
# =============================================================================

def build_argparser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Servidor MQTT de teste para o projeto LockMaxxing",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )

    # Broker
    p.add_argument("--broker",   default="localhost",
                   help="Endereço do broker MQTT")
    p.add_argument("--port",     type=int, default=8883,
                   help="Porta MQTT (8883 = TLS, 1883 = plaintext)")
    p.add_argument("--username", default=None,
                   help="Usuário MQTT (opcional)")
    p.add_argument("--password", default=None,
                   help="Senha MQTT (opcional)")

    # TLS
    p.add_argument("--ca-cert",     default="tools/certs/ca.crt",
                   help="CA que assinou o cert do broker. Vazio desabilita TLS.")
    p.add_argument("--client-cert", default="tools/certs/client.crt",
                   help="Certificado de cliente (mTLS)")
    p.add_argument("--client-key",  default="tools/certs/client.key",
                   help="Chave do certificado de cliente (mTLS)")
    p.add_argument("--insecure", action="store_true",
                   help="Não verificar hostname (só debug)")

    # Tópicos
    p.add_argument("--topic-request", default="lockmaxxing/camera/request",
                   help="Tópico de metadados (JSON)")
    p.add_argument("--topic-image",   default="lockmaxxing/camera/image",
                   help="Tópico de chunks binários")
    p.add_argument("--topic-result",  default="lockmaxxing/camera/result",
                   help="Tópico de resultado (JSON)")

    # Burst
    p.add_argument("--burst-count", type=int, default=3,
                   help="Fotos esperadas por burst (deve casar com "
                        "CONFIG_BURST_COUNT do firmware)")

    # Comportamento
    p.add_argument("--mode", default="always-approve",
                   choices=["always-approve", "always-reject",
                            "alternate", "random"],
                   help="Modo de decisão. Em 'alternate', usa image_id "
                        "(single-shot) ou burst_id (burst).")
    p.add_argument("--analysis-delay", type=float, default=0.0,
                   help="Delay (s) antes de publicar o resultado")
    p.add_argument("--hmac-secret", default=None, metavar="HEX",
                   help="Segredo HMAC-SHA256 hex (64 chars). Se fornecido, "
                        "imagens sem assinatura válida são rejeitadas.")

    # Output
    p.add_argument("--output-dir", default="received_images",
                   help="Diretório onde as imagens são salvas")

    return p


def main() -> int:
    args = build_argparser().parse_args()
    return ImageAnalyzer(args).run()


if __name__ == "__main__":
    sys.exit(main())