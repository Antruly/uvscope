# Event schema

uvscope exposes several bounded, sequenced event streams. The HTTP API reads them with
`?after=<seq>&limit=<n>`; long-lived WebSocket terminals stream output separately. This page is the
1.x compatibility contract for those payloads.

## Compatibility policy

- Within 1.x, event fields may be **added**; existing field names, types and meanings do not
  change without a major release.
- Consumers must ignore unknown fields and unknown `type` values.
- `seq` is monotonic per stream and starts at 1. It is the cursor for `after`. Gaps mean the
  bounded buffer dropped older entries, not that the event was lost silently: the stream's
  `firstSeq`/`nextSeq` (where exposed) describe the retained window.
- Timestamps are ISO-8601 UTC strings. Proxy logs use `time`; other streams use `at`.
- Payloads are truncated at a fixed byte budget. Truncation is always explicit in the payload
  (`truncated: true`) and never changes the event type.
- No stream includes credentials, private keys or complete request/response bodies by default.

## Common envelope

Every stream event carries:

```json
{
  "seq": 12,
  "at": "2026-10-25T09:30:00Z",
  "type": "connected"
}
```

Supervisor events add `id` (service id), `name` and an optional `message`. Proxy logs add
`method`, `path`, `status` and optional `rule`, `action`, `latencyMs`, `error`, `message`.

## Service supervisor

`GET /api/supervisor/events?after=&limit=` returns:

| `type` | Meaning | Extra fields |
| --- | --- | --- |
| `registered` | A service was added to the watchdog | `message` describes desired state |
| `unregistered` | A service was removed (delete, module disable, reset) | — |
| `enabled` / `disabled` | `desired` changed | — |
| `restart-requested` | `POST /api/supervisor/:id/restart` | — |
| `fail-runtime` | `POST /api/supervisor/:id/stop-runtime` | — |
| `restart` | The watchdog started a desired service that was down | `message` |

Snapshot rows (`GET /api/supervisor`) contain `id`, `kind` (`proxy`, `listener`, `socks5`,
`terminal`), `name`, `desired`, `running`, `restarts`, `lastError` and `updatedAt`.

## Persistent TCP sessions

`GET /api/tcp/sessions/:id/events?after=&limit=`:

| `type` | Extra fields |
| --- | --- |
| `connected` | — |
| `recv` | `payload` (see below) |
| `send` | `payload` |
| `closed` | `reason` |
| `peer-closed` | `fin` |
| `error` | `error` |

### Payload objects

Binary-safe payloads use one shape in TCP/UDP/listener events:

```json
{
  "length": 12,
  "truncated": false,
  "hex": "68 65 6c 6c 6f 0a ...",
  "encoding": "utf8",
  "text": "hello"
}
```

`encoding` is `utf8` or `base64` (binary payloads use `base64` instead of `text`). `length` is the
original byte count; `truncated` means the retained sample is shorter than `length`.

## TCP / UDP listeners

`GET /api/transport/listeners/:id/events?after=&limit=`:

| `type` | Extra fields |
| --- | --- |
| `started` | — |
| `stopped` | — |
| `error` | `error` |
| `accepted` | `sessionId`, `peer` |
| `session-closed` | `sessionId` (see the per-session `closed`/`error` event for the reason) |
| `datagram` | `peer`, `partial`, `payload` |
| `sent` | `peer`, `payload` (UDP send succeeded, including forwarded replies) |
| `tls-hello` | `sessionId`, `sni`, `alpn[]`, `version` (forwarded TLS ClientHello metadata) |
| `tls-ready` | `sessionId`, `version`, `alpn`, `sni` (HTTPS interception handshake succeeded; `alpn` is the selected protocol string or `""`, `sni` is the ClientHello SNI or `""`) |

Per-session events (`.../sessions/:sid/events`) use the same envelope:

| `type` | Extra fields |
| --- | --- |
| `accepted` | `peer` |
| `recv` | `payload` (client→upstream bytes when forwarding) |
| `send` | `payload` (upstream→client bytes when forwarding) |
| `closed` | `reason` |
| `peer-closed` | `fin` |
| `error` | `error` |
| `tls-hello` | `sessionId`, `sni`, `alpn[]`, `version` |
| `tls-ready` | `sessionId`, `version`, `alpn`, `sni` (HTTPS interception only) |

