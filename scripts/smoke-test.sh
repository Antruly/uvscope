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
  rm -rf "${DATA_DIR}"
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
import http.client
import http.cookiejar
import http.server
import ssl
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


def pick_port():
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    return port


def wait_until(predicate, timeout=5.0, interval=0.05):
    end = time.time() + timeout
    while time.time() < end:
        if predicate():
            return True
        time.sleep(interval)
    return False


class SmokeWS:
    """Minimal RFC 6455 client used for listener traffic assertions."""

    def __init__(self, path, cookie=None, origin=None, timeout=5.0):
        port = int(os.environ["PORT"])
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        lines = [
            f"GET {path} HTTP/1.1",
            f"Host: 127.0.0.1:{port}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        if origin is not None:
            lines.append(f"Origin: {origin}")
        if cookie is not None:
            lines.append(f"Cookie: {cookie}")
        self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            self.buf += chunk
        if b"\r\n\r\n" in self.buf:
            head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        else:
            head, self.buf = self.buf, b""
        self.status = 0
        if head.startswith(b"HTTP/"):
            parts = head.split(b"\r\n", 1)[0].split()
            if len(parts) >= 2 and parts[1].isdigit():
                self.status = int(parts[1])
        self.messages = []
        self.closed = False
        self._parse()

    def _send_frame(self, opcode, payload):
        mask = os.urandom(4)
        masked = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
        length = len(payload)
        if length < 126:
            head = struct.pack("!BB", 0x80 | opcode, 0x80 | length)
        elif length < 65536:
            head = struct.pack("!BBH", 0x80 | opcode, 0x80 | 126, length)
        else:
            head = struct.pack("!BBQ", 0x80 | opcode, 0x80 | 127, length)
        self.sock.sendall(head + mask + masked)

    def _parse(self):
        while len(self.buf) >= 2:
            b1, b2 = self.buf[0], self.buf[1]
            opcode = b1 & 0x0F
            masked = (b2 >> 7) & 1
            length = b2 & 0x7F
            offset = 2
            if length == 126:
                if len(self.buf) < offset + 2:
                    return
                length = struct.unpack("!H", self.buf[offset:offset + 2])[0]
                offset += 2
            elif length == 127:
                if len(self.buf) < offset + 8:
                    return
                length = struct.unpack("!Q", self.buf[offset:offset + 8])[0]
                offset += 8
            mask = b""
            if masked:
                if len(self.buf) < offset + 4:
                    return
                mask = self.buf[offset:offset + 4]
                offset += 4
            if len(self.buf) < offset + length:
                return
            payload = self.buf[offset:offset + length]
            self.buf = self.buf[offset + length:]
            if masked:
                payload = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
            if opcode == 0x1:
                try:
                    self.messages.append(json.loads(payload.decode("utf-8")))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    pass
            elif opcode == 0x8:
                self.closed = True
            elif opcode == 0x9:
                try:
                    self._send_frame(0xA, payload)
                except OSError:
                    self.closed = True

    def pump(self, timeout=0.05):
        if self.closed:
            return False
        try:
            readable, _, _ = select.select([self.sock], [], [], timeout)
        except (OSError, ValueError):
            self.closed = True
            return False
        if not readable:
            return False
        got = False
        while True:
            try:
                readable, _, _ = select.select([self.sock], [], [], 0)
            except (OSError, ValueError):
                self.closed = True
                return got
            if not readable:
                break
            try:
                chunk = self.sock.recv(65536)
            except OSError:
                self.closed = True
                break
            if not chunk:
                self.closed = True
                break
            self.buf += chunk
            got = True
        self._parse()
        return got

    def wait_for(self, predicate, timeout=2.0):
        end = time.time() + timeout
        while True:
            if predicate(self.messages):
                return True
            remaining = end - time.time()
            if remaining <= 0:
                return predicate(self.messages)
            self.pump(min(0.05, remaining))

    def wait_closed(self, timeout=2.0):
        end = time.time() + timeout
        while not self.closed and time.time() < end:
            self.pump(min(0.05, max(0.0, end - time.time())))
        return self.closed

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def traffic_events(messages):
    result = []
    for message in messages:
        if message.get("type") == "traffic" and isinstance(message.get("event"), dict):
            result.append(message["event"])
    return result


def event_payload_bytes(event):
    payload = event.get("payload") or {}
    hex_text = payload.get("hex") or ""
    try:
        return bytes.fromhex(hex_text)
    except ValueError:
        return b""


def direction_bytes(events, direction):
    return b"".join(
        event_payload_bytes(event)
        for event in events
        if event.get("direction") == direction
    )


def raw_http_request(port, request_bytes, timeout=5.0):
    conn = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    conn.settimeout(timeout)
    conn.sendall(request_bytes)
    chunks = []
    while True:
        try:
            chunk = conn.recv(65536)
        except socket.timeout:
            break
        if not chunk:
            break
        chunks.append(chunk)
    conn.close()
    return b"".join(chunks)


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

# ---------------------------------------------------------------------------
# Port forwarding, traffic ring, capture store and sniffing.
# ---------------------------------------------------------------------------
FORWARD_BIN = bytes(range(256))


class ForwardHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _send(self, status, body, content_type="text/plain"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/bin":
            self._send(200, FORWARD_BIN, "application/octet-stream")
        elif parsed.path == "/large":
            self._send(200, b"L" * 12000)
        else:
            self._send(200, b"smoke-ok-body")

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        body = self.rfile.read(length) if length > 0 else b""
        self._send(200, b"echo:" + body)


forward_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ForwardHandler)
forward_server.daemon_threads = True
forward_port = forward_server.server_address[1]
threading.Thread(target=forward_server.serve_forever, daemon=True).start()

alt_server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ForwardHandler)
alt_server.daemon_threads = True
alt_port = alt_server.server_address[1]
threading.Thread(target=alt_server.serve_forever, daemon=True).start()

# 1. TCP forward + HTTP sniff + traffic/capture/export/clear.
fwd_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-http", "host": "127.0.0.1",
    "port": fwd_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "sniff": True, "start": True,
})
fwd_listener = created.get("listener", "")
check(status == 200 and bool(fwd_listener), f"forward listener create failed: {created}")
if fwd_listener:
    check(wait_listener(fwd_listener), "forward listener did not start")
    client = http.client.HTTPConnection("127.0.0.1", fwd_port, timeout=5)
    client.request("GET", "/ok", headers={"Host": "smoke.local"})
    response = client.getresponse()
    ok_body = response.read()
    check(response.status == 200 and ok_body == b"smoke-ok-body",
          f"forwarded /ok response mismatch: {response.status} {ok_body!r}")
    client.request("GET", "/bin", headers={"Host": "smoke.local"})
    response = client.getresponse()
    bin_body = response.read()
    check(response.status == 200 and bin_body == FORWARD_BIN,
          f"forwarded /bin response mismatch: len={len(bin_body)}")
    client.request("POST", "/echo", body=b"post-body",
                   headers={"Host": "smoke.local", "Content-Type": "text/plain"})
    response = client.getresponse()
    echo_body = response.read()
    check(response.status == 200 and echo_body == b"echo:post-body",
          f"forwarded /echo response mismatch: {echo_body!r}")
    client.close()

    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{fwd_listener}/captures?category=plain-http"
    )[1].get("total", 0) >= 3), "forward HTTP captures were not recorded")

    status, sessions = call("GET", f"/api/transport/listeners/{fwd_listener}/sessions")
    session_ids = [item.get("id") for item in sessions.get("sessions", [])]
    check(len(session_ids) >= 1, "forward listener did not record a session")
    if session_ids:
        status, rejected = call("POST", f"/api/transport/listeners/{fwd_listener}/send", {
            "sessionId": session_ids[0], "payload": "x", "encoding": "text",
        })
        check(status == 400 and
              "forwarding" in str(rejected.get("error", "")),
              f"direct send on a forwarding listener was not rejected: {status} {rejected}")

    status, traffic = call("GET", f"/api/transport/listeners/{fwd_listener}/traffic?after=0")
    events = traffic.get("events", [])
    directions = {item.get("direction") for item in events}
    check(status == 200 and traffic.get("ok") is True and
          {"c2s", "s2c"}.issubset(directions),
          f"forward traffic missing directions: {directions}")
    check(isinstance(traffic.get("firstSeq"), int) and
          isinstance(traffic.get("nextSeq"), int) and traffic.get("nextSeq", 0) >= len(events),
          f"forward traffic sequence fields invalid: {traffic.get('firstSeq')} {traffic.get('nextSeq')}")
    text_payloads = [item.get("payload", {}) for item in events
                     if item.get("payload", {}).get("text")]
    check(any(p.get("encoding") == "utf8" and p.get("hex") ==
              " ".join(f"{b:02x}" for b in p.get("text", "").encode())
              for p in text_payloads),
          "forward traffic utf8 payload hex does not match its text")
    binary_events = [item.get("payload", {}) for item in events
                     if item.get("direction") == "s2c" and
                     item.get("payload", {}).get("encoding") == "base64"]
    check(bool(binary_events), "binary response did not produce a base64 traffic event")
    decoded_binary = b""
    for payload in binary_events:
        try:
            decoded = base64.b64decode(payload.get("base64", ""))
        except Exception:
            decoded = b""
        check(payload.get("length") == len(decoded) and
              payload.get("hex") == " ".join(f"{b:02x}" for b in decoded),
              f"binary traffic payload metadata mismatch: "
              f"{payload.get('length')} vs {len(decoded)}")
        decoded_binary += decoded
    check(FORWARD_BIN in decoded_binary,
          f"binary traffic payload mismatch: {len(decoded_binary)} bytes")

    status, captures = call(
        "GET", f"/api/transport/listeners/{fwd_listener}/captures?category=plain-http&limit=100")
    check(status == 200 and captures.get("ok") is True and
          captures.get("total", 0) >= 3 and
          captures.get("categories", {}).get("plain-http", 0) >= 3,
          f"forward captures list invalid: {captures.get('total')} {captures.get('categories')}")
    ids = [item.get("id") for item in captures.get("captures", [])]
    ok_capture = next((item for item in captures.get("captures", [])
                       if item.get("path") == "/ok"), {})
    check(ok_capture.get("summary") == "GET http://smoke.local/ok" and
          ok_capture.get("method") == "GET" and
          ok_capture.get("url") == "http://smoke.local/ok" and
          ok_capture.get("status") == 200,
          f"plain-http capture summary fields wrong: {ok_capture}")
    check(all(item.get("id") not in (None, "") for item in captures.get("captures", [])) and
          len(set(ids)) == len(ids), "capture ids are missing or duplicated")
    ok_id = ok_capture.get("id", "")
    if ok_id:
        status, detail_payload = call(
            "GET", f"/api/transport/listeners/{fwd_listener}/captures/{ok_id}")
        detail = detail_payload.get("capture", {})
        check(status == 200 and detail_payload.get("ok") is True and
              detail.get("responseBody", {}).get("text") == "smoke-ok-body" and
              detail.get("responseBody", {}).get("length") == len(b"smoke-ok-body") and
              detail.get("requestBody", {}).get("length") == 0 and
              isinstance(detail.get("requestHeaders"), list) and
              isinstance(detail.get("responseHeaders"), list) and
              detail.get("requestBytes", 0) > 0 and detail.get("responseBytes", 0) > 0,
              f"capture detail mismatch: {detail_payload}")
        echo_capture = next((item for item in call(
            "GET", f"/api/transport/listeners/{fwd_listener}/captures?category=plain-http"
        )[1].get("captures", []) if item.get("path") == "/echo"), {})
        if echo_capture.get("id"):
            status, echo_detail_payload = call(
                "GET", f"/api/transport/listeners/{fwd_listener}/captures/{echo_capture['id']}")
            echo_detail = echo_detail_payload.get("capture", {})
            check(echo_detail.get("requestBody", {}).get("text") == "post-body" and
                  echo_detail.get("responseBody", {}).get("text") == "echo:post-body",
                  f"POST capture bodies mismatch: {echo_detail.get('requestBody')} "
                  f"{echo_detail.get('responseBody')}")
        export_request = urllib.request.Request(
            base + f"/api/transport/listeners/{fwd_listener}/captures/{ok_id}/export")
        with opener.open(export_request, timeout=5) as export_response:
            export_headers = export_response.headers
            export_body = export_response.read()
            check(export_response.status == 200 and
                  "uvscope-capture-plain-http-" in export_headers.get("Content-Disposition", "") and
                  "application/json" in export_headers.get("Content-Type", "") and
                  json.loads(export_body).get("id") == ok_id,
                  f"capture JSON export mismatch: {export_headers.get('Content-Disposition')}")
        text_request = urllib.request.Request(
            base + f"/api/transport/listeners/{fwd_listener}/captures/{ok_id}/export?format=text")
        with opener.open(text_request, timeout=5) as text_response:
            text_headers = text_response.headers
            text_body = text_response.read()
            check(text_response.status == 200 and
                  text_headers.get("Content-Disposition", "").endswith('.txt"') and
                  b"GET http://smoke.local/ok" in text_body,
                  f"capture text export mismatch: {text_headers.get('Content-Disposition')}")
        status, missing = call(
            "GET", f"/api/transport/listeners/{fwd_listener}/captures/does-not-exist")
        check(status == 404 and missing.get("ok") is False,
              f"missing capture should be 404: {status} {missing}")
        status, bad_category = call(
            "GET", f"/api/transport/listeners/{fwd_listener}/captures?category=bogus")
        check(status == 400, f"invalid capture category should be 400: {status} {bad_category}")

    status, searched = call("GET", f"/api/transport/listeners/{fwd_listener}/captures?q=smoke")
    check(status == 200 and searched.get("total", 0) >= 1,
          f"capture search did not hit smoke: {searched.get('total')}")
    status, missed = call("GET", f"/api/transport/listeners/{fwd_listener}/captures?q=no-such-xyz")
    check(status == 200 and missed.get("total", 0) == 0,
          f"capture search should be empty: {missed.get('total')}")

    status, cleared = call("DELETE", f"/api/transport/listeners/{fwd_listener}/captures")
    check(status == 200 and cleared.get("ok") is True, f"capture clear failed: {cleared}")
    status, after_clear = call(
        "GET", f"/api/transport/listeners/{fwd_listener}/captures")
    check(after_clear.get("total", -1) == 0, f"captures not cleared: {after_clear.get('total')}")
    status, cleared = call("DELETE", f"/api/transport/listeners/{fwd_listener}/traffic")
    check(status == 200 and cleared.get("ok") is True, f"traffic clear failed: {cleared}")
    status, after_clear = call(
        "GET", f"/api/transport/listeners/{fwd_listener}/traffic?after=0")
    check(after_clear.get("events") == [], f"traffic not cleared: {after_clear.get('events')}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{fwd_listener}")
    check(status == 200 and deleted.get("ok") is True, f"forward listener delete failed: {deleted}")

