# Desktop services

Two optional user services back the desktop apps:

| Service | Port | Purpose |
| --- | --- | --- |
| `code-server.service` | `127.0.0.1:18789` | Full VS Code for the **VS Code** app |
| `uvscope-browser.service` | `127.0.0.1:18790` | Headless Chromium screencast agent for the **Browser** app |

uvscope exposes them through its TLS reverse proxy:

- `8446` → `http://127.0.0.1:18789` (code-server)
- `8447` → `http://127.0.0.1:18790` (browser agent)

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
bind-addr: 127.0.0.1:18789
auth: password
password: <a strong password>
cert: false
```

Then copy `code-server.service` to `~/.config/systemd/user/`, reload systemd and
enable it. The first login inside the desktop app uses that password.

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
