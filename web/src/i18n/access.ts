const en: Record<string, string> = {
  'users.action.access': 'Desktop & file access',
  'users.access.eyebrow': 'Access',
  'users.access.hint':
    'These capabilities override the role defaults for this account. File access is also limited to the roots below.',
  'users.access.cancel': 'Cancel',
  'users.access.save': 'Save access',
  'users.access.saved': 'Access updated',

  'users.capability.desktop.use': 'Desktop',
  'users.capability.terminal.use': 'Terminal',
  'users.capability.files.read': 'Read files',
  'users.capability.files.write': 'Write files',
  'users.capability.files.delete': 'Delete files (trash)',
  'users.capability.process.read': 'View processes',
  'users.capability.process.kill': 'Kill processes',
  'users.capability.browser.use': 'Embedded browser',
  'users.capability.vscode.use': 'VS Code',
  'users.capability.reset': 'Reset to role defaults',

  'users.files.title': 'Filesystem roots',
  'users.files.hint':
    'Only these directories can be browsed by this account. Empty means no file access.',
  'users.files.adminHint':
    'Administrators with no roots have unrestricted filesystem access. Add roots to narrow the scope.',
  'users.files.unrestricted': 'Unrestricted (no roots configured)',
  'users.files.empty': 'No roots configured',
  'users.files.add': 'Add',
  'users.files.remove': 'Remove root',
  'users.files.placeholder': '/home/user/work or C:\\Users\\...',
}

const zh: Record<string, string> = {
  'users.action.access': '桌面与文件权限',
  'users.access.eyebrow': '权限',
  'users.access.hint':
    '这些能力会覆盖该账号的角色默认值；文件访问还会受下面的根目录限制。',
  'users.access.cancel': '取消',
  'users.access.save': '保存权限',
  'users.access.saved': '权限已更新',

  'users.capability.desktop.use': '桌面',
  'users.capability.terminal.use': '终端',
  'users.capability.files.read': '读取文件',
  'users.capability.files.write': '写入文件',
  'users.capability.files.delete': '删除文件（回收站）',
  'users.capability.process.read': '查看进程',
  'users.capability.process.kill': '结束进程',
  'users.capability.browser.use': '内置浏览器',
  'users.capability.vscode.use': 'VS Code',
  'users.capability.reset': '恢复角色默认',

  'users.files.title': '文件根目录',
  'users.files.hint': '该账号只能浏览这些目录；留空表示没有文件权限。',
  'users.files.adminHint': '管理员留空表示不受限；添加根目录可以收窄访问范围。',
  'users.files.unrestricted': '不受限（未配置根目录）',
  'users.files.empty': '未配置根目录',
  'users.files.add': '添加',
  'users.files.remove': '移除根目录',
  'users.files.placeholder': '/home/user/work 或 C:\\Users\\...',
}

export default { en, zh }