# 1a. Listener traffic WebSocket live push, backlog/after, clear and rejection.
ws_forward_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-ws", "host": "127.0.0.1",
    "port": ws_forward_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "start": True,
})
ws_listener = created.get("listener", "")
check(status == 200 and bool(ws_listener), f"WS forward listener create failed: {created}")
if ws_listener:
    check(wait_listener(ws_listener), "WS forward listener did not start")
    cookie_header = "; ".join(
        f"{cookie.name}={cookie.value}" for cookie in jar
    )
    ws_path = f"/api/transport/listeners/{ws_listener}/traffic/ws"

    ws = SmokeWS(ws_path + "?after=0", cookie=cookie_header, origin=base)
    check(ws.status == 101, f"traffic WS handshake was not 101: {ws.status}")
    check(ws.wait_for(
        lambda messages: any(m.get("type") == "hello" for m in messages), 3.0),
        f"traffic WS did not send hello: {ws.messages}")
    hello = next((m for m in ws.messages if m.get("type") == "hello"), {})
    check(hello.get("listenerId") == ws_listener and
          hello.get("firstSeq", -1) == 0 and hello.get("nextSeq", -1) == 0,
          f"traffic WS hello payload wrong: {hello}")

    first_request = (
        b"GET /ws-smoke HTTP/1.1\r\nHost: smoke.local\r\nConnection: close\r\n\r\n"
    )
    started_at = time.time()
    first_response = raw_http_request(ws_forward_port, first_request)
    check(b"smoke-ok-body" in first_response,
          f"WS forwarded request failed: {first_response[:120]!r}")
    realtime_ok = ws.wait_for(
        lambda messages: (
            direction_bytes(traffic_events(messages), "c2s").endswith(first_request) and
            direction_bytes(traffic_events(messages), "s2c") == first_response
        ),
        2.0,
    )
    elapsed = time.time() - started_at
    check(realtime_ok and elapsed <= 2.0,
          f"traffic WS push was not realtime ({elapsed:.2f}s): {ws.messages}")
    live_events = traffic_events(ws.messages)
    check({event.get("direction") for event in live_events}.issuperset({"c2s", "s2c"}) and
          len(live_events) >= 2,
          f"traffic WS live events missing directions: {live_events}")
    check(direction_bytes(live_events, "c2s") == first_request and
          direction_bytes(live_events, "s2c") == first_response,
          "traffic WS payload hex did not match the forwarded bytes")
    for event in live_events:
        payload = event.get("payload") or {}
        check(isinstance(event.get("seq"), int) and event["seq"] > 0 and
              bool(event.get("at")) and bool(event.get("sessionId")) and
              event.get("direction") in ("c2s", "s2c") and
              isinstance(payload.get("hex"), str) and
              payload.get("length") == len(event_payload_bytes(event)),
              f"traffic WS event schema wrong: {event}")
    last_seq = max((event["seq"] for event in live_events), default=0)

    ws_after = SmokeWS(ws_path + f"?after={last_seq}",
                       cookie=cookie_header, origin=base)
    check(ws_after.status == 101,
          f"traffic WS after handshake was not 101: {ws_after.status}")
    check(ws_after.wait_for(
        lambda messages: any(m.get("type") == "hello" for m in messages), 3.0),
        f"traffic WS after did not send hello: {ws_after.messages}")
    ws_after.pump(0.25)
    replayed = [event for event in traffic_events(ws_after.messages)
                if event.get("seq", 0) <= last_seq]
    check(not replayed, f"after cursor replayed old traffic events: {replayed}")

    second_request = (
        b"GET /ws-second HTTP/1.1\r\nHost: smoke.local\r\nConnection: close\r\n\r\n"
    )
    second_response = raw_http_request(ws_forward_port, second_request)
    check(b"smoke-ok-body" in second_response,
          f"second WS forwarded request failed: {second_response[:120]!r}")
    check(ws_after.wait_for(
        lambda messages: (
            direction_bytes(traffic_events(messages), "s2c") == second_response and
            all(event.get("seq", 0) > last_seq for event in traffic_events(messages))
        ),
        2.0,
    ), f"traffic WS after cursor missed new events: {ws_after.messages}")

    status, cleared = call("DELETE", f"/api/transport/listeners/{ws_listener}/traffic")
    check(status == 200 and cleared.get("ok") is True, f"WS traffic clear failed: {cleared}")
    check(ws.wait_for(
        lambda messages: any(m.get("type") == "cleared" for m in messages), 2.0),
        f"traffic WS did not receive cleared: {ws.messages}")
    check(sum(1 for m in ws.messages if m.get("type") == "cleared") == 1,
          f"traffic WS received duplicate cleared messages: {ws.messages}")
    cleared_index = len(ws.messages)
    third_request = (
        b"GET /ws-after-clear HTTP/1.1\r\nHost: smoke.local\r\nConnection: close\r\n\r\n"
    )
    third_response = raw_http_request(ws_forward_port, third_request)
    check(b"smoke-ok-body" in third_response,
          f"post-clear WS request failed: {third_response[:120]!r}")
    new_after_clear = lambda messages: (
        direction_bytes(traffic_events(messages[cleared_index:]), "c2s") == third_request and
        direction_bytes(traffic_events(messages[cleared_index:]), "s2c") == third_response
    )
    check(ws.wait_for(new_after_clear, 2.0),
          f"traffic WS did not resume after clear: {ws.messages[cleared_index:]}")
    resumed = traffic_events(ws.messages[cleared_index:])
    check(resumed and min(event["seq"] for event in resumed) == 1 and
          all(event.get("seq", 0) > 0 for event in resumed),
          f"traffic WS seq did not restart at 1 after clear: {resumed}")

    bad_origin = SmokeWS(ws_path + "?after=0", cookie=cookie_header,
                         origin="http://evil.example")
    rejected_origin = bad_origin.status != 101 or bad_origin.wait_closed(2.0)
    check(rejected_origin, "traffic WS accepted a cross-origin upgrade")
    bad_origin.close()
    no_auth = SmokeWS(ws_path + "?after=0", cookie=None, origin=base)
    rejected_auth = no_auth.status != 101 or no_auth.wait_closed(2.0)
    check(rejected_auth, "traffic WS accepted an unauthenticated upgrade")
    no_auth.close()
    ws_after.close()

    status, deleted = call("DELETE", f"/api/transport/listeners/{ws_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"WS forward listener delete failed: {deleted}")
    check(ws.wait_for(
        lambda messages: any(m.get("type") == "closed" for m in messages), 2.0),
        f"traffic WS did not receive closed on listener delete: {ws.messages}")
    ws.close()

# 1a-2. Isolated listener live push arrives through the child IPC path.
iso_ws_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-ws-isolated", "host": "127.0.0.1",
    "port": iso_ws_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "isolated": True, "start": True,
})
iso_ws_listener = created.get("listener", "")
check(status == 200 and bool(iso_ws_listener),
      f"isolated WS listener create failed: {created}")
if iso_ws_listener:
    check(wait_listener(iso_ws_listener), "isolated WS listener did not start")
    iso_ws_path = f"/api/transport/listeners/{iso_ws_listener}/traffic/ws"
    iso_ws = SmokeWS(iso_ws_path + "?after=0", cookie=cookie_header, origin=base)
    check(iso_ws.status == 101, f"isolated WS handshake was not 101: {iso_ws.status}")
    check(iso_ws.wait_for(
        lambda messages: any(m.get("type") == "hello" for m in messages), 3.0),
        f"isolated WS did not send hello: {iso_ws.messages}")
    iso_request = (
        b"GET /ws-isolated HTTP/1.1\r\nHost: smoke.local\r\nConnection: close\r\n\r\n"
    )
    iso_started = time.time()
    iso_response = raw_http_request(iso_ws_port, iso_request)
    check(b"smoke-ok-body" in iso_response,
          f"isolated WS request failed: {iso_response[:120]!r}")
    iso_realtime = iso_ws.wait_for(
        lambda messages: (
            direction_bytes(traffic_events(messages), "c2s") == iso_request and
            direction_bytes(traffic_events(messages), "s2c") == iso_response
        ),
        2.0,
    )
    iso_elapsed = time.time() - iso_started
    check(iso_realtime and iso_elapsed <= 2.0,
          f"isolated traffic WS push was not realtime ({iso_elapsed:.2f}s): "
          f"{iso_ws.messages}")
    iso_events = traffic_events(iso_ws.messages)
    check(len(iso_events) >= 2 and
          {event.get("direction") for event in iso_events}.issuperset({"c2s", "s2c"}),
          f"isolated traffic WS events missing directions: {iso_events}")
    status, cleared = call("DELETE", f"/api/transport/listeners/{iso_ws_listener}/traffic")
    check(status == 200 and cleared.get("ok") is True,
          f"isolated WS traffic clear failed: {cleared}")
    check(iso_ws.wait_for(
        lambda messages: any(m.get("type") == "cleared" for m in messages), 2.0),
        f"isolated traffic WS did not receive cleared: {iso_ws.messages}")
    check(sum(1 for m in iso_ws.messages if m.get("type") == "cleared") == 1,
          f"isolated traffic WS received duplicate cleared messages: {iso_ws.messages}")
    iso_cleared_index = len(iso_ws.messages)
    iso_after_request = (
        b"GET /ws-isolated-after-clear HTTP/1.1\r\nHost: smoke.local\r\n"
        b"Connection: close\r\n\r\n"
    )
    iso_after_response = raw_http_request(iso_ws_port, iso_after_request)
    check(b"smoke-ok-body" in iso_after_response,
          f"isolated post-clear request failed: {iso_after_response[:120]!r}")
    check(iso_ws.wait_for(
        lambda messages: (
            direction_bytes(traffic_events(messages[iso_cleared_index:]), "c2s") ==
            iso_after_request and
            direction_bytes(traffic_events(messages[iso_cleared_index:]), "s2c") ==
            iso_after_response
        ),
        2.0,
    ), f"isolated traffic WS did not resume after clear: "
       f"{iso_ws.messages[iso_cleared_index:]}")
    iso_resumed = traffic_events(iso_ws.messages[iso_cleared_index:])
    check(iso_resumed and min(event["seq"] for event in iso_resumed) == 1,
          f"isolated traffic WS seq did not restart at 1: {iso_resumed}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{iso_ws_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"isolated WS listener delete failed: {deleted}")
    check(iso_ws.wait_for(
        lambda messages: any(m.get("type") == "closed" for m in messages), 2.0),
        f"isolated traffic WS did not receive closed: {iso_ws.messages}")
    iso_ws.close()

# 1b. TLS ClientHello sniffing and upstream connection failure handling.
tls_sink = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
tls_sink.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
tls_sink.bind(("127.0.0.1", 0))
tls_sink.listen(8)
tls_sink.settimeout(0.2)
tls_sink_port = tls_sink.getsockname()[1]
tls_sink_stop = [False]


def tls_sink_loop():
    while not tls_sink_stop[0]:
        try:
            conn, _ = tls_sink.accept()
        except socket.timeout:
            continue
        except OSError:
            break

        def handle_tls_client(client_conn):
            try:
                while True:
                    chunk = client_conn.recv(4096)
                    if not chunk:
                        break
                    client_conn.sendall(b"ack")
            except OSError:
                pass
            finally:
                client_conn.close()

        threading.Thread(target=handle_tls_client, args=(conn,), daemon=True).start()


threading.Thread(target=tls_sink_loop, daemon=True).start()
tls_sniff_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-tls-sniff", "host": "127.0.0.1",
    "port": tls_sniff_port, "forwardHost": "127.0.0.1", "forwardPort": tls_sink_port,
    "sniff": True, "start": True,
})
tls_sniff_listener = created.get("listener", "")
check(status == 200 and bool(tls_sniff_listener),
      f"TLS sniff listener create failed: {created}")
if tls_sniff_listener:
    check(wait_listener(tls_sniff_listener), "TLS sniff listener did not start")
    client_hello = bytes([
        0x16, 0x03, 0x01, 0x00, 0x62, 0x01, 0x00, 0x00, 0x5e, 0x03, 0x03, 0x00,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
        0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
        0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x00, 0x00, 0x06, 0x13, 0x01,
        0x13, 0x02, 0xc0, 0x2f, 0x01, 0x00, 0x00, 0x2f, 0x00, 0x00, 0x00, 0x10,
        0x00, 0x0e, 0x00, 0x00, 0x0b, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65,
        0x2e, 0x63, 0x6f, 0x6d, 0x00, 0x10, 0x00, 0x0e, 0x00, 0x0c, 0x02, 0x68,
        0x32, 0x08, 0x68, 0x74, 0x74, 0x70, 0x2f, 0x31, 0x2e, 0x31, 0x00, 0x2b,
        0x00, 0x05, 0x04, 0x03, 0x04, 0x03, 0x03,
    ])
    client = socket.create_connection(("127.0.0.1", tls_sniff_port), timeout=5)
    client.sendall(client_hello[:12])
    time.sleep(0.1)
    client.sendall(client_hello[12:])
    client.settimeout(5)
    ack = client.recv(4096)
    client.close()
    check(ack == b"ack", f"TLS sniff relay mismatch: {ack!r}")
    tls_event = {}
    tls_deadline = time.time() + 5
    while time.time() < tls_deadline and not tls_event:
        _, event_payload = call(
            "GET", f"/api/transport/listeners/{tls_sniff_listener}/events?after=0&limit=100")
        tls_event = next((item for item in event_payload.get("events", [])
                          if item.get("type") == "tls-hello"), {})
        if not tls_event:
            time.sleep(0.1)
    check(bool(tls_event), "TLS ClientHello event was not emitted")
    check(tls_event.get("sni") == "example.com" and
          tls_event.get("alpn") == ["h2", "http/1.1"] and
          tls_event.get("version") == "TLSv1.3",
          f"TLS ClientHello event fields wrong: {tls_event}")
    status, tls_caps = call(
        "GET", f"/api/transport/listeners/{tls_sniff_listener}/captures")
    check(tls_caps.get("total", 0) == 0, "TLS stream produced an HTTP capture")
    status, deleted = call("DELETE", f"/api/transport/listeners/{tls_sniff_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"TLS sniff listener delete failed: {deleted}")
tls_sink_stop[0] = True
tls_sink.close()

refused_port = pick_port()
refused_local = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-refused", "host": "127.0.0.1",
    "port": refused_local, "forwardHost": "127.0.0.1", "forwardPort": refused_port,
    "start": True,
})
refused_listener = created.get("listener", "")
check(status == 200 and bool(refused_listener),
      f"refused listener create failed: {created}")
