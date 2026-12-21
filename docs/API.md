# HTTP API

This document describes the uvscope **1.x** HTTP API. Event payloads and their compatibility
policy are in [Event schema](EVENTS.md); extension points are in
[Extending uvscope](EXTENDING.md); deployment and recovery are in [Operations](OPERATIONS.md).

All endpoints are same-origin JSON. Authenticated endpoints use the `uvscope_session` HttpOnly
cookie. Errors are `{ "ok": false, "error": "...", "code": "..." }`.

## Public

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/health` | Liveness, version, libuvcpp version and setup flag |
| GET | `/api/setup/status` | First-run status and data directory |
| POST | `/api/setup/init` | Create the first administrator (only before initialization) |
| POST | `/api/auth/login` | Username/password login; sets the session cookie |

## Authenticated

| Method | Path | Permission | Description |
| --- | --- | --- | --- |
| GET | `/api/auth/me` | dashboard | Current user, module flags and permissions |
| POST | `/api/auth/logout` | cookie | Delete the session |
| POST | `/api/auth/password` | dashboard | Change the current password and rotate the session |
| GET | `/api/auth/sessions` | dashboard | Active sessions (admins see all, others their own) |
| DELETE | `/api/auth/sessions/:id` | dashboard | Revoke a session (admins any, users their own) |
| GET | `/api/audit?after=&limit=` | admin.users | Audit entries with actor, action, target, IP and time |
| GET | `/api/backup` | admin.settings | Consistent SQLite database download (attachment) |
| POST | `/api/backup/restore` | admin.settings | Upload a SQLite database; applied on the next daemon start |
| GET | `/api/dashboard` | dashboard | Server/metrics/activity snapshot |
| GET | `/api/history?kind=&limit=` | history.read | Recent activity summaries |
| DELETE | `/api/history?kind=` | admin.reset | Clear one or all history kinds |
| GET | `/api/proxies` | dashboard | Proxy configuration + runtime state |
| GET | `/api/proxies/:id/logs?after=&limit=` | dashboard | Incremental proxy event log |

## Debug modules

Each module must be enabled in Settings and the role must have `debug`.

| Method | Path | Body / result |
| --- | --- | --- |
| POST | `/api/http/send` | `{url, method, protocol, headers[{name,value}], body, timeoutMs, insecure, decompress, proxy}` → probe result |
| GET | `/api/http/workspace` | Environments, active environment and saved collections |
| PUT | `/api/http/workspace` | Replace the workspace (validated; 2 MiB cap) |
| POST | `/api/http/download` | Same body as `/api/http/send` → background download job |
| GET | `/api/http/download/:id` | Download progress/state |
| DELETE | `/api/http/download/:id` | Cancel and delete a download (owner/admin) |
| GET | `/download/:id` | Staged file (public by token, attachment only) |
| POST | `/api/ws/sessions` | `{url, headers[], subprotocol, insecure, timeoutMs, proxy}` → backend WebSocket session |
| GET | `/api/ws/sessions?all=` | List sessions (admin `all=1` sees every user) |
| GET | `/api/ws/sessions/:id` | Session snapshot and counters |
| GET | `/api/ws/sessions/:id/events?after=&limit=` | Incremental frame/message/close events |
| POST | `/api/ws/sessions/:id/send` | `{type: text\|binary\|ping\|pong, payload, encoding}` |
| POST | `/api/ws/sessions/:id/close` | `{code, reason}` → graceful Close frame |
| DELETE | `/api/ws/sessions/:id` | Close and remove the session |
| POST | `/api/tcp/probe` | `{host, port, payload, encoding, connectTimeoutMs, readTimeoutMs, proxy}` |
| POST | `/api/udp/probe` | `{host, port, payload, encoding, timeoutMs, proxy}` |
| POST | `/api/tcp/sessions` | `{host, port, connectTimeoutMs, proxy}` → persistent TCP session |
| GET | `/api/tcp/sessions` | List retained TCP sessions |
| GET | `/api/tcp/sessions/:id` | One session snapshot |
| GET | `/api/tcp/sessions/:id/events?after=&limit=` | Incremental session event log |
| POST | `/api/tcp/sessions/:id/send` | `{payload, encoding}` → queue a write |
| DELETE | `/api/tcp/sessions/:id` | Close a session |
| GET | `/api/transport/listeners` | List configured TCP/UDP listeners and runtime state |
| POST | `/api/transport/listeners` | `{transport, name, host, port, autoStart, isolated, forwardHost, forwardPort, sniff, intercept, cacheLimitBytes, certId, certPem, keyPem, start}` |
| PATCH | `/api/transport/listeners/:id` | Update `name`, `forwardHost`, `forwardPort`, `sniff`, `intercept`, `cacheLimitBytes`, `autoStart`, `isolated` or cert fields; restarts a running listener |
| GET | `/api/transport/listeners/:id` | One listener snapshot |
| POST | `/api/transport/listeners/:id/start` | Start a listener |
| POST | `/api/transport/listeners/:id/stop` | Stop a listener |
| DELETE | `/api/transport/listeners/:id` | Stop and delete a listener |
| GET | `/api/transport/listeners/:id/events?after=&limit=` | Listener event log |
| GET | `/api/transport/listeners/:id/sessions` | Accepted TCP sessions |
| GET | `/api/transport/listeners/:id/sessions/:sid/events?after=&limit=` | Accepted session event log |
| POST | `/api/transport/listeners/:id/send` | TCP: `{sessionId, payload, encoding}`; UDP: `{peerHost, peerPort, payload, encoding}` (rejected for forwarding listeners) |
| DELETE | `/api/transport/listeners/:id/sessions/:sid` | Close one accepted TCP session |
| GET | `/api/transport/listeners/:id/traffic?after=&limit=` | Forwarded raw traffic events (`after` default 0, `limit` default 200, max 500) |
| WS | `/api/transport/listeners/:id/traffic/ws?after=` | Live traffic stream (WebSocket upgrade; see below) |
| DELETE | `/api/transport/listeners/:id/traffic` | Clear the traffic ring |
| GET | `/api/transport/listeners/:id/captures?category=&q=&limit=&offset=` | List captures newest-first (`limit` default 100, max 500; `offset` default 0) |
| DELETE | `/api/transport/listeners/:id/captures` | Clear the capture cache |
| GET | `/api/transport/listeners/:id/captures/:cid` | One capture with full headers and bodies |
| GET | `/api/transport/listeners/:id/captures/:cid/export?format=json\|text` | Download one capture as attachment |
| GET | `/api/socks5/servers` | List configured SOCKS5 servers and runtime state |
| POST | `/api/socks5/servers` | `{name, host, port, username, password, autoStart, start, isolated}` |
| GET | `/api/socks5/servers/:id` | One SOCKS5 server snapshot |
| POST | `/api/socks5/servers/:id/start` | Start a SOCKS5 server |
| POST | `/api/socks5/servers/:id/stop` | Stop a SOCKS5 server |
| DELETE | `/api/socks5/servers/:id` | Stop and delete a SOCKS5 server |
| GET | `/api/socks5/servers/:id/events?after=&limit=` | Server event log |
| GET | `/api/socks5/servers/:id/sessions` | CONNECT / BIND / UDP ASSOCIATE attempts |
| GET | `/api/routing` | Address groups (built-in + custom), rules and the default action |
| POST | `/api/routing/groups` | `{name, description, cidrs[]}` → create a custom group |
| PUT | `/api/routing/groups/:id` | Update a custom group (built-in groups are read-only) |
| DELETE | `/api/routing/groups/:id` | Delete a custom group that no rule references |
| PUT | `/api/routing/rules` | `{rules: [{groupId, action, proxy?}], default: {action, proxy?}}` |
| POST | `/api/routing/match` | `{address}` → containing groups and the resulting decision |
| POST | `/api/tls/inspect` | `{pem, encoding}` → certificate profile; PEM bundles return `certificates[]` |
| POST | `/api/tls/probe` | `{url, timeoutMs, insecure}` → live peer chain + verification |
| GET | `/api/tls/certificates` | Managed certificate metadata (no private keys) |
| POST | `/api/tls/certificates/generate` | `{name, commonName, sans[], days, keyType, keyBits}` (admin) |
| POST | `/api/tls/certificates/import` | `{name, certPem, keyPem, password}` (admin) |
| GET | `/api/tls/certificates/:id` | Metadata plus parsed certificate chain |
| GET | `/api/tls/certificates/:id/cert` | Download the certificate PEM |
| DELETE | `/api/tls/certificates/:id` | Delete a managed certificate (admin) |
| GET | `/api/tls/workbench` | This workbench's own `--tls-cert` / `--tls-key` paths and public metadata |
| POST | `/api/preview` | `{html, baseUrl, mode: safe\|scripts}` → `{id, url}` preview token (8 MiB, 120 s) |
| DELETE | `/api/preview/:id` | Drop a preview token |
| GET | `/preview/:id` | Token-based HTML with `CSP: sandbox allow-scripts` (no auth) |
| POST | `/api/proxies` | `{id?, name, listenHost, listenPort, target, upstreams[], retries, connectTimeoutMs, requestTimeoutMs, workers, autoStart, tls, certPath, keyPath, rules[], start}` |
| POST | `/api/proxies/:id/start` | Start a proxy |
| POST | `/api/proxies/:id/stop` | Stop a proxy |
| DELETE | `/api/proxies/:id` | Stop and delete a proxy |
| GET | `/api/firewall` | Detected host firewall tool and persisted enabled state |
| POST | `/api/firewall/allow` | `{port, protocol?: "tcp"}` → add a TCP allow rule (admin) |

`encoding` is `text` or `hex`. Probe results always include `ok`; protocol failures are reported in
the result rather than as an API error.

`GET /api/health` reports the build's `capabilities` (`http2`, `http3`, `quic`, `brotli`). Release
builds keep `http3` and `quic` false; a QUIC-enabled SDK build sets both true.

`/api/http/send` results include `streamId` and `retryable` (0 / false on HTTP/1.1). A request
without an explicit `user-agent` is sent with a current browser UA plus a `uvscope/<version>`
token, so sites that serve bot or JS-redirect shims to unknown clients still return their normal
HTML; an explicit header always wins.

The request body is a UTF-8 string by default. Set `bodyEncoding: "base64"` to send arbitrary
bytes (the daemon decodes it before constructing the request); this is how the browser-built
`multipart/form-data` body is forwarded. The same field is accepted by `/api/http/download`.

`decompress` (default `true`) advertises `accept-encoding: gzip, deflate, br` unless the request
already has one, and decodes the response body. The result then carries:

```json
"compression": {
  "requested": true,
  "contentEncoding": "br",
  "decoded": true,
  "wireBodySize": 27,
  "bodySize": 2800
}
```

`wireBodySize` is the compressed size, `bodySize` the decoded size. When decoding is disabled with
`decompress: false`, the body stays compressed (`bodyEncoding: "base64"`), `content-encoding` is
preserved in `headers`, and no `compression` object is returned. An unsupported encoding (for
example `zstd`) leaves the body untouched and adds `compression.error`. The older `compression`
field is accepted as an alias for `decompress`.

With
`protocol: "http2"` over `https://`, the daemon negotiates ALPN `h2` and also returns
`goaway: {received, errorCode, lastStreamId}` plus a frame summary:

