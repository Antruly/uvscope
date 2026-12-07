const en: Record<string, string> = {
  'browser.back': 'Back',
  'browser.forward': 'Forward',
  'browser.reload': 'Reload',
  'browser.address': 'Enter a URL',
  'browser.go': 'Go',
  'browser.paste': 'Paste into page',
  'browser.openExternal': 'Open in a new tab',
  'browser.reconnect': 'Reconnect',
  'browser.connecting': 'Starting the host browser…',
  'browser.disconnected': 'The browser session is disconnected.',
  'browser.blank': 'New page',
  'browser.invalidUrl': 'Enter an http:// or https:// URL.',
  'browser.clipboardDenied': 'Clipboard access was denied.',
  'browser.error': 'The browser reported an error.',
  'browser.notice': 'Browser notice',
  'browser.permission': 'Your account does not have browser permission.',
  'browser.startTitle': 'A browser that runs on the host',
  'browser.startBody':
    'Pages load in headless Chromium on the uvscope host, so host DNS, intranet addresses and the host network are available. Enter a URL above to begin.',
  'browser.startHint': 'Click the page to type. Use the paste button for text.',
  'browser.mobileHint': 'Pinch to zoom · tap the page to type',
}

const zh: Record<string, string> = {
  'browser.back': '后退',
  'browser.forward': '前进',
  'browser.reload': '刷新',
  'browser.address': '输入网址',
  'browser.go': '打开',
  'browser.paste': '粘贴到页面',
  'browser.openExternal': '在新标签页打开',
  'browser.reconnect': '重新连接',
  'browser.connecting': '正在启动主机浏览器…',
  'browser.disconnected': '浏览器会话已断开。',
  'browser.blank': '新页面',
  'browser.invalidUrl': '请输入 http:// 或 https:// 地址。',
  'browser.clipboardDenied': '剪贴板访问被拒绝。',
  'browser.error': '浏览器返回了错误。',
  'browser.notice': '浏览器提示',
  'browser.permission': '当前账号没有浏览器权限。',
  'browser.startTitle': '运行在主机上的浏览器',
  'browser.startBody':
    '页面在 uvscope 主机的无头 Chromium 中加载，因此可以使用主机的 DNS、内网地址和网络环境。在上方输入网址开始。',
  'browser.startHint': '点击页面后可输入；文本可用粘贴按钮。',
  'browser.mobileHint': '双指缩放 · 点击页面输入',
}

export default { en, zh }
