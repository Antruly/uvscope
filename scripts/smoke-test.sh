#!/usr/bin/env bash
# End-to-end smoke test used by CI and release verification.
set -euo pipefail

BIN="${1:-./build/uvscope}"
PORT="${2:-18787}"
PROXY_PORT="${3:-18788}"
TCP_PORT="${4:-18789}"
TCP_LISTEN_PORT="${5:-18790}"
UDP_LISTEN_PORT="${6:-18791}"
SOCKS5_PORT="${7:-18792}"
SOCKS5_AUTH_PORT="${8:-18793}"
SOCKS5_UDP_TARGET_PORT="${9:-18794}"
H2_PORT="${10:-18795}"
COMP_PORT="${11:-18796}"
WS_PORT="${12:-18797}"
MULTI_PORT="${13:-18798}"
DEAD_PORT="${14:-18799}"
WS_PROXY_PORT="${15:-18800}"
WS_ROUTE_PORT="${16:-18801}"
ASYNC_PROXY_PORT="${17:-18802}"
ERROR_PROXY_PORT="${18:-18803}"
TIMEOUT_PROXY_PORT="${19:-18804}"
HOT_PROXY_PORT="${20:-18805}"
BREAKER_PROXY_PORT="${21:-18806}"
ISOLATED_PROXY_PORT="${22:-18807}"
ISOLATED_SOCKS5_PORT="${23:-18808}"
ISOLATED_LISTENER_PORT="${24:-18809}"
DATA_DIR="$(mktemp -d "${TMPDIR:-/tmp}/uvscope-smoke.XXXXXX")"
COOKIE_JAR="${DATA_DIR}/cookies.txt"
LOG="${DATA_DIR}/daemon.log"
PID=""
ECHO_PID=""
H2_PID=""
COMP_PID=""
WS_PID=""

cleanup() {
  if [[ -n "${WS_PID}" ]] && kill -0 "${WS_PID}" 2>/dev/null; then
    kill "${WS_PID}" 2>/dev/null || true
    wait "${WS_PID}" 2>/dev/null || true
  fi
  if [[ -n "${COMP_PID}" ]] && kill -0 "${COMP_PID}" 2>/dev/null; then
    kill "${COMP_PID}" 2>/dev/null || true
    wait "${COMP_PID}" 2>/dev/null || true
  fi
  if [[ -n "${H2_PID}" ]] && kill -0 "${H2_PID}" 2>/dev/null; then
    kill "${H2_PID}" 2>/dev/null || true
    wait "${H2_PID}" 2>/dev/null || true
  fi
  if [[ -n "${ECHO_PID}" ]] && kill -0 "${ECHO_PID}" 2>/dev/null; then
    kill "${ECHO_PID}" 2>/dev/null || true
    wait "${ECHO_PID}" 2>/dev/null || true
  fi
  if [[ -n "${PID}" ]] && kill -0 "${PID}" 2>/dev/null; then
    kill "${PID}" 2>/dev/null || true
    for _ in $(seq 1 30); do
      kill -0 "${PID}" 2>/dev/null || break
      sleep 0.1
    done
    kill -9 "${PID}" 2>/dev/null || true
  fi
  echo "kept ${DATA_DIR}"
}
trap cleanup EXIT

UVSCOPE_DATA_DIR="${DATA_DIR}" "${BIN}" --host 127.0.0.1 --port "${PORT}" >"${LOG}" 2>&1 &
PID=$!

for _ in $(seq 1 80); do
  if curl -fsS --max-time 1 "http://127.0.0.1:${PORT}/api/health" >/dev/null 2>&1; then
    break
  fi
  if ! kill -0 "${PID}" 2>/dev/null; then
    echo "daemon exited during startup" >&2
    cat "${LOG}" >&2
    exit 1
  fi
  sleep 0.1
done

# Local TCP echo server for the persistent-session assertions.
cat >"${DATA_DIR}/echo.py" <<'PY'
import socket
import sys
import threading

port = int(sys.argv[1])
udp_port = int(sys.argv[2]) if len(sys.argv) > 2 else 0
server = socket.socket()
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind(("127.0.0.1", port))
server.listen(16)
print("LISTENING", flush=True)


def handle(conn):
    try:
        while True:
            data = conn.recv(65536)
            if not data:
                break
            conn.sendall(b"echo:" + data)
    except OSError:
        pass
    finally:
        conn.close()


if udp_port:
    udp_echo = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_echo.bind(("127.0.0.1", udp_port))

    def handle_udp():
        while True:
            data, peer = udp_echo.recvfrom(65536)
            udp_echo.sendto(b"udp:" + data, peer)

    threading.Thread(target=handle_udp, daemon=True).start()

while True:
    connection, _ = server.accept()
    threading.Thread(target=handle, args=(connection,), daemon=True).start()
PY
python3 "${DATA_DIR}/echo.py" "${TCP_PORT}" "${SOCKS5_UDP_TARGET_PORT}" >"${DATA_DIR}/echo.log" 2>&1 &
ECHO_PID=$!
for _ in $(seq 1 80); do
  if grep -q LISTENING "${DATA_DIR}/echo.log" 2>/dev/null; then
    break
  fi
  sleep 0.1
done

# Minimal WebSocket echo server. The handshake requires X-Smoke: ok, which also
# proves that the bundled libuvcpp handshake-header patch is applied.
cat >"${DATA_DIR}/ws_echo.py" <<'WSPY'
import base64, hashlib, socket, struct, sys, threading
GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'

def read_frame(conn):
    head = conn.recv(2)
    if len(head) < 2:
        return None
    b1, b2 = head
    opcode = b1 & 0x0f
    masked = b2 >> 7
    length = b2 & 0x7f
    if length == 126:
        length = struct.unpack('!H', conn.recv(2))[0]
    elif length == 127:
        length = struct.unpack('!Q', conn.recv(8))[0]
    mask = conn.recv(4) if masked else b''
    payload = b''
    while len(payload) < length:
        chunk = conn.recv(length - len(payload))
        if not chunk:
            return None
        payload += chunk
    if masked:
        payload = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
    return opcode, payload

def send_frame(conn, opcode, payload):
    b1 = 0x80 | opcode
    n = len(payload)
    if n < 126:
        head = struct.pack('!BB', b1, n)
    elif n < 65536:
        head = struct.pack('!BBH', b1, 126, n)
    else:
        head = struct.pack('!BBQ', b1, 127, n)
    conn.sendall(head + payload)

def handle(conn):
    data = b''
    while b'\r\n\r\n' not in data:
        chunk = conn.recv(4096)
        if not chunk:
            return
        data += chunk
    request_line = data.split(b'\r\n', 1)[0].split()
    path = request_line[1].decode('latin1') if len(request_line) > 1 else '/'
    headers = {}
    for line in data.decode('latin1').split('\r\n')[1:]:
        if ':' in line:
            key, value = line.split(':', 1)
            headers[key.strip().lower()] = value.strip()
    if headers.get('x-smoke') != 'ok':
        conn.sendall(b'HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n')
        conn.close()
        return
    accept = base64.b64encode(hashlib.sha1(
        (headers.get('sec-websocket-key', '') + GUID).encode()).digest()).decode()
    conn.sendall(('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n'
                  'Connection: Upgrade\r\nSec-WebSocket-Accept: ' + accept +
                  '\r\n\r\n').encode())
    while True:
        frame = read_frame(conn)
        if frame is None:
            break
        opcode, payload = frame
        if opcode in (0x1, 0x2):
            prefix = (b'alt:' + path.encode() + b':') if path.startswith('/alt') else b'echo:'
            send_frame(conn, opcode, prefix + payload)
        elif opcode == 0x9:
            send_frame(conn, 0xA, payload)
        elif opcode == 0x8:
            send_frame(conn, 0x8, payload)
            break
    conn.close()

server = socket.socket()
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind(('127.0.0.1', int(sys.argv[1])))
server.listen(16)
print('WS LISTENING', flush=True)
while True:
    conn, _ = server.accept()
    threading.Thread(target=handle, args=(conn,), daemon=True).start()
WSPY
python3 "${DATA_DIR}/ws_echo.py" "${WS_PORT}" >"${DATA_DIR}/ws.log" 2>&1 &
WS_PID=$!
for _ in $(seq 1 80); do
  if grep -q "WS LISTENING" "${DATA_DIR}/ws.log" 2>/dev/null; then
    break
  fi
  sleep 0.1
done

curl -fsS "http://127.0.0.1:${PORT}/api/health" >/dev/null
curl -fsS -c "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/setup/init" \
  -H 'content-type: application/json' \
  -d '{"username":"ci-admin","password":"ci-admin-password"}' >/dev/null

curl -fsS -b "${COOKIE_JAR}" "http://127.0.0.1:${PORT}/api/dashboard" >/dev/null

HTTP_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
  -H 'content-type: application/json' \
  -d "{\"url\":\"http://127.0.0.1:${PORT}/api/health\",\"method\":\"GET\",\"protocol\":\"http1\",\"headers\":[],\"body\":\"\",\"timeoutMs\":5000}")"

# HTTP/2 over TLS (ALPN) against a local Node.js h2 server. Self-signed
# certificates are generated per run and never checked in.
H2_RESULT=""
if command -v node >/dev/null 2>&1 && command -v openssl >/dev/null 2>&1; then
  H2_DIR="${DATA_DIR}/h2"
  mkdir -p "${H2_DIR}"
  openssl req -x509 -newkey rsa:2048 -nodes -keyout "${H2_DIR}/key.pem" \
    -out "${H2_DIR}/cert.pem" -days 2 -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" >/dev/null 2>&1
  node "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/h2-test-server.mjs" \
    "${H2_DIR}/key.pem" "${H2_DIR}/cert.pem" "${H2_PORT}" >"${H2_DIR}/server.log" 2>&1 &
  H2_PID=$!
  for _ in $(seq 1 80); do
    if grep -q "H2 LISTENING" "${H2_DIR}/server.log" 2>/dev/null; then
      break
    fi
    sleep 0.1
  done
  if ! grep -q "H2 LISTENING" "${H2_DIR}/server.log" 2>/dev/null; then
    echo "h2 test server did not start" >&2
    cat "${H2_DIR}/server.log" >&2
    exit 1
  fi
  H2_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
    -H 'content-type: application/json' \
    -d "{\"url\":\"https://127.0.0.1:${H2_PORT}/h2\",\"method\":\"GET\",\"protocol\":\"http2\",\"headers\":[],\"body\":\"\",\"timeoutMs\":8000,\"insecure\":true}")"
else
  echo "skipping HTTP/2 smoke: node or openssl is not available" >&2
fi

# gzip / deflate / brotli decoding and the raw-bytes path.
COMP_GZIP=""
COMP_DEFLATE=""
COMP_BR=""
COMP_RAW=""
COMP_READY=0
if command -v node >/dev/null 2>&1; then
  COMP_DIR="${DATA_DIR}/compression"
  mkdir -p "${COMP_DIR}"
  node "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/compression-test-server.mjs" \
    "${COMP_PORT}" >"${COMP_DIR}/server.log" 2>&1 &
  COMP_PID=$!
  for _ in $(seq 1 80); do
    if grep -q "COMPRESSION LISTENING" "${COMP_DIR}/server.log" 2>/dev/null; then
      break
    fi
    sleep 0.1
  done
  if ! grep -q "COMPRESSION LISTENING" "${COMP_DIR}/server.log" 2>/dev/null; then
    echo "compression test server did not start" >&2
    cat "${COMP_DIR}/server.log" >&2
    exit 1
  fi
  COMP_READY=1
  for encoding in gzip deflate br; do
    payload="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
      -H 'content-type: application/json' \
      -d "{\"url\":\"http://127.0.0.1:${COMP_PORT}/${encoding}\",\"method\":\"GET\",\"headers\":[],\"body\":\"\",\"timeoutMs\":5000,\"decompress\":true}")"
    if [[ "${encoding}" == "gzip" ]]; then COMP_GZIP="${payload}"; fi
    if [[ "${encoding}" == "deflate" ]]; then COMP_DEFLATE="${payload}"; fi
    if [[ "${encoding}" == "br" ]]; then COMP_BR="${payload}"; fi
  done
  COMP_RAW="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
    -H 'content-type: application/json' \
    -d "{\"url\":\"http://127.0.0.1:${COMP_PORT}/gzip\",\"method\":\"GET\",\"headers\":[],\"body\":\"\",\"timeoutMs\":5000,\"decompress\":false}")"
  BODY_BASE64="$(printf 'hello-binary' | base64 -w0)"
  BODY_BINARY_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
    -H 'content-type: application/json' \
    -d "{\"url\":\"http://127.0.0.1:${COMP_PORT}/echo-body\",\"method\":\"POST\",\"headers\":[{\"name\":\"content-type\",\"value\":\"application/octet-stream\"}],\"body\":\"${BODY_BASE64}\",\"bodyEncoding\":\"base64\",\"timeoutMs\":5000,\"decompress\":false}")"
  BODY_FORM_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/http/send" \
    -H 'content-type: application/json' \
    -d "{\"url\":\"http://127.0.0.1:${COMP_PORT}/echo-body\",\"method\":\"POST\",\"headers\":[{\"name\":\"content-type\",\"value\":\"application/x-www-form-urlencoded\"}],\"body\":\"a=1&b=hello%20world\",\"timeoutMs\":5000,\"decompress\":false}")"
else
  echo "skipping compression smoke: node is not available" >&2
fi

# The daemon must serve the built SPA, not Vite's dev index (which loads
# /src/main.ts and leaves the UI blank when served statically).
ROOT_HTML="$(curl -fsS "http://127.0.0.1:${PORT}/")"
if grep -q "/src/main.ts" <<<"${ROOT_HTML}"; then
  echo "daemon served the Vite dev index instead of web/dist" >&2
  exit 1
fi
if ! grep -q "/assets/index-" <<<"${ROOT_HTML}"; then
  echo "daemon did not serve the built SPA shell" >&2
  exit 1
fi

# Preview tokens round-trip through /preview/:id.
PREVIEW_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/preview" \
  -H 'content-type: application/json' \
  -d '{"html":"<html><body><p>preview-ok</p></body></html>","baseUrl":"http://127.0.0.1/","mode":"safe"}')"
PREVIEW_ID="$(printf '%s' "${PREVIEW_RESULT}" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("id",""))')"
if [[ -z "${PREVIEW_ID}" ]]; then
  echo "preview token creation failed: ${PREVIEW_RESULT}" >&2
  exit 1
fi
if ! curl -fsS "http://127.0.0.1:${PORT}/preview/${PREVIEW_ID}" | grep -q "preview-ok"; then
  echo "preview document did not round-trip" >&2
  exit 1
fi
curl -fsS -b "${COOKIE_JAR}" -X DELETE "http://127.0.0.1:${PORT}/api/preview/${PREVIEW_ID}" >/dev/null

# DELETE must remove the terminal, not leave a closing/exited ghost behind.
curl -fsS -b "${COOKIE_JAR}" -X PUT "http://127.0.0.1:${PORT}/api/settings" \
  -H 'content-type: application/json' -d '{"modules":{"terminal":true}}' >/dev/null
TERM_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/terminal/sessions" \
  -H 'content-type: application/json' -d '{"name":"smoke-delete","cols":80,"rows":24}')"
TERM_ID="$(printf '%s' "${TERM_RESULT}" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("session",{}).get("id",""))')"
if [[ -z "${TERM_ID}" ]]; then
  echo "terminal creation failed: ${TERM_RESULT}" >&2
  exit 1
fi
curl -fsS -b "${COOKIE_JAR}" -X DELETE "http://127.0.0.1:${PORT}/api/terminal/sessions/${TERM_ID}" >/dev/null
TERM_LIST="$(curl -fsS -b "${COOKIE_JAR}" "http://127.0.0.1:${PORT}/api/terminal/sessions")"
if printf '%s' "${TERM_LIST}" | grep -q "${TERM_ID}"; then
  echo "deleted terminal still appears in the session list" >&2
  exit 1
