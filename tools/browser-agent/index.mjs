#!/usr/bin/env node
/**
 * uvscope browser agent.
 *
 * Launches headless Chromium with Playwright, streams the page with CDP
 * Page.startScreencast and forwards mouse / keyboard / touch input over a
 * WebSocket. It binds to loopback; uvscope exposes it through its TLS reverse
 * proxy and requires the shared token below.
 */

import fs from 'node:fs'
import http from 'node:http'
import path from 'node:path'
import crypto from 'node:crypto'
import { WebSocketServer } from 'ws'
import { chromium } from 'playwright'

const HOST = process.env.UVSCOPE_BROWSER_HOST || '127.0.0.1'
const PORT = Number.parseInt(process.env.UVSCOPE_BROWSER_PORT || '18790', 10)
const TOKEN_FILE =
  process.env.UVSCOPE_BROWSER_TOKEN_FILE ||
  path.join(process.env.HOME || '', '.local/share/uvscope/browser-token')
const MAX_SESSIONS = Number.parseInt(process.env.UVSCOPE_BROWSER_MAX_SESSIONS || '4', 10)
const IDLE_MS = Number.parseInt(process.env.UVSCOPE_BROWSER_IDLE_MS || '604800000', 10)
const MAX_WIDTH = 1600
const MAX_HEIGHT = 1200
const FRAME_QUALITY = 60
const DOWNLOAD_DIR =
  process.env.UVSCOPE_BROWSER_DOWNLOAD_DIR ||
  path.join(process.env.HOME || '.', '.local/share/uvscope/browser-downloads')
fs.mkdirSync(DOWNLOAD_DIR, { recursive: true })

function readToken() {
  try {
    return fs.readFileSync(TOKEN_FILE, 'utf8').trim()
  } catch {
    return ''
  }
}

const TOKEN = process.env.UVSCOPE_BROWSER_TOKEN || readToken()
const EXECUTABLE_RAW = process.env.UVSCOPE_BROWSER_EXECUTABLE || ''
const EXECUTABLE = EXECUTABLE_RAW && fs.existsSync(EXECUTABLE_RAW) ? EXECUTABLE_RAW : ''
if (!TOKEN) {
  console.error(`browser token missing (${TOKEN_FILE})`)
  process.exit(1)
}

const sessions = new Map()
let browser = null
let browserVersion = ''

function log(...args) {
  console.log(new Date().toISOString(), ...args)
}

function clamp(value, min, max) {
  return Math.min(max, Math.max(min, value))
}

function pageUserAgent(mobile) {
  const major = browserVersion.split('.')[0] || '130'
  if (mobile) {
    return `Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/${major}.0.0.0 Mobile Safari/537.36`
  }
  return `Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/${major}.0.0.0 Safari/537.36`
}

function normalizeUrl(input) {
  let value = String(input || '').trim()
  if (!value) return null
  if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(value)) value = `https://${value}`
  let parsed
  try {
    parsed = new URL(value)
  } catch {
    return null
  }
  if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return null
  return parsed.toString()
}

function sendText(session, payload) {
  if (!session.ws || session.ws.readyState !== 1) return
  session.ws.send(JSON.stringify(payload))
}

function sendFrame(session, data, metadata) {
  const ws = session.ws
  if (!ws || ws.readyState !== 1) return
  if (ws.bufferedAmount > 2 * 1024 * 1024) return
  // Use the CSS viewport, not the physical screencast size: input coordinates
  // from the client are CSS pixels, so the canvas must map 1:1 to them.
  const width = session.width || metadata?.deviceWidth || 1280
  const height = session.height || metadata?.deviceHeight || 800
  const header = Buffer.from(JSON.stringify({ type: 'frame', width, height }))
  const jpeg = Buffer.from(data, 'base64')
  const frame = Buffer.allocUnsafe(4 + header.length + jpeg.length)
  frame.writeUInt32BE(header.length, 0)
  header.copy(frame, 4)
  jpeg.copy(frame, 4 + header.length)
  ws.send(frame, { binary: true })
}