if refused_listener:
    check(wait_listener(refused_listener), "refused listener did not start")
    client = socket.create_connection(("127.0.0.1", refused_local), timeout=5)
    client.settimeout(5)
    client.sendall(b"GET / HTTP/1.1\r\n\r\n")
    try:
        closed_reply = client.recv(1024)
    except OSError:
        closed_reply = b""
    client.close()
    check(closed_reply == b"", f"failed upstream connection was not closed: {closed_reply!r}")
    check(wait_until(lambda: bool(call(
        "GET", f"/api/transport/listeners/{refused_listener}/sessions"
    )[1].get("sessions"))), "refused listener did not record a session")
    status, refused_sessions = call(
        "GET", f"/api/transport/listeners/{refused_listener}/sessions")
    failed_session = refused_sessions.get("sessions", [{}])[0]
    if failed_session.get("id"):
        status, session_events = call(
            "GET", f"/api/transport/listeners/{refused_listener}/sessions/"
                   f"{failed_session['id']}/events?after=0")
        errors = [item.get("error", "") for item in session_events.get("events", [])
                  if item.get("type") == "error"]
        check(bool(errors) and any("failed" in err or "refused" in err for err in errors),
              f"refused upstream did not record an error event: {errors}")
    _, refused_state = call("GET", f"/api/transport/listeners/{refused_listener}")
    check(refused_state.get("listener", {}).get("state") == "listening",
          f"listener left listening after upstream failure: {refused_state.get('listener')}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{refused_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"refused listener delete failed: {deleted}")

# 2. UDP forwarding.
udp_upstream = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
udp_upstream.bind(("127.0.0.1", 0))
udp_upstream_port = udp_upstream.getsockname()[1]
udp_upstream.settimeout(0.2)
udp_stop = threading.Event()


def udp_forward_echo():
    while not udp_stop.is_set():
        try:
            data, peer = udp_upstream.recvfrom(65536)
        except socket.timeout:
            continue
        except OSError:
            break
        udp_upstream.sendto(b"udp:" + data, peer)


threading.Thread(target=udp_forward_echo, daemon=True).start()
udp_fwd_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "udp", "name": "smoke-forward-udp", "host": "127.0.0.1",
    "port": udp_fwd_port, "forwardHost": "127.0.0.1",
    "forwardPort": udp_upstream_port, "sniff": True, "start": True,
})
udp_fwd_listener = created.get("listener", "")
check(status == 200 and bool(udp_fwd_listener), f"UDP forward create failed: {created}")
if udp_fwd_listener:
    check(wait_listener(udp_fwd_listener), "UDP forward listener did not start")
    udp_client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_client.bind(("127.0.0.1", 0))
    udp_client.settimeout(5)
    udp_client.sendto(b"udp-smoke", ("127.0.0.1", udp_fwd_port))
    try:
        udp_reply, _ = udp_client.recvfrom(4096)
    except socket.timeout:
        udp_reply = b""
    check(udp_reply == b"udp:udp-smoke", f"UDP forward reply mismatch: {udp_reply!r}")
    udp_client.close()
    status, udp_traffic = call(
        "GET", f"/api/transport/listeners/{udp_fwd_listener}/traffic?after=0")
    udp_directions = {item.get("direction") for item in udp_traffic.get("events", [])}
    check(status == 200 and {"c2s", "s2c"}.issubset(udp_directions),
          f"UDP forward traffic missing directions: {udp_directions}")
    status, udp_snapshot = call("GET", f"/api/transport/listeners/{udp_fwd_listener}")
    udp_state = udp_snapshot.get("listener", {})
    check(udp_state.get("datagrams", 0) >= 1 and udp_state.get("receivedBytes", 0) >= 9 and
          udp_state.get("sentBytes", 0) >= len(b"udp:udp-smoke"),
          f"UDP forward counters wrong: {udp_state}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{udp_fwd_listener}")
    check(status == 200 and deleted.get("ok") is True, f"UDP forward delete failed: {deleted}")
udp_stop.set()
udp_upstream.close()

# 3. Capture cache eviction with a 64 KiB limit.
cache_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-cache", "host": "127.0.0.1",
    "port": cache_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "sniff": True, "cacheLimitBytes": 65536, "start": True,
})
cache_listener = created.get("listener", "")
check(status == 200 and bool(cache_listener), f"cache listener create failed: {created}")
if cache_listener:
    check(wait_listener(cache_listener), "cache listener did not start")
    client = http.client.HTTPConnection("127.0.0.1", cache_port, timeout=5)
    client.request("GET", "/large?i=0", headers={"Host": "cache.test"})
    response = client.getresponse()
    response.read()
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{cache_listener}/captures"
    )[1].get("total", 0) >= 1), "first cache capture was not recorded")
    status, initial = call(
        "GET", f"/api/transport/listeners/{cache_listener}/captures?limit=500")
    oldest_id = initial.get("captures", [{}])[-1].get("id", "")
    check(bool(oldest_id), "first cache capture id missing")
    for index in range(1, 9):
        client.request("GET", f"/large?i={index}", headers={"Host": "cache.test"})
        response = client.getresponse()
        response.read()
    client.close()
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{cache_listener}/captures?limit=500"
    )[1].get("nextSeq", 0) >= 9), "cache captures were not recorded")
    status, cached = call(
        "GET", f"/api/transport/listeners/{cache_listener}/captures?category=plain-http&limit=500")
    cached_items = cached.get("captures", [])
    cached_ids = [item.get("id") for item in cached_items]
    sequences = [item.get("seq") for item in cached_items]
    check(status == 200 and cached.get("limitBytes") == 65536 and
          cached.get("totalBytes", 1 << 60) <= 65536,
          f"capture cache byte invariant broken: {cached.get('totalBytes')} / {cached.get('limitBytes')}")
    check(oldest_id and oldest_id not in cached_ids,
          "oldest capture was not evicted by the cache limit")
    check(bool(cached_items) and sequences == sorted(sequences, reverse=True),
          f"capture list is not ordered newest-first: {sequences}")
    check(any(item.get("url", "").endswith("?i=8") for item in cached_items),
          "newest capture is missing after eviction")
    status, deleted = call("DELETE", f"/api/transport/listeners/{cache_listener}")
    check(status == 200 and deleted.get("ok") is True, f"cache listener delete failed: {deleted}")

# 4. Isolated forwarding: captures/traffic over IPC and child reaping.
iso_fwd_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-isolated", "host": "127.0.0.1",
    "port": iso_fwd_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "sniff": True, "isolated": True, "start": True,
})
iso_fwd_listener = created.get("listener", "")
check(status == 200 and bool(iso_fwd_listener), f"isolated forward create failed: {created}")
if iso_fwd_listener:
    check(wait_listener(iso_fwd_listener), "isolated forward listener did not start")
    _, iso_snapshot_payload = call("GET", f"/api/transport/listeners/{iso_fwd_listener}")
    iso_state = iso_snapshot_payload.get("listener", {})
    iso_pid = iso_state.get("pid", 0)
    check(iso_state.get("state") == "listening" and iso_pid > 0,
          f"isolated forward snapshot invalid: {iso_state}")
    client = http.client.HTTPConnection("127.0.0.1", iso_fwd_port, timeout=5)
    client.request("GET", "/ok", headers={"Host": "iso.local"})
    response = client.getresponse()
    iso_body = response.read()
    check(response.status == 200 and iso_body == b"smoke-ok-body",
          f"isolated forward response mismatch: {iso_body!r}")
    client.close()
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}/captures?category=plain-http"
    )[1].get("total", 0) >= 1), "isolated forward capture was not visible via IPC")
    status, iso_traffic = call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}/traffic?after=0")
    iso_directions = {item.get("direction") for item in iso_traffic.get("events", [])}
    check(status == 200 and {"c2s", "s2c"}.issubset(iso_directions),
          f"isolated forward traffic missing directions: {iso_directions}")
    status, iso_caps = call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}/captures?category=plain-http")
    check(status == 200 and iso_caps.get("total", 0) >= 1 and
          iso_caps.get("captures", [{}])[0].get("summary") == "GET http://iso.local/ok",
          f"isolated capture fields wrong: {iso_caps}")
    if iso_caps.get("captures"):
        iso_cid = iso_caps["captures"][0]["id"]
        status, iso_detail = call(
            "GET", f"/api/transport/listeners/{iso_fwd_listener}/captures/{iso_cid}")
        check(status == 200 and iso_detail.get("capture", {}).get("responseBody", {}).get("text")
              == "smoke-ok-body", f"isolated capture detail wrong: {iso_detail}")
        iso_export_request = urllib.request.Request(
            base + f"/api/transport/listeners/{iso_fwd_listener}/captures/"
                   f"{iso_cid}/export")
        with opener.open(iso_export_request, timeout=5) as iso_export_response:
            iso_export_headers = iso_export_response.headers
            iso_export_body = iso_export_response.read()
            check(iso_export_response.status == 200 and
                  "uvscope-capture-plain-http-" in
                  iso_export_headers.get("Content-Disposition", "") and
                  json.loads(iso_export_body).get("id") == iso_cid,
                  f"isolated capture export wrong: "
                  f"{iso_export_headers.get('Content-Disposition')}")
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}"
    )[1].get("listener", {}).get("captureCount", 0) >= 1),
          "isolated telemetry did not report captureCount")
    status, iso_cleared = call(
        "DELETE", f"/api/transport/listeners/{iso_fwd_listener}/captures")
    check(status == 200 and iso_cleared.get("ok") is True,
          f"isolated capture clear failed: {iso_cleared}")
    status, iso_after = call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}/captures")
    check(iso_after.get("total", -1) == 0,
          f"isolated captures were not cleared: {iso_after.get('total')}")
    status, iso_cleared = call(
        "DELETE", f"/api/transport/listeners/{iso_fwd_listener}/traffic")
    check(status == 200 and iso_cleared.get("ok") is True,
          f"isolated traffic clear failed: {iso_cleared}")
    status, iso_after = call(
        "GET", f"/api/transport/listeners/{iso_fwd_listener}/traffic?after=0")
    check(iso_after.get("events") == [],
          f"isolated traffic was not cleared: {iso_after.get('events')}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{iso_fwd_listener}")
    check(status == 200 and deleted.get("ok") is True, f"isolated forward delete failed: {deleted}")
    if os.name == "posix" and iso_pid:
        reaped = False
        for _ in range(80):
            try:
                os.kill(iso_pid, 0)
            except ProcessLookupError:
                reaped = True
                break
            except PermissionError:
                pass
            time.sleep(0.1)
        check(reaped, f"isolated forward child was not reaped: {iso_pid}")

# 5. PATCH toggles sniff, cacheLimitBytes, forwardPort and isolated.
patch_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-forward-patch", "host": "127.0.0.1",
    "port": patch_port, "forwardHost": "127.0.0.1", "forwardPort": forward_port,
    "sniff": False, "start": True,
})
patch_listener = created.get("listener", "")
check(status == 200 and bool(patch_listener), f"PATCH listener create failed: {created}")
if patch_listener:
    check(wait_listener(patch_listener), "PATCH listener did not start")
    client = http.client.HTTPConnection("127.0.0.1", patch_port, timeout=5)
    client.request("GET", "/ok", headers={"Host": "patch.local"})
    response = client.getresponse()
    response.read()
    client.close()
    time.sleep(0.2)
    status, before_caps = call(
        "GET", f"/api/transport/listeners/{patch_listener}/captures")
    check(before_caps.get("total", -1) == 0,
          f"captures recorded with sniff disabled: {before_caps.get('total')}")
    status, patched = call(
        "PATCH", f"/api/transport/listeners/{patch_listener}", {"sniff": True})
    check(status == 200 and patched.get("ok") is True, f"PATCH sniff failed: {patched}")
    check(wait_listener(patch_listener), "PATCH sniff listener did not restart")
    client = http.client.HTTPConnection("127.0.0.1", patch_port, timeout=5)
    client.request("GET", "/ok", headers={"Host": "patch.local"})
    response = client.getresponse()
    response.read()
    client.close()
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{patch_listener}/captures?category=plain-http"
    )[1].get("total", 0) >= 1), "PATCH sniff=true did not record captures")
    status, patched = call(
        "PATCH", f"/api/transport/listeners/{patch_listener}",
        {"cacheLimitBytes": 65536, "forwardPort": alt_port})
    check(status == 200 and patched.get("ok") is True, f"PATCH forward settings failed: {patched}")
    check(wait_listener(patch_listener), "PATCH forwardPort listener did not restart")
    _, patched_snapshot = call("GET", f"/api/transport/listeners/{patch_listener}")
    patch_state = patched_snapshot.get("listener", {})
    check(patch_state.get("cacheLimitBytes") == 65536 and
          patch_state.get("forwardPort") == alt_port,
          f"PATCH forward settings not applied: {patch_state}")
    client = http.client.HTTPConnection("127.0.0.1", patch_port, timeout=5)
    client.request("POST", "/echo", body=b"via-alt",
                   headers={"Host": "patch.local", "Content-Type": "text/plain"})
    response = client.getresponse()
    alt_body = response.read()
    client.close()
    check(response.status == 200 and alt_body == b"echo:via-alt",
          f"PATCH forwardPort did not take effect: {alt_body!r}")
    _, patched_caps = call(
        "GET", f"/api/transport/listeners/{patch_listener}/captures?limit=500")
    check(patched_caps.get("limitBytes") == 65536,
          f"PATCH cacheLimitBytes not reflected: {patched_caps.get('limitBytes')}")
    status, patched = call(
        "PATCH", f"/api/transport/listeners/{patch_listener}", {"isolated": True})
    check(status == 200 and patched.get("ok") is True, f"PATCH isolated=true failed: {patched}")
    check(wait_listener(patch_listener), "PATCH isolated=true listener did not start")
    _, iso_switch = call("GET", f"/api/transport/listeners/{patch_listener}")
    check(iso_switch.get("listener", {}).get("isolated") is True and
          iso_switch.get("listener", {}).get("pid", 0) > 0,
          f"PATCH isolated=true snapshot wrong: {iso_switch.get('listener')}")
    client = http.client.HTTPConnection("127.0.0.1", patch_port, timeout=5)
    client.request("GET", "/ok", headers={"Host": "patch.local"})
    response = client.getresponse()
    switch_body = response.read()
    client.close()
    check(response.status == 200 and switch_body == b"smoke-ok-body",
          f"PATCH isolated=true forward failed: {switch_body!r}")
    status, patched = call(
        "PATCH", f"/api/transport/listeners/{patch_listener}", {"isolated": False})
    check(status == 200 and patched.get("ok") is True, f"PATCH isolated=false failed: {patched}")
    check(wait_listener(patch_listener), "PATCH isolated=false listener did not start")
    _, local_switch = call("GET", f"/api/transport/listeners/{patch_listener}")
    check(local_switch.get("listener", {}).get("isolated") is False and
          local_switch.get("listener", {}).get("pid", 0) == 0,
          f"PATCH isolated=false snapshot wrong: {local_switch.get('listener')}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{patch_listener}")
    check(status == 200 and deleted.get("ok") is True, f"PATCH listener delete failed: {deleted}")

