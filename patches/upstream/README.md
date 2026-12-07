# Upstream patches

No patch is currently carried. Everything uvscope needed locally has been released upstream:

| Retired patch | Fixed upstream in |
| --- | --- |
| `0001-tls-sni.patch` | v1.8.1 |
| `0002-sync-io-timeouts.patch` | v1.8.1 |
| `0003-install-complete.patch` | v1.8.1 |
| `0004-socks5-proxy-stage.patch` | v1.8.2 (PR #42) |
| `0005-ws-client-handshake-headers.patch` | v1.12.1 (PR #119) |

uvscope builds against the release SDK (`scripts/build-libuvcpp.sh` clones `v1.12.1`), and CMake
rejects any SDK older than 1.12.1. See
[`docs/LIBUVCPP_UPSTREAM.zh-CN.md`](../../docs/LIBUVCPP_UPSTREAM.zh-CN.md) for the original
reproduction notes.

If a future upstream fix must be carried locally, put a minimal patch in this directory, apply it
from `scripts/build-libuvcpp.sh`, and record the failure and verification alongside it.
