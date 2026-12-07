const en: Record<string, string> = {
  'vscode.title': 'VS Code',
  'vscode.reload': 'Reload',
  'vscode.openExternal': 'Open in a new tab',
  'vscode.loading': 'Connecting to code-server…',
  'vscode.loadingHint':
    'VS Code runs as a code-server instance on the host. If this screen stays empty, check that the code-server service is running.',
  'vscode.autoLogin': 'Signed in automatically with the host code-server password.',
  'vscode.passwordHint':
    'The first sign-in uses the code-server password in ~/.config/code-server/config.yaml on the host.',
  'vscode.mobileHint':
    'The full VS Code interface is designed for a desktop. Use the open button for a full tab, or rotate to landscape.',
}

const zh: Record<string, string> = {
  'vscode.title': 'VS Code',
  'vscode.reload': '刷新',
  'vscode.openExternal': '在新标签页打开',
  'vscode.loading': '正在连接 code-server…',
  'vscode.loadingHint':
    'VS Code 以 code-server 形式运行在主机上。如果一直空白，请检查 code-server 服务是否已启动。',
  'vscode.autoLogin': '已使用主机 code-server 密码自动登录。',
  'vscode.passwordHint':
    '首次登录使用主机上的 ~/.config/code-server/config.yaml 里的 code-server 密码。',
  'vscode.mobileHint':
    '完整 VS Code 界面更适合桌面端。可用“在新标签页打开”，或横屏使用。',
}

export default { en, zh }