# 6. Intercept validation for the implemented modes (https and mysql-tls).
for intercept_mode in ("https", "mysql-tls"):
    status, invalid_intercept = call("POST", "/api/transport/listeners", {
        "transport": "tcp", "name": f"smoke-intercept-no-target-{intercept_mode}",
        "host": "127.0.0.1", "port": pick_port(), "intercept": intercept_mode,
        "start": False,
    })
    check(status == 400 and
          "intercept requires an upstream forward target" in
          str(invalid_intercept.get("error", "")),
          f"intercept without upstream target should fail ({intercept_mode}): "
          f"{status} {invalid_intercept}")
    status, bad_udp = call("POST", "/api/transport/listeners", {
        "transport": "udp", "name": f"smoke-intercept-udp-{intercept_mode}",
        "host": "127.0.0.1", "port": pick_port(), "forwardHost": "127.0.0.1",
        "forwardPort": forward_port, "intercept": intercept_mode, "start": False,
    })
    check(status == 400 and "tcp" in str(bad_udp.get("error", "")).lower(),
          f"UDP interception should be rejected ({intercept_mode}): "
          f"{status} {bad_udp}")

# ---------------------------------------------------------------------------
# 6b. HTTPS interception (intercept="https").
# ---------------------------------------------------------------------------
https_cert_dir = os.path.join(os.path.dirname(os.environ["COOKIE_JAR"]), "https-certs")
os.makedirs(https_cert_dir, exist_ok=True)
upstream_cert = os.path.join(https_cert_dir, "upstream-cert.pem")
upstream_key = os.path.join(https_cert_dir, "upstream-key.pem")
listener_cert = os.path.join(https_cert_dir, "listener-cert.pem")
listener_key = os.path.join(https_cert_dir, "listener-key.pem")
for cert_path, key_path in ((upstream_cert, upstream_key),
                            (listener_cert, listener_key)):
    subprocess.run([
        "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", key_path, "-out", cert_path, "-days", "2",
        "-subj", "/CN=localhost",
        "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
    ], check=True, capture_output=True)
https_cert_pem = open(listener_cert, "r", encoding="utf-8").read()
https_key_pem = open(listener_key, "r", encoding="utf-8").read()

https_seen = {"paths": [], "bodies": [], "hosts": []}


class HttpsUpstreamHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _send(self, status, body, content_type="text/plain"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        https_seen["paths"].append(self.path)
        https_seen["hosts"].append(self.headers.get("Host", ""))
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/ok":
            self._send(200, b"https-ok-body")
        else:
            self._send(404, b"https-missing")

    def do_POST(self):
        https_seen["paths"].append(self.path)
        https_seen["hosts"].append(self.headers.get("Host", ""))
        length = int(self.headers.get("Content-Length", "0") or "0")
        body = self.rfile.read(length) if length > 0 else b""
        https_seen["bodies"].append(body)
        self._send(200, body)


class QuietHttpsServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        # The binary non-HTTP decrypted payload test intentionally makes the
        # TLS-wrapped HTTP server reject a malformed request.
        pass


https_server = QuietHttpsServer(("127.0.0.1", 0), HttpsUpstreamHandler)
https_server_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
https_server_ctx.load_cert_chain(upstream_cert, upstream_key)
https_server.socket = https_server_ctx.wrap_socket(https_server.socket,
                                                   server_side=True)
https_upstream_port = https_server.server_address[1]
threading.Thread(target=https_server.serve_forever, daemon=True).start()


def raw_https_request(port, request_bytes, context=None, server_hostname=None):
    if context is None:
        context = ssl._create_unverified_context()
    raw = socket.create_connection(("127.0.0.1", port), timeout=5)
    tls = context.wrap_socket(raw, server_hostname=server_hostname)
    tls.settimeout(5)
    tls.sendall(request_bytes)
    received = b""
    while True:
        try:
            chunk = tls.recv(4096)
        except OSError:
            break
        if not chunk:
            break
        received += chunk
    tls.close()
    return received


# 6b-1. Empty certificate configuration -> ephemeral MITM certificate.
https_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-https-ephemeral", "host": "127.0.0.1",
    "port": https_port, "forwardHost": "127.0.0.1",
    "forwardPort": https_upstream_port, "sniff": True,
    "intercept": "https", "start": True,
})
https_listener = created.get("listener", "")
check(status == 200 and bool(https_listener),
      f"ephemeral HTTPS listener create failed: {created}")
if https_listener:
    check(wait_listener(https_listener), "ephemeral HTTPS listener did not start")
    _, https_snapshot = call("GET", f"/api/transport/listeners/{https_listener}")
    https_state = https_snapshot.get("listener", {})
    snapshot_text = json.dumps(https_snapshot)
    check(https_state.get("intercept") == "https" and
          https_state.get("hasCertKey") is False and
          "BEGIN CERTIFICATE" not in snapshot_text and
          "BEGIN PRIVATE KEY" not in snapshot_text and
          "certPem" not in snapshot_text and "keyPem" not in snapshot_text,
          f"ephemeral HTTPS snapshot leaked or misreported cert state: {https_state}")
    client = http.client.HTTPSConnection(
        "127.0.0.1", https_port, context=ssl._create_unverified_context(), timeout=5)
    expected_host = f"127.0.0.1:{https_port}"
    try:
        client.request("GET", "/ok", headers={"Host": expected_host})
        response = client.getresponse()
        ok_body = response.read()
        check(response.status == 200 and ok_body == b"https-ok-body",
              f"HTTPS MITM /ok mismatch: {response.status} {ok_body!r}")
        client.request("POST", "/echo", body=b"tls-plain-body",
                       headers={"Host": expected_host,
                                "Content-Type": "text/plain"})
        response = client.getresponse()
        echo_body = response.read()
        check(response.status == 200 and echo_body == b"tls-plain-body",
              f"HTTPS MITM /echo mismatch: {response.status} {echo_body!r}")
    finally:
        client.close()
    check(https_seen["bodies"] and https_seen["bodies"][-1] == b"tls-plain-body",
          f"upstream did not see the decrypted POST body: {https_seen['bodies']}")
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{https_listener}/captures?category=https"
    )[1].get("total", 0) >= 2), "HTTPS captures were not recorded")
    status, https_caps = call(
        "GET", f"/api/transport/listeners/{https_listener}/captures"
              f"?category=https&limit=50")
    cap_items = https_caps.get("captures", [])
    ok_cap = next((item for item in cap_items
                   if item.get("method") == "GET" and item.get("path") == "/ok"), {})
    echo_cap = next((item for item in cap_items
                     if item.get("method") == "POST" and item.get("path") == "/echo"), {})
    expected_url = f"https://{expected_host}/ok"
    check(status == 200 and ok_cap.get("category") == "https" and
          ok_cap.get("scheme") == "https" and
          ok_cap.get("summary") == f"GET {expected_url}" and
          ok_cap.get("url") == expected_url and
          ok_cap.get("host") == expected_host and
          ok_cap.get("status") == 200 and
          https_caps.get("categories", {}).get("https", 0) >= 2,
          f"HTTPS GET capture fields wrong: {ok_cap} / {https_caps.get('categories')}")
    if ok_cap.get("id"):
        status, ok_detail = call(
            "GET", f"/api/transport/listeners/{https_listener}/captures/{ok_cap['id']}")
        ok_detail_cap = ok_detail.get("capture", {})
        check(status == 200 and
              ok_detail_cap.get("responseBody", {}).get("text") == "https-ok-body" and
              ok_detail_cap.get("requestHeaders") is not None,
              f"HTTPS GET capture detail wrong: {ok_detail_cap}")
    check(echo_cap.get("category") == "https" and
          echo_cap.get("summary") ==
          f"POST https://{expected_host}/echo" and
          echo_cap.get("status") == 200,
          f"HTTPS POST capture fields wrong: {echo_cap}")
    if echo_cap.get("id"):
        status, echo_detail = call(
            "GET", f"/api/transport/listeners/{https_listener}/captures/{echo_cap['id']}")
        echo_detail_cap = echo_detail.get("capture", {})
        check(status == 200 and
              echo_detail_cap.get("requestBody", {}).get("text") == "tls-plain-body" and
              echo_detail_cap.get("responseBody", {}).get("text") == "tls-plain-body",
              f"HTTPS POST capture bodies wrong: {echo_detail_cap}")

    status, https_traffic = call(
        "GET", f"/api/transport/listeners/{https_listener}/traffic?after=0")
    traffic_events = https_traffic.get("events", [])
    c2s_events = [item for item in traffic_events if item.get("direction") == "c2s"]
    s2c_events = [item for item in traffic_events if item.get("direction") == "s2c"]
    c2s_text = "".join(item.get("payload", {}).get("text", "") for item in c2s_events)
    s2c_text = "".join(item.get("payload", {}).get("text", "") for item in s2c_events)
    check(status == 200 and bool(c2s_events) and bool(s2c_events) and
          "GET /ok HTTP/1.1" in c2s_text and
          "POST /echo HTTP/1.1" in c2s_text and
          ("HTTP/1.1 200" in s2c_text or "HTTP/1.0 200" in s2c_text) and
          "https-ok-body" in s2c_text and
          all(bool(item.get("payload", {}).get("hex")) for item in traffic_events),
          f"HTTPS traffic was not decrypted plaintext: c2s={c2s_text!r} "
          f"s2c={s2c_text!r}")

    _, https_events_payload = call(
        "GET", f"/api/transport/listeners/{https_listener}/events?after=0&limit=100")
    tls_ready = next((item for item in https_events_payload.get("events", [])
                      if item.get("type") == "tls-ready"), {})
    check(bool(tls_ready) and
          str(tls_ready.get("version", "")).startswith("TLSv1") and
          "alpn" in tls_ready and "sni" in tls_ready,
          f"HTTPS tls-ready event missing or wrong: {tls_ready}")

    # Plaintext and binary clients fail the handshake without hurting the listener.
    for garbage in (b"GET / HTTP/1.1\r\nHost: bad\r\n\r\n",
                    bytes(range(16)), b"\x00\x01binary-garbage"):
        bad_client = socket.create_connection(("127.0.0.1", https_port), timeout=5)
        try:
            bad_client.sendall(garbage)
            bad_client.settimeout(2)
            try:
                bad_client.recv(1024)
            except OSError:
                pass
        finally:
            bad_client.close()
    try:
        binary_raw = socket.create_connection(("127.0.0.1", https_port), timeout=5)
        binary_tls = ssl._create_unverified_context().wrap_socket(
            binary_raw, server_hostname="localhost")
        binary_tls.sendall(b"\x00\x01\x02binary-not-http\xff")
        time.sleep(0.2)
        binary_tls.close()
    except OSError:
        pass
    check(wait_until(lambda: any(
        item.get("state") == "error" and
        ("tls" in str(item.get("error", "")).lower() or
         "handshake" in str(item.get("error", "")).lower())
        for item in call(
            "GET", f"/api/transport/listeners/{https_listener}/sessions"
        )[1].get("sessions", []))),
          "bad TLS clients did not record session error events")
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{https_listener}"
    )[1].get("listener", {}).get("state") == "listening"),
          "HTTPS listener left listening after bad clients")
    after = raw_https_request(
        https_port,
        b"GET /ok HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
    check(b"https-ok-body" in after,
          f"HTTPS listener stopped serving after bad clients: {after!r}")

    # Deleting the listener closes an active, idle keep-alive HTTPS session.
    live_client = http.client.HTTPSConnection(
        "127.0.0.1", https_port, context=ssl._create_unverified_context(), timeout=5)
    live_client.request("GET", "/ok", headers={"Host": expected_host})
    live_response = live_client.getresponse()
    live_response.read()
    status, deleted = call("DELETE", f"/api/transport/listeners/{https_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"HTTPS ephemeral listener delete failed: {deleted}")
    try:
        live_client.request("GET", "/ok", headers={"Host": expected_host})
        live_client.getresponse().read()
        live_failed = False
    except (OSError, http.client.HTTPException):
        live_failed = True
    finally:
        live_client.close()
    check(live_failed, "deleting the HTTPS listener left an active session open")

# 6b-1b. An upstream that rejects TLS fails the session without hurting the listener.
upstream_trap = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
upstream_trap.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
upstream_trap.bind(("127.0.0.1", 0))
upstream_trap.listen(8)
upstream_trap.settimeout(0.2)
upstream_trap_port = upstream_trap.getsockname()[1]
upstream_trap_stop = [False]


def upstream_trap_loop():
    while not upstream_trap_stop[0]:
        try:
            conn, _ = upstream_trap.accept()
        except socket.timeout:
            continue
        except OSError:
            break
        try:
            conn.sendall(b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n")
        except OSError:
            pass
        finally:
            conn.close()


threading.Thread(target=upstream_trap_loop, daemon=True).start()
upstream_tls_fail_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-https-upstream-tls-fail",
    "host": "127.0.0.1", "port": upstream_tls_fail_port,
    "forwardHost": "127.0.0.1", "forwardPort": upstream_trap_port,
    "intercept": "https", "sniff": True, "start": True,
})
upstream_tls_fail_listener = created.get("listener", "")
check(status == 200 and bool(upstream_tls_fail_listener),
      f"upstream TLS failure listener create failed: {created}")
if upstream_tls_fail_listener:
    check(wait_listener(upstream_tls_fail_listener),
          "upstream TLS failure listener did not start")
    try:
        failing_client = http.client.HTTPSConnection(
            "127.0.0.1", upstream_tls_fail_port,
            context=ssl._create_unverified_context(), timeout=5)
        failing_client.request("GET", "/ok", headers={"Host": "localhost"})
        failing_client.getresponse().read()
        failing_client.close()
    except (OSError, http.client.HTTPException):
        pass
    check(wait_until(lambda: any(
        item.get("state") == "error" and
        "upstream tls" in str(item.get("error", "")).lower()
        for item in call(
            "GET", f"/api/transport/listeners/{upstream_tls_fail_listener}/sessions"
        )[1].get("sessions", []))),
          "upstream TLS failure did not record an upstream tls error")
    _, upstream_fail_state = call(
        "GET", f"/api/transport/listeners/{upstream_tls_fail_listener}")
    check(upstream_fail_state.get("listener", {}).get("state") == "listening",
          f"listener left listening after upstream TLS failure: "
          f"{upstream_fail_state.get('listener')}")
    status, deleted = call(
        "DELETE", f"/api/transport/listeners/{upstream_tls_fail_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"upstream TLS failure listener delete failed: {deleted}")
upstream_trap_stop[0] = True
upstream_trap.close()

# 6b-2. Custom certPem/keyPem with certificate verification.
custom_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-https-custom", "host": "127.0.0.1",
    "port": custom_port, "forwardHost": "127.0.0.1",
    "forwardPort": https_upstream_port, "sniff": True,
    "intercept": "https", "certPem": https_cert_pem, "keyPem": https_key_pem,
    "start": True,
})
custom_listener = created.get("listener", "")
check(status == 200 and bool(custom_listener),
      f"custom certificate HTTPS listener create failed: {created}")