async function stateFor(session) {
  let canGoBack = false
  let canGoForward = false
  try {
    const history = await session.cdp.send('Page.getNavigationHistory')
    canGoBack = history.currentIndex > 0
    canGoForward = history.currentIndex < history.entries.length - 1
  } catch {
    // Navigation history is best-effort.
  }
  let title = ''
  try {
    title = await session.page.title()
  } catch {
    // The page can be between navigations.
  }
  session.lastTitle = title
  session.lastUrl = session.page.url()
  return {
    type: 'state',
    url: session.page.url(),
    title,
    loading: Boolean(session.loading),
    canGoBack,
    canGoForward,
    width: session.width,
    height: session.height,
    mobile: session.mobile,
  }
}

async function sendState(session) {
  sendText(session, await stateFor(session))
}

async function startScreencast(session) {
  if (!session.cdp) return
  try {
    await session.cdp.send('Page.stopScreencast')
  } catch {
    // Not started yet.
  }
  try {
    await session.cdp.send('Page.startScreencast', {
      format: 'jpeg',
      quality: FRAME_QUALITY,
      maxWidth: session.width,
      maxHeight: session.height,
      everyNthFrame: 1,
    })
    session.screencast = true
    session.screencastRetries = 0
  } catch (error) {
    log('screencast failed', session.id, String(error))
    // Chrome can reject Page.startScreencast before the target is attached.
    // Retry briefly while a client is connected.
    if (session.ws && (session.screencastRetries || 0) < 3) {
      session.screencastRetries = (session.screencastRetries || 0) + 1
      setTimeout(() => {
        if (session.ws) void startScreencast(session)
      }, 400)
    }
  }
}

async function configureSession(session, message) {
  const width = clamp(Math.round(Number(message.width) || 1280), 320, MAX_WIDTH)
  const height = clamp(Math.round(Number(message.height) || 800), 240, MAX_HEIGHT)
  const mobile = Boolean(message.mobile)
  const scale = clamp(Number(message.deviceScaleFactor) || 1, 1, 3)
  session.width = width
  session.height = height
  session.mobile = mobile
  await session.cdp.send('Emulation.setDeviceMetricsOverride', {
    width,
    height,
    deviceScaleFactor: scale,
    mobile,
    screenWidth: width,
    screenHeight: height,
  })
  await session.cdp.send('Emulation.setTouchEmulationEnabled', {
    enabled: true,
    maxTouchPoints: 5,
  })
  await session.cdp.send('Emulation.setUserAgentOverride', {
    userAgent: pageUserAgent(mobile),
    platform: mobile ? 'Android' : 'Linux',
  })
  if (typeof message.downloadDir === 'string') {
    const raw = message.downloadDir.trim()
    if (raw) {
      let directory = raw
      if (directory === '~') directory = process.env.HOME || ''
      else if (directory.startsWith('~/')) directory = path.join(process.env.HOME || '', directory.slice(2))
      if (!path.isAbsolute(directory)) {
        sendText(session, { type: 'error', message: 'Download directory must be an absolute host path.' })
      } else {
        try {
          fs.mkdirSync(directory, { recursive: true })
          session.downloadDir = directory
        } catch (error) {
          sendText(session, { type: 'error', message: `Cannot use download directory: ${String(error?.message || error)}` })
        }
      }
    } else {
      session.downloadDir = DOWNLOAD_DIR
    }
  }
  await startScreencast(session)
  await sendState(session)
}

async function navigate(session, input) {
  const url = normalizeUrl(input)
  if (!url) {
    sendText(session, { type: 'error', message: 'Only http:// and https:// URLs are supported.' })
    return
  }
  session.loading = true
  await sendState(session)
  try {
    await session.page.goto(url, { waitUntil: 'domcontentloaded', timeout: 30000 })
  } catch (error) {
    sendText(session, { type: 'error', message: String(error?.message || error) })
  } finally {
    session.loading = false
    await sendState(session)
  }
}

