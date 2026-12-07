# Desktop services

Two optional user services back the desktop apps:

| Service | Port | Purpose |
| --- | --- | --- |
| `code-server.service` | `[::]:8446` (HTTPS) | Full VS Code for the **VS Code** app |
| `uvscope-browser.service` | `127.0.0.1:18790` | Headless Chromium screencast agent for the **Browser** app |

The browser agent is exposed through uvscope's TLS reverse proxy on `8447`.
code-server terminates TLS itself on `8446`; the VS Code app embeds it directly
and auto-submits the login form with the password read through
`GET /api/vscode/status`.

The Browser app obtains the agent URL and shared token from
`GET /api/browser/status`; the token is stored in `<data-dir>/browser-token`
(`~/.local/share/uvscope/browser-token` by default, mode `0600`).

## Browser agent

```sh
cd tools/browser-agent
npm ci                 # or npm install
npx playwright install chromium
```

Copy `uvscope-browser.service` to `~/.config/systemd/user/`, then:

```sh
systemctl --user daemon-reload
systemctl --user enable --now uvscope-browser.service
curl -s http://127.0.0.1:18790/health
```

The agent launches Chromium without the OS sandbox (`--no-sandbox`) because the
service runs as an unprivileged user; keep port 18790 on loopback and treat the
shared token as a secret.

The unit also points `LD_LIBRARY_PATH` at `~/opt/chromium-deps/usr/lib/x86_64-linux-gnu`
for hosts where Playwright's Chromium runtime libraries are unpacked locally.
Remove that line if your distribution already has the libraries, or install them
with `sudo npx playwright install-deps chromium`.

Pages with Chinese, Japanese or Korean text need fonts available to the service
user. Install `fonts-noto-cjk` and `fonts-noto-color-emoji` through the package
manager, or unpack those `.deb` files into `~/.local/share/fonts`, run
`fc-cache -f`, and restart `uvscope-browser.service`.

For H.264/AAC video playback, point `UVSCOPE_BROWSER_EXECUTABLE` at a Chrome
build rather than Playwright's Chromium (the example unit uses
`~/opt/google-chrome/opt/google/chrome/chrome`). Downloads are written to the
directory selected in the Browser settings (default
`~/.local/share/uvscope/browser-downloads`) and served back through the agent.

## code-server

Install the standalone [code-server](https://github.com/coder/code-server)
release into `~/opt/code-server` and create
`~/.config/code-server/config.yaml`:

```yaml
bind-addr: "[::]:8446"
auth: password
password: <a strong password>
cert: /path/to/server.crt
cert-key: /path/to/server.key
```

Then copy `code-server.service` to `~/.config/systemd/user/`, reload systemd and
enable it. The desktop app reads the password from this config through the
authenticated status route and signs in automatically; use a plaintext
`password:` entry rather than `hashed-password:`.

The example unit disables code-server's WebSocket origin check with
`--trusted-origins "*"`, because the uvscope reverse proxy changes the Host
header. For a narrower setup, replace `"*"` with one repeated flag per origin
that reaches `8446`, for example
`--trusted-origins "example.com:8446" --trusted-origins "192.0.2.10:8446"`.
Code-server accepts one value per flag; passing several values after one flag
turns the extra values into workspace folders.

## Windows

The browser agent runs natively on Windows with `node index.mjs` and the same
environment variables. code-server is best hosted inside WSL2; configure the
service there and point uvscope's `8446` proxy at the WSL address instead of
`127.0.0.1`.