if custom_listener:
    check(wait_listener(custom_listener), "custom HTTPS listener did not start")
    _, custom_snapshot = call("GET", f"/api/transport/listeners/{custom_listener}")
    custom_text = json.dumps(custom_snapshot)
    check(custom_snapshot.get("listener", {}).get("hasCertKey") is True and
          "BEGIN CERTIFICATE" not in custom_text and
          "BEGIN PRIVATE KEY" not in custom_text and
          "certPem" not in custom_text and "keyPem" not in custom_text,
          f"custom certificate snapshot leaked or misreported cert state: "
          f"{custom_snapshot.get('listener')}")
    with opener.open(base + "/api/transport/listeners", timeout=5) as list_response:
        listener_list_text = list_response.read().decode("utf-8")
    check("BEGIN CERTIFICATE" not in listener_list_text and
          "BEGIN PRIVATE KEY" not in listener_list_text and
          "certPem" not in listener_list_text and
          "keyPem" not in listener_list_text,
          "listener list response leaked certificate material")
    verify_ctx = ssl.create_default_context(cafile=listener_cert)
    verified_reply = raw_https_request(
        custom_port,
        b"GET /ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
        context=verify_ctx, server_hostname="localhost")
    check(b"200" in verified_reply and b"https-ok-body" in verified_reply,
          f"verified HTTPS client did not receive the response: {verified_reply!r}")
    alpn_ctx = ssl._create_unverified_context()
    alpn_ctx.set_alpn_protocols(["h2", "http/1.1"])
    alpn_sock = alpn_ctx.wrap_socket(
        socket.create_connection(("127.0.0.1", custom_port), timeout=5),
        server_hostname="localhost")
    check(alpn_sock.selected_alpn_protocol() == "http/1.1",
          f"HTTPS interception selected the wrong ALPN: "
          f"{alpn_sock.selected_alpn_protocol()}")
    alpn_sock.close()
    h2_only_ctx = ssl._create_unverified_context()
    h2_only_ctx.set_alpn_protocols(["h2"])
    h2_only_sock = h2_only_ctx.wrap_socket(
        socket.create_connection(("127.0.0.1", custom_port), timeout=5),
        server_hostname="localhost")
    check(h2_only_sock.selected_alpn_protocol() is None,
          f"HTTPS interception negotiated h2: {h2_only_sock.selected_alpn_protocol()}")
    h2_only_sock.close()
    check(wait_until(lambda: call(
        "GET", f"/api/transport/listeners/{custom_listener}/captures?category=https"
    )[1].get("total", 0) >= 1), "custom certificate HTTPS capture missing")
    _, custom_events = call(
        "GET", f"/api/transport/listeners/{custom_listener}/events?after=0&limit=100")
    check(any(item.get("type") == "tls-ready" and item.get("sni") == "localhost"
              for item in custom_events.get("events", [])),
          f"tls-ready did not record the ClientHello SNI: "
          f"{custom_events.get('events', [])}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{custom_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"custom HTTPS listener delete failed: {deleted}")

# 6b-3. certId resolution, including an isolated child listener.
status, imported = call("POST", "/api/tls/certificates/import", {
    "name": "smoke-https-import", "certPem": https_cert_pem,
    "keyPem": https_key_pem,
})
imported_cert_id = imported.get("certificate", {}).get("id", "")
check(status == 200 and bool(imported_cert_id),
      f"certificate import failed: {status} {imported}")
if imported_cert_id:
    iso_https_port = pick_port()
    status, created = call("POST", "/api/transport/listeners", {
        "transport": "tcp", "name": "smoke-https-isolated", "host": "127.0.0.1",
        "port": iso_https_port, "forwardHost": "127.0.0.1",
        "forwardPort": https_upstream_port, "sniff": True,
        "intercept": "https", "certId": imported_cert_id,
        "isolated": True, "start": True,
    })
    iso_https_listener = created.get("listener", "")
    check(status == 200 and bool(iso_https_listener),
          f"isolated certId HTTPS listener create failed: {created}")
    if iso_https_listener:
        check(wait_listener(iso_https_listener),
              "isolated certId HTTPS listener did not start")
        _, iso_snapshot = call("GET", f"/api/transport/listeners/{iso_https_listener}")
        iso_state = iso_snapshot.get("listener", {})
        iso_pid = iso_state.get("pid", 0)
        check(iso_state.get("state") == "listening" and iso_pid > 0 and
              iso_state.get("hasCertKey") is True,
              f"isolated HTTPS snapshot wrong: {iso_state}")
        iso_ctx = ssl.create_default_context(cafile=listener_cert)
        iso_client = http.client.HTTPSConnection(
            "127.0.0.1", iso_https_port, context=iso_ctx, timeout=5)
        try:
            iso_client.request("GET", "/ok", headers={"Host": "localhost"})
            iso_response = iso_client.getresponse()
            iso_body = iso_response.read()
            check(iso_response.status == 200 and iso_body == b"https-ok-body",
                  f"isolated certId HTTPS response mismatch: "
                  f"{iso_response.status} {iso_body!r}")
        finally:
            iso_client.close()
        check(wait_until(lambda: call(
            "GET", f"/api/transport/listeners/{iso_https_listener}/captures"
                  f"?category=https"
        )[1].get("total", 0) >= 1),
            "isolated HTTPS capture was not visible via IPC")
        status, iso_caps = call(
            "GET", f"/api/transport/listeners/{iso_https_listener}/captures"
                  f"?category=https")
        iso_cap = iso_caps.get("captures", [{}])[0] if iso_caps.get("captures") else {}
        check(status == 200 and iso_cap.get("category") == "https" and
              iso_cap.get("scheme") == "https" and
              iso_cap.get("summary") == "GET https://localhost/ok" and
              iso_cap.get("status") == 200,
              f"isolated HTTPS capture fields wrong: {iso_caps}")
        status, iso_traffic = call(
            "GET", f"/api/transport/listeners/{iso_https_listener}/traffic?after=0")
        iso_directions = {item.get("direction")
                          for item in iso_traffic.get("events", [])}
        iso_c2s = "".join(item.get("payload", {}).get("text", "")
                          for item in iso_traffic.get("events", [])
                          if item.get("direction") == "c2s")
        check(status == 200 and {"c2s", "s2c"}.issubset(iso_directions) and
              "GET /ok HTTP/1.1" in iso_c2s,
              f"isolated HTTPS traffic was not plaintext via IPC: {iso_directions}")
        status, deleted = call("DELETE",
                               f"/api/transport/listeners/{iso_https_listener}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated HTTPS listener delete failed: {deleted}")
        if os.name == "posix" and iso_pid:
            reaped = False
            for _ in range(80):
                try:
                    os.kill(iso_pid, 0)
                except ProcessLookupError:
                    reaped = True
                    break
                except PermissionError:
                    pass
                time.sleep(0.1)
            check(reaped, f"isolated HTTPS child was not reaped: {iso_pid}")

# 6b-4. Mismatched certificate/private key fails at start; fixing restarts it.
mismatch_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-https-mismatch", "host": "127.0.0.1",
    "port": mismatch_port, "forwardHost": "127.0.0.1",
    "forwardPort": https_upstream_port, "intercept": "https",
    "certPem": https_cert_pem,
    "keyPem": open(upstream_key, "r", encoding="utf-8").read(),
    "start": False,
})
mismatch_listener = created.get("listener", "")
check(status == 200 and bool(mismatch_listener),
      f"mismatch HTTPS listener create failed: {created}")
if mismatch_listener:
    status, started = call(
        "POST", f"/api/transport/listeners/{mismatch_listener}/start")
    error_text = str(started.get("error", "")).lower()
    check(status == 400 and "certificate" in error_text and "key" in error_text,
          f"mismatch certificate start should fail clearly: {status} {started}")
    _, mismatch_state = call("GET", f"/api/transport/listeners/{mismatch_listener}")
    check(mismatch_state.get("listener", {}).get("state") == "error" and
          "certificate" in str(
              mismatch_state.get("listener", {}).get("error", "")).lower(),
          f"mismatch listener state wrong: {mismatch_state.get('listener')}")
    status, patched = call(
        "PATCH", f"/api/transport/listeners/{mismatch_listener}",
        {"certPem": https_cert_pem, "keyPem": https_key_pem})
    check(status == 200 and patched.get("ok") is True,
          f"PATCH certificate fix failed: {status} {patched}")
    status, started = call(
        "POST", f"/api/transport/listeners/{mismatch_listener}/start")
    check(status == 200 and started.get("ok") is True,
          f"fixed certificate listener did not start: {status} {started}")
    check(wait_listener(mismatch_listener),
          "fixed certificate listener is not listening")
    fixed_reply = raw_https_request(
        mismatch_port,
        b"GET /ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
        context=ssl.create_default_context(cafile=listener_cert),
        server_hostname="localhost")
    check(b"https-ok-body" in fixed_reply,
          f"fixed certificate listener did not proxy HTTPS: {fixed_reply!r}")
    status, deleted = call("DELETE",
                           f"/api/transport/listeners/{mismatch_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mismatch HTTPS listener delete failed: {deleted}")
if imported_cert_id:
    status, deleted_cert = call(
        "DELETE", f"/api/tls/certificates/{imported_cert_id}")
    check(status == 200 and deleted_cert.get("ok") is True,
          f"imported certificate delete failed: {status} {deleted_cert}")
    status, missing_cert = call(
        "GET", f"/api/tls/certificates/{imported_cert_id}")
    check(status == 404, f"deleted imported certificate still resolves: {status}")
https_server.shutdown()
https_server.server_close()

# ---------------------------------------------------------------------------
# 6c. MySQL protocol support (plain sniff, then mysql-tls in 6d).
# ---------------------------------------------------------------------------
MYSQL_CAP_PROTOCOL_41 = 0x00000200
MYSQL_CAP_SECURE_CONNECTION = 0x00008000
MYSQL_CAP_PLUGIN_AUTH = 0x00080000
MYSQL_CAP_SSL = 0x00000800
MYSQL_CAP_QUERY_ATTRIBUTES = 0x08000000
MYSQL_LEGACY_CLIENT_CAPS = (MYSQL_CAP_PROTOCOL_41 | MYSQL_CAP_SECURE_CONNECTION |
                            MYSQL_CAP_PLUGIN_AUTH)
MYSQL_CLIENT_CAPS = MYSQL_LEGACY_CLIENT_CAPS | MYSQL_CAP_QUERY_ATTRIBUTES
MYSQL_EOF = b"\xfe\x00\x00\x02\x00"


def mysql_lenenc_int(value):
    if value < 0xfb:
        return bytes([value])
    if value <= 0xffff:
        return b"\xfc" + value.to_bytes(2, "little")
    if value <= 0xffffff:
        return b"\xfd" + value.to_bytes(3, "little")
    return b"\xfe" + value.to_bytes(8, "little")


def mysql_lenenc_bytes(value):
    return mysql_lenenc_int(len(value)) + value


def mysql_packet(seq, payload):
    return (len(payload).to_bytes(3, "little") + bytes([seq & 0xff]) + payload)


def mysql_recv_exact(sock, size):
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError("mysql connection closed")
        data += chunk
    return data


def mysql_read_packet(sock):
    header = mysql_recv_exact(sock, 4)
    length = int.from_bytes(header[:3], "little")
    seq = header[3]
    payload = mysql_recv_exact(sock, length) if length else b""
    return seq, payload


def mysql_greeting(tls_capable=True):
    flags = MYSQL_CLIENT_CAPS | (MYSQL_CAP_SSL if tls_capable else 0)
    out = bytearray()
    out.append(0x0a)
    out += b"8.0.36-mock\x00"
    out += (42).to_bytes(4, "little")
    out += b"12345678"
    out.append(0)
    out += (flags & 0xffff).to_bytes(2, "little")
    out.append(0x21)
    out += (0x0002).to_bytes(2, "little")
    out += ((flags >> 16) & 0xffff).to_bytes(2, "little")
    out.append(21)
    out += b"\x00" * 10
    out += b"abcdefghijkl\x00"
    out += b"mysql_native_password\x00"
    return bytes(out)