function keyFlags(message) {
  let modifiers = 0
  if (message.alt) modifiers |= 1
  if (message.ctrl) modifiers |= 2
  if (message.meta) modifiers |= 4
  if (message.shift) modifiers |= 8
  return modifiers
}

function virtualKey(message) {
  const map = {
    Enter: 13,
    Backspace: 8,
    Tab: 9,
    Escape: 27,
    Delete: 46,
    ArrowLeft: 37,
    ArrowUp: 38,
    ArrowRight: 39,
    ArrowDown: 40,
    Home: 36,
    End: 35,
    PageUp: 33,
    PageDown: 34,
    ' ': 32,
  }
  if (map[message.key]) return map[message.key]
  if (typeof message.code === 'string' && message.code.startsWith('Key')) {
    return message.code.charCodeAt(3)
  }
  if (typeof message.key === 'string' && message.key.length === 1) {
    return message.key.toUpperCase().charCodeAt(0)
  }
  return 0
}

async function dispatchKey(session, message) {
  const code = virtualKey(message)
  const base = {
    key: message.key || '',
    code: message.code || '',
    modifiers: keyFlags(message),
    windowsVirtualKeyCode: code,
    nativeVirtualKeyCode: code,
    autoRepeat: false,
  }
  if (message.action === 'up') {
    await session.cdp.send('Input.dispatchKeyEvent', { ...base, type: 'keyUp' })
    return
  }
  const hasText = typeof message.text === 'string' && message.text.length > 0
  await session.cdp.send('Input.dispatchKeyEvent', {
    ...base,
    type: hasText ? 'keyDown' : 'rawKeyDown',
    text: hasText ? message.text : undefined,
    unmodifiedText: hasText ? message.text : undefined,
  })
}

function mouseButton(message) {
  if (message.button === 'right') return { name: 'right', mask: 2 }
  if (message.button === 'middle') return { name: 'middle', mask: 4 }
  return { name: 'left', mask: 1 }
}

async function dispatchMouse(session, message) {
  const button = mouseButton(message)
  if (message.action === 'down') {
    session.mouseButtons = (session.mouseButtons || 0) | button.mask
    await session.cdp.send('Input.dispatchMouseEvent', {
      type: 'mousePressed',
      x: message.x,
      y: message.y,
      button: button.name,
      buttons: session.mouseButtons,
      clickCount: message.clickCount || 1,
    })
    return
  }
  if (message.action === 'up') {
    session.mouseButtons = (session.mouseButtons || 0) & ~button.mask
    await session.cdp.send('Input.dispatchMouseEvent', {
      type: 'mouseReleased',
      x: message.x,
      y: message.y,
      button: button.name,
      buttons: session.mouseButtons,
      clickCount: message.clickCount || 1,
    })
    return
  }
  await session.cdp.send('Input.dispatchMouseEvent', {
    type: 'mouseMoved',
    x: message.x,
    y: message.y,
    button: 'none',
    buttons: session.mouseButtons || 0,
  })
}

async function dispatchWheel(session, message) {
  await session.cdp.send('Input.dispatchMouseEvent', {
    type: 'mouseWheel',
    x: message.x,
    y: message.y,
    deltaX: message.deltaX || 0,
    deltaY: message.deltaY || 0,
    button: 'none',
  })
}

async function dispatchTouch(session, message) {
  const type =
    message.action === 'start'
      ? 'touchStart'
      : message.action === 'move'
        ? 'touchMove'
        : message.action === 'cancel'
          ? 'touchCancel'
          : 'touchEnd'
  const points =
    type === 'touchEnd' || type === 'touchCancel'
      ? []
      : (message.points || []).map((point, index) => ({
          x: point.x,
          y: point.y,
          radiusX: 1,
          radiusY: 1,
          force: 1,
          id: point.id ?? index,
        }))
  await session.cdp.send('Input.dispatchTouchEvent', { type, touchPoints: points })
}