```json
"h2": {
  "frameCount": 4,
  "framesTruncated": false,
  "maxFrames": 200,
  "frames": [
    {"type": "SETTINGS", "typeId": 4, "flags": 0, "streamId": 0, "length": 0,
     "errorCode": 0, "lastStreamId": 0},
    {"type": "HEADERS", "typeId": 1, "flags": 4, "streamId": 1, "length": 34,
     "errorCode": 0, "lastStreamId": 0}
  ]
}
```

`frames` holds the first 200 **received** frames (payload bytes are not captured), in arrival
order; `frameCount` is the total seen and `framesTruncated` marks the cap. `type` uses the RFC
9113 names, `flags` is the raw bit mask, and `errorCode` / `lastStreamId` are meaningful only on
`RST_STREAM` / `GOAWAY`. An SDK built without nghttp2 makes the daemon reject `protocol: "http2"`
with `this libuvcpp build has no HTTP/2 support`.

With `protocol: "http3"` on an SDK built with `UVCPP_ENABLE_HTTP3=ON`, the result carries
`httpVersion: "HTTP/3"`, `alpn: "h3"`, `streamId`, `retryable` and
`goaway: {received, lastStreamId}`. libuvcpp does not expose an H3 GOAWAY error code, so
`errorCode` is omitted rather than guessed; QPACK summaries, 0-RTT and connection-migration
events are not returned. HTTP/3 cannot be combined with a SOCKS5 proxy. A build without HTTP/3
rejects the request with `this libuvcpp build has no HTTP/3 support`.

### Large response downloads

`POST /api/http/download` accepts the same body as `/api/http/send` (the `protocol`,
`decompress` and `maxBodyBytes` fields are ignored; the transfer is HTTP/1.1 and the bytes are
stored as received). It returns immediately:

```json
{"ok": true, "download": {
  "id": "9f2c…", "state": "running", "bytes": 0, "totalBytes": -1,
  "filename": "big.bin", "url": "/download/9f2c…"
}}
```

Poll `GET /api/http/download/:id` for `state` (`running`, `ready`, `error`, `cancelled`), the
byte counters, `resumable` and `attempts`. When `ready`, `GET /download/:id` serves the file as
HTTP 200 with `Content-Disposition: attachment`, `Content-Length` and byte-range support. The URL
is public by unguessable token, but the file is always sent as `application/octet-stream` so
target HTML can never execute on the uvscope origin.

An errored transfer keeps its partial file; `resumable` is true when `state` is `error` and
`bytes > 0`. `POST /api/http/download/:id/resume` continues the same job (no body required) with
`Range: bytes=<bytes>-`:

- a `206` response must carry a matching `Content-Range`; the remaining bytes are appended and
  `totalBytes` is taken from the range header;
- a `200` response means the upstream ignored Range, so the staged file is truncated and the
  transfer restarts from zero;
- `416`, another 4xx/5xx, or a malformed `Content-Range` leaves the job in `error` with the
  partial bytes intact.

A transfer that ends before the declared `Content-Length` is an error, not `ready`. `attempts`
starts at 1 and increments on each resume. Jobs belong to their creator (admins see all), are
capped at 512 MiB, can be cancelled with `DELETE /api/http/download/:id`, and are pruned
10 minutes after they finish. Staged files and resumable jobs do not survive a daemon restart.

### QUIC

`POST /api/quic/probe` takes `{host, port, alpn, payload, encoding, timeoutMs, verify}` and
returns `{ok, streamId, negotiatedAlpn, replyText | replyBase64, replySize, timing}`. The client
uses TLS 1.3 and does not verify the certificate by default; `verify: true` uses the system CA
bundle and strict verification. A QUIC-enabled SDK is required; otherwise the result is
`{ok: false, code: "unsupported"}` with the build reason.

