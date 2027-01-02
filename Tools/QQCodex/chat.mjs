const PIN_TTL = 5 * 60_000;
const MAX_TURNS = 6;
const MAX_INPUT = 4000;
const HELP = '直接发文字就可以聊天。\n/新建  清空对话并重新开始\n/状态  查看是否正在回答\n/停止  取消当前回答\n/帮助  查看这些指令';

// Only private-message events should reach this function. Owner is a QQ OpenID.
export function createChat({ owner, saveOwner, ask, reply, status, newPin, paired, command }) {
  let closed = false;
  let pin = '';
  let expires = 0;
  let timer;
  let attempts = [];
  let active;
  const waiting = [];
  let history = [];
  const seen = new Set();

  function rotatePin() {
    if (closed || owner) return;
    clearTimeout(timer);
    pin = newPin();
    if (!/^\d{8}$/.test(pin)) throw new Error('绑定码应为 8 位数字');
    expires = Date.now() + PIN_TTL;
    timer = setTimeout(rotatePin, PIN_TTL);
    timer.unref();
    status('pin', { pin });
  }

  async function send(event, text, independent=false) {
    if (closed) return false;
    try {
      await reply(event, text, independent);
      return true;
    } catch {
      if (!closed) status('replyError');
      return false;
    }
  }

  function pair(event, code) {
    // Check the wall clock too, in case the PC has just woken from sleep.
    const now = Date.now();
    if (now >= expires) rotatePin();
    attempts = attempts.filter(item => now - item.time < 60_000);
    if (attempts.length >= 30 || attempts.filter(a => a.from === event.from).length >= 5) return;
    if (code !== pin) {
      attempts.push({ time: now, from: event.from });
      return;
    }

    // Commit the binding before awaiting anything or allowing any model calls.
    try {
      saveOwner(event.from);
    } catch {
      rotatePin();
      status('saveError');
      return;
    }
    owner = event.from;
    clearTimeout(timer);
    pin = '';
    attempts = [];
    status('paired');
    paired?.(event);
  }

  function cancel() {
    waiting.length=0;
    const job = active;
    active = undefined;
    job?.abort();
    if (job && !closed) status('idle');
    return Boolean(job);
  }

  async function receive(event) {
    if (closed || !event) return;
    const { from, id } = event;
    if (typeof from !== 'string' || !from.trim() || typeof id !== 'string' || !id.trim()) return;
    if (owner && from !== owner) return;

    const text = typeof event.text === 'string' ? event.text.trim() : '';
    const binding = /^绑定\s+(\d{8})$/.exec(text);
    if (!owner && !binding) return;
    const key = JSON.stringify([from, id]);
    if (seen.has(key)) return;
    seen.add(key);
    if (seen.size > 512) seen.delete(seen.values().next().value);

    if (!owner) return pair(event, binding[1]);
    if (binding || (!text && !event.attachments?.length)) return;
    if (text.length > MAX_INPUT) { status('inputError'); return; }
    if (command) {
      try {
        if (await command(event,text,message=>send(event,message))) return;
      } catch { status('threadError'); return; }
      if (closed) return;
    }
    if (event.media?.length) {
      if (active) {
        if (waiting.length<20) waiting.push({event,text});
        else status('inputError');
        return;
      }
      return answerOne(event,text);
    }
    if (text === '/帮助') return send(event, HELP);
    if (text === '/状态') return send(event, active ? '正在回答。发送 /停止 可取消。' : '已连接，可以聊天。');
    if (text === '/停止') { cancel(); return; }
    if (text === '/新建') {
      cancel();
      history = [];
      return;
    }
    if (active) {
      if (waiting.length<20) waiting.push({event,text});
      else status('inputError');
      return;
    }
    return answerOne(event,text);
  }
  async function answerOne(event,text) {
    const job = new AbortController();
    active = job;
    status('busy');
    const files=event.media??[];
    const note=files.some(f=>f.kind==='video')?'视频附件以抽取的静态帧展示，不含音频。':'';
    const input = [...history, { role: 'user', content: [text,note].filter(Boolean).join('\n') || '图片附件' }];
    try {
      const answer = await ask(input, job.signal, files);
      if (active !== job) return;
      if (typeof answer !== 'string' || !answer.trim()) throw new Error('empty');
      const delivered = await send(event, answer, true);
      if (delivered && active === job) {
        history = [...input, { role: 'assistant', content: answer }].slice(-2 * MAX_TURNS);
      }
    } catch {
      if (active !== job) return;
      status('askError');
    } finally {
      if (active === job) {
        active = undefined;
        if (!closed && waiting.length) {
          const next=waiting.shift();
          void answerOne(next.event,next.text);
        } else status('idle');
      }
    }
  }

  function close() {
    closed = true;
    clearTimeout(timer);
    cancel();
    pin = '';
    history = [];
    attempts = [];
    seen.clear();
  }

  if (owner) status('paired');
  else rotatePin();
  return { receive, close };
}
