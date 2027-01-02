const PAGE_SIZE = 8;
// Distinguish silent success from unhandled input, which starts independent chat.
const SILENT = Symbol('handled');
const HELP = [
  '/会话 [页码]  列出桌面会话',
  '/搜索 词  按标题查找',
  '/切换 编号  此后文字发往该会话',
  '/发 编号 内容  只发一次，也可用 #编号 内容',
  '/当前  查看消息发往哪里',
  '/最近 [编号]  查看最新回复',
  '/停止  撤回最近排队消息或停止独立私聊',
  '/独立  回到 QQ 独立私聊',
  '/新建  回到独立私聊并清空上下文',
  '/状态  查看连接及推送状态',
  '/推送 开 或 /推送 关  调整推送',
  '/未读  领取未读消息',
].join('\n');
const MISSING = '当前桌面会话已不可用。请用 /会话 查找，再用 /切换 编号 选择，或发 /独立 返回私聊。';
const UNKNOWN = '找不到这个会话编号，请发 /会话 查看。';
const USAGE = '请发送 /发 编号 内容，例如 /发 12 进度怎么样了？也可用 #12 进度怎么样了？';

function title(item) {
  return String(item.name || '').replace(/\s+/gu, ' ').trim() || '未命名会话';
}

function label(item) {
  const chars = Array.from(title(item));
  return '#' + item.code + ' ' + chars.slice(0, 32).join('') + (chars.length > 32 ? '…' : '');
}

function list(items, page, selected, search) {
  if (!items.length) return search ? '没有匹配的会话，换个关键词试试。' : '还没有可用的桌面会话。';
  const pages = Math.ceil(items.length / PAGE_SIZE);
  if (page > pages) return '共 ' + pages + ' 页，请发 /会话 页码 查看。';
  const lines = [search ? '匹配到 ' + items.length + ' 个会话' : '桌面会话  ' + page + '/' + pages];
  for (const item of items.slice((page - 1) * PAGE_SIZE, page * PAGE_SIZE)) {
    lines.push(label(item) + (item.id === selected ? '（当前）' : ''));
  }
  lines.push('/切换 编号 进入会话');
  if (page < pages) lines.push(search ? '仅列出前 8 个，请缩小搜索范围。' : '下一页 /会话 ' + (page + 1));
  return lines.join('\n');
}

// Called only after the sender has been authenticated and the message deduplicated.
export function createCommands({ catalog, sendTurn, latest, stop, take, settings, persist, health, onChange, onFailure=()=>{} }) {
  function change(key, value) {
    const previous = settings[key];
    if (previous === value) return;
    settings[key] = value;
    try {
      persist();
    } catch (error) {
      settings[key] = previous;
      throw error;
    }
    onChange();
  }

  async function dispatch(text, reply, prepare) {
    const selected = settings.selected;
    if (prepare) {
      // Wait for the download inside the same queue as /切换 and later text.
      // A caption is conversation content, never an implicit control command.
      const once=/^(?:\/发\s+|#)(\d+)(?:\s+([\s\S]+))?$/.exec(text);
      let item;
      if (once || selected) {
        item=(await catalog()).find(t=>once?t.code===once[1]:t.id===selected);
        if (!item) { onFailure(); return SILENT; }
      }
      const files=await prepare();
      if (!files) return SILENT;
      if (!item) return false;
      await sendTurn(item.id,once?(once[2]||''):text,files);
      return SILENT;
    }
    if (text === '/帮助') return HELP;
    if (text === '/未读') {
      await take(reply);
      return true;
    }
    if (text === '/独立' || text === '/新建') {
      change('selected', '');
      return text === '/新建' ? false : SILENT;
    }
    if (text === '/推送') return health();
    const push = /^\/推送\s+(开|关)$/.exec(text);
    if (push) {
      change('enabled', push[1] === '开');
      return SILENT;
    }
    if (!text || (text === '/停止' && !selected)) return false;

    if (text === '/状态' || text === '/当前') {
      let route = '当前为 QQ 独立私聊。';
      if (selected) {
        try {
          const item = (await catalog()).find(row => row.id === selected);
          route = item ? '当前桌面会话 ' + label(item) : MISSING;
        } catch {
          route = '暂时无法读取当前桌面会话。请检查电脑上的 Codex 连接。';
        }
      }
      return text === '/状态' ? route + '\n' + health() : route;
    }
    const page = /^\/会话(?:\s+([1-9]\d*))?$/.exec(text);
    if (page) return list(await catalog(), Number(page[1] || 1), selected, false);
    const search = /^\/搜索\s+(.+)$/s.exec(text);
    if (search) {
      const term = search[1].toLowerCase();
      return list((await catalog()).filter(row => title(row).toLowerCase().includes(term)), 1, selected, true);
    }

    const select = /^\/切换\s+(\d+)$/.exec(text);
    const recent = /^\/最近(?:\s+(\d+))?$/.exec(text);
    const once = /^(?:\/发\s+|#)(\d+)\s+(.+)$/s.exec(text);
    const code = select?.[1] || recent?.[1] || once?.[1];
    if (!code && !recent && text !== '/停止') {
      if (/^(#\d+(?:\s|$)|\/发)/.test(text)) return USAGE;
      if (/^[/／]/.test(text)) return '指令或格式有误，发送 /帮助 查看用法。';
      if (!selected) return false;
    }
    if (!code && !selected) return '请发 /最近 编号 查看指定桌面会话的回复。';

    // Resolve once by a stable code or the captured thread ID, never by list position.
    const rows = await catalog();
    const matches = rows.filter(item => code ? item.code === code : item.id === selected);
    if (matches.length !== 1 || !matches[0].id) {
      if (!code && !recent && text !== '/停止') { onFailure(); return SILENT; }
      return code ? UNKNOWN : MISSING;
    }
    const item = matches[0];
    if (select) {
      change('selected', item.id);
      return SILENT;
    }
    if (recent) return (await latest(item.id)) || '这个会话暂时没有回复。';
    if (text === '/停止') { await stop(item.id); return SILENT; }
    await sendTurn(item.id, once ? once[2] : text);
    return SILENT;
  }

  // Serialize changes and routing so a message directly after /切换 cannot go to the old thread.
  let queue = Promise.resolve();
  return async function handle(text, reply, prepare) {
    const run = async () => {
      let sent = false;
      async function once(message) {
        if (sent) throw new Error('同一指令不能重复回复');
        sent = true;
        return reply(message);
      }
      let result;
      try {
        result = await dispatch(text.trim(), once, prepare);
      } catch (error) {
        if (sent) throw error;
        onFailure();
        result = text.startsWith('/') ? '操作未能确认。' : SILENT;
      }
      if (result === false) return false;
      if (!sent && (result?.type==='response' || typeof result==='string' && result)) await once(result);
      return true;
    };
    const result = queue.then(run);
    queue = result.catch(() => {});
    return result;
  };
}