fi
TERM_CODE="$(curl -sS -o /dev/null -w '%{http_code}' -b "${COOKIE_JAR}" \
  "http://127.0.0.1:${PORT}/api/terminal/sessions/${TERM_ID}")"
if [[ "${TERM_CODE}" != "404" ]]; then
  echo "deleted terminal should return 404, got ${TERM_CODE}" >&2
  exit 1
fi

PROXY_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/proxies" \
  -H 'content-type: application/json' \
  -d "{\"name\":\"smoke\",\"listenHost\":\"127.0.0.1\",\"listenPort\":${PROXY_PORT},\"target\":\"http://127.0.0.1:${PORT}\",\"start\":true,\"rules\":[{\"name\":\"redirect\",\"matchType\":\"exact\",\"pattern\":\"/smoke-redirect\",\"action\":\"redirect\",\"status\":301,\"destination\":\"/api/health\",\"preserveQuery\":true},{\"name\":\"rewrite\",\"matchType\":\"prefix\",\"pattern\":\"/smoke-rewrite\",\"action\":\"rewrite\",\"destination\":\"/api\$rest\",\"preserveQuery\":true},{\"name\":\"method\",\"matchType\":\"exact\",\"pattern\":\"/smoke-method\",\"method\":\"POST\",\"action\":\"redirect\",\"status\":307,\"destination\":\"/api/health\",\"preserveQuery\":false},{\"name\":\"header\",\"matchType\":\"exact\",\"pattern\":\"/smoke-header\",\"headerName\":\"X-Smoke\",\"headerValue\":\"yes\",\"action\":\"redirect\",\"status\":302,\"destination\":\"/api/health\",\"preserveQuery\":false},{\"name\":\"host\",\"matchType\":\"exact\",\"pattern\":\"/smoke-host\",\"host\":\"proxy.test\",\"action\":\"redirect\",\"status\":301,\"destination\":\"/api/health\",\"preserveQuery\":false},{\"name\":\"combined\",\"pattern\":\"\",\"method\":\"POST,PUT\",\"host\":\"proxy.test\",\"headerName\":\"X-Secret\",\"headerValue\":\"1\",\"action\":\"redirect\",\"status\":308,\"destination\":\"/api/health\",\"preserveQuery\":false}]}")"

sleep 0.3
PROXIED="$(curl -fsS --max-time 5 "http://127.0.0.1:${PROXY_PORT}/api/health")"
REDIRECT_HEADERS="$(curl -sS -D - -o /dev/null --max-time 5 "http://127.0.0.1:${PROXY_PORT}/smoke-redirect?x=1")"
REWRITTEN="$(curl -fsS --max-time 5 "http://127.0.0.1:${PROXY_PORT}/smoke-rewrite/health?x=1")"

METHOD_POST="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 -X POST "http://127.0.0.1:${PROXY_PORT}/smoke-method")"
METHOD_GET="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 "http://127.0.0.1:${PROXY_PORT}/smoke-method")"
HEADER_HIT="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 -H 'X-Smoke: yes' "http://127.0.0.1:${PROXY_PORT}/smoke-header")"
HEADER_MISS="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 "http://127.0.0.1:${PROXY_PORT}/smoke-header")"
HOST_HIT="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 -H 'Host: proxy.test' "http://127.0.0.1:${PROXY_PORT}/smoke-host")"
HOST_MISS="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 "http://127.0.0.1:${PROXY_PORT}/smoke-host")"
ALL_HIT="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 -X POST -H 'Host: proxy.test' -H 'X-Secret: 1' "http://127.0.0.1:${PROXY_PORT}/smoke-all")"
ALL_MISS="$(curl -sS -o /dev/null -w '%{http_code}|%{redirect_url}' --max-time 5 -X POST -H 'Host: proxy.test' "http://127.0.0.1:${PROXY_PORT}/smoke-all")"
MULTI_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/proxies" \
  -H 'content-type: application/json' \
  -d "{\"name\":\"smoke-multi\",\"listenHost\":\"127.0.0.1\",\"listenPort\":${MULTI_PORT},\"target\":\"http://127.0.0.1:${DEAD_PORT}\",\"upstreams\":[{\"url\":\"http://127.0.0.1:${DEAD_PORT}\",\"weight\":1},{\"url\":\"http://127.0.0.1:${PORT}\",\"weight\":1}],\"retries\":1,\"start\":true,\"rules\":[]}")"
# Let the active health checker mark the dead upstream before the requests.
sleep 1.2
MULTI_STATUSES=""
for _ in $(seq 1 10); do
  MULTI_STATUSES="${MULTI_STATUSES}$(curl -sS -o /dev/null -w '%{http_code}' --max-time 5 "http://127.0.0.1:${MULTI_PORT}/api/health") "
done

SESSION_RESULT="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/tcp/sessions" \
  -H 'content-type: application/json' \
  -d "{\"host\":\"127.0.0.1\",\"port\":${TCP_PORT},\"connectTimeoutMs\":3000}")"
SESSION_ID="$(printf '%s' "${SESSION_RESULT}" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("session",{}).get("id",""))')"
if [[ -z "${SESSION_ID}" ]]; then
  echo "could not create a TCP session: ${SESSION_RESULT}" >&2
  exit 1
fi
STATE=""
for _ in $(seq 1 50); do
  STATE="$(curl -fsS -b "${COOKIE_JAR}" "http://127.0.0.1:${PORT}/api/tcp/sessions/${SESSION_ID}" \
    | python3 -c 'import json,sys; print(json.load(sys.stdin).get("session",{}).get("state",""))')"
  [[ "${STATE}" == "connected" ]] && break
  sleep 0.1
done
if [[ "${STATE}" != "connected" ]]; then
  echo "TCP session did not connect (state=${STATE})" >&2
  exit 1
fi
SEND_ONE="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/tcp/sessions/${SESSION_ID}/send" \
  -H 'content-type: application/json' -d '{"payload":"smoke-1","encoding":"text"}')"
SEND_TWO="$(curl -fsS -b "${COOKIE_JAR}" -X POST "http://127.0.0.1:${PORT}/api/tcp/sessions/${SESSION_ID}/send" \
  -H 'content-type: application/json' -d '{"payload":"736d6f6b652d32","encoding":"hex"}')"
sleep 0.5
EVENTS_RESULT="$(curl -fsS -b "${COOKIE_JAR}" \
  "http://127.0.0.1:${PORT}/api/tcp/sessions/${SESSION_ID}/events?after=0&limit=50")"
curl -fsS -b "${COOKIE_JAR}" -X DELETE "http://127.0.0.1:${PORT}/api/tcp/sessions/${SESSION_ID}" >/dev/null

HTTP_RESULT="${HTTP_RESULT}" PROXY_RESULT="${PROXY_RESULT}" PROXIED="${PROXIED}" \
H2_RESULT="${H2_RESULT}" \
COMP_GZIP="${COMP_GZIP}" COMP_DEFLATE="${COMP_DEFLATE}" COMP_BR="${COMP_BR}" \
COMP_RAW="${COMP_RAW}" BODY_BINARY_RESULT="${BODY_BINARY_RESULT}" \
BODY_FORM_RESULT="${BODY_FORM_RESULT}" \
REDIRECT_HEADERS="${REDIRECT_HEADERS}" REWRITTEN="${REWRITTEN}" \
METHOD_POST="${METHOD_POST}" METHOD_GET="${METHOD_GET}" \
HEADER_HIT="${HEADER_HIT}" HEADER_MISS="${HEADER_MISS}" \
HOST_HIT="${HOST_HIT}" HOST_MISS="${HOST_MISS}" \
ALL_HIT="${ALL_HIT}" ALL_MISS="${ALL_MISS}" \
MULTI_RESULT="${MULTI_RESULT}" MULTI_STATUSES="${MULTI_STATUSES}" \
SESSION_RESULT="${SESSION_RESULT}" SEND_ONE="${SEND_ONE}" SEND_TWO="${SEND_TWO}" \
EVENTS_RESULT="${EVENTS_RESULT}" python3 - <<'PY'
import json
import os
import sys

failures = []


def check(condition, message):
    if not condition:
        failures.append(message)


http = json.loads(os.environ["HTTP_RESULT"])
check(http.get("ok") is True, f"HTTP probe failed: {http.get('error')}")
check(http.get("status") == 200, f"HTTP probe status was {http.get('status')}")
check(http.get("streamId") == 0, f"HTTP/1.1 streamId should be 0: {http.get('streamId')}")
check(http.get("retryable") is False, f"HTTP/1.1 retryable should be false: {http.get('retryable')}")

h2_checked = False
if os.environ.get("H2_RESULT"):
    h2 = json.loads(os.environ["H2_RESULT"])
    if h2.get("ok") is not True:
        if "no HTTP/2 support" in (h2.get("error") or ""):
            print("skipping HTTP/2 assertions: SDK built without nghttp2", file=sys.stderr)
        else:
            check(False, f"HTTP/2 probe failed: {h2.get('error')}")
    else:
        h2_checked = True
        check(h2.get("httpVersion") == "HTTP/2",
              f"HTTP/2 version was {h2.get('httpVersion')}")
        check(h2.get("alpn") == "h2", f"HTTP/2 ALPN was {h2.get('alpn')}")
        check(h2.get("streamId", 0) > 0, f"HTTP/2 stream id was {h2.get('streamId')}")
        check(h2.get("bodyText") == "h2-ok", f"HTTP/2 body was {h2.get('bodyText')!r}")
        frames = (h2.get("h2") or {}).get("frames") or []
        types = [frame.get("type") for frame in frames]
        check("HEADERS" in types, f"HTTP/2 frame summary has no HEADERS: {types}")
        check("DATA" in types, f"HTTP/2 frame summary has no DATA: {types}")
        check(h2.get("h2", {}).get("frameCount", 0) >= len(frames),
              "HTTP/2 frame count is smaller than the captured frames")

compression_checked = False
for label, env_name, encoding in (
    ("gzip", "COMP_GZIP", "gzip"),
    ("deflate", "COMP_DEFLATE", "deflate"),
    ("brotli", "COMP_BR", "br"),
):
    raw = os.environ.get(env_name)
    if not raw:
        continue
    decoded = json.loads(raw)
    info = decoded.get("compression") or {}
    compression_checked = True
    check(decoded.get("ok") is True, f"{label} probe failed: {decoded.get('error')}")
    check(decoded.get("bodyText", "").startswith("compressed-ok"),
          f"{label} body was not decoded: {decoded.get('bodyText', '')[:40]!r}")
    check(info.get("decoded") is True, f"{label} was not marked decoded: {info}")
    check(info.get("contentEncoding") == encoding,
          f"{label} contentEncoding was {info.get('contentEncoding')}")
    check(info.get("wireBodySize", 0) > 0 and
          info.get("wireBodySize", 0) < info.get("bodySize", 0),
          f"{label} wire/decoded sizes look wrong: {info}")

if os.environ.get("BODY_BINARY_RESULT"):
    binary = json.loads(os.environ["BODY_BINARY_RESULT"])
    check(binary.get("ok") is True, f"base64 body probe failed: {binary.get('error')}")
    check(binary.get("bodyText") == "hello-binary",
          f"base64 body was not forwarded: {binary.get('bodyText')!r}")

if os.environ.get("BODY_FORM_RESULT"):
    form = json.loads(os.environ["BODY_FORM_RESULT"])
    check(form.get("ok") is True, f"form body probe failed: {form.get('error')}")
    check(form.get("bodyText") == "a=1&b=hello%20world",
          f"urlencoded body was not forwarded: {form.get('bodyText')!r}")

if os.environ.get("COMP_RAW"):
    raw_result = json.loads(os.environ["COMP_RAW"])
    check(raw_result.get("ok") is True, f"raw compression probe failed: {raw_result.get('error')}")
    check(raw_result.get("bodyEncoding") == "base64",
          f"raw compressed body should be binary: {raw_result.get('bodyEncoding')}")
    check(raw_result.get("compression") is None,
          "raw compressed response should not claim decompression")
    encodings = [h.get("value") for h in raw_result.get("headers", [])
                 if h.get("name", "").lower() == "content-encoding"]
    check(encodings == ["gzip"], f"raw response lost content-encoding: {encodings}")

proxy = json.loads(os.environ["PROXY_RESULT"])
check(proxy.get("ok") is True, f"proxy creation failed: {proxy.get('error')}")
check(any(p.get("running") for p in proxy.get("proxies", [])), "proxy is not running")
check(any(len(p.get("rules", [])) == 6 for p in proxy.get("proxies", [])),
      f"proxy rules were not persisted: {proxy.get('proxies')}")
redirect = os.environ["REDIRECT_HEADERS"].lower()
check("301" in redirect, f"proxy redirect status missing: {redirect[:120]}")
check("location: /api/health?x=1" in redirect,
      f"proxy redirect lost the query: {redirect[:200]}")
rewritten = json.loads(os.environ["REWRITTEN"])
check(rewritten.get("name") == "uvscope",
      f"proxy rewrite did not reach /api/health: {rewritten}")

def status_of(name):
    code, _, location = os.environ[name].partition("|")
    return code, location

def check_rule(name, expected, message):
    code, location = status_of(name)
    check(code == expected and bool(location),
          f"{message}: status={code} location={location!r}")

def check_miss(name, message):
    code, location = status_of(name)
    check(not location, f"{message}: status={code} location={location!r}")

check_rule("METHOD_POST", "307", "method rule did not fire on POST")
check_miss("METHOD_GET", "method rule fired on GET")
check_rule("HEADER_HIT", "302", "header rule did not fire with the header")
check_miss("HEADER_MISS", "header rule fired without the header")
check_rule("HOST_HIT", "301", "host rule did not fire for proxy.test")
check_miss("HOST_MISS", "host rule fired for the wrong host")
check_rule("ALL_HIT", "308", "combined method+host+header rule did not fire")
check_miss("ALL_MISS", "combined rule fired with a missing header")

multi = json.loads(os.environ["MULTI_RESULT"])
check(multi.get("ok") is True, f"multi-upstream proxy creation failed: {multi}")
multi_proxy = next((p for p in multi.get("proxies", []) if p.get("name") == "smoke-multi"), {})
check(multi_proxy.get("retries") == 1,
      f"retries were not persisted: {multi_proxy.get('retries')}")
check(len(multi_proxy.get("upstreams", [])) == 2,
      f"upstreams were not persisted: {multi_proxy.get('upstreams')}")
statuses = os.environ["MULTI_STATUSES"].split()
check(len(statuses) == 10 and all(code == "200" for code in statuses),
      f"failover did not serve every request: {statuses}")

proxied = json.loads(os.environ["PROXIED"])
check(proxied.get("ok") is True, "proxied health endpoint failed")
check(proxied.get("name") == "uvscope", "proxied response was not uvscope")

session = json.loads(os.environ["SESSION_RESULT"])
check(session.get("ok") is True, f"TCP session creation failed: {session.get('error')}")
check(session.get("session", {}).get("state") in ("connecting", "connected"),
      "TCP session did not start")
check(json.loads(os.environ["SEND_ONE"]).get("ok") is True, "first TCP send was rejected")
check(json.loads(os.environ["SEND_TWO"]).get("ok") is True, "second TCP send was rejected")
events = json.loads(os.environ["EVENTS_RESULT"])
check(events.get("ok") is True, "TCP session events failed")
texts = [item.get("payload", {}).get("text") for item in events.get("events", [])
         if item.get("type") == "recv"]
check(texts[:2] == ["echo:smoke-1", "echo:smoke-2"],
      f"TCP session echo mismatch: {texts}")
check(events.get("session", {}).get("queuedWrites") == 0,
      "TCP session still reports queued writes")

if failures:
    for failure in failures:
        print("FAIL:", failure, file=sys.stderr)
    sys.exit(1)
print("smoke test OK (setup, login, HTTP probe, reverse proxy, persistent TCP session"
      + (", HTTP/2" if h2_checked else "")
      + (", compression" if compression_checked else "") + ")")
PY

