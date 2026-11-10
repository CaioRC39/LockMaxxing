#!/usr/bin/env bash
# =============================================================================
# tools/gen_cert.sh - Self-signed TLS certificate generator for the local
#                     OTA HTTPS server (main/ota_server.c).
# =============================================================================
#
# Usage:
#   ./tools/gen_cert.sh            # generates main/certs.h if missing
#   ./tools/gen_cert.sh --force    # regenerates main/certs.h even if present
#
# Prerequisites:
#   - bash 4+
#   - openssl 1.1.1+ (present by default on Linux/macOS; on Windows, use
#     Git Bash, WSL, or install via "winget install ShiningLight.OpenSSL")
#
# The generated file, main/certs.h, contains:
#   static const char     SERVER_CERT_PEM[];
#   static const unsigned SERVER_CERT_PEM_LEN;
#   static const char     SERVER_KEY_PEM[];
#   static const unsigned SERVER_KEY_PEM_LEN;
#
# The certificate is self-signed, valid for 10 years, with a configurable
# CN below. Clients must accept the self-signed cert:
#   curl  -k  https://<ip>:8443/status
#   python with ssl._create_unverified_context() or by loading the cert
#
# DO NOT COMMIT main/certs.h. Add it to .gitignore.
# =============================================================================

set -euo pipefail

# -----------------------------------------------------------------------------
# Configuration - edit here if you want a different CN/SAN/validity
# -----------------------------------------------------------------------------

# Common Name of the certificate. Does not need to resolve in DNS - it is
# just an identifier. The server listens by IP.
CN_NAME="esp32-camera.local"

# Subject Alternative Names. Include localhost and the IP the board usually
# gets on your local network (optional, but avoids warnings in modern
# clients). To discover the board IP after connecting, check the serial
# monitor log.
SAN_LIST="DNS:esp32-camera.local,DNS:localhost,IP:127.0.0.1"

# Validity in days. 3650 = 10 years. Adjust if the firmware stays in
# production for longer (unlikely on the bench).
VALIDITY_DAYS=3650

# RSA key size. 2048 is the minimum acceptable today and the fastest in
# the handshake; the ESP32-S3 has RSA acceleration, so it is not a
# bottleneck.
RSA_BITS=2048

# -----------------------------------------------------------------------------
# Resolve paths
# -----------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
OUTPUT_FILE="$PROJECT_ROOT/main/certs.h"

# -----------------------------------------------------------------------------
# Argument parsing
# -----------------------------------------------------------------------------

FORCE=false
for arg in "$@"; do
    case "$arg" in
        --force|-f) FORCE=true ;;
        --help|-h)
            echo "Usage: $0 [--force]"
            echo "  --force, -f   Regenerate main/certs.h even if it exists"
            exit 0
            ;;
        *)
            echo "Unknown argument: $arg" >&2
            echo "Use --help to see the options." >&2
            exit 1
            ;;
    esac
done

# -----------------------------------------------------------------------------
# Idempotency: skip if certs.h already exists (unless --force)
# -----------------------------------------------------------------------------

if [ -f "$OUTPUT_FILE" ] && [ "$FORCE" = false ]; then
    echo "[gen_cert] $OUTPUT_FILE already exists - skipping (use --force to regenerate)"
    exit 0
fi

# -----------------------------------------------------------------------------
# Environment checks
# -----------------------------------------------------------------------------

if ! command -v openssl >/dev/null 2>&1; then
    echo "[gen_cert] ERROR: openssl not found in PATH." >&2
    echo "[gen_cert] Install with:" >&2
    echo "[gen_cert]   Debian/Ubuntu:  sudo apt install openssl" >&2
    echo "[gen_cert]   Fedora:         sudo dnf install openssl" >&2
    echo "[gen_cert]   macOS:          brew install openssl" >&2
    echo "[gen_cert]   Windows:        winget install ShiningLight.OpenSSL" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUTPUT_FILE")"

# -----------------------------------------------------------------------------
# Generate certificate and key in a temporary directory
# -----------------------------------------------------------------------------

WORK_DIR="$(mktemp -d)"
# Ensures cleanup even on error (set -e aborts on the first error).
trap 'rm -rf "$WORK_DIR"' EXIT

CERT_PEM="$WORK_DIR/cert.pem"
KEY_PEM="$WORK_DIR/key.pem"
OPENSSL_ERR="$WORK_DIR/openssl-req.err"

echo "[gen_cert] Generating self-signed certificate (RSA-$RSA_BITS, $VALIDITY_DAYS days)"
echo "[gen_cert] CN=$CN_NAME"
echo "[gen_cert] SAN=$SAN_LIST"

# -x509           emits a self-signed certificate (not a CSR)
# -newkey rsa:N   generates an N-bit RSA key
# -nodes          does NOT encrypt the key with a passphrase (the firmware
#                 cannot type a passphrase at boot)
# -keyout         private key file (PEM)
# -out            certificate file (PEM)
# -days           validity in days
# -subj           subject (CN etc.) without an interactive prompt
# -addext         SAN (required by modern clients, even with -k)
#
# stderr is captured to OPENSSL_ERR so it can be printed on failure without
# leaking the "Generating a RSA private key" progress dots on success.
if ! MSYS2_ARG_CONV_EXCL='/C=' openssl req -x509 \
        -newkey "rsa:$RSA_BITS" \
        -nodes \
        -keyout "$KEY_PEM" \
        -out "$CERT_PEM" \
        -days "$VALIDITY_DAYS" \
        -subj "/C=BR/O=ESP32-Camera-MQTT/OU=OTA/CN=$CN_NAME" \
        -addext "subjectAltName=$SAN_LIST" \
        2>"$OPENSSL_ERR"; then
    echo "[gen_cert] ERROR: openssl req failed." >&2
    echo "[gen_cert] openssl output:" >&2
    sed 's/^/[gen_cert]   /' "$OPENSSL_ERR" >&2 || true
    exit 1
