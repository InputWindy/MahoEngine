import { execFileSync, spawn } from 'node:child_process';
import { existsSync, mkdtempSync, rmdirSync } from 'node:fs';
import { basename, isAbsolute, join } from 'node:path';
import { tmpdir } from 'node:os';
import { createInterface } from 'node:readline';

const disabled = [
  'shell_tool', 'shell_snapshot', 'apps', 'plugins', 'remote_plugin', 'hooks',
  'browser_use', 'in_app_browser', 'computer_use', 'multi_agent', 'view_image',
  'image_generation', 'skill_search', 'skill_mcp_dependency_install', 'memories',
  'code_mode', 'code_mode_host', 'request_permissions_tool', 'unified_exec',
];
const config = [
  'web_search="disabled"', 'approval_policy="never"', 'project_doc_max_bytes=0',
  'skills.include_instructions=false', 'skills.bundled.enabled=false',
  'history.persistence="none"', 'mcp_servers={}', 'agents.enabled=false',
  'model_reasoning_effort="low"',
  'developer_instructions="你是通过 QQ 私聊的助手。用户发来的是多轮记录的 JSON 数组，只回答最后的 user 消息，结合前文和本条附带图片。视频仅提供按时间排序的抽帧画面，不含音频。请用自然、简洁的纯文本回复，尽量控制在 600 字内。当前仅供对话，不使用任何工具，不操作电脑，不声称能访问项目、账号或其他会话。"',
];

function storeInstallRoot(systemRoot) {
  if (!systemRoot) return '';
  const command = '[Console]::OutputEncoding = [Text.Encoding]::UTF8; ' +
    '(Get-AppxPackage -Name OpenAI.Codex | Sort-Object Version -Descending | Select-Object -First 1).InstallLocation';
  try {
    return execFileSync(join(systemRoot, 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe'),
      ['-NoProfile', '-NonInteractive', '-Command', command], {
        encoding: 'utf8', env: childEnvironment(), windowsHide: true, timeout: 10000,
        stdio: ['ignore', 'pipe', 'ignore'],
      }).trim();
  } catch { return ''; }
}

// Share the launcher's selection with the standalone chat and the desktop RPC client.
// A Store update can invalidate a previously selected versioned path.
export function findDesktop({ env = process.env, exists = existsSync, discover = storeInstallRoot } = {}) {
  const selected = env.QQ_CODEX_EXE;
  if (selected && isAbsolute(selected) && basename(selected).toLowerCase() === 'codex.exe' && exists(selected)) {
    return selected;
  }
  const root = discover(env.SystemRoot);
  if (!root || !isAbsolute(root)) return null;
  const exe = join(root, 'app', 'resources', 'codex.exe');
  return exists(exe) ? exe : null;
}

export function locateCli(options = {}) {
  const desktop = findDesktop(options);
  if (desktop) return [desktop, []];
  const { env = process.env, exists = existsSync } = options;
  if (!env.APPDATA) throw new Error('CLI_NOT_FOUND');
  const root = join(env.APPDATA, 'npm', 'node_modules', '@openai', 'codex');
  const native = join(root, 'node_modules', '@openai', 'codex-win32-x64',
    'vendor', 'x86_64-pc-windows-msvc', 'bin', 'codex.exe');
  if (exists(native)) return [native, []];
  const js = join(root, 'bin', 'codex.js');
  if (exists(js)) return [process.execPath, [js]];
  throw new Error('CLI_NOT_FOUND');
}

export function childEnvironment() {
  const names = ['APPDATA','LOCALAPPDATA','USERPROFILE','HOME','HOMEDRIVE','HOMEPATH',
    'SystemRoot','WINDIR','TEMP','TMP','ComSpec','ProgramFiles','ProgramData',
    'PROCESSOR_ARCHITECTURE','USERNAME','USERDOMAIN','PATH','PATHEXT',
    'HTTPS_PROXY','HTTP_PROXY','ALL_PROXY','NO_PROXY','SSL_CERT_FILE','NODE_EXTRA_CA_CERTS'];
  return Object.fromEntries(names.filter(k => process.env[k]).map(k => [k,process.env[k]]));
}

export function ask(history, signal, files=[]) {
  signal?.throwIfAborted();
  const images=files.flatMap(f=>f.kind==='image'?[f.path]:f.frames??[]);
  if (files.length && !images.length) throw new Error('MEDIA_NOT_READABLE');
  const [exe, base] = locateCli();
  const dir = mkdtempSync(join(tmpdir(), 'qqchat-'));
  const args = [...base, 'exec', '--ignore-user-config','--ignore-rules','--ephemeral',
    '--skip-git-repo-check','--sandbox','read-only','--color','never','--json',
    '--enable','skip_host_skill_discovery', ...disabled.flatMap(f => ['--disable', f]),
    ...config.flatMap(k => ['-c',k]), ...images.flatMap(path=>['--image',path]), '-'];
  return new Promise((resolve, reject) => {
    const proc = spawn(exe, args, { cwd: dir, env: childEnvironment(), windowsHide: true,
      shell: false, stdio: ['pipe', 'pipe', 'pipe'] });
    let failure, complete = false, answer = '', size = 0, diagnostic = '';
    function stop(reason) {
      failure ??= reason;
      if (proc.exitCode === null && !proc.killed) proc.kill();
    }
    const abort = () => stop('CANCELLED');
    const timeout = setTimeout(() => stop('TIMEOUT'), 105000);
    signal?.addEventListener('abort', abort, {once:true});
    proc.on('error', () => stop('CLI_START'));
    proc.stdin.on('error', () => stop('CLI_INPUT'));
    proc.stderr.on('data', chunk => {
      // Keep only coarse diagnostic categories. Never return arbitrary stderr.
      const s = chunk.toString();
      if (/unknown feature|unexpected argument|invalid (?:value|config)|failed to parse/i.test(s)) diagnostic = 'CLI_CONFIG';
      if (/unauthorized|not logged in|sign in|401\b/i.test(s)) diagnostic = 'CLI_LOGIN';
    });
    const lines = createInterface({input: proc.stdout, crlfDelay:Infinity});
    lines.on('line', line => {
      size += line.length;
      if (size > 1024*1024) return stop('CLI_SIZE');
      let e;
      try { e = JSON.parse(line); } catch { return stop('CLI_PROTOCOL'); }
      if (e.type === 'turn.completed') complete = true;
      if (e.type === 'turn.failed') {
        const msg = e.error?.message || '';
        failure = /limit|quota|429/i.test(msg) ? 'CLI_LIMIT'
          : /401\b|login|unauthorized|sign in/i.test(msg) ? 'CLI_LOGIN' : 'CLI_FAILURE';
      }
      if (e.item && !['agent_message','reasoning','plan','error'].includes(e.item.type)) return stop('CLI_TOOL');
      if (e.type === 'item.completed' && e.item?.type === 'agent_message') answer = e.item.text?.trim() || '';
    });
    proc.once('close', code => {
      clearTimeout(timeout);
      signal?.removeEventListener('abort', abort);
      if (!failure && code === 0 && complete && answer) resolve(answer);
      else reject(new Error(failure || diagnostic || 'CLI_EXIT'));
    });
    proc.stdin.end(JSON.stringify(history) + '\n','utf8');
  }).finally(() => {
    try { rmdirSync(dir); } catch { /* Never recursively remove user files. */ }
  });
}