BASE="http://127.0.0.1:${PORT}" COOKIE_JAR="${COOKIE_JAR}" \
PORT="${PORT}" DEAD_PORT="${DEAD_PORT}" WS_PORT="${WS_PORT}" WS_PROXY_PORT="${WS_PROXY_PORT}" \
WS_ROUTE_PORT="${WS_ROUTE_PORT}" ASYNC_PROXY_PORT="${ASYNC_PROXY_PORT}" \
ERROR_PROXY_PORT="${ERROR_PROXY_PORT}" TIMEOUT_PROXY_PORT="${TIMEOUT_PROXY_PORT}" \
HOT_PROXY_PORT="${HOT_PROXY_PORT}" BREAKER_PROXY_PORT="${BREAKER_PROXY_PORT}" \
ISOLATED_PROXY_PORT="${ISOLATED_PROXY_PORT}" ISOLATED_SOCKS5_PORT="${ISOLATED_SOCKS5_PORT}" \
ISOLATED_LISTENER_PORT="${ISOLATED_LISTENER_PORT}" \
COMP_PORT="${COMP_PORT}" COMP_READY="${COMP_READY}" WS_PORT="${WS_PORT}" \
TCP_LISTEN_PORT="${TCP_LISTEN_PORT}" UDP_LISTEN_PORT="${UDP_LISTEN_PORT}" \
SOCKS5_PORT="${SOCKS5_PORT}" SOCKS5_AUTH_PORT="${SOCKS5_AUTH_PORT}" \
SOCKS5_UDP_TARGET_PORT="${SOCKS5_UDP_TARGET_PORT}" TCP_PORT="${TCP_PORT}" python3 - <<'PY'
import base64
import hashlib
import http.cookiejar
import http.server
import json
import os
import shutil
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

base = os.environ["BASE"]
jar = http.cookiejar.MozillaCookieJar(os.environ["COOKIE_JAR"])
jar.load(ignore_discard=True, ignore_expires=True)
opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
failures = []


def check(condition, message):
    if not condition:
        failures.append(message)


def call(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    headers = {"content-type": "application/json"} if body is not None else {}
    request = urllib.request.Request(base + path, data=data, headers=headers, method=method)
    try:
        with opener.open(request, timeout=10) as response:
            return response.status, json.loads(response.read())
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read())


# In-process HTTP server for the resumable-download test. The first response
# stops after 64 KiB; later requests honor Range so the job can continue.
RESUME_SIZE = 256 * 1024
RESUME_PAYLOAD = bytes((i * 7 + 11) % 256 for i in range(RESUME_SIZE))


class ResumeHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    dropped = False

    def log_message(self, *args):
        pass

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        drop = urllib.parse.parse_qs(parsed.query).get("drop", ["0"])[0] == "1"
        range_header = self.headers.get("Range", "")
        if drop and not ResumeHandler.dropped:
            ResumeHandler.dropped = True
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(RESUME_SIZE))
            self.end_headers()
            self.wfile.write(RESUME_PAYLOAD[:64 * 1024])
            self.wfile.flush()
            self.close_connection = True
            return
        if range_header.startswith("bytes="):
            try:
                start = int(range_header[6:].split("-")[0])
            except ValueError:
                start = 0
            start = max(0, min(start, RESUME_SIZE - 1))
            body = RESUME_PAYLOAD[start:]
            self.send_response(206)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Range",
                             f"bytes {start}-{RESUME_SIZE - 1}/{RESUME_SIZE}")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(RESUME_SIZE))
        self.end_headers()
        self.wfile.write(RESUME_PAYLOAD)


resume_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ResumeHandler)
resume_port = resume_server.server_address[1]
threading.Thread(target=resume_server.serve_forever, daemon=True).start()


# Slow origin for the proxy async test. ThreadingHTTPServer keeps the slow and
# fast requests in flight at the same time.
class SlowProxyHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    flaky_count = 0

    def log_message(self, *args):
        pass

    def do_GET(self):
        status = 200
        if self.path.startswith("/flaky"):
            SlowProxyHandler.flaky_count += 1
            if SlowProxyHandler.flaky_count <= 2:
                status = 500
                body = b"flaky-fail"
            else:
                body = b"flaky-ok"
        elif self.path.startswith("/slow"):
            time.sleep(2.0)
            body = b"slow-ok"
        elif self.path.startswith("/echo"):
            body = ("path:" + self.path).encode()
        else:
            body = b"fast-ok"
        try:
            self.send_response(status)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            # The proxy may have hit its request timeout and closed first.
            pass


slow_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), SlowProxyHandler)
slow_proxy_port = slow_server.server_address[1]
threading.Thread(target=slow_server.serve_forever, daemon=True).start()


def wait_listener(listener_id, state="listening", timeout=5):
    end = time.time() + timeout
    while time.time() < end:
        status, payload = call("GET", f"/api/transport/listeners/{listener_id}")
        if payload.get("listener", {}).get("state") == state:
            return True
        time.sleep(0.1)
    return False


status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-tcp", "host": "127.0.0.1",
    "port": int(os.environ["TCP_LISTEN_PORT"]), "start": True,
})
check(status == 200 and created.get("ok") is True, f"TCP listener create failed: {created}")
tcp_listener = created.get("listener")
check(bool(tcp_listener), "TCP listener id missing")
if tcp_listener:
    check(wait_listener(tcp_listener), "TCP listener did not start")
    client = socket.create_connection(("127.0.0.1", int(os.environ["TCP_LISTEN_PORT"])), timeout=5)
    client.sendall(b"listener-hello")
    session_id = ""
    for _ in range(50):
        status, sessions = call("GET", f"/api/transport/listeners/{tcp_listener}/sessions")
        if sessions.get("sessions"):
            session_id = sessions["sessions"][0]["id"]
            break
        time.sleep(0.1)
    check(bool(session_id), "TCP listener did not accept a session")
    if session_id:
        status, sent = call("POST", f"/api/transport/listeners/{tcp_listener}/send", {
            "sessionId": session_id, "payload": "listener-reply", "encoding": "text",
        })
        check(status == 200 and sent.get("ok") is True, f"listener send failed: {sent}")
        client.settimeout(5)
        reply = client.recv(4096)
        check(reply == b"listener-reply", f"TCP listener reply mismatch: {reply}")
        status, events = call(
            "GET", f"/api/transport/listeners/{tcp_listener}/sessions/{session_id}/events?after=0")
        texts = [item.get("payload", {}).get("text") for item in events.get("events", [])
                 if item.get("type") == "recv"]
        check("listener-hello" in texts, f"TCP listener did not record the client bytes: {texts}")
    client.close()
    status, deleted = call("DELETE", f"/api/transport/listeners/{tcp_listener}")
    check(status == 200 and deleted.get("ok") is True, f"TCP listener delete failed: {deleted}")

status, created = call("POST", "/api/transport/listeners", {
    "transport": "udp", "name": "smoke-udp", "host": "127.0.0.1",
    "port": int(os.environ["UDP_LISTEN_PORT"]), "start": True,
})
check(status == 200 and created.get("ok") is True, f"UDP listener create failed: {created}")
udp_listener = created.get("listener")
check(bool(udp_listener), "UDP listener id missing")
if udp_listener:
    check(wait_listener(udp_listener), "UDP listener did not start")
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    udp.settimeout(5)
    udp.sendto(b"udp-smoke", ("127.0.0.1", int(os.environ["UDP_LISTEN_PORT"])))
    peer = ""
    for _ in range(50):
        status, events = call(
            "GET", f"/api/transport/listeners/{udp_listener}/events?after=0&limit=50")
        datagrams = [item for item in events.get("events", []) if item.get("type") == "datagram"]
        if datagrams:
            peer = datagrams[0].get("peer", "")
            break
        time.sleep(0.1)
    check(bool(peer), "UDP listener did not receive the datagram")
    if peer:
        host, port_text = peer.rsplit(":", 1)
        status, sent = call("POST", f"/api/transport/listeners/{udp_listener}/send", {
            "peerHost": host, "peerPort": int(port_text),
            "payload": "udp-reply", "encoding": "text",
        })
        check(status == 200 and sent.get("ok") is True, f"UDP listener send failed: {sent}")
        reply, _ = udp.recvfrom(4096)
        check(reply == b"udp-reply", f"UDP listener reply mismatch: {reply}")
    udp.close()
    status, deleted = call("DELETE", f"/api/transport/listeners/{udp_listener}")
    check(status == 200 and deleted.get("ok") is True, f"UDP listener delete failed: {deleted}")

def recv_exact(sock, size):
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError("connection closed")
        data += chunk
    return data


def socks5_connect(port, target_host, target_port, username=None, password=None):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    if username is None:
        sock.sendall(b"\x05\x01\x00")
        method = recv_exact(sock, 2)
        if method != b"\x05\x00":
            sock.close()
            raise RuntimeError(f"method selection failed: {method.hex()}")
    else:
        sock.sendall(b"\x05\x01\x02")
        method = recv_exact(sock, 2)
        if method != b"\x05\x02":
            sock.close()
            raise RuntimeError(f"auth method not selected: {method.hex()}")
        user = username.encode()
        pw = password.encode()
        sock.sendall(b"\x01" + bytes([len(user)]) + user + bytes([len(pw)]) + pw)
        status = recv_exact(sock, 2)
        if status[1] != 0:
            sock.close()
            raise RuntimeError(f"authentication rejected: {status.hex()}")
    host = target_host.encode()
    sock.sendall(b"\x05\x01\x00\x03" + bytes([len(host)]) + host +
                 target_port.to_bytes(2, "big"))
    reply = recv_exact(sock, 4)
    if reply[1] != 0:
        sock.close()
        raise RuntimeError(f"CONNECT rejected: {reply.hex()}")
    atyp = reply[3]
    if atyp == 1:
        recv_exact(sock, 4)
    elif atyp == 4:
        recv_exact(sock, 16)
    elif atyp == 3:
        recv_exact(sock, recv_exact(sock, 1)[0])
    else:
        sock.close()
        raise RuntimeError(f"unexpected address type: {atyp}")
    recv_exact(sock, 2)
    return sock


def read_reply(sock):
    head = recv_exact(sock, 4)
    atyp = head[3]
    if atyp == 1:
        host = socket.inet_ntoa(recv_exact(sock, 4))
    elif atyp == 4:
        host = socket.inet_ntop(socket.AF_INET6, recv_exact(sock, 16))
    elif atyp == 3:
        host = recv_exact(sock, recv_exact(sock, 1)[0]).decode()
    else:
        raise RuntimeError(f"unexpected address type: {atyp}")
    port = int.from_bytes(recv_exact(sock, 2), "big")
    return head[1], host, port


def socks5_greeting(port):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    sock.sendall(b"\x05\x01\x00")
    if recv_exact(sock, 2) != b"\x05\x00":
        sock.close()
        raise RuntimeError("no-auth was not selected")
    return sock


def create_socks5(port, body):
    status, created = call("POST", "/api/socks5/servers", dict(body, port=port, start=True))
    check(status == 200 and created.get("ok") is True, f"SOCKS5 create failed: {created}")
    return created.get("server", "")


def wait_socks5(server_id, timeout=5):
    end = time.time() + timeout
    while time.time() < end:
        status, payload = call("GET", f"/api/socks5/servers/{server_id}")
        if payload.get("server", {}).get("state") == "listening":
            return True
        time.sleep(0.1)
    return False