def mysql_ssl_request(caps):
    out = bytearray()
    out += (caps | MYSQL_CAP_SSL).to_bytes(4, "little")
    out += (16 * 1024 * 1024).to_bytes(4, "little")
    out.append(0x21)
    out += b"\x00" * 23
    return bytes(out)


def mysql_handshake_response(caps):
    out = bytearray()
    out += (caps & ~MYSQL_CAP_SSL).to_bytes(4, "little")
    out += (16 * 1024 * 1024).to_bytes(4, "little")
    out.append(0x21)
    out += b"\x00" * 23
    out += b"root\x00"
    out += b"\x00"
    out += b"mysql_native_password\x00"
    return bytes(out)


def mysql_ok(affected=0, last_id=0, warnings=0):
    return (b"\x00" + mysql_lenenc_int(affected) + mysql_lenenc_int(last_id) +
            b"\x02\x00" + warnings.to_bytes(2, "little"))


def mysql_err(code, message):
    return (b"\xff" + code.to_bytes(2, "little") + b"#42000" +
            message.encode("utf-8"))


def mysql_coldef(name):
    encoded = name if isinstance(name, bytes) else name.encode("utf-8")
    return (mysql_lenenc_bytes(b"def") + mysql_lenenc_bytes(b"") +
            mysql_lenenc_bytes(b"") + mysql_lenenc_bytes(b"") +
            mysql_lenenc_bytes(encoded) + mysql_lenenc_bytes(encoded) +
            b"\x0c\x21\x00" + (255).to_bytes(4, "little") + b"\xfd\x00\x00\x00\x00\x00")


def mysql_row(values):
    return b"".join(mysql_lenenc_bytes(v if isinstance(v, bytes) else str(v).encode())
                    for v in values)


def mysql_parse_lenenc_int(data, pos):
    first = data[pos]
    if first < 0xfb:
        return first, pos + 1
    if first == 0xfc:
        return int.from_bytes(data[pos + 1:pos + 3], "little"), pos + 3
    if first == 0xfd:
        return int.from_bytes(data[pos + 1:pos + 4], "little"), pos + 4
    if first == 0xfe:
        return int.from_bytes(data[pos + 1:pos + 9], "little"), pos + 9
    return None, pos + 1


def mysql_parse_row(data):
    pos = 0
    values = []
    while pos < len(data):
        if data[pos] == 0xfb:
            values.append(None)
            pos += 1
            continue
        length, pos = mysql_parse_lenenc_int(data, pos)
        values.append(data[pos:pos + length].decode("utf-8", "replace"))
        pos += length
    return values


def mysql_parse_coldef_name(data):
    pos = 0
    name = ""
    for index in range(6):
        length, pos = mysql_parse_lenenc_int(data, pos)
        field = data[pos:pos + length]
        pos += length
        if index == 4:
            name = field.decode("utf-8", "replace")
    return name


def mysql_read_response(sock):
    seq, first = mysql_read_packet(sock)
    if not first:
        return {"kind": "empty"}
    if first[0] == 0x00:
        affected, pos = mysql_parse_lenenc_int(first, 1)
        last_id, pos = mysql_parse_lenenc_int(first, pos)
        warnings = int.from_bytes(first[pos + 2:pos + 4], "little") if len(first) >= pos + 4 else 0
        return {"kind": "ok", "affectedRows": affected, "lastInsertId": last_id,
                "warnings": warnings}
    if first[0] == 0xff:
        code = int.from_bytes(first[1:3], "little")
        pos = 3
        if len(first) > pos and first[pos:pos + 1] == b"#":
            pos += 6
        return {"kind": "err", "errorCode": code,
                "message": first[pos:].decode("utf-8", "replace")}
    column_count = first[0]
    columns = []
    for _ in range(column_count):
        _, payload = mysql_read_packet(sock)
        columns.append(mysql_parse_coldef_name(payload))
    _, terminator = mysql_read_packet(sock)
    rows = []
    while True:
        _, payload = mysql_read_packet(sock)
        if payload and payload[0] == 0xfe and len(payload) < 9:
            break
        rows.append(mysql_parse_row(payload))
    return {"kind": "result", "columns": columns, "rows": rows}


def mysql_send_query(sock, sql, seq=0, query_attributes=True):
    body = b"\x03"
    if query_attributes:
        body += mysql_lenenc_int(0) + mysql_lenenc_int(1)
    body += sql.encode("utf-8")
    sock.sendall(mysql_packet(seq, body))


def mysql_decode_query_body(body, client_caps):
    if not (client_caps & MYSQL_CAP_QUERY_ATTRIBUTES):
        return body
    if not body:
        raise ValueError("empty mysql query body")
    parameter_count, pos = mysql_parse_lenenc_int(body, 0)
    if parameter_count is None or pos >= len(body):
        raise ValueError("truncated mysql query attributes")
    parameter_set_count, pos = mysql_parse_lenenc_int(body, pos)
    if parameter_count != 0 or parameter_set_count != 1:
        raise ValueError(
            f"unsupported mock query attributes: {parameter_count}/"
            f"{parameter_set_count}")
    return body[pos:]


def mysql_login(sock, use_tls=False, ssl_context=None, server_hostname=None,
                tls_after_greeting=False, caps=MYSQL_CLIENT_CAPS):
    mseq, greeting = mysql_read_packet(sock)
    if not greeting or greeting[0] != 0x0a:
        raise RuntimeError(f"unexpected mysql greeting: {greeting!r}")
    if use_tls:
        sock.sendall(mysql_packet(mseq + 1, mysql_ssl_request(caps)))
        if tls_after_greeting:
            return sock
        sock = (ssl_context or ssl._create_unverified_context()).wrap_socket(
            sock, server_hostname=server_hostname)
        sock.sendall(mysql_packet(mseq + 2, mysql_handshake_response(caps)))
    else:
        sock.sendall(mysql_packet(mseq + 1, mysql_handshake_response(caps)))
    _, reply = mysql_read_packet(sock)
    if not reply or reply[0] != 0x00:
        raise RuntimeError(f"mysql auth failed: {reply!r}")
    return sock


class MockMysqlServer:
    def __init__(self, certfile=None, keyfile=None, tls_support=True):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.received = []
        self.tls_support = tls_support
        self.ssl_context = None
        if certfile and keyfile:
            self.ssl_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            self.ssl_context.load_cert_chain(certfile, keyfile)
        self.stopped = False
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def close(self):
        self.stopped = True
        try:
            self.sock.close()
        except OSError:
            pass

    def _accept_loop(self):
        while not self.stopped:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                break
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _handle(self, conn):
        try:
            conn.settimeout(10)
            conn.sendall(mysql_packet(0, mysql_greeting(self.tls_support and
                                                        self.ssl_context is not None)))
            seq, payload = mysql_read_packet(conn)
            client_caps = (int.from_bytes(payload[:4], "little")
                           if len(payload) >= 4 else 0)
            if len(payload) == 32 and (client_caps & MYSQL_CAP_SSL):
                if self.ssl_context is None:
                    return
                conn = self.ssl_context.wrap_socket(conn, server_side=True)
                seq, payload = mysql_read_packet(conn)
                client_caps = (int.from_bytes(payload[:4], "little")
                               if len(payload) >= 4 else 0)
            conn.sendall(mysql_packet((seq + 1) & 0xff, mysql_ok()))
            while not self.stopped:
                seq, payload = mysql_read_packet(conn)
                if not payload:
                    continue
                command = payload[0]
                body = payload[1:]
                next_seq = (seq + 1) & 0xff
                if command == 0x01:
                    break
                if command == 0x02:
                    self.received.append(("init_db", body.decode("utf-8", "replace")))
                    conn.sendall(mysql_packet(next_seq, mysql_ok()))
                    continue
                if command != 0x03:
                    conn.sendall(mysql_packet(next_seq, mysql_ok()))
                    continue
                body = mysql_decode_query_body(body, client_caps)
                sql = body.decode("utf-8", "replace")
                self.received.append(("query", sql))
                if sql == "SELECT 1":
                    cur = next_seq
                    conn.sendall(mysql_packet(cur, b"\x01"))
                    conn.sendall(mysql_packet((cur + 1) & 0xff, mysql_coldef(b"1")))
                    conn.sendall(mysql_packet((cur + 2) & 0xff, MYSQL_EOF))
                    conn.sendall(mysql_packet((cur + 3) & 0xff, mysql_row([b"1"])))
                    conn.sendall(mysql_packet((cur + 4) & 0xff, MYSQL_EOF))
                elif sql == "SELECT a, b":
                    cur = next_seq
                    conn.sendall(mysql_packet(cur, b"\x02"))
                    conn.sendall(mysql_packet((cur + 1) & 0xff, mysql_coldef(b"a")))
                    conn.sendall(mysql_packet((cur + 2) & 0xff, mysql_coldef(b"b")))
                    conn.sendall(mysql_packet((cur + 3) & 0xff, MYSQL_EOF))
                    conn.sendall(mysql_packet((cur + 4) & 0xff, mysql_row([b"1", b"2"])))
                    conn.sendall(mysql_packet((cur + 5) & 0xff, mysql_row([b"3", b"4"])))
                    conn.sendall(mysql_packet((cur + 6) & 0xff, MYSQL_EOF))
                elif sql == "SELECT bad":
                    conn.sendall(mysql_packet(next_seq, mysql_err(1064, "syntax error")))
                elif sql.upper().startswith("INSERT"):
                    conn.sendall(mysql_packet(
                        next_seq, mysql_ok(affected=2, last_id=7, warnings=1)))
                else:
                    conn.sendall(mysql_packet(next_seq, mysql_ok()))
        except (OSError, EOFError, ssl.SSLError, ValueError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


def traffic_bytes(events, direction):
    data = b""
    for item in events:
        if item.get("direction") != direction:
            continue
        payload = item.get("payload", {})
        try:
            data += bytes.fromhex(payload.get("hex", "").replace(" ", ""))
        except ValueError:
            pass
    return data


# 6c-1. Plain MySQL sniffing through a forwarding listener.
mysql_plain_server = MockMysqlServer(tls_support=False)
mysql_plain_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-plain", "host": "127.0.0.1",
    "port": mysql_plain_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_plain_server.port, "sniff": True, "start": True,
})
mysql_plain_listener = created.get("listener", "")
check(status == 200 and bool(mysql_plain_listener),
      f"plain MySQL listener create failed: {created}")
