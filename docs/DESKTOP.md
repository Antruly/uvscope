# Desktop

The desktop is a full-screen web shell served by uvscope at `/desktop` (also
reachable from the sidebar). It is one Vue application, so the layout is
identical on Linux and Windows; the apps operate on the host through uvscope's
APIs.

## Apps

| App | Backend | Capability |
| --- | --- | --- |
| Terminal | Unix PTY / Windows ConPTY + WebSocket | `terminal.use` |
| Files | `/api/files/*`, per-user roots, recycle bin | `files.read` / `files.write` / `files.delete` |
| Task manager | `/api/processes`, Linux `/proc` / Windows Toolhelp | `process.read` / `process.kill` |
| Browser | Playwright Chromium agent on the host | `browser.use` |
| VS Code | code-server (iframe) | `vscode.use` |
| HTTP, WebSocket, TCP/UDP, SOAP, TLS, Proxy | existing uvscope modules | role defaults |

Capabilities are role defaults plus per-user overrides; administrators also
assign filesystem roots. See **Users & Roles → lock icon**. A user with
`files.read` but no roots sees an explanatory empty state. `files.write` and
`files.delete` are separate, and deletes go to a per-user recycle bin unless
`permanent: true` is sent with `confirm: true`.

## Ports

| Port | Service |
| --- | --- |
| `8788` | uvscope workbench (HTTPS) |
| `8446` | code-server HTTPS (direct, dual-stack) |
| `8447` | uvscope reverse proxy → browser agent (`127.0.0.1:18790`) |

The browser agent binds loopback only; code-server terminates TLS itself on
`8446`. Their user-service units and setup notes live in
[`tools/desktop-services/`](../tools/desktop-services/). The browser agent
requires Playwright's Chromium and a shared token stored at
`<data-dir>/browser-token` (mode `0600`); `GET /api/browser/status` returns the
token only to accounts with `browser.use`.

## Browser agent

`tools/browser-agent/` is a small Node service:

```sh
cd tools/browser-agent
npm ci
npx playwright install chromium
```

It starts headless Chromium, streams JPEG frames through
`Page.startScreencast`, and forwards mouse, keyboard, wheel and multi-touch
input. Pages use the host's DNS and network. Client frames are binary
(`4-byte header length`, JSON header, JPEG); JSON control messages are described
in [`docs/API.md`](API.md#browser-agent).

The agent runs Chromium with `--no-sandbox` because it runs as an unprivileged
user. Keep `18790` on loopback and treat the token as a secret. Sites that
detect automation may still block the browser; CAPTCHAs can be solved in the
streamed view. DRM video and audio are not supported.

## VS Code

`code-server` terminates HTTPS directly on `[::]:8446` with the workbench
certificate. Its password in `~/.config/code-server/config.yaml` is read by
`GET /api/vscode/status` (requires `vscode.use`); the VS Code app auto-submits
the login form, so users do not type it. On Windows, run code-server in WSL2 and
publish its HTTPS port on `8446`; the browser agent itself can run natively on
Windows.

## Notes and limitations

- The `8446` and `8447` listeners use the workbench certificate. If the browser
  does not trust that certificate, the iframe / WebSocket will fail; install the
  certificate authority or use a publicly trusted certificate.
- File operations are synchronous in the daemon; very large directories or
  cross-filesystem recycle-bin moves can briefly block the event loop.
- The browser agent does not implement file upload pickers or downloads yet.
- Mobile VS Code is usable in landscape; the desktop shell itself switches to a
  full-screen app mode with an app grid and dock.