socks5_server = create_socks5(int(os.environ["SOCKS5_PORT"]), {"name": "smoke-socks5"})
if socks5_server:
    check(wait_socks5(socks5_server), "SOCKS5 server did not start")
    try:
        tunnel = socks5_connect(int(os.environ["SOCKS5_PORT"]), "127.0.0.1",
                                int(os.environ["TCP_PORT"]))
        tunnel.sendall(b"through-socks5")
        reply = recv_exact(tunnel, len(b"echo:through-socks5"))
        check(reply == b"echo:through-socks5", f"SOCKS5 tunnel reply mismatch: {reply}")
        tunnel.close()
    except (OSError, RuntimeError, EOFError) as error:
        check(False, f"SOCKS5 tunnel failed: {error}")
    status, sessions = call("GET", f"/api/socks5/servers/{socks5_server}/sessions")
    established = [item for item in sessions.get("sessions", [])
                   if item.get("state") in ("established", "closed")]
    check(bool(established), "SOCKS5 server did not record the session")
    if established and established[0].get("bytesAvailable"):
        session_id = established[0]["id"]
        closed = None
        for _ in range(20):
            status, sessions = call("GET", f"/api/socks5/servers/{socks5_server}/sessions")
            closed = next((item for item in sessions.get("sessions", [])
                           if item.get("id") == session_id), None)
            if closed and closed.get("state") == "closed":
                break
            time.sleep(0.1)
        check(closed is not None and closed.get("state") == "closed",
              f"SOCKS5 session did not close: {closed}")
        if closed:
            check(closed.get("bytesClientToTarget") == len("through-socks5"),
                  f"SOCKS5 client bytes mismatch: {closed.get('bytesClientToTarget')}")
            check(closed.get("bytesTargetToClient") == len("echo:through-socks5"),
                  f"SOCKS5 target bytes mismatch: {closed.get('bytesTargetToClient')}")
    curl = subprocess.run(
        ["curl", "-fsS", "--max-time", "5", "--socks5-hostname",
         f"127.0.0.1:{os.environ['SOCKS5_PORT']}", f"{base}/api/health"],
        capture_output=True)
    check(curl.returncode == 0,
          f"curl --socks5-hostname failed: {curl.stderr.decode(errors='replace')}")

    # Routing: a rule with protocol=http must dial the HTTP CONNECT upstream.
    class HttpConnectProxy:
        def __init__(self, username=None, password=None):
            self.targets = []
            self.authorized = False
            self.expected = None
            if username is not None:
                token = base64.b64encode(
                    f"{username}:{password}".encode()).decode()
                self.expected = f"Proxy-Authorization: Basic {token}"
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.sock.bind(("127.0.0.1", 0))
            self.port = self.sock.getsockname()[1]
            self.sock.listen(4)
            self.thread = threading.Thread(target=self._serve, daemon=True)

        def start(self):
            self.thread.start()

        def _serve(self):
            while True:
                try:
                    conn, _ = self.sock.accept()
                except OSError:
                    return
                threading.Thread(target=self._handle, args=(conn,),
                                 daemon=True).start()

        def _handle(self, conn):
            try:
                head = b""
                while b"\r\n\r\n" not in head:
                    chunk = conn.recv(4096)
                    if not chunk:
                        conn.close()
                        return
                    head += chunk
                line = head.split(b"\r\n", 1)[0].decode()
                self.targets.append(line)
                if self.expected is not None:
                    if self.expected.encode() not in head:
                        conn.sendall(
                            b"HTTP/1.1 407 Proxy Authentication Required\r\n"
                            b"Proxy-Authenticate: Basic realm=\"smoke\"\r\n\r\n")
                        conn.close()
                        return
                    self.authorized = True
                if not line.startswith("CONNECT "):
                    conn.sendall(b"HTTP/1.1 400 Bad Request\r\n\r\n")
                    conn.close()
                    return
                host, port = line.split(" ")[1].rsplit(":", 1)
                upstream = socket.create_connection((host, int(port)), timeout=5)
                conn.sendall(b"HTTP/1.1 200 Connection Established\r\n\r\n")
                data = conn.recv(4096)
                if data:
                    upstream.sendall(data)
                reply = upstream.recv(4096)
                if reply:
                    conn.sendall(reply)
                upstream.close()
                conn.close()
            except OSError:
                try:
                    conn.close()
                except OSError:
                    pass

        def close(self):
            try:
                self.sock.close()
            except OSError:
                pass

    import base64 as _base64  # noqa: F401 - the proxy stub needs it above
    rule_proxy = HttpConnectProxy("smoke-http", "smoke-http-pass")
    rule_proxy.start()
    group_id = None
    try:
        status, created = call("POST", "/api/routing/groups", {
            "name": "smoke-http-upstream",
            "description": "smoke: HTTP CONNECT upstream",
            "cidrs": ["127.0.0.1/32"],
        })
        check(status == 200 and created.get("group"),
              f"routing group create failed: {created}")
        group_id = (created.get("group") or {}).get("id")
        status, saved = call("PUT", "/api/routing/rules", {
            "rules": [{
                "groupId": group_id,
                "action": "proxy",
                "proxy": {"protocol": "http", "host": "127.0.0.1",
                          "port": rule_proxy.port,
                          "username": "smoke-http",
                          "password": "smoke-http-pass"},
            }],
            "default": {"action": "direct"},
        })
        check(status == 200 and saved.get("ok") is not False,
              f"routing rules with an HTTP upstream rejected: {saved}")
        tunnel = socks5_connect(int(os.environ["SOCKS5_PORT"]), "127.0.0.1",
                                int(os.environ["TCP_PORT"]))
        tunnel.sendall(b"via-http-upstream")
        reply = recv_exact(tunnel, len(b"echo:via-http-upstream"))
        check(reply == b"echo:via-http-upstream",
              f"HTTP upstream echo mismatch: {reply}")
        tunnel.close()
        deadline = time.time() + 3
        while time.time() < deadline and not rule_proxy.targets:
            time.sleep(0.05)
        expected = f"CONNECT 127.0.0.1:{os.environ['TCP_PORT']} "
        check(any(item.startswith(expected) for item in rule_proxy.targets),
              f"HTTP upstream did not see the CONNECT: {rule_proxy.targets}")
        check(rule_proxy.authorized,
              "HTTP upstream did not receive the encrypted rule password")
    finally:
        call("PUT", "/api/routing/rules", {
            "rules": [], "default": {"action": "direct"}})
        if group_id:
            call("DELETE", f"/api/routing/groups/{group_id}")
        rule_proxy.close()

    # Outbound client paths must use the proxy and never fall back to direct.
    proxy = {"host": "127.0.0.1", "port": int(os.environ["SOCKS5_PORT"])}
    status, probed = call("POST", "/api/tcp/probe", {
        "host": "127.0.0.1", "port": int(os.environ["TCP_PORT"]),
        "payload": "client-socks5", "connectTimeoutMs": 3000,
        "readTimeoutMs": 2000, "proxy": proxy,
    })
    check(status == 200 and probed.get("ok") is True,
          f"TCP probe through SOCKS5 failed: {probed}")
    if probed.get("ok"):
        check(probed.get("received", {}).get("text") == "echo:client-socks5",
              f"TCP probe through SOCKS5 got {probed.get('received')}")

    status, http_probe = call("POST", "/api/http/send", {
        "url": f"{base}/api/health", "method": "GET", "protocol": "http1",
        "timeoutMs": 5000, "proxy": proxy,
    })
    check(status == 200 and http_probe.get("ok") is True and http_probe.get("status") == 200,
          f"HTTP probe through SOCKS5 failed: {http_probe}")

    status, udp_probe = call("POST", "/api/udp/probe", {
        "host": "127.0.0.1", "port": int(os.environ["SOCKS5_UDP_TARGET_PORT"]),
        "payload": "udp-client-socks5", "timeoutMs": 3000, "proxy": proxy,
    })
    check(status == 200 and udp_probe.get("ok") is True,
          f"UDP probe through SOCKS5 failed: {udp_probe}")
    if udp_probe.get("ok"):
        check(udp_probe.get("received", {}).get("text") == "udp:udp-client-socks5",
              f"UDP probe through SOCKS5 got {udp_probe.get('received')}")

    # BIND: the server listens, a peer connects, and the control connection
    # becomes the data tunnel after the second reply.
    try:
        ctrl = socks5_greeting(int(os.environ["SOCKS5_PORT"]))
        ctrl.sendall(b"\x05\x02\x00\x01" + socket.inet_aton("127.0.0.1") +
                     (0).to_bytes(2, "big"))
        rep, bind_host, bind_port = read_reply(ctrl)
        check(rep == 0, f"BIND request was rejected: {rep}")
        if rep == 0:
            peer = socket.create_connection((bind_host, bind_port), timeout=5)
            rep2, peer_host, peer_port = read_reply(ctrl)
            check(rep2 == 0, f"BIND peer reply was rejected: {rep2}")
            peer.sendall(b"bind-hello")
            echoed = recv_exact(ctrl, len(b"bind-hello"))
            check(echoed == b"bind-hello", f"BIND inbound mismatch: {echoed}")
            ctrl.sendall(b"bind-reply")
            echoed = recv_exact(peer, len(b"bind-reply"))
            check(echoed == b"bind-reply", f"BIND outbound mismatch: {echoed}")
            peer.close()
        ctrl.close()
    except (OSError, RuntimeError, EOFError) as error:
        check(False, f"BIND round-trip failed: {error}")

    # An unsupported command must be rejected, not silently accepted.
    try:
        ctrl = socks5_greeting(int(os.environ["SOCKS5_PORT"]))
        ctrl.sendall(b"\x05\x04\x00\x01" + socket.inet_aton("127.0.0.1") +
                     (80).to_bytes(2, "big"))
        rep, _, _ = read_reply(ctrl)
        check(rep == 7, f"unsupported command returned REP={rep}, expected 7")
        ctrl.close()
    except (OSError, RuntimeError, EOFError) as error:
        check(False, f"unsupported command probe failed: {error}")

    status, unreachable = call("POST", "/api/tcp/probe", {
        "host": "127.0.0.1", "port": int(os.environ["TCP_PORT"]),
        "payload": "x", "connectTimeoutMs": 2000,
        "proxy": {"host": "127.0.0.1", "port": int(os.environ["SOCKS5_PORT"]) + 50},
    })
    check(status == 200 and unreachable.get("ok") is False,
          f"a dead proxy fell back to a direct connection: {unreachable}")
    check(unreachable.get("proxy", {}).get("errorClass") == "proxy_unreachable",
          f"dead proxy was not classified: {unreachable.get('proxy')}")

    close_port = int(os.environ["SOCKS5_UDP_TARGET_PORT"]) + 50
    status, refused = call("POST", "/api/tcp/probe", {
        "host": "127.0.0.1", "port": close_port, "payload": "x",
        "connectTimeoutMs": 3000, "proxy": proxy,
    })
    check(status == 200 and refused.get("ok") is False,
          f"target refusal unexpectedly succeeded: {refused}")
    check(refused.get("proxy", {}).get("errorClass") == "target_rejected",
          f"target refusal was not classified: {refused.get('proxy')}")

    status, deleted = call("DELETE", f"/api/socks5/servers/{socks5_server}")
    check(status == 200 and deleted.get("ok") is True, f"SOCKS5 delete failed: {deleted}")

auth_server = create_socks5(int(os.environ["SOCKS5_AUTH_PORT"]),
                            {"name": "smoke-socks5-auth", "username": "smoke",
                             "password": "smoke-pass"})
if auth_server:
    check(wait_socks5(auth_server), "authenticated SOCKS5 server did not start")
    status, rejected = call("POST", "/api/tcp/probe", {
        "host": "127.0.0.1", "port": int(os.environ["TCP_PORT"]),
        "payload": "x", "connectTimeoutMs": 3000,
        "proxy": {"host": "127.0.0.1", "port": int(os.environ["SOCKS5_AUTH_PORT"]),
                  "username": "smoke", "password": "wrong"},
    })
    check(status == 200 and rejected.get("ok") is False,
          f"wrong proxy password unexpectedly connected: {rejected}")
    check(rejected.get("proxy", {}).get("errorClass") == "auth_failed",
          f"wrong proxy password was not classified: {rejected.get('proxy')}")
    try:
        socks5_connect(int(os.environ["SOCKS5_AUTH_PORT"]), "127.0.0.1",
                       int(os.environ["TCP_PORT"]), "smoke", "wrong")
        check(False, "SOCKS5 accepted a wrong password")
    except RuntimeError as error:
        check("rejected" in str(error), f"unexpected auth failure: {error}")
    try:
        tunnel = socks5_connect(int(os.environ["SOCKS5_AUTH_PORT"]), "127.0.0.1",
                                int(os.environ["TCP_PORT"]), "smoke", "smoke-pass")
        tunnel.sendall(b"auth-socks5")
        reply = recv_exact(tunnel, len(b"echo:auth-socks5"))
        check(reply == b"echo:auth-socks5", f"authenticated tunnel mismatch: {reply}")
        tunnel.close()
    except (OSError, RuntimeError, EOFError) as error:
        check(False, f"authenticated SOCKS5 tunnel failed: {error}")
    status, deleted = call("DELETE", f"/api/socks5/servers/{auth_server}")
    check(status == 200 and deleted.get("ok") is True, f"SOCKS5 auth delete failed: {deleted}")

# Isolated SOCKS5 server: the child serves CONNECT; kill/restart and delete
# reaping are checked on POSIX hosts.
status, created = call("POST", "/api/socks5/servers", {
    "name": "smoke-isolated-socks5", "host": "127.0.0.1",
    "port": int(os.environ["ISOLATED_SOCKS5_PORT"]),
    "isolated": True, "start": True,
})
isolated_socks = created.get("server", "")
check(status == 200 and bool(isolated_socks),
      f"isolated SOCKS5 create failed: {created}")
if isolated_socks:
    child_pid = 0
    state = {}
    for _ in range(100):
        status, payload = call("GET", f"/api/socks5/servers/{isolated_socks}")
        state = payload.get("server", {})
        child_pid = state.get("pid", 0)
        if state.get("state") == "listening" and child_pid:
            break
        time.sleep(0.1)
    check(state.get("state") == "listening" and child_pid > 0 and
          state.get("isolated") is True,
          f"isolated SOCKS5 did not listen: {state}")
    try:
        tunnel = socks5_connect(int(os.environ["ISOLATED_SOCKS5_PORT"]), "127.0.0.1",
                                int(os.environ["TCP_PORT"]))
        tunnel.sendall(b"isolated-socks")
        reply = recv_exact(tunnel, len(b"echo:isolated-socks"))
        check(reply == b"echo:isolated-socks",
              f"isolated SOCKS5 tunnel mismatch: {reply}")
        tunnel.close()
    except (OSError, RuntimeError, EOFError) as error:
        check(False, f"isolated SOCKS5 tunnel failed: {error}")
    if os.name == "posix" and child_pid:
        os.kill(child_pid, signal.SIGKILL)
        new_pid = 0
        for _ in range(150):
            status, payload = call("GET", f"/api/socks5/servers/{isolated_socks}")
            state = payload.get("server", {})
            new_pid = state.get("pid", 0)
            if state.get("state") == "listening" and new_pid and new_pid != child_pid:
                break
            time.sleep(0.1)
        check(new_pid and new_pid != child_pid,
              f"supervisor did not restart the SOCKS5 child: "
              f"old={child_pid} new={new_pid} state={state.get('state')}")
        supervisor_entry = {}
        for _ in range(50):
            status, supervised = call("GET", "/api/supervisor")
            supervisor_entry = next(
                (item for item in supervised.get("services", [])
                 if item.get("id") == isolated_socks), {})
            if supervisor_entry.get("restarts", 0) >= 1:
                break
            time.sleep(0.1)
        check(supervisor_entry.get("kind") == "socks5" and
              supervisor_entry.get("desired") is True and
              supervisor_entry.get("restarts", 0) >= 1,
              f"supervisor did not track the SOCKS5 restart: {supervisor_entry}")
        tunnel = socks5_connect(int(os.environ["ISOLATED_SOCKS5_PORT"]), "127.0.0.1",
                                int(os.environ["TCP_PORT"]))
        tunnel.sendall(b"isolated-again")
        reply = recv_exact(tunnel, len(b"echo:isolated-again"))
        check(reply == b"echo:isolated-again",
              f"restarted SOCKS5 tunnel mismatch: {reply}")
        tunnel.close()
        restarted_pid = new_pid
        # A manual stop clears the desired state: the watchdog must leave it down.
        status, stopped = call("POST", f"/api/socks5/servers/{isolated_socks}/stop")
        check(status == 200 and stopped.get("ok") is True,
              f"isolated SOCKS5 stop failed: {stopped}")
        time.sleep(3)
        status, payload = call("GET", f"/api/socks5/servers/{isolated_socks}")
        state = payload.get("server", {})
        check(state.get("state") == "stopped",
              f"stopped SOCKS5 was restarted by the supervisor: {state}")
        status, started = call("POST", f"/api/socks5/servers/{isolated_socks}/start")
        check(status == 200 and started.get("ok") is True,
              f"isolated SOCKS5 restart failed: {started}")
        new_pid = 0
        for _ in range(100):
            status, payload = call("GET", f"/api/socks5/servers/{isolated_socks}")
            state = payload.get("server", {})
            new_pid = state.get("pid", 0)
            if state.get("state") == "listening" and new_pid and new_pid != restarted_pid:
                break
            time.sleep(0.1)
        check(new_pid and new_pid != restarted_pid,
              f"isolated SOCKS5 did not restart: old={restarted_pid} new={new_pid}")
        status, deleted = call("DELETE", f"/api/socks5/servers/{isolated_socks}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated SOCKS5 delete failed: {deleted}")
        reaped = False
        for _ in range(80):
            try:
                os.kill(new_pid, 0)
            except ProcessLookupError:
                reaped = True
                break
            except PermissionError:
                pass
            time.sleep(0.1)
        check(reaped, f"isolated SOCKS5 child was not reaped: {new_pid}")
    else:
        status, deleted = call("DELETE", f"/api/socks5/servers/{isolated_socks}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated SOCKS5 delete failed: {deleted}")

# Isolated TCP listener: accept a client, reply through the daemon API, read the
# session events, kill/restart the child and reap it on delete.
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-isolated-listener",
    "host": "127.0.0.1", "port": int(os.environ["ISOLATED_LISTENER_PORT"]),
    "isolated": True, "start": True,
})
isolated_listener = created.get("listener", "")
check(status == 200 and bool(isolated_listener),
      f"isolated listener create failed: {created}")