if mysql_plain_listener:
    check(wait_listener(mysql_plain_listener), "plain MySQL listener did not start")
    try:
        sock = mysql_login(socket.create_connection(("127.0.0.1", mysql_plain_port),
                                                    timeout=5))
        mysql_send_query(sock, "SELECT 1")
        rs = mysql_read_response(sock)
        check(rs.get("kind") == "result" and rs.get("rows") == [["1"]] and
              rs.get("columns") == ["1"],
              f"plain MySQL SELECT 1 response wrong: {rs}")
        mysql_send_query(sock, "INSERT INTO t VALUES (1), (2)")
        insert_reply = mysql_read_response(sock)
        check(insert_reply.get("kind") == "ok" and
              insert_reply.get("affectedRows") == 2,
              f"plain MySQL INSERT response wrong: {insert_reply}")
        mysql_send_query(sock, "SELECT bad")
        bad_reply = mysql_read_response(sock)
        check(bad_reply.get("kind") == "err" and
              bad_reply.get("errorCode") == 1064 and
              bad_reply.get("message") == "syntax error",
              f"plain MySQL ERR response wrong: {bad_reply}")
        sock.sendall(mysql_packet(0, b"\x02mydb"))
        init_reply = mysql_read_response(sock)
        check(init_reply.get("kind") == "ok", f"plain MySQL COM_INIT_DB failed: {init_reply}")
        sock.close()
        legacy_sock = mysql_login(
            socket.create_connection(("127.0.0.1", mysql_plain_port), timeout=5),
            caps=MYSQL_LEGACY_CLIENT_CAPS)
        mysql_send_query(legacy_sock, "SELECT legacy", query_attributes=False)
        legacy_reply = mysql_read_response(legacy_sock)
        check(legacy_reply.get("kind") == "ok",
              f"plain MySQL legacy query response wrong: {legacy_reply}")
        legacy_sock.close()
        check(wait_until(lambda: call(
            "GET", f"/api/transport/listeners/{mysql_plain_listener}/captures"
                  f"?category=plain-mysql"
        )[1].get("total", 0) >= 5),
            "plain MySQL captures were not recorded")
        status, plain_caps = call(
            "GET", f"/api/transport/listeners/{mysql_plain_listener}/captures"
                  f"?category=plain-mysql&limit=50")
        plain_items = plain_caps.get("captures", [])
        by_sql = {item.get("sql", ""): item for item in plain_items}
        select_cap = by_sql.get("SELECT 1", {})
        insert_cap = by_sql.get("INSERT INTO t VALUES (1), (2)", {})
        bad_cap = by_sql.get("SELECT bad", {})
        init_cap = by_sql.get("", {})
        legacy_cap = by_sql.get("SELECT legacy", {})
        check(status == 200 and plain_caps.get("categories", {}).get("plain-mysql", 0) >= 5 and
              plain_caps.get("categories", {}).get("mysql-tls", 0) == 0,
              f"plain MySQL categories wrong: {plain_caps.get('categories')}")
        check(not any(str(item.get("sql", "")).startswith("\x00\x01")
                      for item in plain_items),
              f"plain MySQL capture SQL kept query-attributes prefix: {plain_items}")
        check(select_cap.get("command") == "query" and select_cap.get("ok") is True and
              select_cap.get("rowCount") == 1 and select_cap.get("columnCount") == 1 and
              select_cap.get("summary") == "SELECT 1" and
              select_cap.get("columns") == ["1"],
              f"plain MySQL SELECT 1 capture wrong: {select_cap}")
        check(legacy_cap.get("command") == "query" and legacy_cap.get("ok") is True and
              legacy_cap.get("summary") == "SELECT legacy",
              f"plain MySQL legacy capture wrong: {legacy_cap}")
        check(insert_cap.get("ok") is True and insert_cap.get("affectedRows") == 2 and
              insert_cap.get("lastInsertId") == 7 and insert_cap.get("warnings") == 1,
              f"plain MySQL INSERT capture wrong: {insert_cap}")
        check(bad_cap.get("ok") is False and bad_cap.get("errorCode") == 1064 and
              bad_cap.get("errorMessage") == "syntax error",
              f"plain MySQL ERR capture wrong: {bad_cap}")
        check(init_cap.get("command") == "init_db" and init_cap.get("database") == "mydb" and
              init_cap.get("summary") == "USE mydb",
              f"plain MySQL init_db capture wrong: {init_cap}")
        check(("query", "SELECT 1") in mysql_plain_server.received and
              ("query", "SELECT bad") in mysql_plain_server.received,
              f"plain MySQL upstream did not see SQL: {mysql_plain_server.received}")
        if select_cap.get("id"):
            status, detail = call(
                "GET", f"/api/transport/listeners/{mysql_plain_listener}/captures/"
                      f"{select_cap['id']}")
            detail_cap = detail.get("capture", {})
            check(status == 200 and detail_cap.get("category") == "plain-mysql" and
                  detail_cap.get("sql") == "SELECT 1" and
                  detail_cap.get("command") == "query" and
                  detail_cap.get("rowCount") == 1 and
                  detail_cap.get("columnCount") == 1 and
                  detail_cap.get("columns") == ["1"] and
                  detail_cap.get("requestBytes", 0) > 0 and
                  detail_cap.get("responseBytes", 0) > 0 and
                  "durationMs" in detail_cap,
                  f"plain MySQL capture detail wrong: {detail_cap}")
            export_request = urllib.request.Request(
                base + f"/api/transport/listeners/{mysql_plain_listener}/captures/"
                       f"{select_cap['id']}/export?format=text")
            with opener.open(export_request, timeout=5) as export_response:
                export_text = export_response.read().decode("utf-8")
                check(export_response.status == 200 and
                      "sql: SELECT 1" in export_text and
                      "uvscope-capture-plain-mysql-" in
                      export_response.headers.get("Content-Disposition", ""),
                      f"plain MySQL text export wrong: {export_text!r}")
        status, search = call(
            "GET", f"/api/transport/listeners/{mysql_plain_listener}/captures"
                  f"?category=plain-mysql&q=syntax")
        check(status == 200 and search.get("total", 0) >= 1 and
              search["captures"][0].get("sql") == "SELECT bad",
              f"plain MySQL capture search failed: {search}")
        status, traffic = call(
            "GET", f"/api/transport/listeners/{mysql_plain_listener}/traffic?after=0")
        c2s_plain = traffic_bytes(traffic.get("events", []), "c2s")
        s2c_plain = traffic_bytes(traffic.get("events", []), "s2c")
        check(status == 200 and b"SELECT 1" in c2s_plain and
              b"syntax error" in s2c_plain,
              f"plain MySQL traffic missing plaintext: c2s={c2s_plain[:80]!r}")
    except Exception as error:
        check(False, f"plain MySQL listener test raised: {error!r}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{mysql_plain_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"plain MySQL listener delete failed: {deleted}")
mysql_plain_server.close()

# ---------------------------------------------------------------------------
# 6d. MySQL TLS interception (intercept="mysql-tls").
# ---------------------------------------------------------------------------
mysql_tls_upstream = MockMysqlServer(certfile=upstream_cert, keyfile=upstream_key,
                                     tls_support=True)

# 6d-1. Ephemeral certificate, full TLS MITM flow and captures/traffic.
mysql_tls_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls", "host": "127.0.0.1",
    "port": mysql_tls_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_tls_upstream.port, "sniff": True,
    "intercept": "mysql-tls", "start": True,
})
mysql_tls_listener = created.get("listener", "")
check(status == 200 and bool(mysql_tls_listener),
      f"mysql-tls listener create failed: {created}")
if mysql_tls_listener:
    check(wait_listener(mysql_tls_listener), "mysql-tls listener did not start")
    _, tls_snapshot = call("GET", f"/api/transport/listeners/{mysql_tls_listener}")
    tls_listener_state = tls_snapshot.get("listener", {})
    tls_snapshot_text = json.dumps(tls_snapshot)
    check(tls_listener_state.get("intercept") == "mysql-tls" and
          tls_listener_state.get("hasCertKey") is False and
          "BEGIN CERTIFICATE" not in tls_snapshot_text and
          "BEGIN PRIVATE KEY" not in tls_snapshot_text,
          f"ephemeral mysql-tls snapshot wrong: {tls_listener_state}")
    try:
        mysql_tls_upstream.received.clear()
        tls_sock = mysql_login(
            socket.create_connection(("127.0.0.1", mysql_tls_port), timeout=5),
            use_tls=True)
        mysql_send_query(tls_sock, "SELECT 1")
        tls_rs = mysql_read_response(tls_sock)
        check(tls_rs.get("kind") == "result" and tls_rs.get("rows") == [["1"]] and
              tls_rs.get("columns") == ["1"],
              f"mysql-tls SELECT 1 response wrong: {tls_rs}")
        mysql_send_query(tls_sock, "SELECT a, b")
        tls_multi = mysql_read_response(tls_sock)
        check(tls_multi.get("kind") == "result" and
              tls_multi.get("rows") == [["1", "2"], ["3", "4"]] and
              tls_multi.get("columns") == ["a", "b"],
              f"mysql-tls multi-column response wrong: {tls_multi}")
        mysql_send_query(tls_sock, "INSERT INTO t VALUES (1), (2)")
        tls_insert = mysql_read_response(tls_sock)
        check(tls_insert.get("kind") == "ok" and
              tls_insert.get("affectedRows") == 2 and
              tls_insert.get("lastInsertId") == 7,
              f"mysql-tls INSERT response wrong: {tls_insert}")
        mysql_send_query(tls_sock, "SELECT bad")
        tls_bad = mysql_read_response(tls_sock)
        check(tls_bad.get("kind") == "err" and
              tls_bad.get("errorCode") == 1064 and
              tls_bad.get("message") == "syntax error",
              f"mysql-tls ERR response wrong: {tls_bad}")
        tls_sock.sendall(mysql_packet(0, b"\x02otherdb"))
        tls_init = mysql_read_response(tls_sock)
        check(tls_init.get("kind") == "ok", f"mysql-tls COM_INIT_DB failed: {tls_init}")
        tls_sock.close()
        upstream_sql = [body for command, body in mysql_tls_upstream.received]
        expected_sql = ["SELECT 1", "SELECT a, b", "INSERT INTO t VALUES (1), (2)",
                        "SELECT bad"]
        check([sql for sql in upstream_sql if sql in expected_sql] == expected_sql,
              f"mysql-tls upstream SQL mismatch: {mysql_tls_upstream.received}")
        check(wait_until(lambda: call(
            "GET", f"/api/transport/listeners/{mysql_tls_listener}/captures"
                  f"?category=mysql-tls"
        )[1].get("total", 0) >= 5),
            "mysql-tls captures were not recorded")
        status, tls_caps = call(
            "GET", f"/api/transport/listeners/{mysql_tls_listener}/captures"
                  f"?category=mysql-tls&limit=50")
        tls_items = tls_caps.get("captures", [])
        tls_by_sql = {item.get("sql", ""): item for item in tls_items}
        tls_select = tls_by_sql.get("SELECT 1", {})
        tls_select_multi = tls_by_sql.get("SELECT a, b", {})
        tls_insert_cap = tls_by_sql.get("INSERT INTO t VALUES (1), (2)", {})
        tls_bad_cap = tls_by_sql.get("SELECT bad", {})
        tls_init_cap = tls_by_sql.get("", {})
        check(status == 200 and
              tls_caps.get("categories", {}).get("mysql-tls", 0) >= 5 and
              tls_caps.get("categories", {}).get("plain-mysql", 0) == 0,
              f"mysql-tls categories wrong: {tls_caps.get('categories')}")
        check(not any(str(item.get("sql", "")).startswith("\x00\x01")
                      for item in tls_items),
              f"mysql-tls capture SQL kept query-attributes prefix: {tls_items}")
        check(tls_select.get("category") == "mysql-tls" and
              tls_select.get("command") == "query" and
              tls_select.get("ok") is True and
              tls_select.get("rowCount") == 1 and
              tls_select.get("columnCount") == 1 and
              tls_select.get("columns") == ["1"] and
              tls_select.get("summary") == "SELECT 1",
              f"mysql-tls SELECT 1 capture wrong: {tls_select}")
        check(tls_select_multi.get("ok") is True and
              tls_select_multi.get("rowCount") == 2 and
              tls_select_multi.get("columnCount") == 2 and
              tls_select_multi.get("columns") == ["a", "b"],
              f"mysql-tls multi capture wrong: {tls_select_multi}")
        check(tls_insert_cap.get("ok") is True and
              tls_insert_cap.get("affectedRows") == 2 and
              tls_insert_cap.get("lastInsertId") == 7 and
              tls_insert_cap.get("warnings") == 1,
              f"mysql-tls INSERT capture wrong: {tls_insert_cap}")
        check(tls_bad_cap.get("ok") is False and
              tls_bad_cap.get("errorCode") == 1064 and
              tls_bad_cap.get("errorMessage") == "syntax error",
              f"mysql-tls ERR capture wrong: {tls_bad_cap}")
        check(tls_init_cap.get("command") == "init_db" and
              tls_init_cap.get("database") == "otherdb" and
              tls_init_cap.get("summary") == "USE otherdb",
              f"mysql-tls init_db capture wrong: {tls_init_cap}")
        if tls_select.get("id"):
            status, tls_detail = call(
                "GET", f"/api/transport/listeners/{mysql_tls_listener}/captures/"
                      f"{tls_select['id']}")
            tls_detail_cap = tls_detail.get("capture", {})
            check(status == 200 and tls_detail_cap.get("category") == "mysql-tls" and
                  tls_detail_cap.get("sql") == "SELECT 1" and
                  tls_detail_cap.get("command") == "query" and
                  tls_detail_cap.get("ok") is True and
                  tls_detail_cap.get("rowCount") == 1 and
                  tls_detail_cap.get("columnCount") == 1 and
                  tls_detail_cap.get("columns") == ["1"] and
                  tls_detail_cap.get("requestBytes", 0) > 0 and
                  tls_detail_cap.get("responseBytes", 0) > 0 and
                  "durationMs" in tls_detail_cap,
                  f"mysql-tls capture detail wrong: {tls_detail_cap}")
            export_req = urllib.request.Request(
                base + f"/api/transport/listeners/{mysql_tls_listener}/captures/"
                       f"{tls_select['id']}/export?format=json")
            with opener.open(export_req, timeout=5) as export_resp:
                exported = json.loads(export_resp.read())
                check(export_resp.status == 200 and
                      exported.get("sql") == "SELECT 1" and
                      "uvscope-capture-mysql-tls-" in
                      export_resp.headers.get("Content-Disposition", ""),
                      f"mysql-tls JSON export wrong: {exported}")
        status, tls_search = call(
            "GET", f"/api/transport/listeners/{mysql_tls_listener}/captures"
                  f"?category=mysql-tls&q=syntax")
        check(status == 200 and tls_search.get("total", 0) >= 1 and
              tls_search["captures"][0].get("sql") == "SELECT bad",
              f"mysql-tls capture search failed: {tls_search}")
        status, tls_traffic = call(
            "GET", f"/api/transport/listeners/{mysql_tls_listener}/traffic?after=0")
        tls_events = tls_traffic.get("events", [])
        tls_c2s = traffic_bytes(tls_events, "c2s")
        tls_s2c = traffic_bytes(tls_events, "s2c")
        check(status == 200 and b"SELECT 1" in tls_c2s and
              b"INSERT INTO t VALUES (1), (2)" in tls_c2s and
              b"syntax error" in tls_s2c and b"8.0.36-mock" in tls_s2c,
              f"mysql-tls traffic is not decrypted plaintext: "
              f"c2s={tls_c2s[:120]!r} s2c={tls_s2c[:120]!r}")
        check(b"\x16\x03\x01" not in tls_c2s and b"\x16\x03\x01" not in tls_s2c,
              "mysql-tls traffic leaked TLS ciphertext")
        _, tls_events_payload = call(
            "GET", f"/api/transport/listeners/{mysql_tls_listener}/events?after=0&limit=200")
        tls_ready_event = next(
            (item for item in tls_events_payload.get("events", [])
             if item.get("type") == "tls-ready"), {})
        check(bool(tls_ready_event) and
              str(tls_ready_event.get("version", "")).startswith("TLSv1") and
              "alpn" in tls_ready_event and "sni" in tls_ready_event and
              bool(tls_ready_event.get("sessionId")),
              f"mysql-tls tls-ready event wrong: {tls_ready_event}")
    except Exception as error:
        check(False, f"mysql-tls listener test raised: {error!r}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{mysql_tls_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mysql-tls listener delete failed: {deleted}")

# 6d-2. Non-SSLRequest client falls back to plaintext MySQL (plain-mysql).
mysql_fallback_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls-fallback", "host": "127.0.0.1",
    "port": mysql_fallback_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_tls_upstream.port, "sniff": True,
    "intercept": "mysql-tls", "start": True,
})
mysql_fallback_listener = created.get("listener", "")
check(status == 200 and bool(mysql_fallback_listener),
      f"mysql-tls fallback listener create failed: {created}")
if mysql_fallback_listener:
    check(wait_listener(mysql_fallback_listener),
          "mysql-tls fallback listener did not start")
    try:
        plain_sock = mysql_login(
            socket.create_connection(("127.0.0.1", mysql_fallback_port), timeout=5),
            use_tls=False)
        mysql_send_query(plain_sock, "SELECT 1")
        plain_rs = mysql_read_response(plain_sock)
        check(plain_rs.get("kind") == "result" and plain_rs.get("rows") == [["1"]],
              f"mysql-tls plaintext fallback response wrong: {plain_rs}")
        plain_sock.close()
        check(wait_until(lambda: call(
            "GET", f"/api/transport/listeners/{mysql_fallback_listener}/captures"
                  f"?category=plain-mysql"
        )[1].get("total", 0) >= 1),
            "mysql-tls plaintext fallback capture missing")
        _, fallback_caps = call(
            "GET", f"/api/transport/listeners/{mysql_fallback_listener}/captures")
        check(fallback_caps.get("categories", {}).get("plain-mysql", 0) >= 1 and
              fallback_caps.get("categories", {}).get("mysql-tls", 0) == 0,
              f"mysql-tls fallback categories wrong: "
              f"{fallback_caps.get('categories')}")
    except Exception as error:
        check(False, f"mysql-tls fallback test raised: {error!r}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{mysql_fallback_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mysql-tls fallback listener delete failed: {deleted}")

