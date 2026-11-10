#!/usr/bin/env python3
# =============================================================================
# tools/mqtt_test_server.py - Test MQTT server (simulated analysis)
# =============================================================================
#
# Plays the role of the LockMaxxing "analysis system":
#   - Subscribes to the REQUEST (metadata) and IMAGE (binary chunks) topics
#   - Reconstructs the JPEG from the chunks
#   - Saves it to disk for inspection
#   - Publishes {"id":N,"resultado":"aprovado"|"reprovado"} on the RESULT topic
#
# Prerequisites:
#   pip install paho-mqtt
#   Local MQTT broker (Mosquitto): see the README for installation
#
# Basic usage:
#   python tools/mqtt_test_server.py --broker localhost
#
# Decision modes (--mode):
#   always-approve  (default) Always approves
#   always-reject            Always rejects
#   alternate                Approves even IDs, rejects odd
#   random                   Random choice
#
# Chunk protocol (defined in main/config.h):
#   [0..3]  image_id     uint32 big-endian
#   [4..5]  chunk_index  uint16 big-endian
#   [6..7]  total_chunks uint16 big-endian
#   [8..N]  payload      JPEG bytes
#
# Compatible with paho-mqtt 1.x and 2.x.
# =============================================================================

import argparse
import hashlib
import hmac as hmac_lib
import json
import os
import random
import signal
import struct
import sys
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime

try:
    import paho.mqtt.client as mqtt
except ImportError:
    print("ERROR: paho-mqtt not installed.", file=sys.stderr)
    print("Install with: pip install paho-mqtt", file=sys.stderr)
    sys.exit(1)


# =============================================================================
# Protocol constants - must mirror main/config.h
# =============================================================================

CHUNK_HEADER_SIZE = 8
MAX_IMAGE_SIZE    = 200 * 1024
IMAGE_TIMEOUT_S   = 30.0
MAX_CHUNKS        = 1000


# =============================================================================
# State of an image being received
# =============================================================================

@dataclass
class PendingImage:
    image_id:     int
    total_chunks: int
    total_size:   int
    received_at:  float           # monotonic timestamp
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
# paho-mqtt 1.x / 2.x compatibility
# =============================================================================

def _make_mqtt_client(client_id: str) -> "mqtt.Client":
    """Creates a Client that works on both paho-mqtt 1.x and 2.x."""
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
# Server
# =============================================================================