if isolated_listener:
    child_pid = 0
    state = {}
    for _ in range(100):
        status, payload = call("GET", f"/api/transport/listeners/{isolated_listener}")
        state = payload.get("listener", {})
        child_pid = state.get("pid", 0)
        if state.get("state") == "listening" and child_pid:
            break
        time.sleep(0.1)
    check(state.get("state") == "listening" and child_pid > 0 and
          state.get("isolated") is True,
          f"isolated listener did not listen: {state}")
    client = socket.create_connection(
        ("127.0.0.1", int(os.environ["ISOLATED_LISTENER_PORT"])), timeout=5)
    client.sendall(b"iso-listener")
    session_id = ""
    for _ in range(100):
        status, payload = call(
            "GET", f"/api/transport/listeners/{isolated_listener}/sessions")
        sessions = payload.get("sessions", [])
        if sessions:
            session_id = sessions[0].get("id", "")
            break
        time.sleep(0.1)
    check(bool(session_id), "isolated listener did not record a session")
    if session_id:
        status, sent = call(
            "POST", f"/api/transport/listeners/{isolated_listener}/send",
            {"sessionId": session_id, "payload": "listener-reply", "encoding": "text"})
        check(status == 200 and sent.get("ok") is True,
              f"isolated listener send failed: {sent}")
        client.settimeout(5)
        reply = client.recv(4096)
        check(reply == b"listener-reply",
              f"isolated listener reply mismatch: {reply}")
        status, events = call(
            "GET",
            f"/api/transport/listeners/{isolated_listener}/sessions/{session_id}/events?after=0")
        types = [item.get("type") for item in events.get("events", [])]
        check("recv" in types and "send" in types,
              f"isolated listener session events missing: {types}")
    client.close()
    restarted_pid = 0
    if os.name == "posix" and child_pid:
        os.kill(child_pid, signal.SIGKILL)
        for _ in range(150):
            status, payload = call("GET", f"/api/transport/listeners/{isolated_listener}")
            state = payload.get("listener", {})
            restarted_pid = state.get("pid", 0)
            if state.get("state") == "listening" and restarted_pid and restarted_pid != child_pid:
                break
            time.sleep(0.1)
        check(restarted_pid and restarted_pid != child_pid,
              f"supervisor did not restart the listener child: "
              f"old={child_pid} new={restarted_pid} state={state.get('state')}")
        supervisor_entry = {}
        for _ in range(50):
            status, supervised = call("GET", "/api/supervisor")
            supervisor_entry = next(
                (item for item in supervised.get("services", [])
                 if item.get("id") == isolated_listener), {})
            if supervisor_entry.get("restarts", 0) >= 1:
                break
            time.sleep(0.1)
        check(supervisor_entry.get("kind") == "listener" and
              supervisor_entry.get("desired") is True and
              supervisor_entry.get("restarts", 0) >= 1,
              f"supervisor did not track the listener restart: {supervisor_entry}")
        # A manual stop clears the desired state: the watchdog must leave it down.
        status, stopped = call(
            "POST", f"/api/transport/listeners/{isolated_listener}/stop")
        check(status == 200 and stopped.get("ok") is True,
              f"isolated listener stop failed: {stopped}")
        time.sleep(3)
        status, payload = call("GET", f"/api/transport/listeners/{isolated_listener}")
        state = payload.get("listener", {})
        check(state.get("state") == "stopped",
              f"stopped listener was restarted by the supervisor: {state}")
        status, started = call(
            "POST", f"/api/transport/listeners/{isolated_listener}/start")
        check(status == 200 and started.get("ok") is True,
              f"isolated listener restart failed: {started}")
        for _ in range(100):
            status, payload = call("GET", f"/api/transport/listeners/{isolated_listener}")
            state = payload.get("listener", {})
            new_pid = state.get("pid", 0)
            if state.get("state") == "listening" and new_pid and new_pid != restarted_pid:
                break
            time.sleep(0.1)
        check(new_pid and new_pid != restarted_pid,
              f"isolated listener did not restart: old={restarted_pid} new={new_pid}")
        restarted_pid = new_pid
    status, deleted = call(
        "DELETE", f"/api/transport/listeners/{isolated_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"isolated listener delete failed: {deleted}")
    if os.name == "posix":
        target_pid = restarted_pid if restarted_pid else child_pid
        reaped = False
        for _ in range(80):
            try:
                os.kill(target_pid, 0)
            except ProcessLookupError:
                reaped = True
                break
            except PermissionError:
                pass
            time.sleep(0.1)
        check(reaped, f"isolated listener child was not reaped: {target_pid}")

# Managed certificates: generate, inspect, import the same pair, delete.
status, generated = call("POST", "/api/tls/certificates/generate", {
    "name": "smoke-cert", "commonName": "localhost",
    "sans": ["localhost", "127.0.0.1"], "days": 2,
    "keyType": "ec", "keyBits": 256,
})
cert_meta = generated.get("certificate", {})
check(status == 200 and generated.get("ok") is True,
      f"certificate generation failed: {generated}")
if cert_meta:
    check(os.path.exists(cert_meta.get("certPath", "")), "generated cert.pem is missing")
    key_path = cert_meta.get("keyPath", "")
    check(os.path.exists(key_path), "generated key.pem is missing")
    if key_path and hasattr(os, "stat") and os.name == "posix":
        import stat as stat_module
        check(stat_module.S_IMODE(os.stat(key_path).st_mode) == 0o600,
              "private key permissions are not 0600")
    status, detail = call("GET", f"/api/tls/certificates/{cert_meta['id']}")
    sans = detail.get("certificate", {}).get("certificate", {}).get("san", [])
    check(any(item.get("value") == "127.0.0.1" for item in sans),
          f"generated certificate is missing the IP SAN: {sans}")
    cert_pem = open(cert_meta["certPath"], encoding="utf-8").read()
    key_pem = open(key_path, encoding="utf-8").read()
    status, imported = call("POST", "/api/tls/certificates/import", {
        "name": "smoke-import", "certPem": cert_pem, "keyPem": key_pem,
    })
    check(status == 200 and imported.get("ok") is True,
          f"certificate import failed: {imported}")
    if imported.get("certificate", {}).get("id"):
        status, renew_imported = call(
            "POST", f"/api/tls/certificates/{imported['certificate']['id']}/renew",
            {"days": 30})
        check(status == 409 and renew_imported.get("code") == "not_renewable",
              f"imported certificate renewal was not refused: {renew_imported}")
        status, deleted = call(
            "DELETE", f"/api/tls/certificates/{imported['certificate']['id']}")
        check(status == 200 and deleted.get("ok") is True,
              f"imported certificate delete failed: {deleted}")
    status, deleted = call("DELETE", f"/api/tls/certificates/{cert_meta['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"generated certificate delete failed: {deleted}")
    check(not os.path.exists(cert_meta["certPath"]), "certificate files were not removed")

# Local CA: create the root, issue a signed leaf, verify the chain with OpenSSL,
# then renew the leaf in place.
status, ca_status = call("GET", "/api/tls/ca")
check(status == 200 and ca_status.get("exists") is False,
      f"fresh vault unexpectedly has a local CA: {ca_status}")
status, created_ca = call("POST", "/api/tls/ca", {
    "commonName": "uvscope smoke CA", "days": 365,
})
check(status == 200 and created_ca.get("ok") is True,
      f"local CA creation failed: {created_ca}")
ca_meta = created_ca.get("ca", {})
check(ca_meta.get("exists") is True and ca_meta.get("subject"),
      f"local CA status is incomplete: {ca_meta}")
if ca_meta.get("certPath"):
    check(os.path.exists(ca_meta["certPath"]), "local CA cert.pem is missing")
    with opener.open(base + "/api/tls/ca/cert", timeout=10) as response:
        downloaded_ca = response.read().decode()
    check("BEGIN CERTIFICATE" in downloaded_ca,
          "local CA download did not return a PEM certificate")

status, issued_ca = call("POST", "/api/tls/certificates/generate", {
    "name": "smoke-ca-leaf", "commonName": "localhost",
    "sans": ["localhost", "127.0.0.1"], "days": 30,
    "keyType": "ec", "keyBits": 256, "signedBy": "ca",
})
issued_meta = issued_ca.get("certificate", {})
check(status == 200 and issued_meta.get("source") == "ca",
      f"CA-signed certificate generation failed: {issued_ca}")
if issued_meta and ca_meta.get("certPath"):
    check(issued_meta.get("certificateCount", 0) >= 2,
          f"issued bundle does not include the root: {issued_meta}")
    check(issued_meta.get("issuer") == ca_meta.get("subject"),
          f"issued certificate issuer mismatch: {issued_meta.get('issuer')} != {ca_meta.get('subject')}")
    if shutil.which("openssl"):
        verify = subprocess.run(
            ["openssl", "verify", "-CAfile", ca_meta["certPath"], issued_meta["certPath"]],
            capture_output=True, text=True)
        check(verify.returncode == 0,
              f"openssl verify rejected the issued chain: {verify.stdout}{verify.stderr}")
    status, renewed = call(
        "POST", f"/api/tls/certificates/{issued_meta['id']}/renew", {"days": 30})
    renewed_meta = renewed.get("certificate", {})
    check(status == 200 and renewed_meta.get("renewCount") == 1,
          f"certificate renewal failed: {renewed}")
    check(renewed_meta.get("certPath") == issued_meta.get("certPath") and
          renewed_meta.get("keyPath") == issued_meta.get("keyPath"),
          "renewal changed the certificate paths")
    if shutil.which("openssl"):
        verify = subprocess.run(
            ["openssl", "verify", "-CAfile", ca_meta["certPath"], renewed_meta["certPath"]],
            capture_output=True, text=True)
        check(verify.returncode == 0,
              f"openssl verify rejected the renewed chain: {verify.stdout}{verify.stderr}")
    status, deleted = call("DELETE", f"/api/tls/certificates/{issued_meta['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"issued certificate delete failed: {deleted}")

# Address groups and routing rules: built-in groups are read-only, custom
# groups round-trip CIDR text, the matcher follows rule order, and a real
# CONNECT can be chained through an upstream that demands a password.
class Socks5Upstream:
    """Minimal RFC 1928/1929 upstream proxy that records what it was asked for."""

    def __init__(self, username, password):
        self.username = username
        self.password = password
        self.records = []
        self.lock = threading.Lock()
        self.stop_flag = False
        self.server = socket.socket()
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(8)
        self.port = self.server.getsockname()[1]
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self):
        self.thread.start()

    def close(self):
        self.stop_flag = True
        try:
            self.server.close()
        except OSError:
            pass

    def targets(self):
        with self.lock:
            return list(self.records)

    def _accept_loop(self):
        while not self.stop_flag:
            try:
                conn, _ = self.server.accept()
            except OSError:
                return
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _handle(self, conn):
        try:
            greeting = recv_exact(conn, 2)
            if greeting[0] != 5:
                return
            methods = recv_exact(conn, greeting[1])
            if 2 not in methods:
                conn.sendall(b"\x05\xff")
                return
            conn.sendall(b"\x05\x02")
            auth = recv_exact(conn, 2)
            user = recv_exact(conn, auth[1])
            password = recv_exact(conn, recv_exact(conn, 1)[0])
            if user.decode() != self.username or password.decode() != self.password:
                conn.sendall(b"\x01\x01")
                return
            conn.sendall(b"\x01\x00")
            request = recv_exact(conn, 4)
            if request[0] != 5 or request[1] != 1:
                conn.sendall(b"\x05\x07\x00\x01\x00\x00\x00\x00\x00\x00")
                return
            atyp = request[3]
            if atyp == 1:
                host = socket.inet_ntoa(recv_exact(conn, 4))
            elif atyp == 4:
                host = socket.inet_ntop(socket.AF_INET6, recv_exact(conn, 16))
            elif atyp == 3:
                host = recv_exact(conn, recv_exact(conn, 1)[0]).decode()
            else:
                conn.sendall(b"\x05\x08\x00\x01\x00\x00\x00\x00\x00\x00")
                return
            port = int.from_bytes(recv_exact(conn, 2), "big")
            with self.lock:
                self.records.append({"target": f"{host}:{port}", "username": user.decode()})
            upstream = socket.create_connection((host, port), timeout=5)
            conn.sendall(b"\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00")
            Socks5Upstream._splice(conn, upstream)
        except (OSError, EOFError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    @staticmethod
    def _splice(a, b):
        a.setblocking(False)
        b.setblocking(False)
        while True:
            try:
                readable, _, _ = select.select([a, b], [], [], 5)
            except (OSError, ValueError):
                return
            if not readable:
                return
            for source in readable:
                target = b if source is a else a
                try:
                    data = source.recv(65536)
                except (BlockingIOError, InterruptedError):
                    continue
                except OSError:
                    return
                if not data:
                    return
                target.sendall(data)


upstream = Socks5Upstream("smoke-up", "smoke-up-pass")
upstream.start()

status, routing = call("GET", "/api/routing")
check(status == 200 and routing.get("ok") is True, f"routing read failed: {routing}")
group_ids = {group.get("id") for group in routing.get("groups", [])}
check({"mainland", "overseas", "loopback"} <= group_ids,
      f"built-in address groups missing: {group_ids}")
mainland = next((g for g in routing.get("groups", []) if g.get("id") == "mainland"), {})
check(mainland.get("rangeCount", 0) > 0,
      "the embedded mainland ranges are empty")
status, created_group = call("POST", "/api/routing/groups", {
    "name": "smoke-lan",
    "cidrs": ["10.77.0.0/16", "10.78.0.0/16", "127.0.0.1/32"],
})
check(status == 200 and created_group.get("ok") is True,
      f"custom address group create failed: {created_group}")
smoke_group = created_group.get("group", {}).get("id", "")
check(bool(smoke_group), "custom address group has no id")
if smoke_group:
    status, rules = call("PUT", "/api/routing/rules", {
        "rules": [
            {"groupId": smoke_group, "action": "proxy",
             "proxy": {"protocol": "socks5", "host": "127.0.0.1", "port": 1080}},
            {"groupId": "overseas", "action": "proxy",
             "proxy": {"protocol": "socks5", "host": "127.0.0.1", "port": 1080}},
        ],
        "default": {"action": "direct"},
    })
    check(status == 200 and rules.get("ok") is True,
          f"routing rules save failed: {rules}")

    status, matched = call("POST", "/api/routing/match", {"address": "10.77.1.2"})
    check(matched.get("action") == "proxy" and matched.get("groupId") == smoke_group,
          f"custom group did not route to the proxy: {matched}")
    status, overseas = call("POST", "/api/routing/match", {"address": "8.8.8.8"})
    check(overseas.get("action") == "proxy" and overseas.get("groupId") == "overseas",
          f"overseas address did not route to the proxy: {overseas}")
    status, private_ip = call("POST", "/api/routing/match", {"address": "172.20.1.1"})
    check(private_ip.get("reason") == "default" and private_ip.get("action") == "direct",
          f"unmatched private address did not use the default action: {private_ip}")
    # 127.0.0.2 is inside the built-in loopback group but not in the custom
    # group, so it exercises "matches a group, matches no rule".
    status, loopback = call("POST", "/api/routing/match", {"address": "127.0.0.2"})
    check(loopback.get("reason") == "default" and "loopback" in loopback.get("groups", []),
          f"loopback address did not fall through to the default: {loopback}")

    # Built-in groups are immutable and a referenced group cannot be deleted.
    status, _ = call("DELETE", "/api/routing/groups/mainland")
    check(status == 400, "a built-in address group was deleted")
    status, _ = call("DELETE", f"/api/routing/groups/{smoke_group}")
    check(status == 400, "an address group referenced by a rule was deleted")

    # A real CONNECT chained through the upstream; the password supplied to the
    # rule is stored encrypted and decrypted for the dial.
    route_port = int(os.environ["SOCKS5_PORT"])
    status, route_created = call("POST", "/api/socks5/servers", {
        "name": "smoke-routing", "host": "127.0.0.1",
        "port": route_port, "start": True,
    })
    route_server = route_created.get("server", "")
    check(status == 200 and bool(route_server),
          f"routing SOCKS5 server create failed: {route_created}")
    if route_server:
        check(wait_socks5(route_server), "routing SOCKS5 server did not start")
        status, rules = call("PUT", "/api/routing/rules", {
            "rules": [{
                "groupId": smoke_group, "action": "proxy",
                "proxy": {"protocol": "socks5", "host": "127.0.0.1",
                          "port": upstream.port, "username": "smoke-up",
                          "password": "smoke-up-pass"},
            }],
            "default": {"action": "direct"},
        })
        check(status == 200 and rules.get("ok") is True,
              f"routing rules with an encrypted password failed: {rules}")
        check(rules.get("routing", {}).get("rules", [{}])[0]
              .get("proxy", {}).get("hasPassword") is True,
              "the saved rule does not report hasPassword")
        try:
            tunnel = socks5_connect(route_port, "127.0.0.1",
                                    int(os.environ["TCP_PORT"]))
            tunnel.sendall(b"routed-chain")
            reply = recv_exact(tunnel, len(b"echo:routed-chain"))
            check(reply == b"echo:routed-chain",
                  f"chained echo mismatch: {reply}")
            tunnel.close()
        except (OSError, RuntimeError, EOFError) as error:
            check(False, f"chained CONNECT failed: {error}")
        records = upstream.targets()
        check(any(record["target"].endswith(f":{os.environ['TCP_PORT']}") and
                  record["username"] == "smoke-up" for record in records),
              f"the upstream did not see the CONNECT: {records}")

        # Editing the rule without a new password keeps the stored blob.
        saved_rule = rules.get("routing", {}).get("rules", [{}])[0]
        status, kept = call("PUT", "/api/routing/rules", {
            "rules": [{
                "id": saved_rule.get("id"),
                "groupId": smoke_group, "action": "proxy",
                "proxy": {"protocol": "socks5", "host": "127.0.0.1",
                          "port": upstream.port, "username": "smoke-up"},
            }],
            "default": {"action": "direct"},
        })
        check(status == 200 and
              kept.get("routing", {}).get("rules", [{}])[0]
              .get("proxy", {}).get("hasPassword") is True,
              f"editing a rule without a password cleared the stored blob: {kept}")

        # An http upstream pointing at an endpoint that does not speak HTTP must
        # fail the CONNECT (any error is acceptable) instead of falling back to a
        # direct dial. A direct dial would deliver the echo payload.
        status, _ = call("PUT", "/api/routing/rules", {
            "rules": [{
                "groupId": smoke_group, "action": "proxy",
                "proxy": {"protocol": "http", "host": "127.0.0.1",
                          "port": upstream.port},
            }],
            "default": {"action": "direct"},
        })
        check(status == 200, "an http upstream rule was rejected")
        direct = False
        try:
            tunnel = socks5_connect(route_port, "127.0.0.1",
                                    int(os.environ["TCP_PORT"]))
            tunnel.settimeout(2)
            try:
                tunnel.sendall(b"http-upstream-direct")
                recv_exact(tunnel, len(b"echo:http-upstream-direct"))
                direct = True
            except (OSError, EOFError):
                pass
            finally:
                tunnel.close()
        except (RuntimeError, OSError):
            pass
        check(not direct, "an http upstream fell back to a direct dial")

        call("PUT", "/api/routing/rules", {"rules": [], "default": {"action": "direct"}})
        call("DELETE", f"/api/socks5/servers/{route_server}")

    # The earlier block's "password is rejected" expectation is gone: a
    # supplied password is now encrypted. A direct client-supplied blob must
    # still be discarded, so the rule reports hasPassword only when a real
    # password was supplied.
    status, rejected_proxy = call("PUT", "/api/routing/rules", {
        "rules": [{"groupId": "overseas", "action": "proxy",
                   "proxy": {"protocol": "socks5", "host": "127.0.0.1",
                             "port": 1080, "passwordEnc": "v1:planted"}}],
        "default": {"action": "direct"},
    })
    check(status == 200, f"a planted passwordEnc was rejected: {rejected_proxy}")
    saved = rejected_proxy.get("routing", {}).get("rules", [{}])[0]
    check(saved.get("proxy", {}).get("hasPassword") is False,
          "a client-supplied passwordEnc was stored")

    call("PUT", "/api/routing/rules", {"rules": [], "default": {"action": "direct"}})
    status, deleted_group = call("DELETE", f"/api/routing/groups/{smoke_group}")
    check(status == 200 and deleted_group.get("ok") is True,
          f"custom address group delete failed: {deleted_group}")
upstream.close()

# Virtual terminal: the module is off by default, then a real PTY round-trip.
status, settings = call("PUT", "/api/settings", {"modules": {"terminal": True}})
check(status == 200 and settings.get("ok") is True,
      f"could not enable the terminal module: {settings}")
status, catalog = call("GET", "/api/terminal/commands?platform=linux")
check(status == 200 and len(catalog.get("commands", [])) > 50,
      f"terminal command catalog was not seeded: {len(catalog.get('commands', []))}")
check(any(item.get("quick") for item in catalog.get("commands", [])),
      "terminal command catalog has no quick entries")
status, added_command = call("POST", "/api/terminal/commands", {
    "name": "smoke command", "command": "echo smoke-command",
    "category": "custom", "platform": "linux", "description": "smoke",
    "quick": True,
})
check(status == 200 and added_command.get("ok") is True,
      f"terminal command add failed: {added_command}")
command_id = added_command.get("command", {}).get("id")
if command_id:
    status, edited = call("PATCH", f"/api/terminal/commands/{command_id}", {"quick": False})
    check(status == 200 and edited.get("command", {}).get("quick") is False,
          f"terminal command edit failed: {edited}")
    status, removed = call("DELETE", f"/api/terminal/commands/{command_id}")
    check(status == 200 and removed.get("ok") is True,
          f"terminal command delete failed: {removed}")
status, created = call("POST", "/api/terminal/sessions",
                       {"name": "smoke", "cols": 80, "rows": 24})
check(status == 200 and created.get("session", {}).get("state") == "running",
      f"terminal create failed: {created}")
terminal_id = created.get("session", {}).get("id", "")
if terminal_id:
    status, sent = call("POST", f"/api/terminal/sessions/{terminal_id}/input",
                        {"data": "printf 'term-smoke\\n'; exit\n", "encoding": "text"})
    check(status == 200 and sent.get("ok") is True, f"terminal input failed: {sent}")
    terminal_state = ""
    terminal_text = ""
    for _ in range(60):
        status, output = call(
            "GET", f"/api/terminal/sessions/{terminal_id}/output?after=0&limit=200")
        chunks = output.get("chunks", [])
        terminal_text = b"".join(base64.b64decode(item["data"]) for item in chunks).decode(
            errors="replace")
        terminal_state = output.get("session", {}).get("state", "")
        if terminal_state == "exited" and "term-smoke" in terminal_text:
            break
        time.sleep(0.1)
    check(terminal_state == "exited", f"terminal did not exit: {terminal_state}")
    check(output.get("session", {}).get("exitCode") == 0,
          f"terminal exit code: {output.get('session', {}).get('exitCode')}")
    check("term-smoke" in terminal_text, f"terminal output missing: {terminal_text!r}")
    status, deleted = call("DELETE", f"/api/terminal/sessions/{terminal_id}")
    check(status in (200, 400), f"terminal close failed: {deleted}")

# An isolated terminal keeps the PTY in a child process while the parent still
# serves the session list, input, scrollback and exit status.
status, created = call("POST", "/api/terminal/sessions",
                       {"name": "smoke-isolated", "cols": 80, "rows": 24,
                        "isolated": True})
isolated_session = created.get("session", {})
check(status == 200 and isolated_session.get("state") == "running",
      f"isolated terminal create failed: {created}")
check(isolated_session.get("isolated") is True,
      f"isolated terminal did not report isolation: {created}")
check(isolated_session.get("pid", 0) > 0,
      f"isolated terminal has no child pid: {created}")
isolated_id = isolated_session.get("id", "")
if isolated_id:
    status, sent = call("POST", f"/api/terminal/sessions/{isolated_id}/input",
                        {"data": "printf 'term-isolated\\n'; exit\n",
                         "encoding": "text"})
    check(status == 200 and sent.get("ok") is True,
          f"isolated terminal input failed: {sent}")
    isolated_state = ""
    isolated_text = ""
    isolated_output = {}
    for _ in range(80):
        status, isolated_output = call(
            "GET", f"/api/terminal/sessions/{isolated_id}/output?after=0&limit=200")
        chunks = isolated_output.get("chunks", [])
        isolated_text = b"".join(base64.b64decode(item["data"])
                                 for item in chunks).decode(errors="replace")
        isolated_state = isolated_output.get("session", {}).get("state", "")
        if isolated_state == "exited" and "term-isolated" in isolated_text:
            break
        time.sleep(0.1)
    check(isolated_state == "exited",
          f"isolated terminal did not exit: {isolated_state}")
    check(isolated_output.get("session", {}).get("exitCode") == 0,
          f"isolated terminal exit code: "
          f"{isolated_output.get('session', {}).get('exitCode')}")
    check("term-isolated" in isolated_text,
          f"isolated terminal output missing: {isolated_text!r}")
    # A normal shell exit must not look like a crash: the child process stays
    # alive so the scrollback and exit status remain readable.
    status, current = call("GET", f"/api/terminal/sessions/{isolated_id}")
    exited_pid = current.get("session", {}).get("pid", 0)
    check(exited_pid == isolated_session.get("pid") and
          current.get("session", {}).get("state") == "exited",
          f"normal shell exit changed the terminal state: {current}")
    time.sleep(3)
    status, current = call("GET", f"/api/terminal/sessions/{isolated_id}")
    check(current.get("session", {}).get("pid") == exited_pid,
          f"a normal shell exit triggered a supervisor restart: {current}")
    revived_pid = 0
    if os.name == "posix" and exited_pid:
        os.kill(exited_pid, signal.SIGKILL)
        for _ in range(150):
            status, current = call("GET", f"/api/terminal/sessions/{isolated_id}")
            session_state = current.get("session", {})
            revived_pid = session_state.get("pid", 0)
            if (session_state.get("state") == "running" and revived_pid and
                    revived_pid != exited_pid):
                break
            time.sleep(0.1)
        check(revived_pid and revived_pid != exited_pid,
              f"supervisor did not restart the terminal child: "
              f"old={exited_pid} new={revived_pid}")
        supervisor_entry = {}
        for _ in range(50):
            status, supervised = call("GET", "/api/supervisor")
            supervisor_entry = next(
                (item for item in supervised.get("services", [])
                 if item.get("id") == isolated_id), {})
            if supervisor_entry.get("restarts", 0) >= 1:
                break
            time.sleep(0.1)
        check(supervisor_entry.get("kind") == "terminal" and
              supervisor_entry.get("desired") is True and
              supervisor_entry.get("restarts", 0) >= 1,
              f"supervisor did not track the terminal restart: {supervisor_entry}")
        status, sent = call("POST", f"/api/terminal/sessions/{isolated_id}/input",
                            {"data": "printf 'term-revived\\n'; exit\n",
                             "encoding": "text"})
        check(status == 200 and sent.get("ok") is True,
              f"revived terminal input failed: {sent}")
        revived_state = ""
        revived_text = ""
        revived_output = {}
        for _ in range(80):
            status, revived_output = call(
                "GET", f"/api/terminal/sessions/{isolated_id}/output?after=0&limit=200")
            revived_text = b"".join(base64.b64decode(item["data"])
                                    for item in revived_output.get("chunks", [])).decode(
                                        errors="replace")
            revived_state = revived_output.get("session", {}).get("state", "")
            if revived_state == "exited" and "term-revived" in revived_text:
                break
            time.sleep(0.1)
        check(revived_state == "exited" and "term-revived" in revived_text,
              f"revived terminal did not run a new shell: "
              f"state={revived_state} text={revived_text!r}")
        revived_pid = revived_output.get("session", {}).get("pid", revived_pid)
    status, deleted = call("DELETE", f"/api/terminal/sessions/{isolated_id}")
    check(status == 200, f"isolated terminal close failed: {deleted}")
    time.sleep(2.5)
    status, listed = call("GET", "/api/terminal/sessions")
    check(all(item.get("id") != isolated_id for item in listed.get("sessions", [])),
          "deleted isolated terminal still appears in the session list")
    status, gone = call("GET", f"/api/terminal/sessions/{isolated_id}")
    check(status == 404, f"deleted isolated terminal was resurrected: {status} {gone}")
    if os.name == "posix" and revived_pid:
        reaped = False
        for _ in range(80):
            try:
                os.kill(revived_pid, 0)
            except ProcessLookupError:
                reaped = True
                break
            except PermissionError:
                pass
            time.sleep(0.1)
        check(reaped, f"isolated terminal child was not reaped: {revived_pid}")
status, settings = call("PUT", "/api/settings", {"modules": {"terminal": False}})
check(status == 200 and settings.get("ok") is True,
      f"could not disable the terminal module: {settings}")

# Preview documents: safe mode keeps scripts off, scripts mode opts in, both
# carry a CSP sandbox and a base URL injection.
for mode, csp_must, csp_must_not in [
    ("safe", "script-src 'none'", "allow-scripts"),
    ("scripts", "sandbox allow-scripts", None),
]:
    status, preview = call("POST", "/api/preview", {
        "html": "<!doctype html><html><head></head><body><div id=\"p\">ok</div></body></html>",
        "baseUrl": base + "/target/page",
        "mode": mode,
    })
    check(status == 200 and bool(preview.get("url")),
          f"preview {mode} create failed: {preview}")
    if preview.get("url"):
        with urllib.request.urlopen(base + preview["url"], timeout=5) as response:
            csp = response.headers.get("content-security-policy", "")
            page = response.read().decode()
        check(csp_must in csp, f"preview {mode} CSP missing {csp_must}: {csp}")
        if csp_must_not:
            check(csp_must_not not in csp,
                  f"preview {mode} CSP unexpectedly has {csp_must_not}: {csp}")
        check(f'<base href="{base}/target/page">' in page,
              f"preview {mode} did not inject the base URL")
        status, deleted = call("DELETE", f"/api/preview/{preview['id']}")
        check(status == 200 and deleted.get("ok") is True,
              f"preview {mode} delete failed: {deleted}")

if os.environ.get("COMP_READY") == "1":
    big_size = 6 * 1024 * 1024
    comp_base = "http://127.0.0.1:" + os.environ["COMP_PORT"]
    status, created = call("POST", "/api/http/download", {
        "url": comp_base + "/big.bin", "method": "GET", "headers": [],
        "body": "", "timeoutMs": 30000,
    })
    download = created.get("download", {})
    download_id = download.get("id", "")
    check(status == 200 and bool(download_id),
          f"download start failed: {created}")
    state = download
    for _ in range(150):
        status, payload = call("GET", f"/api/http/download/{download_id}")
        state = payload.get("download", {})
        if state.get("state") != "running":
            break
        time.sleep(0.2)
    check(state.get("state") == "ready", f"download did not finish: {state}")
    check(state.get("bytes") == big_size,
          f"download size was {state.get('bytes')}, expected {big_size}")
    with opener.open(base + f"/download/{download_id}", timeout=30) as stream:
        body = stream.read()
    expected = bytes(range(256)) * (big_size // 256)
    check(len(body) == big_size, f"downloaded {len(body)} bytes, expected {big_size}")
    check(hashlib.sha256(body).digest() == hashlib.sha256(expected).digest(),
          "downloaded bytes differ from the upstream payload")
    status, deleted = call("DELETE", f"/api/http/download/{download_id}")
    check(status == 200 and deleted.get("ok") is True,
          f"download delete failed: {deleted}")
    try:
        opener.open(base + f"/download/{download_id}", timeout=5)
        check(False, "deleted download is still reachable")
    except urllib.error.HTTPError as error:
        check(error.code == 404, f"deleted download returned {error.code}")

# Resumable download: the first response stops after 64 KiB, the job keeps the
# partial file, and resume fetches the remainder with Range (206).
status, created = call("POST", "/api/http/download", {
    "url": f"http://127.0.0.1:{resume_port}/file?drop=1",
    "method": "GET", "headers": [], "body": "", "timeoutMs": 2000,
})
resume_download = created.get("download", {})
resume_id = resume_download.get("id", "")
check(status == 200 and bool(resume_id),
      f"resumable download start failed: {created}")
state = resume_download
for _ in range(150):
    status, payload = call("GET", f"/api/http/download/{resume_id}")
    state = payload.get("download", {})
    if state.get("state") != "running":
        break
    time.sleep(0.1)
check(state.get("state") == "error",
      f"dropped download did not end in the error state: {state}")
check(0 < state.get("bytes", 0) < RESUME_SIZE,
      f"dropped download retained unexpected bytes: {state}")
check(state.get("resumable") is True,
      f"errored download is not marked resumable: {state}")
status, resumed = call(
    "POST", f"/api/http/download/{resume_id}/resume")
check(status == 200 and resumed.get("ok") is True,
      f"download resume failed: {resumed}")
state = resumed.get("download", {})
for _ in range(150):
    status, payload = call("GET", f"/api/http/download/{resume_id}")
    state = payload.get("download", {})
    if state.get("state") != "running":
        break
    time.sleep(0.1)
check(state.get("state") == "ready",
      f"resumed download did not finish: {state}")
check(state.get("attempts") == 2,
      f"resume attempt count is wrong: {state}")
check(state.get("bytes") == RESUME_SIZE and
      state.get("totalBytes") == RESUME_SIZE,
      f"resumed download size is wrong: {state}")
with opener.open(base + f"/download/{resume_id}", timeout=30) as stream:
    resumed_body = stream.read()
check(resumed_body == RESUME_PAYLOAD,
      "resumed download bytes differ from the upstream payload")
status, deleted = call("DELETE", f"/api/http/download/{resume_id}")
check(status == 200 and deleted.get("ok") is True,
      f"resumed download delete failed: {deleted}")

if os.environ.get("WS_PORT"):
    ws_url = "ws://127.0.0.1:" + os.environ["WS_PORT"] + "/echo"
    status, created = call("POST", "/api/ws/sessions", {
        "url": ws_url,
        "headers": [{"name": "X-Smoke", "value": "ok"}],
        "timeoutMs": 5000,
    })
    ws_session = created.get("session", {})
    ws_id = ws_session.get("id", "")
    check(status == 200 and bool(ws_id), f"websocket create failed: {created}")
    for _ in range(60):
        _, payload = call("GET", f"/api/ws/sessions/{ws_id}")
        ws_session = payload.get("session", {})
        if ws_session.get("state") != "connecting":
            break
        time.sleep(0.1)
    check(ws_session.get("state") == "open",
          f"websocket did not open: {ws_session}")

    status, sent = call("POST", f"/api/ws/sessions/{ws_id}/send",
                        {"type": "text", "encoding": "text", "payload": "smoke-ws"})
    check(status == 200 and sent.get("ok") is True,
          f"websocket text send failed: {sent}")
    status, pinged = call("POST", f"/api/ws/sessions/{ws_id}/send",
                          {"type": "ping", "encoding": "text", "payload": "pp"})
    check(status == 200 and pinged.get("ok") is True,
          f"websocket ping failed: {pinged}")

    ws_events = []
    for _ in range(60):
        _, payload = call("GET", f"/api/ws/sessions/{ws_id}/events?after=0&limit=200")
        ws_events = payload.get("events", [])
        texts = [item.get("text") for item in ws_events if item.get("type") == "text"]
        pongs = [item for item in ws_events
                 if item.get("type") == "frame" and item.get("opcode") == "PONG"]
        if "echo:smoke-ws" in texts and pongs:
            break
        time.sleep(0.1)
    texts = [item.get("text") for item in ws_events if item.get("type") == "text"]
    pongs = [item for item in ws_events
             if item.get("type") == "frame" and item.get("opcode") == "PONG"]
    check("echo:smoke-ws" in texts, f"websocket echo missing: {texts}")
    check(bool(pongs), "websocket PONG frame missing")
    frames = [item for item in ws_events if item.get("type") == "frame"]
    check(all("opcode" in item and "length" in item for item in frames),
          f"websocket frame events are incomplete: {frames[:2]}")

    status, closed = call("POST", f"/api/ws/sessions/{ws_id}/close",
                          {"code": 1000, "reason": "smoke"})
    check(status == 200 and closed.get("ok") is True,
          f"websocket close failed: {closed}")
    for _ in range(60):
        _, payload = call("GET", f"/api/ws/sessions/{ws_id}")
        ws_session = payload.get("session", {})
        if ws_session.get("state") == "closed":
            break
        time.sleep(0.1)
    check(ws_session.get("state") == "closed",
          f"websocket did not close: {ws_session}")
    check(ws_session.get("closeCode") == 1000,
          f"websocket close code was {ws_session.get('closeCode')}")
    status, deleted = call("DELETE", f"/api/ws/sessions/{ws_id}")
    check(status == 200 and deleted.get("ok") is True,
          f"websocket delete failed: {deleted}")

    # The handshake server requires X-Smoke: ok; without it the Upgrade must
    # fail, proving both the header plumbing and the error path.
    status, denied = call("POST", "/api/ws/sessions", {
        "url": ws_url, "timeoutMs": 3000,
    })
    denied_id = denied.get("session", {}).get("id", "")
    check(status == 200 and bool(denied_id), f"denied create failed: {denied}")
    denied_state = {}
    for _ in range(60):
        _, payload = call("GET", f"/api/ws/sessions/{denied_id}")
        denied_state = payload.get("session", {})
        if denied_state.get("state") not in ("connecting", ""):
            break
        time.sleep(0.1)
    check(denied_state.get("state") == "error",
          f"handshake without the header should fail: {denied_state}")
    call("DELETE", f"/api/ws/sessions/{denied_id}")

status, proxy_payload = call("GET", "/api/proxies")
smoke_proxy = next((item for item in proxy_payload.get("proxies", [])
                    if item.get("name") == "smoke"), {})
metrics = smoke_proxy.get("metrics", {})
check(metrics.get("windowSeconds") == 60,
      f"proxy metrics window missing: {metrics}")
check(metrics.get("qps", 0) > 0, f"proxy qps was not recorded: {metrics}")
check(metrics.get("status2xx", 0) > 0,
      f"proxy 2xx status counts missing: {metrics}")
check(metrics.get("p95Ms", 0) >= metrics.get("p50Ms", 0),
      f"proxy latency percentiles are inverted: {metrics}")

multi_proxy = next((item for item in proxy_payload.get("proxies", [])
                    if item.get("name") == "smoke-multi"), {})
multi_health = multi_proxy.get("health", [])
dead_entry = next((item for item in multi_health
                   if os.environ["DEAD_PORT"] in item.get("url", "")), {})
live_entry = next((item for item in multi_health
                   if (":" + os.environ["PORT"]) in item.get("url", "")), {})
check(dead_entry.get("checked") is True and dead_entry.get("healthy") is False,
      f"dead upstream was not marked unhealthy: {dead_entry}")
check(live_entry.get("checked") is True and live_entry.get("healthy") is True,
      f"live upstream was not marked healthy: {live_entry}")

# Proxy upstream I/O runs on worker threads, so a slow request must not block a
# second request on the same proxy instance.
status, created = call("POST", "/api/proxies", {
    "name": "smoke-async-proxy",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["ASYNC_PROXY_PORT"]),
    "target": f"http://127.0.0.1:{slow_proxy_port}",
    "connectTimeoutMs": 5000,
    "requestTimeoutMs": 5000,
    "workers": 2,
    "start": True,
    "rules": [],
})
async_proxy = next((item for item in created.get("proxies", [])
                    if item.get("name") == "smoke-async-proxy"), {})
check(status == 200 and created.get("ok") is True and bool(async_proxy.get("id")),
      f"async proxy creation failed: {created}")
check(async_proxy.get("workers") == 2 and
      async_proxy.get("connectTimeoutMs") == 5000 and
      async_proxy.get("requestTimeoutMs") == 5000,
      f"proxy upstream tuning was not persisted: {async_proxy}")
if async_proxy.get("id"):
    base_async = f"http://127.0.0.1:{os.environ['ASYNC_PROXY_PORT']}"
    ready = False
    for _ in range(50):
        try:
            with urllib.request.urlopen(base_async + "/fast", timeout=1) as response:
                ready = response.read() == b"fast-ok"
            if ready:
                break
        except Exception:
            time.sleep(0.1)
    check(ready, "async proxy did not become reachable")
    if ready:
        slow_result = {}

        def run_slow():
            try:
                with urllib.request.urlopen(base_async + "/slow", timeout=10) as response:
                    slow_result["status"] = response.status
                    slow_result["body"] = response.read()
            except Exception as error:
                slow_result["error"] = str(error)

        slow_thread = threading.Thread(target=run_slow)
        slow_thread.start()
        time.sleep(0.3)
        started = time.time()
        with urllib.request.urlopen(base_async + "/fast", timeout=5) as response:
            fast_body = response.read()
        fast_elapsed = time.time() - started
        slow_thread.join()
        check(fast_body == b"fast-ok", f"async proxy fast body mismatch: {fast_body}")
        check(fast_elapsed < 1.0,
              f"proxy loop was blocked by the slow upstream ({fast_elapsed:.2f}s)")
        check(slow_result.get("status") == 200 and slow_result.get("body") == b"slow-ok",
              f"async proxy slow request failed: {slow_result}")
    status, deleted = call("DELETE", f"/api/proxies/{async_proxy['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"async proxy delete failed: {deleted}")

# A failed upstream returns the structured 502 from the worker completion path.
status, created = call("POST", "/api/proxies", {
    "name": "smoke-error-proxy",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["ERROR_PROXY_PORT"]),
    "target": "http://127.0.0.1:" + os.environ["DEAD_PORT"],
    "start": True,
    "rules": [],
})
error_proxy = next((item for item in created.get("proxies", [])
                    if item.get("name") == "smoke-error-proxy"), {})
check(status == 200 and created.get("ok") is True and bool(error_proxy.get("id")),
      f"error proxy creation failed: {created}")
if error_proxy.get("id"):
    error_payload = {}
    for _ in range(50):
        try:
            urllib.request.urlopen(
                f"http://127.0.0.1:{os.environ['ERROR_PROXY_PORT']}/fail", timeout=2)
        except urllib.error.HTTPError as error:
            if error.code == 502:
                error_payload = json.loads(error.read())
                break
        except Exception:
            pass
        time.sleep(0.1)
    check(bool(error_payload.get("detail")),
          f"failed upstream did not return a structured 502: {error_payload}")
    status, deleted = call("DELETE", f"/api/proxies/{error_proxy['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"error proxy delete failed: {deleted}")

# Configurable request timeout: 500 ms against the 2 s slow origin.
status, created = call("POST", "/api/proxies", {
    "name": "smoke-timeout-proxy",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["TIMEOUT_PROXY_PORT"]),
    "target": f"http://127.0.0.1:{slow_proxy_port}",
    "connectTimeoutMs": 1000,
    "requestTimeoutMs": 500,
    "workers": 1,
    "start": True,
    "rules": [],
})
timeout_proxy = next((item for item in created.get("proxies", [])
                      if item.get("name") == "smoke-timeout-proxy"), {})
check(status == 200 and created.get("ok") is True and bool(timeout_proxy.get("id")),
      f"timeout proxy creation failed: {created}")
check(timeout_proxy.get("requestTimeoutMs") == 500 and
      timeout_proxy.get("connectTimeoutMs") == 1000 and
      timeout_proxy.get("workers") == 1,
      f"timeout proxy tuning was not persisted: {timeout_proxy}")
if timeout_proxy.get("id"):
    timeout_payload = {}
    started = time.time()
    for _ in range(50):
        try:
            urllib.request.urlopen(
                f"http://127.0.0.1:{os.environ['TIMEOUT_PROXY_PORT']}/slow", timeout=5)
        except urllib.error.HTTPError as error:
            if error.code == 502:
                timeout_payload = json.loads(error.read())
                break
        except Exception:
            pass
        time.sleep(0.1)
    timeout_elapsed = time.time() - started
    check(bool(timeout_payload.get("detail")),
          f"request timeout did not return a structured 502: {timeout_payload}")
    check(timeout_elapsed < 3.0,
          f"configured request timeout was not applied ({timeout_elapsed:.2f}s)")
    status, deleted = call("DELETE", f"/api/proxies/{timeout_proxy['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"timeout proxy delete failed: {deleted}")

# Hot reload: rule changes apply without restarting the listener; worker-count
# changes still restart it.
hot_rule_old = [{"name": "old", "matchType": "prefix", "pattern": "/hot-old",
                 "action": "rewrite", "destination": "/echo-old",
                 "preserveQuery": False}]
hot_rule_new = [{"name": "new", "matchType": "prefix", "pattern": "/hot-new",
                 "action": "rewrite", "destination": "/echo-new",
                 "preserveQuery": False}]
status, created = call("POST", "/api/proxies", {
    "name": "smoke-hot-proxy",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["HOT_PROXY_PORT"]),
    "target": f"http://127.0.0.1:{slow_proxy_port}",
    "workers": 1,
    "start": True,
    "rules": hot_rule_old,
})
hot_proxy = next((item for item in created.get("proxies", [])
                  if item.get("name") == "smoke-hot-proxy"), {})
check(status == 200 and created.get("ok") is True and bool(hot_proxy.get("id")),
      f"hot proxy creation failed: {created}")
if hot_proxy.get("id"):
    base_hot = f"http://127.0.0.1:{os.environ['HOT_PROXY_PORT']}"
    ready = False
    for _ in range(50):
        try:
            with urllib.request.urlopen(base_hot + "/hot-old", timeout=1) as response:
                ready = response.read() == b"path:/echo-old"
            if ready:
                break
        except Exception:
            time.sleep(0.1)
    check(ready, "hot proxy did not apply its initial rewrite")
    started_at = hot_proxy.get("startedAt")
    version = hot_proxy.get("configVersion", 0)
    time.sleep(1.1)  # make a restart distinguishable by startedAt
    status, updated = call("POST", "/api/proxies", {
        "id": hot_proxy["id"],
        "name": "smoke-hot-proxy",
        "listenHost": "127.0.0.1",
        "listenPort": int(os.environ["HOT_PROXY_PORT"]),
        "target": f"http://127.0.0.1:{slow_proxy_port}",
        "workers": 1,
        "start": True,
        "rules": hot_rule_new,
    })
    updated_proxy = next((item for item in updated.get("proxies", [])
                          if item.get("id") == hot_proxy["id"]), {})
    check(status == 200 and updated_proxy.get("running") is True,
          f"hot reload update failed: {updated}")
    check(updated_proxy.get("configVersion", 0) > version,
          f"hot reload did not bump configVersion: {updated_proxy}")
    check(updated_proxy.get("startedAt") == started_at,
          f"hot reload restarted the listener: {updated_proxy}")
    with urllib.request.urlopen(base_hot + "/hot-new", timeout=5) as response:
        check(response.read() == b"path:/echo-new", "new rewrite was not applied")
    with urllib.request.urlopen(base_hot + "/hot-old", timeout=5) as response:
        check(response.read() == b"fast-ok", "old rewrite was not removed")
    status, log_payload = call("GET", f"/api/proxies/{hot_proxy['id']}/logs?after=0")
    messages = [item.get("message", "") for item in log_payload.get("logs", [])]
    check(any("hot-reloaded" in message for message in messages),
          f"hot reload log missing: {messages}")

    # Worker-count changes require a restart.
    status, restarted = call("POST", "/api/proxies", {
        "id": hot_proxy["id"],
        "name": "smoke-hot-proxy",
        "listenHost": "127.0.0.1",
        "listenPort": int(os.environ["HOT_PROXY_PORT"]),
        "target": f"http://127.0.0.1:{slow_proxy_port}",
        "workers": 2,
        "start": True,
        "rules": hot_rule_new,
    })
    check(status == 200 and restarted.get("ok") is True,
          f"worker-count update failed: {restarted}")
    status, log_payload = call("GET", f"/api/proxies/{hot_proxy['id']}/logs?after=0")
    messages = [item.get("message", "") for item in log_payload.get("logs", [])]
    check(any("proxy stopped" in message for message in messages) and
          any("proxy started" in message for message in messages),
          f"worker-count change did not restart the proxy: {messages}")
    with urllib.request.urlopen(base_hot + "/hot-new", timeout=5) as response:
        check(response.read() == b"path:/echo-new",
              "proxy did not serve after the worker-count restart")
    status, deleted = call("DELETE", f"/api/proxies/{hot_proxy['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"hot proxy delete failed: {deleted}")

# Circuit breaker: two 5xx responses open the circuit, the next request fails
# fast without touching the upstream, and a half-open probe closes it.
SlowProxyHandler.flaky_count = 0
status, created = call("POST", "/api/proxies", {
    "name": "smoke-breaker",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["BREAKER_PROXY_PORT"]),
    "target": f"http://127.0.0.1:{slow_proxy_port}/flaky",
    "workers": 1,
    "retries": 0,
    "breakerThreshold": 2,
    "breakerCooldownMs": 2000,
    "start": True,
    "rules": [],
})
breaker_proxy = next((item for item in created.get("proxies", [])
                      if item.get("name") == "smoke-breaker"), {})
check(status == 200 and created.get("ok") is True and bool(breaker_proxy.get("id")),
      f"breaker proxy creation failed: {created}")
if breaker_proxy.get("id"):
    base_breaker = f"http://127.0.0.1:{os.environ['BREAKER_PROXY_PORT']}"
    running = False
    for _ in range(50):
        status, payload = call("GET", "/api/proxies")
        entry = next((item for item in payload.get("proxies", [])
                      if item.get("id") == breaker_proxy["id"]), {})
        if entry.get("running"):
            running = True
            break
        time.sleep(0.1)
    check(running, "breaker proxy did not start")
    time.sleep(0.2)
    SlowProxyHandler.flaky_count = 0
    codes = []
    for _ in range(2):
        try:
            with urllib.request.urlopen(base_breaker + "/", timeout=5) as response:
                codes.append(response.status)
        except urllib.error.HTTPError as error:
            codes.append(error.code)
    check(codes == [500, 500], f"breaker seed requests returned {codes}")
    check(SlowProxyHandler.flaky_count == 2,
          f"breaker seed requests hit the upstream {SlowProxyHandler.flaky_count} times")
    started = time.time()
    breaker_code = 0
    breaker_error = ""
    try:
        with urllib.request.urlopen(base_breaker + "/", timeout=5) as response:
            breaker_code = response.status
    except urllib.error.HTTPError as error:
        breaker_code = error.code
        breaker_error = json.loads(error.read()).get("error", "")
    breaker_elapsed = time.time() - started
    check(breaker_code == 502 and "circuit" in breaker_error.lower(),
          f"open circuit did not fail fast with 502: {breaker_code} {breaker_error}")
    check(SlowProxyHandler.flaky_count == 2,
          "open circuit still forwarded the request upstream")
    check(breaker_elapsed < 1.0,
          f"open circuit was not fast ({breaker_elapsed:.2f}s)")
    time.sleep(2.1)
    with urllib.request.urlopen(base_breaker + "/", timeout=5) as response:
        check(response.read() == b"flaky-ok", "half-open probe did not reach the upstream")
    check(SlowProxyHandler.flaky_count == 3,
          f"half-open probe count is {SlowProxyHandler.flaky_count}")
    with urllib.request.urlopen(base_breaker + "/", timeout=5) as response:
        check(response.read() == b"flaky-ok", "closed circuit did not serve the next request")
    status, payload = call("GET", "/api/proxies")
    entry = next((item for item in payload.get("proxies", [])
                  if item.get("id") == breaker_proxy["id"]), {})
    breaker_state = next((item.get("breaker") for item in entry.get("health", [])
                          if "/flaky" in item.get("url", "")), {})
    check(breaker_state.get("open") is False and breaker_state.get("failures") == 0,
          f"breaker did not close after recovery: {breaker_state}")
    status, logs = call("GET", f"/api/proxies/{breaker_proxy['id']}/logs?after=0")
    messages = [item.get("message", "") for item in logs.get("logs", [])]
    check(any("circuit opened" in message for message in messages),
          f"breaker open log missing: {messages}")
    check(any("circuit closed" in message for message in messages),
          f"breaker close log missing: {messages}")
    status, deleted = call("DELETE", f"/api/proxies/{breaker_proxy['id']}")
    check(status == 200 and deleted.get("ok") is True,
          f"breaker proxy delete failed: {deleted}")

# Isolated proxy: the child process serves the proxy, the parent caches its
# telemetry, killing the child makes the supervisor restart it, and delete
# reaps the child.
status, created = call("POST", "/api/proxies", {
    "name": "smoke-isolated",
    "listenHost": "127.0.0.1",
    "listenPort": int(os.environ["ISOLATED_PROXY_PORT"]),
    "target": f"http://127.0.0.1:{slow_proxy_port}",
    "isolated": True,
    "workers": 1,
    "start": True,
    "rules": [],
})
isolated_proxy = next((item for item in created.get("proxies", [])
                       if item.get("name") == "smoke-isolated"), {})
check(status == 200 and created.get("ok") is True and bool(isolated_proxy.get("id")),
      f"isolated proxy creation failed: {created}")
check(isolated_proxy.get("isolated") is True,
      f"isolated flag missing: {isolated_proxy}")
if isolated_proxy.get("id"):
    base_isolated = f"http://127.0.0.1:{os.environ['ISOLATED_PROXY_PORT']}"
    ready = False
    for _ in range(100):
        try:
            with urllib.request.urlopen(base_isolated + "/fast", timeout=1) as response:
                ready = response.read() == b"fast-ok"
            if ready:
                break
        except Exception:
            time.sleep(0.1)
    check(ready, "isolated proxy did not become reachable")
    child_pid = 0
    requests_seen = 0
    for _ in range(50):
        status, payload = call("GET", "/api/proxies")
        entry = next((item for item in payload.get("proxies", [])
                      if item.get("id") == isolated_proxy["id"]), {})
        child_pid = entry.get("pid", 0)
        requests_seen = entry.get("requests", 0)
        if child_pid and entry.get("running") and requests_seen >= 1:
            break
        time.sleep(0.1)
    check(child_pid > 0 and requests_seen >= 1,
          f"isolated proxy telemetry missing: pid={child_pid} requests={requests_seen}")
    if os.name == "posix" and child_pid > 0:
        os.kill(child_pid, signal.SIGKILL)
        new_pid = 0
        for _ in range(100):
            time.sleep(0.2)
            status, payload = call("GET", "/api/proxies")
            entry = next((item for item in payload.get("proxies", [])
                          if item.get("id") == isolated_proxy["id"]), {})
            new_pid = entry.get("pid", 0)
            if entry.get("running") and new_pid and new_pid != child_pid:
                break
        check(new_pid and new_pid != child_pid,
              f"supervisor did not restart the isolated proxy: old={child_pid} new={new_pid}")
        with urllib.request.urlopen(base_isolated + "/fast", timeout=5) as response:
            check(response.read() == b"fast-ok",
                  "restarted isolated proxy did not serve")
        status, deleted = call("DELETE", f"/api/proxies/{isolated_proxy['id']}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated proxy delete failed: {deleted}")
        reaped = False
        for _ in range(100):
            try:
                os.kill(new_pid, 0)
            except ProcessLookupError:
                reaped = True
                break
            except PermissionError:
                pass
            time.sleep(0.1)
        check(reaped, f"isolated child process was not reaped: {new_pid}")
    else:
        status, deleted = call("DELETE", f"/api/proxies/{isolated_proxy['id']}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated proxy delete failed: {deleted}")

if os.environ.get("WS_PROXY_PORT") and os.environ.get("WS_PORT"):
    status, created = call("POST", "/api/proxies", {
        "name": "smoke-ws-proxy",
        "listenHost": "127.0.0.1",
        "listenPort": int(os.environ["WS_PROXY_PORT"]),
        "target": "http://127.0.0.1:" + os.environ["WS_PORT"],
        "start": True,
        "rules": [],
    })
    check(status == 200 and created.get("ok") is True,
          f"WebSocket proxy creation failed: {created}")

    def ws_connect(port, path):
        sock = socket.create_connection(("127.0.0.1", port), timeout=8)
        key = base64.b64encode(os.urandom(16)).decode()
        request = (f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                   f"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                   f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
                   f"X-Smoke: ok\r\n\r\n")
        sock.sendall(request.encode())
        response = b""
        while b"\r\n\r\n" not in response:
            chunk = sock.recv(4096)
            if not chunk:
                break
            response += chunk
        return sock, response

    def ws_send(sock, opcode, payload):
        mask = os.urandom(4)
        length = len(payload)
        if length < 126:
            head = struct.pack("!BB", 0x80 | opcode, 0x80 | length)
        elif length < 65536:
            head = struct.pack("!BBH", 0x80 | opcode, 0x80 | 126, length)
        else:
            head = struct.pack("!BBQ", 0x80 | opcode, 0x80 | 127, length)
        masked = bytes(payload[i] ^ mask[i % 4] for i in range(length))
        sock.sendall(head + mask + masked)

    def ws_read(sock):
        head = sock.recv(2)
        if len(head) < 2:
            return None, b""
        first, second = head
        opcode = first & 0x0f
        length = second & 0x7f
        if length == 126:
            length = struct.unpack("!H", sock.recv(2))[0]
        elif length == 127:
            length = struct.unpack("!Q", sock.recv(8))[0]
        mask = sock.recv(4) if second & 0x80 else b""
        data = b""
        while len(data) < length:
            chunk = sock.recv(length - len(data))
            if not chunk:
                break
            data += chunk
        if mask:
            data = bytes(data[i] ^ mask[i % 4] for i in range(len(data)))
        return opcode, data

    sock = None
    try:
        sock, response = ws_connect(int(os.environ["WS_PROXY_PORT"]), "/echo")
        check(response.startswith(b"HTTP/1.1 101"),
              f"WebSocket proxy handshake failed: {response[:80]!r}")
        ws_send(sock, 0x1, b"ws-proxy")
        opcode, data = ws_read(sock)
        check(opcode == 0x1 and data == b"echo:ws-proxy",
              f"WebSocket proxy echo mismatch: {opcode} {data!r}")
        ws_send(sock, 0x2, b"\x01\x02")
        opcode, data = ws_read(sock)
        check(opcode == 0x2 and data == b"echo:\x01\x02",
              f"WebSocket proxy binary mismatch: {opcode} {data!r}")
        ws_send(sock, 0x8, struct.pack("!H", 1000) + b"bye")
        opcode, data = ws_read(sock)
        check(opcode == 0x8 and data[:2] == struct.pack("!H", 1000),
              f"WebSocket proxy close mismatch: {opcode} {data[:2]!r}")
    finally:
        if sock is not None:
            sock.close()
    ws_proxy = next((item for item in created.get("proxies", [])
                     if item.get("name") == "smoke-ws-proxy"), {})
    if ws_proxy.get("id"):
        call("DELETE", "/api/proxies/" + ws_proxy["id"])

    # WebSocket upgrades share the HTTP routing rules and healthy-upstream
    # selection. The redirect rule cannot apply after the 101 and is skipped;
    # the rewrite rule then matches on the X-Smoke header and selects the live
    # upstream over the dead one.
    status, routed = call("POST", "/api/proxies", {
        "name": "smoke-ws-route",
        "listenHost": "127.0.0.1",
        "listenPort": int(os.environ["WS_ROUTE_PORT"]),
        "target": "http://127.0.0.1:" + os.environ["WS_PORT"],
        "upstreams": [
            {"url": "http://127.0.0.1:" + os.environ["DEAD_PORT"], "weight": 1},
            {"url": "http://127.0.0.1:" + os.environ["WS_PORT"], "weight": 1},
        ],
        "start": True,
        "rules": [
            {"name": "ws-redirect", "matchType": "prefix", "pattern": "/ws-route",
             "action": "redirect", "status": 302, "destination": "/elsewhere"},
            {"name": "ws-rewrite", "matchType": "prefix", "pattern": "/ws-route",
             "headerName": "X-Smoke", "headerValue": "ok",
             "action": "rewrite", "destination": "/alt", "preserveQuery": False},
        ],
    })
    check(status == 200 and routed.get("ok") is True,
          f"WebSocket routing proxy creation failed: {routed}")
    routed_id = next((item.get("id") for item in routed.get("proxies", [])
                      if item.get("name") == "smoke-ws-route"), "")
    check(bool(routed_id), "WebSocket routing proxy id missing")
    if routed_id:
        healthy = False
        for _ in range(80):
            status, payload = call("GET", "/api/proxies")
            entry = next((item for item in payload.get("proxies", [])
                          if item.get("id") == routed_id), {})
            dead = next((item for item in entry.get("health", [])
                         if os.environ["DEAD_PORT"] in item.get("url", "")), {})
            if dead.get("checked") and dead.get("healthy") is False:
                healthy = True
                break
            time.sleep(0.1)
        check(healthy, "dead WebSocket upstream was not marked unhealthy")
        sock = None
        try:
            sock, response = ws_connect(int(os.environ["WS_ROUTE_PORT"]),
                                        "/ws-route?x=1")
            check(response.startswith(b"HTTP/1.1 101"),
                  f"routed WebSocket handshake failed: {response[:80]!r}")
            ws_send(sock, 0x1, b"route")
            opcode, data = ws_read(sock)
            check(opcode == 0x1 and data == b"alt:/alt:route",
                  f"WebSocket rewrite/upstream selection failed: {opcode} {data!r}")
            ws_send(sock, 0x8, struct.pack("!H", 1000))
            ws_read(sock)
        finally:
            if sock is not None:
                sock.close()
        status, log_payload = call(
            "GET", f"/api/proxies/{routed_id}/logs?after=0")
        upgrade = next((item for item in log_payload.get("logs", [])
                        if item.get("status") == 101), {})
        check(upgrade.get("rule") == "ws-rewrite",
              f"WebSocket upgrade log did not record the rewrite rule: {upgrade}")
        check(os.environ["WS_PORT"] in upgrade.get("upstream", ""),
              f"WebSocket upgrade used the wrong upstream: {upgrade}")
        call("DELETE", "/api/proxies/" + routed_id)

status, sessions = call("GET", "/api/auth/sessions")
session_list = sessions.get("sessions", [])
check(any(item.get("current") for item in session_list),
      f"current session was not marked: {sessions}")
check(len(session_list) >= 1, f"no active sessions listed: {sessions}")

# A failed login is audited even though it creates no session.
try:
    bad = urllib.request.Request(
        base + "/api/auth/login",
        data=json.dumps({"username": "admin", "password": "wrong"}).encode(),
        headers={"content-type": "application/json"}, method="POST")
    urllib.request.urlopen(bad, timeout=5)
except urllib.error.HTTPError:
    pass

status, audit_payload = call("GET", "/api/audit?limit=200")
actions = [item.get("action") for item in audit_payload.get("entries", [])]
check("setup.init" in actions, f"setup.init missing from audit: {actions}")
check("auth.login_failed" in actions,
      f"failed login missing from audit: {actions}")
check("settings.update" in actions,
      f"settings update missing from audit: {actions}")

with opener.open(base + "/api/backup", timeout=30) as stream:
    backup_bytes = stream.read()
check(backup_bytes.startswith(b"SQLite format 3\x00"),
      f"backup is not a SQLite database: {backup_bytes[:16]!r}")
check(len(backup_bytes) > 512, f"backup is too small: {len(backup_bytes)}")
restore_request = urllib.request.Request(
    base + "/api/backup/restore", data=backup_bytes,
    headers={"content-type": "application/octet-stream"}, method="POST")
with opener.open(restore_request, timeout=30) as response:
    restored = json.loads(response.read())
check(restored.get("restartRequired") is True,
      f"restore was not staged: {restored}")

workspace_payload = {
    "environments": [{"id": "e1", "name": "Local",
                      "variables": [{"key": "base_url", "value": "http://127.0.0.1"}]}],
    "activeEnvironmentId": "e1",
    "collections": [{"id": "c1", "name": "Smoke", "items": [
        {"id": "i1", "name": "Health", "method": "GET",
         "url": "{{base_url}}/api/health", "headers": [], "body": "",
         "bodyType": "application/json", "bodyMode": "raw"}]}],
}
status, saved = call("PUT", "/api/http/workspace", workspace_payload)
check(status == 200 and saved.get("ok") is True,
      f"workspace save failed: {saved}")
status, loaded = call("GET", "/api/http/workspace")
workspace = loaded.get("workspace", {})
check(workspace.get("activeEnvironmentId") == "e1",
      f"workspace environment was not persisted: {workspace}")
check(workspace.get("collections", [{}])[0].get("items", [{}])[0].get("url") ==
      "{{base_url}}/api/health",
      f"workspace collection was not persisted: {workspace}")
status, _ = call("PUT", "/api/http/workspace", {"collections": "invalid"})
check(status == 400, f"invalid workspace was accepted: {status}")

status, supervisor_payload = call("GET", "/api/supervisor")
supervised = next((item for item in supervisor_payload.get("services", [])
                   if item.get("name") == "smoke"), {})
check(supervised.get("desired") is True and supervised.get("running") is True,
      f"smoke proxy is not supervised as running: {supervised}")
supervised_id = supervised.get("id", "")
status, failed = call("POST", f"/api/supervisor/{supervised_id}/stop-runtime")
check(status == 200 and failed.get("ok") is True,
      f"could not stop the supervised runtime: {failed}")
restarted = False
for _ in range(60):
    time.sleep(0.2)
    _, current = call("GET", "/api/supervisor")
    entry = next((item for item in current.get("services", [])
                  if item.get("id") == supervised_id), {})
    if entry.get("running") is True and entry.get("restarts", 0) >= 1:
        restarted = True
        break
check(restarted, "supervisor did not restart the proxy runtime")

if failures:
    for failure in failures:
        print("FAIL:", failure, file=sys.stderr)
    sys.exit(1)
print("smoke test OK (listener TCP/UDP, SOCKS5, outbound proxy, preview modes, downloads, WebSocket, proxy metrics, health checks, WS pass-through, TLS CA/renewal, audit, backup, workspace, supervisor)")
PY