`peer` is `"host:port"`. UDP datagrams also report `partial` when the datagram was clipped at the
receive buffer size. A forwarding listener keeps `state: "listening"` when an upstream dial fails;
the failure is recorded as a session `error` event. `tls-hello` is emitted at most once per
connection after the ClientHello is fully parsed, and sniffing stops for that connection.
`tls-ready` is emitted once for an HTTPS interception session after the client-side TLS handshake
succeeds, with the negotiated TLS version, selected ALPN protocol string (empty when none) and the
ClientHello SNI (empty when absent).

### Traffic ring

`GET /api/transport/listeners/:id/traffic?after=&limit=` returns `{ok, events[], firstSeq,
nextSeq}`. Each event has:

```json
{
  "seq": 7,
  "at": "2026-10-25T09:30:00Z",
  "sessionId": "936a4ff67a5d79bce05d89aa",
  "direction": "c2s",
  "payload": { "length": 65, "truncated": false, "hex": "47 45 54 ...", "encoding": "utf8", "text": "GET / HTTP/1.1\r\n..." }
}
```

- `direction` is `c2s` (client to upstream) or `s2c` (upstream to client).
- For TCP forwarding `sessionId` is the accepted session id. For UDP forwarding it is the client
  `host:port` key.
- For `intercept: "https"`, traffic events (and per-session `recv`/`send` payloads and byte
  counters) contain the decrypted plaintext, not TLS ciphertext. Plain TCP/UDP forwarding records
  the raw wire bytes.
- The payload object is the same binary-safe shape as the payload objects above, sampled at 16 KiB.
- `firstSeq` is the oldest retained event sequence (0 when empty); `nextSeq` is the newest assigned
  sequence (0 when the ring has never received an event or was cleared). Events with
  `seq <= after` are skipped. The ring keeps 2000 events / 4 MiB per listener.

### Capture objects

`GET /api/transport/listeners/:id/captures` and `.../captures/:cid` expose protocol captures.
The common fields on every capture are:

| Field | Meaning |
| --- | --- |
| `id` | Stable opaque capture id (used by detail and export URLs) |
| `seq` | Monotonic per-listener insertion sequence (newest-first listing) |
| `at` | ISO-8601 UTC insertion timestamp |
| `sessionId` | Accepted session id that produced the capture |
| `category` | `plain-http`, `https`, `mysql-tls` or `plain-mysql` |
| `summary` | One-line human summary, e.g. `GET http://host/path` |
| `truncated` | True when a header/body sample was trimmed |
| `bytes` | Original request + response body byte count |

Cleartext HTTP/1.x forwarding with `sniff: true` records `plain-http`. HTTPS interception
(`intercept: "https"` with `sniff: true`) records `https` captures from the decrypted plaintext,
using the same fields as `plain-http` with `category: "https"`, `scheme: "https"`,
`url: "https://" + host + target` and `summary: "<METHOD> https://<host><target>"`. The remaining
categories (`mysql-tls`, `plain-mysql`) are reserved for later interception phases and are
reported as `0` in `categories`. Capture fields may be added within 1.x but existing names and
types are stable.

A `plain-http` / `https` capture adds:

| Field | Meaning |
| --- | --- |
| `method` | Request method |
| `scheme` | `"http"` for plain-http, `"https"` for https interception |
| `host` | Request `Host` header value (including port when present), or listener host |
| `url` | `"<scheme>://" + host + target` (or the absolute target when the request used one) |
| `path` | Request target (path plus query) |
| `status` | Response status code |
| `requestHeaders` / `responseHeaders` | Arrays of `{name, value}` in wire order |
| `requestBody` / `responseBody` | Binary-safe payload objects (`length` is the decoded body length, `hex`, `encoding`, `text` or `base64`, `truncated`) |
| `contentType` | Trimmed response `Content-Type` header (empty string when absent) |
| `requestBytes` / `responseBytes` | Wire bytes observed for the request/response head and body |
| `startedAt` / `durationMs` | Request start timestamp and wall-clock exchange duration |