`/api/quic/servers` creates and manages QUIC listeners:
`POST {name, host, port, alpn, certPath, keyPath, echo, start}`; `GET` lists them;
`POST /:id/start|stop`, `DELETE /:id` and `GET /:id/events?after=&limit=` follow the same shapes
as TCP/UDP listeners. When `certPath`/`keyPath` are empty the server generates a self-signed
certificate in memory. With `echo: true` (default) received stream bytes are written back and
datagrams are echoed. Servers are not persisted across daemon restarts.

### Backend WebSocket sessions

`POST /api/ws/sessions` connects from the daemon to a `ws://` or `wss://` URL. `headers` are added
to the Upgrade request (`Authorization`, `Cookie`, `Origin`, `Sec-WebSocket-Protocol`, …); the
standard handshake headers are reserved. `subprotocol` is a shortcut for
`Sec-WebSocket-Protocol`, `insecure` disables TLS verification and `proxy` takes the same SOCKS5
object as the HTTP probe. Each session runs on its own thread and loop.

Snapshots carry `state` (`connecting`, `open`, `closing`, `closed`, `error`), byte/frame counters,
close code/reason and `nextSeq`. Event types:

- `connecting`, `open`, `closing`, `close` (`code`, `reason`), `error`;
- `sent` (`opcode`, `size`);
- `text` (`text`, `encoding`, `size`, `truncated`) and `binary` (`base64`, `size`, `truncated`);
- `frame` (`opcode`, `opcodeId`, `fin`, `rsv1`, `masked`, `length`, optional `text`/`base64`,
  `truncated`, and `closeCode`/`closeReason` on CLOSE). Frames are received frames only; payloads
  are capped at 16 KiB in the event, while messages are capped at 256 KiB.

`send` accepts `type: "text" | "binary" | "ping" | "pong"` and `encoding: "text" | "hex" |
"base64"` (hex/base64 are decoded before sending). `close` sends a Close frame with the requested
code and reason; a locally initiated close settles as `closed` once the peer answers or after a
five-second grace period. `DELETE` sends `1001` and hides the session immediately.

`POST /api/preview` stores a captured HTML document in memory (max 8 entries, 8 MiB each,
120 s TTL) and returns a random token. `mode: "safe"` allows remote CSS/images/fonts/frames but
keeps `script-src 'none'`; `mode: "scripts"` additionally runs scripts. `GET /preview/:id` is
public by token and always responds with `Content-Security-Policy: sandbox ...` in addition to the
iframe sandbox, so the document runs on an opaque origin with no access to uvscope cookies,
storage or API responses. The default `srcdoc` preview remains script-free; remote assets switch to
the safe `/preview` document so they are not blocked by the SPA's own CSP.

## Persistent TCP sessions

A session is created with `POST /api/tcp/sessions` and stays open until `DELETE` or the peer closes
it. It runs on a dedicated libuv loop, so a stalled target never blocks the control plane.

```json
{
  "ok": true,
  "session": {
    "id": "…",
    "transport": "tcp",
    "host": "127.0.0.1",
    "port": 9000,
    "state": "connected",
    "error": "",
    "closeReason": "",
    "createdAt": "2026-10-20T…Z",
    "connectedAt": "2026-10-20T…Z",
    "closedAt": "",
    "sentBytes": 10,
    "receivedBytes": 20,
    "nextSeq": 6,
    "queuedWrites": 0,
    "queuedBytes": 0
  }
}
```

`state` is `connecting`, `connected`, `closing`, `closed` or `error`. Sends are queued; the
`send` event is appended only after libuv reports the write complete. Event types are `created`,
`connected`, `send`, `recv`, `peer-closed`, `closed` and `error`; every event has `seq` and `at`.
Data events carry `payload` with `length`, `encoding` (`utf8` or `base64`), `text` or `base64`,
`hex`, and `truncated` (payloads over 64 KiB are clipped for the event log).

Limits: 64 live sessions, 1 MiB per payload, 1 MiB queued per session, 512 KiB / 2,000 events
retained per session. Closed sessions remain visible until the retained list exceeds 128.

## TCP / UDP listeners

### SOCKS5 outbound proxy

`/api/http/send`, `/api/tcp/probe`, `/api/udp/probe` and `/api/tcp/sessions` accept an optional
`proxy` object:

```json
{"proxy": {"host": "127.0.0.1", "port": 1080, "username": "", "password": ""}}
```

- HTTP and TCP use SOCKS5 CONNECT; UDP uses UDP ASSOCIATE. The target hostname is sent to the
  proxy and never resolved locally.
- A configured proxy is mandatory: a failed handshake fails the request and never falls back to a
  direct connection.
- `username` empty means no-auth. A password without a username is rejected with
  `invalid_config` rather than silently downgrading to no-auth.