fi

# -----------------------------------------------------------------------------
# Sanity check: verify the generated PEM is valid before embedding
# -----------------------------------------------------------------------------

if ! openssl x509 -in "$CERT_PEM" -noout -subject >/dev/null 2>&1; then
    echo "[gen_cert] ERROR: generated certificate is invalid (openssl x509 failed)" >&2
    exit 1
fi

if ! openssl rsa -in "$KEY_PEM" -check -noout >/dev/null 2>&1; then
    echo "[gen_cert] ERROR: generated private key is invalid" >&2
    exit 1
fi

echo "[gen_cert] Verification OK"

# -----------------------------------------------------------------------------
# Convert PEM to a C string literal (with \n between lines)
# -----------------------------------------------------------------------------
#
# Strategy: read line by line and emit:
#     "content-of-the-line\n"
# This avoids the problems of xxd -i (which produces huge, unreadable
# hexadecimal byte arrays) and keeps the header inspectable.
#
# NOTE: if the input file does not end with a newline, sed still appends
# "\n" to the last line, so the C string will have one extra byte that was
# not in the source. Harmless for PEM parsers; the *_LEN macro reflects
# the C string length, not the file size.

emit_pem_literal() {
    local file="$1"
    # Escapes \, " and wraps in "" with \n at the end.
    # Standard PEM contains no \ or " (just base64 and dashes), but the
    # escape makes it robust if the format ever changes.
    sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/    "/' -e 's/$/\\n"/' "$file"
}

echo "[gen_cert] Writing $OUTPUT_FILE"

# Write to a temporary file and rename atomically, so a partial write is
# never mistaken for a valid header.
TMP_OUT="${OUTPUT_FILE}.tmp.$$"
trap 'rm -rf "$WORK_DIR" "$TMP_OUT"' EXIT

{
    cat <<'HEADER_EOF'
/* =============================================================================
 * main/certs.h - AUTOMATICALLY GENERATED by tools/gen_cert.sh
 * =============================================================================
 *
 * DO NOT EDIT THIS FILE BY HAND. It is overwritten when you run
 *   ./tools/gen_cert.sh --force
 *
 * To change CN, SAN, validity, or key size, edit the variables at the top
 * of tools/gen_cert.sh and regenerate with --force.
 *
 * The strings below are embedded in the firmware and served by the local
 * HTTPS server (main/ota_server.c).
 *
 * Declared as "static" to avoid multiple definitions if this header is
 * included in more than one translation unit. Since only ota_server.c
 * includes it, the cost is one copy per including file.
 *
 * DO NOT COMMIT THIS FILE. Add it to .gitignore.
 * ========================================================================== */

#ifndef CERTS_H
#define CERTS_H

HEADER_EOF

    # --- Certificate ---
    echo "static const char SERVER_CERT_PEM[] ="
    emit_pem_literal "$CERT_PEM"
    echo "    ;"
    echo ""
    echo "static const unsigned int SERVER_CERT_PEM_LEN ="
    echo "    sizeof(SERVER_CERT_PEM);   /* including the trailing '\\0' */"
    echo ""

    # --- Private key ---
    echo "static const char SERVER_KEY_PEM[] ="
    emit_pem_literal "$KEY_PEM"
    echo "    ;"
    echo ""
    echo "static const unsigned int SERVER_KEY_PEM_LEN ="
    echo "    sizeof(SERVER_KEY_PEM);    /* including the trailing '\\0' */"
    echo ""

    cat <<'FOOTER_EOF'
#endif /* CERTS_H */
FOOTER_EOF
} > "$TMP_OUT"

mv "$TMP_OUT" "$OUTPUT_FILE"
trap 'rm -rf "$WORK_DIR"' EXIT

# -----------------------------------------------------------------------------
# Final report
# -----------------------------------------------------------------------------

CERT_BYTES=$(wc -c < "$CERT_PEM")
KEY_BYTES=$(wc -c < "$KEY_PEM")
HEADER_BYTES=$(wc -c < "$OUTPUT_FILE")

echo "[gen_cert] OK"
echo "[gen_cert]   certificate: $CERT_BYTES bytes"
echo "[gen_cert]   key:         $KEY_BYTES bytes"
echo "[gen_cert]   C header:    $HEADER_BYTES bytes ($OUTPUT_FILE)"
echo "[gen_cert] Certificate SHA-256 fingerprint (for manual pinning):"
openssl x509 -in "$CERT_PEM" -noout -fingerprint -sha256 2>/dev/null \
    | sed -e 's/^SHA256 Fingerprint=/[gen_cert]   /' \
          -e 's/^sha256 Fingerprint=/[gen_cert]   /'