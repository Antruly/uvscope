#!/usr/bin/env bash
# Linux transparent-capture smoke test.
#
# Topology (two network namespaces, so uvscope's own outbound is never seen by
# the redirect and no uid exclusion is needed):
#
#   ns A (this script)                     ns B
#   10.9.9.1 dummy  <- target server       veth 10.9.9.3
#   10.9.9.2 veth0  <--------------------> veth1
#   helper + nft redirect + curl           uvscope (web + SOCKS5)
#
# curl (in A) connects to 10.9.9.1:18892; the nft redirect sends it to the
# helper's relay; the helper tunnels through uvscope (B), which dials the
# target back in A over the veth pair. The target is only reachable through the
# tunnel when the session shows up in uvscope.
#
# Needs root (nft, veth, netns). Locally: unshare -rn bash scripts/transparent-smoke.sh BIN HELPER
set -euo pipefail

BIN="${1:-./build/uvscope}"
HELPER="${2:-./build/uvscope-transparent}"
PORT="${3:-18890}"
SOCKS="${4:-18891}"
TARGET_PORT="${5:-18892}"

if [[ "$(id -u)" != "0" ]]; then
  echo "transparent-smoke: needs root (or run under 'unshare -rn')" >&2
  exit 1
fi

if ! command -v nft >/dev/null 2>&1; then
  apt-get update -qq && apt-get install -y -qq nftables >/dev/null
fi

TMP="$(mktemp -d /tmp/uvscope-transparent.XXXXXX)"
BPID=""
UVPID=""
HPID=""
TPID=""
cleanup() {
  set +e
  [[ -n "${HPID}" ]] && kill "${HPID}" 2>/dev/null
  [[ -n "${UVPID}" ]] && kill "${UVPID}" 2>/dev/null
  [[ -n "${TPID}" ]] && kill "${TPID}" 2>/dev/null
  [[ -n "${BPID}" ]] && kill "${BPID}" 2>/dev/null
  nft delete table ip uvscope_transparent 2>/dev/null
  ip link del veth0 2>/dev/null
  ip link del dummy0 2>/dev/null
  rm -rf "${TMP}"
}
trap cleanup EXIT

ip link set lo up
ip link add dummy0 type dummy
# /32 only: a /24 here would claim the veth subnet and black-hole 10.9.9.3.
ip addr add 10.9.9.1/32 dev dummy0
ip link set dummy0 up
ip link add veth0 type veth peer name veth1
ip addr add 10.9.9.2/24 dev veth0
ip link set veth0 up

unshare -n sleep 300 &
BPID=$!
sleep 0.5
ip link set veth1 netns "${BPID}"
nsenter -t "${BPID}" -n ip link set lo up
nsenter -t "${BPID}" -n ip link set veth1 up
nsenter -t "${BPID}" -n ip addr add 10.9.9.3/24 dev veth1

mkdir -p "${TMP}/data"
# uvscope lives in ns B; its web API and SOCKS5 server are reached over veth.
nsenter -t "${BPID}" -n env UVSCOPE_DATA_DIR="${TMP}/data" "${BIN}" \
  --host 0.0.0.0 --port "${PORT}" >"${TMP}/uvscope.log" 2>&1 &
UVPID=$!
for _ in $(seq 1 80); do
  if curl -fsS --max-time 1 "http://10.9.9.3:${PORT}/api/health" >/dev/null 2>&1; then
    break
  fi
  sleep 0.1
done
CJ="${TMP}/cookies"
curl -fsS --max-time 10 -c "${CJ}" -X POST "http://10.9.9.3:${PORT}/api/setup/init" \
  -H 'content-type: application/json' \
  -d '{"username":"admin","password":"admin-password-1"}' >/dev/null
curl -fsS --max-time 10 -b "${CJ}" -c "${CJ}" -X POST "http://10.9.9.3:${PORT}/api/auth/login" \
  -H 'content-type: application/json' \
  -d '{"username":"admin","password":"admin-password-1"}' >/dev/null
SERVER=$(curl -fsS --max-time 10 -b "${CJ}" -X POST "http://10.9.9.3:${PORT}/api/socks5/servers" \
  -H 'content-type: application/json' \
  -d "{\"name\":\"transparent\",\"host\":\"0.0.0.0\",\"port\":${SOCKS},\"start\":true}" |
  python3 -c 'import json,sys; print(json.load(sys.stdin).get("server",""))')
[[ -n "${SERVER}" ]] || { echo "could not create the SOCKS5 server" >&2; exit 1; }
for _ in $(seq 1 50); do
  STATE=$(curl -fsS --max-time 5 -b "${CJ}" "http://10.9.9.3:${PORT}/api/socks5/servers/${SERVER}" |
    python3 -c 'import json,sys; print(json.load(sys.stdin).get("server",{}).get("state",""))')
  [[ "${STATE}" == "listening" ]] && break
  sleep 0.1
done

python3 -m http.server "${TARGET_PORT}" --bind 10.9.9.1 >"${TMP}/target.log" 2>&1 &
TPID=$!
sleep 0.5

"${HELPER}" --run --socks5 "10.9.9.3:${SOCKS}" --target 10.9.9.1/32 \
  >"${TMP}/helper.log" 2>&1 &
HPID=$!
sleep 1

CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 10 \
  "http://10.9.9.1:${TARGET_PORT}/")
if [[ "${CODE}" != "200" ]]; then
  echo "transparent-smoke: request through the proxy returned ${CODE}" >&2
  cat "${TMP}/helper.log" >&2 || true
  exit 1
fi
SESSIONS=$(curl -fsS --max-time 10 -b "${CJ}" \
  "http://10.9.9.3:${PORT}/api/socks5/servers/${SERVER}/sessions")
if ! printf '%s' "${SESSIONS}" | grep -q "10.9.9.1:${TARGET_PORT}"; then
  echo "transparent-smoke: uvscope did not record the tunneled target" >&2
  printf '%s\n' "${SESSIONS}" >&2
  cat "${TMP}/helper.log" >&2 || true
  exit 1
fi

# Stopping the helper removes the nftables table: the same request now goes
# direct and must still succeed without adding a session.
kill -TERM "${HPID}"
wait "${HPID}" 2>/dev/null || true
HPID=""
sleep 0.5
BEFORE=$(printf '%s' "${SESSIONS}" | grep -o "10.9.9.1:${TARGET_PORT}" | wc -l)
CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 10 \
  "http://10.9.9.1:${TARGET_PORT}/")
[[ "${CODE}" == "200" ]] || { echo "transparent-smoke: direct request failed after cleanup" >&2; exit 1; }
AFTER_SESSIONS=$(curl -fsS --max-time 10 -b "${CJ}" \
  "http://10.9.9.3:${PORT}/api/socks5/servers/${SERVER}/sessions")
AFTER=$(printf '%s' "${AFTER_SESSIONS}" | grep -o "10.9.9.1:${TARGET_PORT}" | wc -l)
if [[ "${AFTER}" != "${BEFORE}" ]]; then
  echo "transparent-smoke: a session was created after the redirect was removed" >&2
  exit 1
fi

echo "transparent smoke OK (nftables redirect, SO_ORIGINAL_DST, SOCKS5 tunnel)"