- Failures include `proxy.errorClass`: `invalid_config`, `proxy_unreachable`, `auth_failed`,
  `target_rejected`, `timeout`, `protocol_error` or `proxy_error`, plus `proxy.errorCode`
  (libuv) and `proxy.error` (the proxy's own message).
- HTTP/3 and SOCKS5 cannot be combined; that combination is rejected explicitly.

### Live TLS certificate probe

`POST /api/tls/probe` accepts `{url, timeoutMs, insecure}` and connects to an `https://` URL without
sending an HTTP request. It returns the captured certificate profile (`certificates[]`, leaf fields
at the top level) plus `live`:

```json
{"verified": true, "verifyResult": 0, "verifyError": "ok", "alpn": "", "insecure": false,
 "handshakeError": "", "certificateCount": 4}
```

- The chain is returned even when verification fails (self-signed, expired, wrong host), so the
  UI can inspect the certificate; `verified` is false and `verifyError` carries the OpenSSL text.
- `insecure: true` disables verification for the handshake itself.
- The build requires libuvcpp 1.12.1, which provides `peer_cert_chain_der`.
- HTTP/3 is not supported by this probe; ALPN is reported when the build enables HTTP/2.

`POST /api/socks5/servers` binds a local SOCKS5 port. Leaving `username` and `password` empty
enables no-auth; providing both enables RFC 1929 username/password authentication. The password is
stored as a PBKDF2 hash and is never returned. SOCKS5 servers default to `127.0.0.1` and must be
moved to a LAN address explicitly. Sessions report the requested command, target, peer, status and
error. The libuvcpp 1.12.1 session-end callback adds `bytesClientToTarget`,
`bytesTargetToClient`, `udpDatagrams`, `udpBytes`, `durationMs`, `endedAt` and `endStatus`.

With `isolated: true` the server runs in a `--socks5-child` process. Its snapshot includes
`isolated: true` and `pid`, and the event/session endpoints serve the cached child logs. The
desired-state supervisor restarts the child if it exits unexpectedly and the snapshot reports the
new `pid`; `POST .../stop` clears the desired state and `POST .../start` re-arms it. Deleting the
server unregisters it first, then stops the child and waits for it to be reaped.

### Address groups and routing rules

`GET /api/routing` returns the built-in groups (`mainland`, `overseas`, `loopback`), custom groups,
the ordered rule list and the default action. All of it is admin-only (`admin.settings`).

- `mainland` is the APNIC allocation list for `CN`, embedded into the binary at build time from
  `data/geo/cn-cidrs.txt` (regenerate with `scripts/gen-geo-cidrs.py`). `GET /api/routing` reports
  the range counts under `geo`; a group whose data is missing reports `available: false` instead of
  silently matching nothing.
- `overseas` is a complement predicate: a public address that is not in `mainland` and not
  private, loopback, link-local, multicast or documentation space. Private ranges match no
  built-in group, so they fall through to the default action.
- Built-in groups cannot be edited or deleted. A custom group cannot be deleted while a rule
  references it.
- Rules are evaluated in order; the first group that contains the destination wins. `POST
  /api/routing/match` returns `{ok, address, groups[], matched, groupId, ruleId, action, proxy,
  reason}` where `groups[]` is every group containing the address and `reason` is `rule` or
  `default`.
- `action` is `direct` or `proxy`. A proxy target carries `{protocol, host, port, username,
  hasPassword}`. Supplying `password` stores it encrypted (AES-256-GCM, key file `routing.key`
  next to the database); the plaintext and the ciphertext are never returned by the API. Omitting
  `password` keeps the stored value for the same rule id, and `clearPassword: true` removes it.
  A client-supplied `passwordEnc` is discarded.
- Routing is applied by in-process SOCKS5 servers through libuvcpp's `route_target`: a numeric
  target is matched against the rules and a `direct` decision keeps the old path. Only a SOCKS5
  upstream is implemented; a rule pointing at an `http` upstream fails the CONNECT instead of
  falling back to a direct dial. A domain target cannot be matched by address, so it only follows
  the default action (the proxy still resolves it as `ATYP=DOMAIN`). Isolated (`--socks5-child`)
  servers do not receive the rules and keep dialling directly.
- Custom groups are stored as CIDR text in the `routing.groups` setting; rules live in
  `routing.rules`. The rule ids are generated on save and are stable across updates.

`POST /api/transport/listeners` binds a local port; `transport` is `tcp` or `udp`. TCP listeners
produce accepted-session records with `peer`, `state`, byte counters and a per-session event log.
UDP listeners produce `datagram` and `sent` events with `peer` and `payload`; replies use the
numeric peer host/port from the datagram log when direct send is enabled.

New listener fields:

- `forwardHost` / `forwardPort`: optional upstream target. Both are required together;
  `forwardPort` must be 1–65535 and the target must not loop back to the listener's own
  `host:port`. Hostnames, IPv4 and IPv6 are resolved asynchronously with `uv_getaddrinfo`.
- `sniff` (default `false`): parse forwarded TCP streams for cleartext HTTP, TLS ClientHello
  metadata and plain MySQL commands. UDP listeners accept the flag but do not parse datagrams.
- `intercept` (default `""`): `""`, `"https"` or `"mysql-tls"`. `"https"` runs HTTPS
  man-in-the-middle interception and `"mysql-tls"` runs MySQL TLS man-in-the-middle interception
  (see below). Any non-empty `intercept` requires `transport: "tcp"` and an upstream
  `forwardHost`/`forwardPort` target; missing targets return
  `intercept requires an upstream forward target`. UDP interception is rejected during validation.
- `cacheLimitBytes`: capture cache byte budget, 65536–536870912 (default 4 MiB). Changing it via
  `PATCH` updates the running in-process cache immediately and evicts oldest entries if needed.
- `certId`, `certPem`, `keyPem`, `hasCertKey`: server certificate material for `intercept: "https"`
  and `intercept: "mysql-tls"` (identical rules and resolution order). Custom PEM pairs are stored
  under `<data>/listeners/<id>/` with mode 0600; `certId` and custom PEM are mutually exclusive and
  a `certId` must reference a managed certificate. The API never returns PEM or private key
  material; `hasCertKey` reports whether certificate material was configured (`certId` or custom
  PEM; `false` for an ephemeral certificate).

TCP forwarding: on accept the listener resolves and connects to the upstream asynchronously with a
5-second timeout. DNS/connect failures or a refused connection record an `error` session event,
close that client and leave the listener `listening`. Once connected, bytes are relayed full-duplex
(`c2s` records `receivedBytes` plus session `recv` events, `s2c` records `sentBytes` plus session
`send` events). Each direction uses one in-flight write and a bounded queue; queued bytes above
1 MiB close the session with a buffer limit error. Either side's EOF tears down both sides.
`POST .../send` is rejected with HTTP 400 and `listener is forwarding; direct send is disabled`.

With `sniff: true` on a forwarding TCP listener:

- A stream whose first byte is `0x16` is fed to the TLS ClientHello parser (fragmented reads are
  reassembled). Once parsed, the listener and session logs receive a `tls-hello` event with
  `sessionId`, `sni`, `alpn[]` and `version`; parsing for that connection then stops.
- A stream starting with an HTTP method and space is parsed per direction with keep-alive,
  Content-Length and chunked support. Requests and responses are paired FIFO (pipelining and
  multiple requests per connection work). A pair becomes a `plain-http` capture when the response
  completes, and an EOF-delimited response body is finalized on upstream EOF. Unpaired requests at
  EOF are discarded. Capture `host` is the request `Host` header (including any port), or the
  listener host when the header is missing; `url` is `http://<host><target>`. Parsing failures stop
  sniffing that direction without affecting forwarding.
- Plain MySQL is detected from the **upstream** (s2c) first packet: a Protocol 10 greeting
  (sequence byte 0, payload byte `0x0a`). Once detected, both directions are framed into MySQL
  packets (3-byte little-endian length, sequence byte, payload) and fed to the conversation
  parser. The authentication phase produces no capture; after the server answers the handshake
  with OK/ERR, each completed `COM_QUERY`, `COM_STMT_PREPARE` or `COM_INIT_DB` response becomes a
  `plain-mysql` capture (unfinished requests at EOF are dropped). First-packet classification
  tolerates fragmentation, buffers at most 64 KiB per direction and treats overflow or unknown
  bytes as `Other` (forwarded unchanged, no further parsing). Malformed MySQL stops parsing for
  that connection without affecting forwarding.
- Other protocols (binary or unknown) are forwarded unchanged and produce no capture or TLS event.

HTTPS interception (`intercept: "https"`): on accept the listener terminates TLS with the client,
dials the upstream and relays decrypted plaintext between the two TLS sessions. Certificate
resolution happens once when the listener starts (and is cached for that listener lifetime):

1. `certId` non-empty: reads `<data>/certs/<id>/cert.pem` and `key.pem` from the managed
   certificate store. A missing or unreadable certificate fails the start with
   `certificate not found: <id>`.
2. `certPem`/`keyPem` non-empty: uses the provided PEM pair. Both must be present.
3. Both empty: generates a temporary self-signed RSA 2048 certificate (`CN=localhost`, SAN
   `DNS:localhost, IP:127.0.0.1, IP:::1`, 7 days, SHA-256, `serverAuth` EKU). It is never written
   to the database or returned by any API response.

The certificate and private key must parse and match; parse errors and mismatches fail the start
with an error mentioning the certificate/key and leave the listener in `error`. For
`isolated: true`, `certId` is resolved in the parent and the PEM pair is passed to the child over
the private local IPC channel; the child never needs the certificate directory.

TLS behavior:

- Client side: TLS 1.2/1.3 server handshake with 10-second timeout. ALPN selects only `http/1.1`
  when the client offers it; clients with no ALPN (or only `h2`) still complete the handshake
  without negotiating a protocol. On success the listener and session event logs receive
  `{type: "tls-ready", sessionId, version, alpn, sni}`.
- Upstream side: the existing asynchronous TCP connect (5-second timeout) is followed by a TLS
  client handshake (10-second timeout) with SNI set to `forwardHost` when it is a hostname.
  Upstream certificate verification is intentionally disabled (`VERIFY_NONE`) because this is a
  local debugging proxy. Failures record a session `error` event mentioning `upstream tls` and
  close both sides.
- Decrypted relay: plaintext is relayed full-duplex with one in-flight write per direction and the
  same 1 MiB queue limit as plain forwarding. Either side's EOF or error tears down both TLS
  sessions and sockets. Listener stop/remove closes every active HTTPS session; a handshake
  failure (for example a plaintext client or binary bytes sent to the HTTPS port) records a
  session `error` event, closes that session and leaves the listener `listening`.
- Traffic log and session byte counters record **decrypted plaintext** for `intercept: "https"`:
  `c2s`/`s2c` traffic payloads, session `recv`/`send` events and `receivedBytes`/`sentBytes` are
  plaintext bytes, not TLS ciphertext. Ordinary TCP forwarding records raw wire bytes.
- With `sniff: true`, decrypted plaintext is fed to the HTTP/1.x parser and paired exchanges become
  `https` captures (`category: "https"`, `scheme: "https"`, `url: "https://" + host + target`,
  `summary: "<METHOD> https://<host><target>"`, same remaining fields as `plain-http`). Non-HTTP
  plaintext is relayed normally without a capture, and parse failures never affect forwarding.
  With `sniff: false`, no captures are produced (traffic still logs plaintext).

MySQL TLS interception (`intercept: "mysql-tls"`): certificate resolution, custom PEM storage,
ephemeral certificate generation, validation failures and isolated-child IPC delivery are shared
with HTTPS interception (see above). The connection flow is MySQL-specific:

1. On accept the listener connects asynchronously to `forwardHost:forwardPort` (5-second
   timeout) and reads the upstream MySQL greeting with a packet framer (10-second timeout). The
   complete greeting packet is forwarded unchanged to the client and logged as raw `s2c`
   plaintext traffic.
2. The listener waits for the client's first complete MySQL packet. If it is an **SSLRequest**
   (32-byte payload with `CLIENT_SSL` set):
   - the exact SSLRequest packet bytes (4-byte header plus payload) are written unchanged to the
     upstream TCP socket and logged as raw `c2s` plaintext traffic;
   - a TLS 1.2/1.3 server handshake is started with the client using the resolved certificate
     while a TLS 1.2/1.3 client handshake (SNI = `forwardHost` when it is a hostname, certificate
     verification disabled / `VERIFY_NONE` because this is a local debugging proxy) is started
     with the upstream. Any TLS ClientHello bytes that arrived coalesced in the same read right
     after the SSLRequest are fed to the server TLS engine, not lost;
   - once both handshakes complete, decrypted plaintext is relayed full-duplex with one
     in-flight write per direction and the same 1 MiB queue bound as plain forwarding. A
     `tls-ready` event is emitted when the client-side handshake succeeds.
3. If the client's first packet is **not** an SSLRequest (plaintext MySQL client response), the
   listener forwards it unchanged to the upstream and continues plaintext full-duplex relaying;
   MySQL parsing still runs but captures use `category: "plain-mysql"`.
4. A non-standard ClientHello sent directly to the port without an SSLRequest is rejected with a
   session `error` event and the connection is closed; it is not forwarded.

Capture, traffic and error semantics:

- Greeting and SSLRequest are recorded as raw plaintext traffic/byte counters; after TLS is
  established, traffic payloads (`c2s`/`s2c`), per-session `recv`/`send` events and
  `receivedBytes`/`sentBytes` contain **decrypted plaintext**, never TLS ciphertext.
- Authentication packets produce no capture; only completed SQL commands are stored. With
  `sniff: true` the decrypted stream is parsed and captures use `category: "mysql-tls"` (or
  `"plain-mysql"` for plaintext fallback). With `sniff: false` no captures are produced (traffic
  still logs plaintext).
- Client TLS handshake failures, upstream TLS handshake failures, timeouts (10 seconds) and
  invalid/garbage MySQL packets record a session `error` event with a readable `mysql`/`tls`
  reason, close both sides and leave the listener `listening`. Upstream connect failures follow
  the ordinary forwarding rules. Stopping, removing or patching the listener closes all active
  sessions including TLS sessions.

UDP forwarding: each client address gets its own upstream UDP socket (resolved asynchronously).
Client datagrams are forwarded upstream and upstream replies return to the original client.
Datagrams still emit `datagram` events on receipt and `sent` events when a reply is delivered;
traffic is logged as `c2s`/`s2c` with the client `host:port` as `sessionId`, and listener
`receivedBytes`/`sentBytes` are updated. Idle client mappings are removed after 60 seconds.
`sniff` is ignored for UDP. The listener `POST .../send` endpoint is also disabled for forwarding
UDP listeners because replies go to each client's upstream mapping.

Traffic log (`GET .../traffic?after=&limit=`): returns `{ok, events[], firstSeq, nextSeq}`. Each
event is `{seq, at, sessionId, direction, payload}` where `direction` is `c2s` or `s2c` and
`payload` is the binary-safe payload object (up to a 16 KiB sample; `length` is the original byte
count). The ring retains 2000 events / 4 MiB per listener. `DELETE .../traffic` returns `{ok:true}`.

Live traffic stream (`GET /api/transport/listeners/:id/traffic/ws?after=<seq>`): standard
WebSocket upgrade (registered for h1 `Upgrade` and h2/h3 extended CONNECT). It requires an
authenticated session cookie, the `debug` permission and the `tcpudp` module; when an `Origin`
header is present its authority must match `Host`. Missing/invalid auth, a missing module or
listener, or a cross-origin upgrade closes the socket with policy-violation code 1008 (after the
HTTP upgrade when the handshake itself was valid).

- Immediately after connect the server sends `{"type":"hello","listenerId":"<id>","firstSeq":N,"nextSeq":M}`
  with the current ring bounds (both 0 when empty), followed by every retained event with
  `seq > after` in ascending order as `{"type":"traffic","event":{...}}` (`after` defaults to 0;
  invalid values are treated as 0, and the backlog is capped at the current ring contents).
- Every new chunk is pushed immediately as its own `{"type":"traffic","event":{...}}` message with
  the same event object returned by the REST endpoint. This also applies when `isolated: true`: the
  child process forwards events over IPC and the parent fans them out to WebSocket clients, so no
  polling is needed.
- `DELETE .../traffic` broadcasts `{"type":"cleared"}` to the listener's connections and resets
  `seq` to 1; subsequent events continue to stream with the new sequence numbers.
- If `after` is greater than the current newest sequence (for example the client reconnected after
  a clear or daemon restart), the server sends `{"type":"cleared"}` after `hello` and replays the
  ring from the beginning.
- Deleting a listener sends `{"type":"closed","reason":"listener deleted"}` and closes the stream.
  Stopping a listener keeps the stream connected (no events arrive while it is stopped); starting
  a fresh isolated child emits `cleared` because its traffic ring restarts at sequence 1.
- The stream is exempt from the HTTP idle timeout. Clients may send `{"type":"ping"}` and receive
  `{"type":"pong"}`. The REST `GET .../traffic` endpoint remains available for exports and polling
  clients.

Capture API:

- `GET .../captures?category=&q=&limit=&offset=` returns
  `{ok, captures[], total, totalBytes, limitBytes, categories, firstSeq, nextSeq}`. Captures are
  ordered newest-first by `seq`; `total` is the number of matching entries before pagination and
  `captures` omits request/response headers and bodies. `firstSeq` is the oldest retained entry
  sequence (0 when empty); `nextSeq` is the newest assigned sequence (0 when empty or cleared). `q` is a case-insensitive substring search
  over summary, URL, SQL, host, path, method, command, database, error message, columns, headers
  and bodies. `category` must be empty or one of
  `https`, `mysql-tls`, `plain-http`, `plain-mysql`; any other value returns HTTP 400
  `unknown capture category`. `categories` always reports all four counters. Entries are evicted
  oldest-first when serialized bytes exceed `cacheLimitBytes` or entries exceed 5000.
- `GET .../captures/:cid` returns `{ok, capture}` with full details; an unknown capture or listener
  returns HTTP 404 `capture not found` / `not_found`.
- `GET .../captures/:cid/export` returns an attachment with
  `Content-Disposition: attachment; filename="uvscope-capture-<category>-<id>.json"` (or `.txt`
  with `?format=text`). `format` defaults to `json`; JSON uses
  `application/json; charset=utf-8` (pretty-printed capture object) and `text` uses
  `text/plain; charset=utf-8` (plain text rendering). Unknown formats return HTTP 400.
- `DELETE .../captures` clears the cache and returns `{ok:true}`.

Capture cache lifecycle: `PATCH` restarts a running listener but keeps the in-process capture cache
and traffic ring; `cacheLimitBytes` is applied and may immediately evict entries. For an
`isolated: true` listener the cache lives in the child process, so switching isolation or a child
restart starts with an empty cache. The traffic and capture endpoints, including export and clear,
are proxied over IPC for isolated listeners; if an isolated listener is stopped they return empty
results (or 404 for a single capture).

`isolated: true` runs the listener in a `--listener-child` process. Its snapshot includes
`isolated` and `pid`, and session send / close / event reads, traffic, captures and export are
proxied over IPC. The desired-state supervisor restarts a crashed child with a new `pid`;
`POST .../stop` clears the desired state and `POST .../start` re-arms it. Deleting the listener
unregisters it first, then stops and reaps the child.

Listener states are `stopped`, `starting`, `listening`, `stopping` and `error`. A listener error
keeps the config; fix the port and start it again. Listener configs are stored in SQLite settings
and auto-started when `autoStart` is true. Limits mirror the TCP session limits; accepted sessions
are retained up to 128 per listener.

`PATCH /api/transport/listeners/:id` validates the merged configuration, stops a running listener,
applies the new settings, persists them and restarts it when it was running or desired by the
supervisor. Changing `isolated` stops the old runtime (child or in-process) and starts the new one.
`transport`, `host` and `port` cannot be changed while a listener is running.

### Managed certificates

`POST /api/tls/certificates/generate` creates a self-signed server certificate (RSA 2048/3072/4096
or ECDSA P-256/P-384) with SAN entries, `serverAuth` EKU and `CA:FALSE`. `POST .../import`
accepts a PEM certificate (leaf first, intermediates optional) and a matching private key;
encrypted keys are decrypted with the optional `password`. Files live under `<data>/certs/<id>/`:
`cert.pem`, `key.pem` (0600) and `meta.json`. The API never returns key material, only local
`certPath`/`keyPath` values that the reverse proxy editor can select.

`generate` accepts `signedBy` (`"self"`, the default, or `"ca"`). With `"ca"` the leaf is
signed by the local CA, `cert.pem` contains the leaf followed by the root, and the metadata
records `source: "ca"`. If no CA exists the API returns `409 ca_missing`; an expired CA returns
`409 ca_expired`.

`POST /api/tls/certificates/:id/renew` rebuilds a generated or CA-signed certificate in place with
the same id, paths, name and key type. SANs are read from the current leaf. The body accepts
`days` (1–3650, default 365); CA-signed leaves are clamped to the remaining CA lifetime. Imported
certificates return `409 not_renewable`. The response contains the updated metadata including
`renewCount` and `renewedAt`.

### Local certificate authority

The local CA is a single root stored under `<data>/ca/` (`cert.pem`, 0600 `key.pem`,
`meta.json`):

- `GET /api/tls/ca` returns `{ ok, exists, subject, notBefore, notAfter, daysRemaining, expired,
  fingerprintSha256, certPath }`.
- `POST /api/tls/ca` creates it once (`commonName`, `days`, default `uvscope Local CA` / 3650).
  A second call returns `409 ca_exists`.
- `GET /api/tls/ca/cert` downloads the root certificate as PEM.

The CA key never leaves the daemon. Deleting the vault does not remove the CA; delete the
`<data>/ca` directory to start over.

Deleting a certificate still referenced by a proxy returns `409 certificate_in_use`.

### Workbench HTTPS certificate

`GET /api/tls/workbench` exposes the certificate the daemon itself was started with
(`--tls-cert` / `--tls-key`). The reverse-proxy editor uses it for a one-click "use the same
certificate" option:

```json
{"ok": true, "available": true, "source": "workbench", "name": "Workbench HTTPS",
 "certPath": "/home/me/.config/uvscope/tls/server.crt",
 "keyPath": "/home/me/.config/uvscope/tls/server.key",
 "subject": "CN=example", "notAfter": "Nov 22 14:06:00 2041 GMT",
 "certificate": {"…": "parsed profile"}}
```

When the daemon runs without TLS, `available` is `false` and no paths are returned. Only local
paths and public certificate metadata are exposed; key material is never returned. Paths are
absolute, so a supervised proxy child resolves them regardless of its working directory. The route
requires the `proxy` module and the `debug` permission.

## Reverse proxy routing rules

Upstream requests run on a per-instance worker pool (default 4 threads, 32 queued jobs). The
listener loop only resolves rules and writes the result back, so a slow upstream does not block
other requests on the same proxy. A full queue returns `503` with
`proxy is stopping or overloaded`. Stopping a proxy waits for in-flight upstream requests before
closing the listener.

Per-proxy tuning fields are stored in SQLite and applied when the proxy starts:

- `connectTimeoutMs`: 100–120000, default 15000.
- `requestTimeoutMs`: 100–300000, default 30000 (per upstream attempt).
- `workers`: 1–16, default 4.
- `breakerThreshold`: 0–100, default 5; consecutive transport failures or 5xx responses
  needed to open an upstream circuit. `0` disables the breaker.
- `breakerCooldownMs`: 1000–300000, default 30000; how long an open circuit skips the upstream
  before allowing one half-open probe.
- `isolated`: run this proxy in a child process. The snapshot then includes `pid` and telemetry
  is cached from the child. Stop the proxy before changing the value; a running proxy returns
  `409 proxy_running`.

An isolated proxy is supervised: if the child exits unexpectedly the supervisor restarts it, and
the `/api/proxies` snapshot reports the new PID. Deleting the proxy stops the child and waits for
it to be reaped.

The same connect timeout applies to WebSocket upgrade attempts. Omitted fields keep the existing
value on update, or the default for a new proxy.

`POST /api/proxies` with an existing `id` hot-reloads a running proxy when only `name`, `target`,
`upstreams`, `retries`, the timeouts, breaker settings or `rules` changed: the listener and worker
pool stay up,
in-flight requests keep their snapshot, existing WebSocket sessions keep their upstream, and the
proxy snapshot's `configVersion` increments with a `configuration hot-reloaded` log entry. Changes
to `listenHost`, `listenPort`, `tls`, certificate paths or `workers` stop and restart the runtime.

`POST /api/proxies` accepts an ordered `rules` array (max 64). The first enabled matching rule
wins. A rule is:

```json
{
  "id": "optional; generated when empty",
  "name": "old docs",
  "enabled": true,
  "matchType": "exact | prefix | regex",
  "pattern": "/old",
  "method": "GET,POST",
  "host": "api.example.com",
  "headerName": "Authorization",
  "headerValue": "Bearer dev",
  "action": "redirect | rewrite",
  "status": 301,
  "destination": "/new",
  "preserveQuery": true
}
```

- Matching uses the raw request path (without the query). `exact` compares the whole path,
  `prefix` is a byte-prefix match, `regex` uses ECMAScript `std::regex_search`.
- `method`, `host`, `headerName`/`headerValue` are optional conditions combined with AND. `method`
  is a comma-separated, case-insensitive list. `host` matches case-insensitively with the port
  ignored unless the pattern contains one, and `*.example.com` matches any subdomain.
  `headerName` requires the header to exist; `headerValue` additionally requires an exact value.
  An empty `pattern` matches every path, so a rule can be driven by method/host/header alone.
- `redirect` answers with `status` (301, 302, 303, 307 or 308) and a `Location` header without
  contacting the upstream. `rewrite` replaces the upstream path and continues proxying; the configured target
  path is not prepended for a rewritten request.
- Destination variables: `$uri` (path), `$args` (query), `$request_uri` (path + query),
  `$rest` (remainder after a prefix match), `$1`–`$9` (regex captures), `$host` (request Host),
  `$scheme` (`http`/`https`). Unknown variables are left literal.
- With `preserveQuery: true`, the original query is appended unless the destination already
  contains `?`; destinations using `$args` or `$request_uri` are not appended twice.
- Invalid regexes, rewrite destinations that do not start with `/` or `$`, rules without any
  path/method/host/header condition, or more than 64 rules are rejected with `400 bad_request`.

### WebSocket pass-through

A reverse proxy answers WebSocket upgrades on every path and relays them to a configured upstream
(`target` when `upstreams` is empty). `http://` targets become `ws://` and `https://` targets
become `wss://`. Upstream selection uses the same weighted list and health filtering as HTTP
forwarding; retries do not apply to upgrades.

Routing rules also apply to upgrades: `method`, `host` and `headerName`/`headerValue`
conditions are evaluated, and `rewrite` rules replace the upstream path before the handshake
(`preserveQuery` and the destination variables behave as for HTTP). A `redirect` rule is skipped
because the downstream `101 Switching Protocols` has already been sent; the next matching rule
wins. Without a rewrite, the upstream base path, request path and query are preserved.

Client headers other than hop-by-hop and `Sec-WebSocket-*` headers are forwarded, so
`Authorization`, `Cookie` and `Origin` reach the upstream. Text and binary messages and
close codes/reasons are relayed in both directions; the upstream TLS certificate is verified
strictly. Each accepted upgrade is logged with `action: "upgrade"`, `status: 101`, the selected
`upstream` and the matched `rule` when one applied; relayed frames are not logged individually.

### Proxy metrics

Every proxy snapshot in `GET /api/proxies` carries `metrics` computed from the last 60 seconds
(up to 2048 in-memory samples, reset on daemon restart):

```json
"metrics": {
  "windowSeconds": 60,
  "qps": 1.4,
  "p50Ms": 3,
  "p95Ms": 11,
  "status2xx": 82,
  "status3xx": 4,
  "status4xx": 1,
  "status5xx": 0
}
```

`requests`, `errors` and `bytes` remain lifetime totals for the running instance.

### Upstream health

Proxies with more than one upstream run an active TCP/TLS connect probe against each upstream
every 10 seconds (3-second timeout). Snapshots include a `health` array:

```json
"health": [
  {"url": "http://127.0.0.1:8001", "healthy": true, "checked": true,
   "latencyMs": 2, "checkedAt": "2026-10-21T13:07:48Z", "error": "",
   "breaker": {"open": false, "failures": 0, "retryAfterMs": 0, "lastError": ""}},
  {"url": "http://127.0.0.1:8002", "healthy": false, "checked": true,
   "latencyMs": 1, "checkedAt": "2026-10-21T13:07:48Z", "error": "connection refused",
   "breaker": {"open": true, "failures": 5, "retryAfterMs": 21400,
               "lastError": "connection refused"}}
]
```

Healthy upstreams are preferred; an unhealthy upstream is skipped as long as at least one healthy
one remains, and becomes eligible again automatically once a probe succeeds. The probe checks
TCP reachability (and the TLS handshake for `https://`), not application-level health.

Consecutive transport failures or 5xx responses increment `breaker.failures`; any response below
500 resets it. Once `breakerThreshold` is reached, `breaker.open` becomes true and the upstream is
skipped until `breakerCooldownMs` elapses (shown as `retryAfterMs`); the next request is a
half-open probe whose success closes the circuit. When every upstream is circuit-open the proxy
returns `502 {"error":"all upstreams are circuit-open"}` without contacting them.

### Upstreams and retries

`upstreams` is an optional array of `{"url": "http://…", "weight": 1}` objects (maximum 16,
weights 1–1000). When present it replaces `target` for routing; when empty, `target` is the only
upstream. Each request picks an upstream with probability proportional to its weight, and the
access log plus `502` responses name the chosen `upstream` and the `attempts` count.

`retries` (0–3) is the number of extra attempts after the first. A failed connection retries with
another upstream for any method because nothing was sent. A failed send, or an upstream
responding `502`/`503`/`504`, retries only for idempotent methods (`GET`, `HEAD`, `OPTIONS`,
`TRACE`); other methods return the failure instead of risking a duplicate request. There is no
active health checking: an upstream is tried again on the next request.

### Host firewall helper

`GET /api/firewall` detects `ufw` or `firewalld` and reports its persisted enabled state.
`POST /api/firewall/allow` takes `{port, protocol: "tcp"}` (admin) and adds an allow rule:

```json
{"ok": true, "supported": true, "applied": false, "requiresElevation": true,
 "tool": "ufw", "command": "sudo /usr/sbin/ufw allow 8765/tcp",
 "output": "sudo: a password is required"}
```

The daemon runs unprivileged, so it first tries a non-interactive `sudo -n`; it never prompts and
never uses a shell. When elevation is unavailable, `applied` is `false`, `requiresElevation` is
`true`, and `command` is the exact command to run on the host. An unsupported platform returns
`supported: false`. The helper only adds an allow rule; it never enables, disables or flushes the
firewall, and it never adds a deny rule. Attempts are written to the audit log as
`firewall.allow`.

## Virtual terminals

The `terminal` module (Unix PTY or Windows ConPTY) is disabled by default; enable it in Settings. Routes require the `terminal`
permission (admin and operator) and an enabled module. Sessions are owned by the creating user and
survive browser disconnects for the lifetime of the daemon.

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/terminal/sessions` | Own sessions; admins may pass `?all=1` |
| POST | `/api/terminal/sessions` | `{name, shell, cwd, cols, rows, isolated}` → session |
| GET | `/api/terminal/sessions/:id` | One session (owner or admin) |
| DELETE | `/api/terminal/sessions/:id` | Close a session (owner or admin) |
| POST | `/api/terminal/sessions/:id/input` | `{data, encoding}` where encoding is text, hex or base64 |
| POST | `/api/terminal/sessions/:id/resize` | `{cols, rows}` |
| GET | `/api/terminal/sessions/:id/output?after=&limit=` | Ordered output chunks, base64 encoded |
| WS | `/api/terminal/ws/:id` | Live stream: binary output frames, JSON control/input frames |
| GET | `/api/terminal/commands?platform=&category=&q=&all=` | Command catalog (seeded + own custom) |
| POST | `/api/terminal/commands` | Add a custom command `{name, command, category, platform, description, quick}` |
| PATCH | `/api/terminal/commands/:id` | Edit a command or toggle `quick` |
| DELETE | `/api/terminal/commands/:id` | Delete a command |
| POST | `/api/terminal/commands/restore` | Re-insert deleted built-in commands (admin) |

Session states are `starting`, `running`, `closing`, `exited`, `stopped` and `error`. Output
chunks carry `seq` and base64 `data`; `nextSeq`, `firstSeq`, `truncated` and `missed` describe the
bounded scrollback (256 KiB). `shell` must be an absolute executable; `cwd` must be an absolute
directory. Limits: 4 running sessions per user, 32 total.

`isolated: true` runs the PTY in a `--terminal-child` process. The parent keeps the id, owner,
name, input/resize/redraw proxying and a cached 256 KiB scrollback; its snapshot adds `isolated`
and the child `pid`. The child's PTY state and exit code remain authoritative.

An isolated session is supervised while it exists. If the child process dies, the supervisor
spawns a fresh shell for the same session and the snapshot reports a new `pid`; the previous
scrollback is dropped, so attached WebSocket clients receive `{"type":"reset"}` before the new
output. A normal shell `exit` is not a crash: the child stays alive with status `exited` so the
output and exit code remain readable. Deleting the session unregisters it first, then stops and
reaps the child.

The daemon seeds a command catalog into SQLite on first migration (Linux and Windows, grouped by
system/CPU/disk/network/process/users/files/packages/services/logs/security/containers/development).
Built-ins and custom snippets are searchable by command, name, description and tags. Custom
commands belong to their creator; admins can edit/delete any entry and restore deleted built-ins.
`quick: true` pins an entry to the terminal quick bar.

The WebSocket upgrade checks the session cookie, module flag, role, terminal ownership and the
`Origin` header. Server messages:

- binary frames: terminal output bytes (feed them to a UTF-8 terminal emulator);
- `{"type":"attached","id":...}` on attach, followed by the retained scrollback;
- `{"type":"reset"}` when the client fell behind the scrollback ring;
- `{"type":"exit","state":"exited","code":0}` after the process exits;
- `{"type":"error","error":"..."}` for input failures.

Client messages: `{"type":"input","data":"...","encoding":"text|hex|base64"}`,
`{"type":"resize","cols":100,"rows":30}` and `{"type":"ping"}`. The server sends SIGWINCH on
attach so full-screen programs repaint.

## Desktop files

The desktop Files app uses the `files` routes. Access is gated by the `files.read`,
`files.write` and `files.delete` capabilities (role defaults plus per-user overrides; see
`GET /api/auth/me`) and by the user's configured roots:

- an administrator with no roots is unrestricted and may browse the whole filesystem;
- any other account with no roots has no file access;
- otherwise every resolved path must stay inside one of the configured roots. Paths are
  canonicalised before the check, so symlinks cannot escape a root.

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/files/roots` | Allowed roots (and `unrestricted`) |
| GET | `/api/files/list?path=` | Directory listing (5000-entry cap) |
| GET | `/api/files/read?path=&max=` | Text/base64 preview (default 2 MiB, max 8 MiB) |
| PUT | `/api/files/write` | `{path, content, encoding: text\|base64, expectedHash?}` |
| POST | `/api/files/mkdir` | `{path}` |
| POST | `/api/files/rename` | `{from, to}` |
| POST | `/api/files/delete` | `{path, permanent?: bool, confirm?: bool}` |
| GET | `/api/files/download?path=` | Raw file download (streamed) |
| GET | `/api/files/trash` | Recycle bin for the current user |
| POST | `/api/files/trash/restore` | `{id}` |
| POST | `/api/files/trash/purge` | `{id}` |
| POST | `/api/files/upload/init` | `{path, size}` → `{uploadId}` |
| PUT | `/api/files/upload/:id` | Raw chunk; headers `x-upload-offset`, `x-upload-final` |

Writes use a temporary file and an atomic replace. `expectedHash` (the SHA-256 returned by
`read`) detects edits made since the file was opened and returns `409 conflict`. Deletes move
items into `<data>/trash/<user>/<id>/` by default; `permanent: true` requires `confirm: true`
and removes the item. Chunked uploads accept up to 16 MiB per request and are finalised with
`x-upload-final: 1`. Writes, deletes, trash operations, uploads and downloads are written to the
audit log.

## Processes

The desktop Task manager uses the `process` routes. `GET` requires `process.read`; `kill`
requires `process.kill` (an administrator-only default that can be overridden per user).

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/processes` | `{system, processes}`; CPU is sampled from the previous call |
| POST | `/api/processes/:pid/kill` | `{force?: bool}` → SIGTERM, or SIGKILL when forced |

Linux metrics come from `/proc` (`stat`, `status`, `cmdline`, `meminfo`, `loadavg`,
`uptime`); Windows uses Toolhelp32 plus `GetProcessTimes`/`GetProcessMemoryInfo`. The first
snapshot reports 0% CPU because usage is a delta between calls. PID 1 (and PID 4 on Windows)
and the uvscope process itself are protected. Every kill is audited.

## Browser agent

The desktop Browser app renders a headless Chromium running on the host. `GET
/api/browser/status` (requires `browser.use`) returns:

```json
{"ok": true, "url": "https://host.example:8447", "token": "…",
 "proxyPort": 8447, "agentPort": 18790}
```

The agent is expected on `127.0.0.1:18790` and is exposed through the uvscope reverse proxy
on `8447`. It accepts a WebSocket at `/ws?token=<token>&session=<id>`; frames are binary
(`4-byte JSON header length`, JSON `{"type":"frame","width","height"}`, JPEG). Client messages
are JSON: `configure`, `navigate`, `back`, `forward`, `reload`, `mouse`, `wheel`, `key`,
`text`, `touch` and `ping`. `configure` also accepts `downloadDir`, an absolute host
directory used for page downloads. The agent emits `{"type":"download","name","size","url"}`
and serves the file at `GET /downloads/<session>/<name>?token=…` with an attachment
disposition. The token lives in `<data-dir>/browser-token` (mode `0600`) and is only
returned by the authenticated status route. See `tools/desktop-services/` for the
user-service units and setup notes (including the optional Chrome executable used for
H.264/AAC video).

## VS Code

`GET /api/vscode/status` (requires `vscode.use`) returns the code-server HTTPS URL
(`https://<host>:8446/`), the plaintext password read from
`~/.config/code-server/config.yaml` (or `UVSCOPE_CODE_SERVER_CONFIG`), and whether a
password is available. The desktop VS Code app uses it to auto-submit the code-server
login form. `hashed-password:` entries cannot be recovered and fall back to the normal
login page.

## Service supervisor

`/api/supervisor` lists desired-state services of every kind (`proxy`, `listener`, `socks5`,
`terminal`) with `desired`, `running`, `restarts`, `lastError` and `updatedAt`. The watchdog polls
liveness every 2 s; a desired service that is not running is started again with exponential
backoff (2–60 s), and each attempt is recorded in `/api/supervisor/events`.

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/supervisor` | Snapshot of every supervised service (admin) |
| GET | `/api/supervisor/events?after=&limit=` | Restart/registration event log (admin) |
| POST | `/api/supervisor/:id/restart` | Stop and start a service on the daemon loop (admin) |
| POST | `/api/supervisor/:id/stop-runtime` | Stop the runtime but keep `desired`, so the watchdog restarts it (admin) |

Services register when they are created or loaded at startup. Stopping a proxy, listener or SOCKS5
server through its own stop route clears `desired`; deleting it unregisters the entry before the
runtime is removed. Terminals register only when `isolated` is true and stay desired until the
session is deleted or the module is disabled.

## Administration

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/settings` | Modules, update policy, data directory |
| PUT | `/api/settings` | `{modules, autoUpdateCheck, updateIntervalHours}` |
| GET | `/api/users` | List users |
| POST | `/api/users` | `{username, password, role}` |
| PATCH | `/api/users/:id` | `{role?, enabled?, password?}` |
| DELETE | `/api/users/:id` | Delete a user |
| POST | `/api/reset` | `{module}` where module is `http`, `tcpudp`, `tls`, `proxy`, `history` or `all` |

`module: "all"` stops proxies, removes the SQLite database, recreates the schema and returns
`{ "ok": true, "setupRequired": true }`.

## About / updates

| Method | Path | Description |
| --- | --- | --- |
| GET | `/api/about` | Version, libuvcpp/libuv, repository, cached stars and capabilities |
| GET | `/api/update/check?force=1` | Latest GitHub release from `Antruly/uvscope` |

The release check is cached for 15 minutes and can also run automatically at the configured
interval. It uses only the public GitHub API and sends no project or user data.