# 6d-3. Custom certPem/keyPem verified by the client, plus certId + isolated.
mysql_custom_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls-custom", "host": "127.0.0.1",
    "port": mysql_custom_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_tls_upstream.port, "sniff": True,
    "intercept": "mysql-tls", "certPem": https_cert_pem,
    "keyPem": https_key_pem, "start": True,
})
mysql_custom_listener = created.get("listener", "")
check(status == 200 and bool(mysql_custom_listener),
      f"custom certificate mysql-tls listener create failed: {created}")
if mysql_custom_listener:
    check(wait_listener(mysql_custom_listener),
          "custom certificate mysql-tls listener did not start")
    _, custom_mysql_snapshot = call(
        "GET", f"/api/transport/listeners/{mysql_custom_listener}")
    custom_mysql_text = json.dumps(custom_mysql_snapshot)
    check(custom_mysql_snapshot.get("listener", {}).get("hasCertKey") is True and
          "BEGIN CERTIFICATE" not in custom_mysql_text and
          "BEGIN PRIVATE KEY" not in custom_mysql_text and
          "certPem" not in custom_mysql_text and "keyPem" not in custom_mysql_text,
          f"custom mysql-tls snapshot leaked cert state: "
          f"{custom_mysql_snapshot.get('listener')}")
    try:
        verify_mysql_ctx = ssl.create_default_context(cafile=listener_cert)
        custom_sock = mysql_login(
            socket.create_connection(("127.0.0.1", mysql_custom_port), timeout=5),
            use_tls=True, ssl_context=verify_mysql_ctx,
            server_hostname="localhost")
        mysql_send_query(custom_sock, "SELECT 1")
        custom_rs = mysql_read_response(custom_sock)
        check(custom_rs.get("kind") == "result" and custom_rs.get("rows") == [["1"]],
              f"verified mysql-tls client response wrong: {custom_rs}")
        custom_sock.close()
        check(wait_until(lambda: call(
            "GET", f"/api/transport/listeners/{mysql_custom_listener}/captures"
                  f"?category=mysql-tls"
        )[1].get("total", 0) >= 1),
            "custom certificate mysql-tls capture missing")
    except Exception as error:
        check(False, f"custom certificate mysql-tls test raised: {error!r}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{mysql_custom_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"custom mysql-tls listener delete failed: {deleted}")

status, imported = call("POST", "/api/tls/certificates/import", {
    "name": "smoke-mysql-import", "certPem": https_cert_pem,
    "keyPem": https_key_pem,
})
mysql_imported_cert_id = imported.get("certificate", {}).get("id", "")
check(status == 200 and bool(mysql_imported_cert_id),
      f"mysql certificate import failed: {status} {imported}")
if mysql_imported_cert_id:
    iso_mysql_port = pick_port()
    status, created = call("POST", "/api/transport/listeners", {
        "transport": "tcp", "name": "smoke-mysql-tls-isolated",
        "host": "127.0.0.1", "port": iso_mysql_port,
        "forwardHost": "127.0.0.1", "forwardPort": mysql_tls_upstream.port,
        "sniff": True, "intercept": "mysql-tls",
        "certId": mysql_imported_cert_id, "isolated": True, "start": True,
    })
    iso_mysql_listener = created.get("listener", "")
    check(status == 200 and bool(iso_mysql_listener),
          f"isolated mysql-tls listener create failed: {created}")
    if iso_mysql_listener:
        check(wait_listener(iso_mysql_listener),
              "isolated mysql-tls listener did not start")
        _, iso_mysql_snapshot = call(
            "GET", f"/api/transport/listeners/{iso_mysql_listener}")
        iso_mysql_state = iso_mysql_snapshot.get("listener", {})
        iso_mysql_pid = iso_mysql_state.get("pid", 0)
        check(iso_mysql_state.get("state") == "listening" and
              iso_mysql_pid > 0 and iso_mysql_state.get("isolated") is True and
              iso_mysql_state.get("hasCertKey") is True,
              f"isolated mysql-tls snapshot wrong: {iso_mysql_state}")
        try:
            iso_verify_ctx = ssl.create_default_context(cafile=listener_cert)
            iso_mysql_sock = mysql_login(
                socket.create_connection(("127.0.0.1", iso_mysql_port), timeout=5),
                use_tls=True, ssl_context=iso_verify_ctx,
                server_hostname="localhost")
            mysql_send_query(iso_mysql_sock, "SELECT 1")
            iso_mysql_rs = mysql_read_response(iso_mysql_sock)
            check(iso_mysql_rs.get("kind") == "result" and
                  iso_mysql_rs.get("rows") == [["1"]],
                  f"isolated mysql-tls query failed: {iso_mysql_rs}")
            iso_mysql_sock.close()
            check(wait_until(lambda: call(
                "GET", f"/api/transport/listeners/{iso_mysql_listener}/captures"
                      f"?category=mysql-tls"
            )[1].get("total", 0) >= 1),
                "isolated mysql-tls capture was not visible via IPC")
            status, iso_mysql_caps = call(
                "GET", f"/api/transport/listeners/{iso_mysql_listener}/captures"
                      f"?category=mysql-tls")
            iso_mysql_cap = (iso_mysql_caps.get("captures") or [{}])[0]
            check(status == 200 and iso_mysql_cap.get("category") == "mysql-tls" and
                  iso_mysql_cap.get("sql") == "SELECT 1" and
                  iso_mysql_cap.get("ok") is True and
                  iso_mysql_cap.get("rowCount") == 1,
                  f"isolated mysql-tls capture fields wrong: {iso_mysql_caps}")
            status, iso_mysql_traffic = call(
                "GET", f"/api/transport/listeners/{iso_mysql_listener}/traffic?after=0")
            iso_mysql_c2s = traffic_bytes(iso_mysql_traffic.get("events", []), "c2s")
            check(status == 200 and b"SELECT 1" in iso_mysql_c2s,
                  f"isolated mysql-tls traffic is not plaintext over IPC: "
                  f"{iso_mysql_c2s[:80]!r}")
        except Exception as error:
            check(False, f"isolated mysql-tls test raised: {error!r}")
        status, deleted = call(
            "DELETE", f"/api/transport/listeners/{iso_mysql_listener}")
        check(status == 200 and deleted.get("ok") is True,
              f"isolated mysql-tls listener delete failed: {deleted}")
        if os.name == "posix" and iso_mysql_pid:
            reaped = False
            for _ in range(80):
                try:
                    os.kill(iso_mysql_pid, 0)
                except ProcessLookupError:
                    reaped = True
                    break
                except PermissionError:
                    pass
                time.sleep(0.1)
            check(reaped, f"isolated mysql-tls child was not reaped: {iso_mysql_pid}")
    status, deleted_cert = call(
        "DELETE", f"/api/tls/certificates/{mysql_imported_cert_id}")
    check(status == 200 and deleted_cert.get("ok") is True,
          f"mysql imported certificate delete failed: {status} {deleted_cert}")

# 6d-4. Error paths: mismatched cert/key, garbage clients, upstream TLS failure.
mysql_bad_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls-mismatch", "host": "127.0.0.1",
    "port": mysql_bad_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_tls_upstream.port, "intercept": "mysql-tls",
    "certPem": https_cert_pem,
    "keyPem": open(upstream_key, "r", encoding="utf-8").read(),
    "start": False,
})
mysql_mismatch_listener = created.get("listener", "")
check(status == 200 and bool(mysql_mismatch_listener),
      f"mismatch mysql-tls listener create failed: {created}")
if mysql_mismatch_listener:
    status, started = call(
        "POST", f"/api/transport/listeners/{mysql_mismatch_listener}/start")
    error_text = str(started.get("error", "")).lower()
    check(status == 400 and "certificate" in error_text and "key" in error_text,
          f"mismatch mysql-tls start should fail clearly: {status} {started}")
    _, mismatch_state = call(
        "GET", f"/api/transport/listeners/{mysql_mismatch_listener}")
    check(mismatch_state.get("listener", {}).get("state") == "error" and
          "certificate" in str(
              mismatch_state.get("listener", {}).get("error", "")).lower(),
          f"mismatch mysql-tls state wrong: {mismatch_state.get('listener')}")
    status, deleted = call(
        "DELETE", f"/api/transport/listeners/{mysql_mismatch_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mismatch mysql-tls listener delete failed: {deleted}")

mysql_garbage_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls-garbage", "host": "127.0.0.1",
    "port": mysql_garbage_port, "forwardHost": "127.0.0.1",
    "forwardPort": mysql_tls_upstream.port, "sniff": True,
    "intercept": "mysql-tls", "start": True,
})
mysql_garbage_listener = created.get("listener", "")
check(status == 200 and bool(mysql_garbage_listener),
      f"mysql-tls garbage listener create failed: {created}")
if mysql_garbage_listener:
    check(wait_listener(mysql_garbage_listener),
          "mysql-tls garbage listener did not start")
    try:
        bad1 = socket.create_connection(("127.0.0.1", mysql_garbage_port), timeout=5)
        try:
            mysql_read_packet(bad1)
        except (EOFError, OSError):
            pass
        bad1.sendall(b"\xff\xff\xff\x00garbage")
        time.sleep(0.2)
        bad1.close()
        bad2 = socket.create_connection(("127.0.0.1", mysql_garbage_port), timeout=5)
        bad2.sendall(b"\x16\x03\x01\x00\x05hello")
        time.sleep(0.2)
        bad2.close()
        # Direct TLS without SSLRequest is rejected explicitly.
        check(wait_until(lambda: any(
            "tls before" in str(item.get("error", "")).lower() or
            "invalid mysql" in str(item.get("error", "")).lower()
            for item in call(
                "GET", f"/api/transport/listeners/{mysql_garbage_listener}/sessions"
            )[1].get("sessions", []))),
            "garbage mysql clients did not record a session error")
        _, garbage_state = call(
            "GET", f"/api/transport/listeners/{mysql_garbage_listener}")
        check(garbage_state.get("listener", {}).get("state") == "listening",
              f"mysql-tls listener left listening after garbage: "
              f"{garbage_state.get('listener')}")
        good_sock = mysql_login(
            socket.create_connection(("127.0.0.1", mysql_garbage_port), timeout=5),
            use_tls=True)
        mysql_send_query(good_sock, "SELECT 1")
        good_rs = mysql_read_response(good_sock)
        check(good_rs.get("kind") == "result" and good_rs.get("rows") == [["1"]],
              f"mysql-tls listener did not recover after garbage: {good_rs}")
        good_sock.close()
    except Exception as error:
        check(False, f"mysql-tls garbage client test raised: {error!r}")
    status, deleted = call("DELETE", f"/api/transport/listeners/{mysql_garbage_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mysql-tls garbage listener delete failed: {deleted}")

mysql_no_tls_upstream = MockMysqlServer(tls_support=False)
mysql_tls_fail_port = pick_port()
status, created = call("POST", "/api/transport/listeners", {
    "transport": "tcp", "name": "smoke-mysql-tls-upstream-fail",
    "host": "127.0.0.1", "port": mysql_tls_fail_port,
    "forwardHost": "127.0.0.1", "forwardPort": mysql_no_tls_upstream.port,
    "intercept": "mysql-tls", "sniff": True, "start": True,
})
mysql_tls_fail_listener = created.get("listener", "")
check(status == 200 and bool(mysql_tls_fail_listener),
      f"mysql-tls upstream failure listener create failed: {created}")
if mysql_tls_fail_listener:
    check(wait_listener(mysql_tls_fail_listener),
          "mysql-tls upstream failure listener did not start")
    try:
        fail_sock = socket.create_connection(
            ("127.0.0.1", mysql_tls_fail_port), timeout=5)
        try:
            mysql_login(fail_sock, use_tls=True)
        except (OSError, EOFError, ssl.SSLError, RuntimeError):
            pass
        try:
            fail_sock.close()
        except OSError:
            pass
    except OSError:
        pass
    check(wait_until(lambda: any(
        item.get("state") == "error" and
        "tls" in str(item.get("error", "")).lower()
        for item in call(
            "GET", f"/api/transport/listeners/{mysql_tls_fail_listener}/sessions"
        )[1].get("sessions", []))),
        "upstream TLS failure did not record a mysql tls error")
    _, mysql_fail_state = call(
        "GET", f"/api/transport/listeners/{mysql_tls_fail_listener}")
    check(mysql_fail_state.get("listener", {}).get("state") == "listening",
          f"mysql-tls listener left listening after upstream TLS failure: "
          f"{mysql_fail_state.get('listener')}")
    status, deleted = call(
        "DELETE", f"/api/transport/listeners/{mysql_tls_fail_listener}")
    check(status == 200 and deleted.get("ok") is True,
          f"mysql-tls upstream failure listener delete failed: {deleted}")
mysql_no_tls_upstream.close()
mysql_tls_upstream.close()

forward_server.shutdown()
forward_server.server_close()
alt_server.shutdown()
alt_server.server_close()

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

        # An http upstream is not implemented yet; the CONNECT must fail instead
        # of falling back to a direct dial.
        status, _ = call("PUT", "/api/routing/rules", {
            "rules": [{
                "groupId": smoke_group, "action": "proxy",
                "proxy": {"protocol": "http", "host": "127.0.0.1",
                          "port": upstream.port},
            }],
            "default": {"action": "direct"},
        })
        check(status == 200, "an http upstream rule was rejected")
        try:
            socks5_connect(route_port, "127.0.0.1", int(os.environ["TCP_PORT"]))
            check(False, "an http upstream fell back to a direct dial")
        except RuntimeError:
            pass
        except OSError as error:
            check(False, f"unexpected error for an http upstream: {error}")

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