The list endpoint omits `requestHeaders`, `responseHeaders`, `requestBody` and `responseBody` from
each item; fetch `.../captures/:cid` for the complete object. Export with `?format=json` returns
the pretty-printed capture object (including those fields) as an attachment; `?format=text`
returns a plain-text rendering. Unpaired requests at connection EOF are not stored. For `https`
captures, non-HTTP decrypted plaintext produces no capture and parse failures never affect
forwarding; with `sniff: false` no captures are produced.

### Capture cache limits

Each listener cache defaults to 4 MiB (`cacheLimitBytes`). Entries are evicted oldest-first when
the serialized byte total exceeds the limit or the entry count exceeds 5000. A single entry that
cannot fit even after body samples are reduced is dropped. `totalBytes` in the list response is
the serialized byte total of retained entries and never exceeds `limitBytes`.

## SOCKS5 servers

`GET /api/socks5/servers/:id/events?after=&limit=`:

| `type` | Extra fields |
| --- | --- |
| `started` | `port` (actual bound port) |
| `stopped` | — |
| `error` | `error` |
| `session-end` | `sessionId`, `command`, `target`, `peer`, `endStatus`, `durationMs`, `bytesClientToTarget`, `bytesTargetToClient`, `udpDatagrams`, `udpBytes` |

Session records (`.../sessions`) use the same fields plus `state`, `endedAt`,
`bytesAvailable` and `error` when the session failed.

## Reverse proxy logs

`GET /api/proxies/:id/logs?after=&limit=` returns entries with `seq`, `time`, `method`, `path`,
`status` and, when relevant, `rule`, `action`, `latencyMs`, `error` or `message`. `method` is
`SYSTEM` for lifecycle entries (started, stopped, hot reload, supervisor restart) and the request
method for traffic. A WebSocket upgrade is logged with `status: 101` and `action: "upgrade"`.

## Backend WebSocket sessions

`GET /api/ws/sessions/:id/events?after=&limit=`:

| `type` | Extra fields |
| --- | --- |
| `connecting` | `url` |
| `open` | — |
| `error` | `error`, optional `detail`, `closeCode` |
| `sent` | `opcode` (`text`, `binary`, `ping`, `pong`), `size` |
| `text` | `text` or `base64` + `encoding`, `size`, `truncated` |
| `binary` | `base64`, `size`, `truncated` |
| `frame` | `opcode`, `opcodeId`, `fin`, `rsv1`, `masked`, `length`, `truncated` and a body field |
| `closing` | `code`, `reason` |
| `close` | `code`, `reason`, `clean` |

## Virtual terminal output

Terminal output is not an event log; it is a sequenced chunk stream exposed by both
`GET /api/terminal/sessions/:id/output?after=&limit=` and the terminal WebSocket:

```json
{
  "ok": true,
  "session": { "id": "...", "state": "running", "nextSeq": 42 },
  "chunks": [{ "seq": 41, "data": "base64-bytes" }],
  "firstSeq": 40,
  "nextSeq": 42,
  "truncated": false,
  "missed": false
}
```

`missed: true` means the client cursor is ahead of or older than the retained window; reset the
cursor to 0 (the WebSocket sends `{"type":"reset"}` and the UI clears xterm). A supervised
restart resets the sequence numbers because the new child starts a fresh stream.

## Terminal WebSocket control frames

| Direction | Message |
| --- | --- |
| Server → client | `{"type":"attached","id":"..."}` |
| Server → client | `{"type":"reset"}` |
| Server → client | `{"type":"exit","state":"exited","code":0}` |
| Server → client | `{"type":"error","error":"..."}` |
| Client → server | `{"type":"input","data":"...","encoding":"text\|hex\|base64"}` |
| Client → server | `{"type":"resize","cols":100,"rows":30}` |
| Client → server | `{"type":"ping"}` (server replies `{"type":"pong"}`) |

Output is sent as binary WebSocket frames; terminal input may also be sent as raw binary frames.