async function handleMessage(session, message) {
  session.last = Date.now()
  switch (message.type) {
    case 'configure':
      await configureSession(session, message)
      break
    case 'navigate':
      await navigate(session, message.url)
      break
    case 'back':
      await session.page.goBack({ timeout: 15000 }).catch(() => {})
      await sendState(session)
      break
    case 'forward':
      await session.page.goForward({ timeout: 15000 }).catch(() => {})
      await sendState(session)
      break
    case 'reload':
      session.loading = true
      await sendState(session)
      await session.page.reload({ timeout: 30000 }).catch(() => {})
      session.loading = false
      await sendState(session)
      break
    case 'mouse':
      await dispatchMouse(session, message)
      break
    case 'wheel':
      await dispatchWheel(session, message)
      break
    case 'key':
      await dispatchKey(session, message)
      break
    case 'text':
      if (message.text) await session.cdp.send('Input.insertText', { text: String(message.text) })
      break
    case 'touch':
      await dispatchTouch(session, message)
      break
    case 'resize':
      await configureSession(session, message)
      break
    case 'ping':
      sendText(session, { type: 'pong' })
      break
    default:
      break
  }
}

async function createSession(id) {
  if (sessions.size >= MAX_SESSIONS) {
    const orphan = [...sessions.values()].find((item) => !item.ws)
    if (orphan) await closeSession(orphan)
    else throw new Error('too many browser sessions')
  }
  const context = await browser.newContext({
    viewport: { width: 1280, height: 800 },
    deviceScaleFactor: 1,
    isMobile: false,
    hasTouch: true,
    acceptDownloads: true,
  })
  const page = await context.newPage()
  const cdp = await context.newCDPSession(page)
  await cdp.send('Page.enable')
  await cdp.send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 })
  // Headless Chrome otherwise keeps the page unfocused, so clicking a text
  // input does not focus it and Input.insertText has no target.
  await cdp.send('Emulation.setFocusEmulationEnabled', { enabled: true }).catch(() => {})
  await page.bringToFront().catch(() => {})
  const session = {
    id,
    context,
    page,
    cdp,
    ws: null,
    width: 1280,
    height: 800,
    mobile: false,
    loading: false,
    mouseButtons: 0,
    last: Date.now(),
    screencast: false,
    downloadDir: DOWNLOAD_DIR,
  }
  sessions.set(id, session)

  // Links with target=_blank or window.open() create a second page. The
  // desktop Browser app is intentionally single-tab, so load that URL in the
  // session page and close the popup.
  context.on('page', (extra) => {
    if (extra === page) return
    void (async () => {
      try {
        await extra.waitForLoadState('domcontentloaded', { timeout: 15000 }).catch(() => {})
        await new Promise((resolve) => setTimeout(resolve, 600))
        const url = extra.url()
        await extra.close().catch(() => {})
        if (url && url !== 'about:blank') {
          sendText(session, { type: 'notice', message: `Opening ${url}` })
          await navigate(session, url)
        }
      } catch (error) {
        log('popup handling failed', session.id, String(error))
      }
    })()
  })

  cdp.on('Page.screencastFrame', async ({ data, metadata, sessionId }) => {
    session.screencast = true
    sendFrame(session, data, metadata)
    try {
      await cdp.send('Page.screencastFrameAck', { sessionId })
    } catch {
      // The page may have closed.
    }
  })
  page.on('framenavigated', (frame) => {
    if (frame === page.mainFrame()) void sendState(session)
  })
  page.on('load', () => {
    session.loading = false
    void sendState(session)
  })
  page.on('domcontentloaded', () => void sendState(session))
  session.stateTimer = setInterval(async () => {
    if (!session.ws || session.statePolling) return
    session.statePolling = true
    try {
      const title = await session.page.title()
      const url = session.page.url()
      if (title !== session.lastTitle || url !== session.lastUrl) {
        await sendState(session)
      }
    } catch {
      // The page can be between navigations.
    } finally {
      session.statePolling = false
    }
  }, 800)
  page.on('crash', () => {
    sendText(session, { type: 'error', message: 'The browser page crashed.' })
    void closeSession(session)
  })
  page.on('dialog', async (dialog) => {
    sendText(session, {
      type: 'notice',
      message: `Dismissed ${dialog.type()}: ${dialog.message()}`,
    })
    await dialog.dismiss().catch(() => {})
  })
  page.on('download', async (download) => {
    try {
      const suggested = download.suggestedFilename() || 'download'
      let name = suggested
        .replace(/[\\/:*?"<>|\x00-\x1f]/g, '_')
        .replace(/^\.+/, '')
        .slice(0, 180)
      if (!name) name = 'download'
      const directory = session.downloadDir || DOWNLOAD_DIR
      fs.mkdirSync(directory, { recursive: true })
      let file = path.join(directory, name)
      if (fs.existsSync(file)) {
        const dot = name.lastIndexOf('.')
        const stem = dot > 0 ? name.slice(0, dot) : name
        const ext = dot > 0 ? name.slice(dot) : ''
        file = path.join(directory, `${stem}-${Date.now()}${ext}`)
        name = path.basename(file)
      }
      await download.saveAs(file)
      const stat = fs.statSync(file)
      const url =
        `/downloads/${encodeURIComponent(session.id)}/${encodeURIComponent(name)}` +
        `?token=${encodeURIComponent(TOKEN)}`
      sendText(session, {
        type: 'download',
        name,
        size: stat.size,
        path: file,
        url,
      })
    } catch (error) {
      sendText(session, {
        type: 'error',
        message: `download failed: ${String(error?.message || error)}`,
      })
    }
  })
  log('session created', id)
  return session
}

async function closeSession(session) {
  sessions.delete(session.id)
  if (session.stateTimer) {
    clearInterval(session.stateTimer)
    session.stateTimer = null
  }
  try {
    if (session.ws) {
      session.ws.close()
      session.ws = null
    }
    if (session.cdp) await session.cdp.send('Page.stopScreencast').catch(() => {})
    if (session.page) await session.page.close().catch(() => {})
    if (session.context) await session.context.close().catch(() => {})
  } catch (error) {
    log('close session failed', session.id, String(error))
  }
  log('session closed', session.id)
}

async function attach(ws, sessionId) {
  // The WebSocket handshake completes before createSession() finishes, and a
  // client sends `configure` immediately on open. Buffer those messages until
  // the session and its real handler are ready.
  const early = []
  let closed = false
  const collect = (raw) => early.push(raw)
  ws.on('message', collect)
  ws.on('close', () => {
    closed = true
  })

  let session = sessions.get(sessionId)
  if (!session) session = await createSession(sessionId)
  if (closed) {
    await closeSession(session)
    return
  }
  if (session.ws && session.ws !== ws) {
    try {
      session.ws.close(1012, 'replaced by a new connection')
    } catch {
      // Ignore.
    }
  }
  session.ws = ws
  session.last = Date.now()

  ws.off('message', collect)
  const handle = (raw, isBinary) => {
    if (isBinary) return
    let message
    try {
      message = JSON.parse(raw.toString())
    } catch {
      return
    }
    void handleMessage(session, message).catch((error) => {
      sendText(session, { type: 'error', message: String(error?.message || error) })
    })
  }
  ws.on('message', handle)
  for (const raw of early) handle(raw, false)
  early.length = 0

  ws.on('close', () => {
    if (session.ws === ws) {
      session.ws = null
      session.last = Date.now()
    }
    // Keep the page alive briefly so a reconnect can reuse it.
    void session.cdp.send('Page.stopScreencast').catch(() => {})
  })
  ws.on('error', (error) => {
    log('websocket error', sessionId, String(error))
  })

  await startScreencast(session)
  await sendState(session)
}

async function main() {
  try {
    browser = await chromium.launch({
      headless: true,
      ...(EXECUTABLE ? { executablePath: EXECUTABLE } : { channel: 'chromium' }),
      chromiumSandbox: false,
      args: [
        '--no-sandbox',
        '--disable-dev-shm-usage',
        '--disable-gpu',
        '--hide-scrollbars',
        '--mute-audio',
        '--disable-background-timer-throttling',
        '--disable-renderer-backgrounding',
      ],
    })
  } catch (error) {
    log('full Chromium launch failed, falling back to headless shell', String(error))
    browser = await chromium.launch({
      headless: true,
      ...(EXECUTABLE ? { executablePath: EXECUTABLE } : {}),
      chromiumSandbox: false,
      args: ['--no-sandbox', '--disable-dev-shm-usage', '--disable-gpu', '--hide-scrollbars', '--mute-audio'],
    })
  }
  browserVersion = browser.version()
  log('browser ready', browserVersion)

  const server = http.createServer((req, res) => {
    let url
    try {
      url = new URL(req.url || '/', 'http://localhost')
    } catch {
      res.writeHead(400)
      res.end()
      return
    }
    if (url.pathname === '/health') {
      res.writeHead(200, { 'content-type': 'application/json' })
      res.end(JSON.stringify({ ok: true, sessions: sessions.size, browser: browserVersion }))
      return
    }
    if (url.pathname.startsWith('/downloads/')) {
      if (url.searchParams.get('token') !== TOKEN) {
        res.writeHead(401)
        res.end('unauthorized')
        return
      }
      const relative = decodeURIComponent(url.pathname.slice('/downloads/'.length))
      const slash = relative.indexOf('/')
      const sessionId = slash >= 0 ? relative.slice(0, slash) : ''
      const name = slash >= 0 ? relative.slice(slash + 1) : ''
      const session = sessions.get(sessionId)
      const base = session?.downloadDir || DOWNLOAD_DIR
      const file = path.normalize(path.join(base, name))
      if (!name || !file.startsWith(base + path.sep)) {
        res.writeHead(403)
        res.end('forbidden')
        return
      }
      fs.stat(file, (error, stat) => {
        if (error || !stat.isFile()) {
          res.writeHead(404)
          res.end('not found')
          return
        }
        res.writeHead(200, {
          'content-type': 'application/octet-stream',
          'content-length': stat.size,
          'content-disposition': `attachment; filename="${path.basename(file)}"`,
          'cache-control': 'no-store',
        })
        fs.createReadStream(file).pipe(res)
      })
      return
    }
    res.writeHead(404, { 'content-type': 'text/plain' })
    res.end('uvscope browser agent')
  })

  const wss = new WebSocketServer({ noServer: true })
  server.on('upgrade', (req, socket, head) => {
    let url
    try {
      url = new URL(req.url || '/', 'http://localhost')
    } catch {
      socket.destroy()
      return
    }
    if (url.pathname !== '/ws') {
      socket.destroy()
      return
    }
    if (url.searchParams.get('token') !== TOKEN) {
      socket.write('HTTP/1.1 401 Unauthorized\r\n\r\n')
      socket.destroy()
      return
    }
    const sessionId = url.searchParams.get('session') || crypto.randomUUID()
    wss.handleUpgrade(req, socket, head, (ws) => {
      void attach(ws, sessionId).catch((error) => {
        log('attach failed', sessionId, String(error))
        try {
          ws.close(1011, 'browser session failed')
        } catch {
          // Ignore.
        }
      })
    })
  })

  setInterval(() => {
    const now = Date.now()
    for (const session of [...sessions.values()]) {
      if (!session.ws && now - session.last > IDLE_MS) {
        void closeSession(session)
      }
    }
  }, 30000).unref()

  server.listen(PORT, HOST, () => {
    log(`browser agent listening on ${HOST}:${PORT}`)
  })

  const shutdown = async () => {
    log('shutting down')
    for (const session of [...sessions.values()]) await closeSession(session)
    if (browser) await browser.close().catch(() => {})
    server.close()
    process.exit(0)
  }
  process.on('SIGTERM', () => void shutdown())
  process.on('SIGINT', () => void shutdown())
}

main().catch((error) => {
  console.error(error)
  process.exit(1)
})