class ImageAnalyzer:

    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.pending_images: "dict[int, PendingImage]" = {}
        self.lock    = threading.Lock()
        self.running = True

        self.stats = {
            "requests":         0,
            "images_complete":  0,
            "images_timeout":   0,
            "images_duplicate": 0,
            "chunks_total":     0,
            "bytes_received":   0,
            "approved":         0,
            "rejected":         0,
            "hmac_rejected":    0,
        }

        self.client = _make_mqtt_client(client_id="mqtt-test-server")
        if args.username:
            self.client.username_pw_set(args.username, args.password or "")
        self.client.on_connect    = self.on_connect
        self.client.on_disconnect = self.on_disconnect
        self.client.on_message    = self.on_message

        # -- TLS / mTLS --------------------------------------------------
        if self.args.ca_cert:
            try:
                self.client.tls_set(
                    ca_certs=self.args.ca_cert,
                    certfile=self.args.client_cert or None,
                    keyfile=self.args.client_key or None,
                )
                if self.args.insecure:
                    self.client.tls_insecure_set(True)
                    print("[TLS] WARNING: hostname verification disabled")
                else:
                    print(f"[TLS] CA: {self.args.ca_cert}")
                    if self.args.client_cert:
                        print(f"[TLS] Client cert: {self.args.client_cert}")
            except Exception as exc:
                print(f"[TLS] Error while configuring: {exc}", file=sys.stderr)
                raise
        # ----------------------------------------------------------------

        if args.hmac_secret:
            try:
                self.hmac_secret = bytes.fromhex(args.hmac_secret)
            except ValueError as exc:
                print(f"[INIT] Invalid HMAC secret (must be hex): {exc}",
                      file=sys.stderr)
                raise SystemExit(2)
            if len(self.hmac_secret) != 32:
                print(f"[INIT] WARNING: HMAC secret has {len(self.hmac_secret)} "
                      f"bytes (expected 32 for a 64-hex-char secret)")
            print(f"[INIT] HMAC active (key of {len(self.hmac_secret)} bytes)")
        else:
            self.hmac_secret = None

        # Stores the expected HMAC per image_id (arrives on /request)
        self.expected_hmac: "dict[int, str]" = {}

        os.makedirs(args.output_dir, exist_ok=True)

    # -------------------------------------------------------------------------
    # MQTT callbacks
    # -------------------------------------------------------------------------

    def on_connect(self, client, userdata, flags, rc) -> None:
        if rc == 0:
            print(f"[MQTT] Connected to {self.args.broker}:{self.args.port}")
            client.subscribe(self.args.topic_request, qos=1)
            client.subscribe(self.args.topic_image,   qos=1)
            print(f"[MQTT] Subscribed: {self.args.topic_request}")
            print(f"[MQTT] Subscribed: {self.args.topic_image}")
        else:
            print(f"[MQTT] Connection failed, rc={rc}")

    def on_disconnect(self, client, userdata, rc) -> None:
        if rc != 0 and self.running:
            print(f"[MQTT] Unexpectedly disconnected, rc={rc}")

    def on_message(self, client, userdata, msg) -> None:
        try:
            if msg.topic == self.args.topic_request:
                self.handle_request(msg.payload)
            elif msg.topic == self.args.topic_image:
                self.handle_chunk(msg.payload)
        except Exception as exc:  # noqa: BLE001 - do not let an exception kill the loop
            print(f"[ERROR] on_message: {exc}")

    # -------------------------------------------------------------------------
    # Handlers
    # -------------------------------------------------------------------------

    def handle_request(self, payload: bytes) -> None:
        try:
            data = json.loads(payload.decode("utf-8"))
        except (json.JSONDecodeError, UnicodeDecodeError) as exc:
            print(f"[REQUEST] Invalid JSON: {exc}")
            return

        image_id     = data.get("id")
        total_size   = data.get("size", 0)
        total_chunks = data.get("chunks", 0)
        hmac_hex     = data.get("hmac", None)

        if not isinstance(image_id, int) or image_id <= 0:
            print(f"[REQUEST] Invalid id: {image_id!r}")
            return

        if (not isinstance(total_size, int)
                or total_size <= 0
                or total_size > MAX_IMAGE_SIZE):
            print(f"[REQUEST] Invalid size: {total_size!r}")
            return

        if (not isinstance(total_chunks, int)
                or total_chunks <= 0
                or total_chunks > MAX_CHUNKS):
            print(f"[REQUEST] Invalid chunks: {total_chunks!r}")
            return

        # -- HMAC validation --
        if self.hmac_secret is not None:
            if not isinstance(hmac_hex, str) or len(hmac_hex) != 64:
                print(f"[REQUEST] id={image_id}: HMAC missing or malformed "
                      f"(server requires signing) - rejecting")
                with self.lock:
                    self.stats["hmac_rejected"] += 1
                return
            self.expected_hmac[image_id] = hmac_hex.lower()
            print(f"[REQUEST] id={image_id}: HMAC received "
                  f"(will be validated on completion)")
        else:
            if hmac_hex:
                print(f"[REQUEST] id={image_id}: HMAC present but server "
                      f"has no secret - ignoring")

        with self.lock:
            if image_id in self.pending_images:
                print(f"[REQUEST] id={image_id} already pending - overwriting")
                self.stats["images_duplicate"] += 1

            self.pending_images[image_id] = PendingImage(
                image_id=image_id,
                total_chunks=total_chunks,
                total_size=total_size,
                received_at=time.monotonic(),
            )
            self.stats["requests"] += 1

        print(f"[REQUEST] id={image_id}, size={total_size}B, "
              f"chunks={total_chunks}")

    def handle_chunk(self, payload: bytes) -> None:
        if len(payload) < CHUNK_HEADER_SIZE:
            print(f"[CHUNK] payload too short ({len(payload)}B)")
            return

        image_id     = struct.unpack(">I", payload[0:4])[0]
        chunk_idx    = struct.unpack(">H", payload[4:6])[0]
        total_chunks = struct.unpack(">H", payload[6:8])[0]
        data         = payload[CHUNK_HEADER_SIZE:]

        with self.lock:
            img = self.pending_images.get(image_id)
            if img is None:
                # Occasionally happens because the broker may reorder
                # messages across different topics (request vs image).
                print(f"[CHUNK] id={image_id} without prior request - dropping")
                return

            if img.total_chunks != total_chunks:
                print(f"[CHUNK] id={image_id}: total_chunks mismatch "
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
                # Remove from the dict BEFORE finalizing, to prevent
                # re-entrancy if a duplicate chunk arrives during the save.
                del self.pending_images[image_id]
                self.finalize_image(img)

    # -------------------------------------------------------------------------
    # Image finalization
    # -------------------------------------------------------------------------

    def finalize_image(self, img: PendingImage) -> None:
        try:
            data = img.reconstruct()
        except (KeyError, ValueError) as exc:
            print(f"[FINALIZE] id={img.image_id}: reconstruction error: {exc}")
            # If we cannot reconstruct, drop the expected HMAC entry too,
            # otherwise it leaks.
            self.expected_hmac.pop(img.image_id, None)
            return

        # -- HMAC verification --
        if self.hmac_secret is not None:
            expected = self.expected_hmac.pop(img.image_id, None)
            if expected is None:
                print(f"[FINALIZE] id={img.image_id}: no expected HMAC "
                      f"- rejecting")
                self.stats["hmac_rejected"] += 1
                return

            # Rebuild what the ESP32 signed: metadata + image
            metadata = struct.pack(">IIH", img.image_id,
                                   img.total_size, img.total_chunks)
            computed = hmac_lib.new(self.hmac_secret,
                                    metadata + data,
                                    hashlib.sha256).hexdigest()

            if not hmac_lib.compare_digest(computed, expected):
                print(f"[FINALIZE] id={img.image_id}: INVALID HMAC - rejecting")
                print(f"  expected:  {expected}")
                print(f"  computed:  {computed}")
                self.stats["hmac_rejected"] += 1
                return

            print(f"[FINALIZE] id={img.image_id}: valid HMAC")

        self.stats["images_complete"] += 1

        if len(data) != img.total_size:
            print(f"[FINALIZE] id={img.image_id}: size mismatch "
                  f"(expected {img.total_size}B, got {len(data)}B)")

        # Quick JPEG magic check (SOI + EOI)
        if not (data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9"):
            print(f"[FINALIZE] id={img.image_id}: invalid JPEG header/footer")

        ts    = datetime.now().strftime("%Y%m%d_%H%M%S")
        fname = f"img_{ts}_id{img.image_id:08d}.jpg"
        fpath = os.path.join(self.args.output_dir, fname)

        try:
            with open(fpath, "wb") as fh:
                fh.write(data)
        except IOError as exc:
            print(f"[FINALIZE] id={img.image_id}: save error: {exc}")
            return

        print(f"[FINALIZE] id={img.image_id}: {len(data)}B -> {fpath}")

        resultado = self.decide_result(img.image_id)
        self.publish_result_async(img.image_id, resultado)

    def decide_result(self, image_id: int) -> str:
        if self.args.mode == "always-approve":
            return "aprovado"
        if self.args.mode == "always-reject":
            return "reprovado"
        if self.args.mode == "alternate":
            return ("aprovado") if (image_id % 2 == 0) else ("reprovado")
        if self.args.mode == "random":
            return random.choice(["aprovado", "reprovado"])
        return "aprovado"

    # -------------------------------------------------------------------------
    # Publishing (async, to avoid blocking the message loop)
    # -------------------------------------------------------------------------

    def publish_result_async(self, image_id: int, resultado: str) -> None:
        delay = self.args.analysis_delay

        def _worker() -> None:
            if delay > 0:
                time.sleep(delay)
            self.publish_result(image_id, resultado)

        if delay > 0:
            threading.Thread(target=_worker, daemon=True).start()
        else:
            self.publish_result(image_id, resultado)

    def publish_result(self, image_id: int, resultado: str) -> None:
        payload = json.dumps({"id": image_id, "resultado": resultado})
        info = self.client.publish(self.args.topic_result, payload, qos=1)

        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            print(f"[RESULT] publish error id={image_id}: rc={info.rc}")
            return

        # Protect the counters shared with the network/cleanup threads.
        with self.lock:
            if resultado == "aprovado":
                self.stats["approved"] += 1
            else:
                self.stats["rejected"] += 1

        print(f"[RESULT] id={image_id} -> {resultado}")

    # -------------------------------------------------------------------------
    # Timeouts
    # -------------------------------------------------------------------------

    def check_timeouts(self) -> None:
        now     = time.monotonic()
        expired = []

        with self.lock:
            for image_id, img in list(self.pending_images.items()):
                if now - img.received_at > IMAGE_TIMEOUT_S:
                    expired.append(img)
                    del self.pending_images[image_id]
                    # Prevent the expected-HMAC dict from leaking.
                    self.expected_hmac.pop(image_id, None)

        for img in expired:
            missing = [i for i in range(img.total_chunks) if i not in img.chunks]
            preview = missing[:5]
            suffix  = ("...") if (len(missing) > 5) else ("")
            print(f"[TIMEOUT] id={img.image_id}: missing {len(missing)} "
                  f"chunks {preview}{suffix}")
            self.stats["images_timeout"] += 1

    def cleanup_loop(self) -> None:
        while self.running:
            time.sleep(2.0)
            if self.running:
                self.check_timeouts()

    # -------------------------------------------------------------------------
    # Main loop
    # -------------------------------------------------------------------------

    def print_stats(self) -> None:
        print()
        print("=" * 60)
        print(" STATISTICS")
        print("=" * 60)
        with self.lock:
            for key, val in self.stats.items():
                print(f"  {key:20s}: {val}")
        print("=" * 60)
        print()

    def run(self) -> int:
        print(f"[INIT] Mode: {self.args.mode}")
        print(f"[INIT] Output: {os.path.abspath(self.args.output_dir)}")
        print(f"[INIT] Image timeout: {IMAGE_TIMEOUT_S}s")
        if self.args.analysis_delay > 0:
            print(f"[INIT] Analysis delay: {self.args.analysis_delay}s")

        try:
            self.client.connect(self.args.broker,
                                self.args.port,
                                keepalive=60)
        except Exception as exc:  # noqa: BLE001 - report the failure cleanly
            print(f"[ERROR] Failed to connect to "
                  f"{self.args.broker}:{self.args.port}: {exc}")
            return 1

        cleanup_thread = threading.Thread(target=self.cleanup_loop,
                                          daemon=True)
        cleanup_thread.start()

        def _sig_handler(signum, frame):  # noqa: ARG001
            print("\n[SIGNAL] Exiting...")
            self.running = False
            # Best-effort disconnect. In theory the network thread will exit
            # loop_forever() shortly after.
            try:
                self.client.disconnect()
            except Exception:  # noqa: BLE001 - signal context; best effort
                pass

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
        description="Test MQTT server for the LockMaxxing project",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )

    # Connection
    p.add_argument("--broker", default="localhost",
                   help="MQTT broker address")
    p.add_argument("--port", type=int, default=8883,
                   help="MQTT port (8883 = TLS, 1883 = plaintext)")
    p.add_argument("--username", default=None,
                   help="MQTT username (optional)")
    p.add_argument("--password", default=None,
                   help="MQTT password (optional)")

    # Topics
    p.add_argument("--topic-request", default="lockmaxxing/camera/request",
                   help="Metadata topic (JSON)")
    p.add_argument("--topic-image",   default="lockmaxxing/camera/image",
                   help="Binary chunk topic")
    p.add_argument("--topic-result",  default="lockmaxxing/camera/result",
                   help="Result topic (JSON)")

    # Behavior
    p.add_argument("--mode", default="always-approve",
                   choices=["always-approve", "always-reject",
                            "alternate", "random"],
                   help="Result decision mode")
    p.add_argument("--analysis-delay", type=float, default=0.0,
                   help="Delay (s) before publishing the result")
    p.add_argument("--hmac-secret", default=None, metavar="HEX",
                   help="HMAC-SHA256 secret in hex (64 chars). "
                        "If set, images without a valid signature are rejected.")

    # TLS
    p.add_argument("--ca-cert", default="tools/certs/ca.crt",
                   help="CA that signed the broker cert. Empty disables TLS.")
    p.add_argument("--client-cert", default="tools/certs/client.crt",
                   help="Client certificate (for mTLS)")
    p.add_argument("--client-key", default="tools/certs/client.key",
                   help="Client certificate key (for mTLS)")
    p.add_argument("--insecure", action="store_true",
                   help="Do not verify hostname (debug only)")

    # Output
    p.add_argument("--output-dir", default="received_images",
                   help="Directory where received images are saved")

    return p


def main() -> int:
    args = build_argparser().parse_args()
    return ImageAnalyzer(args).run()


if __name__ == "__main__":
    sys.exit(main())