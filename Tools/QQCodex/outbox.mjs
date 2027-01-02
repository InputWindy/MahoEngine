import { contents, isFilePart } from './presentation.mjs';
const MAX_BYTES = 1500;
const MAX_PARTS = 128;
const graphemes = new Intl.Segmenter('zh', {granularity:'grapheme'});

// Make each part small enough to retrieve with one passive QQ response too.
export function partsFor(text, maxBytes=MAX_BYTES) {
  if (Buffer.byteLength(text) <= maxBytes) return [text];
  const parts = [];
  let body = '', bytes = 0;
  for (const {segment} of graphemes.segment(text)) {
    // Keep the original text, including emoji and indentation, across parts.
    const pieces=Buffer.byteLength(segment)>maxBytes ? segment : [segment];
    for (const piece of pieces) {
      const size = Buffer.byteLength(piece);
      if (bytes + size > maxBytes) {
        parts.push(body);
        body = '';
        bytes = 0;
      }
      body += piece;
      bytes += size;
    }
  }
  if (body) parts.push(body);
  return parts;
}

// Stamp the original source before queueing. Switching chats later cannot
// change a delayed reply, an attachment, or a message claimed via /未读.
export function withSource(message, row) {
  if (!message) return message;
  let source='【QQ 独立私聊】';
  if (row) {
    const full=(row.name ?? '').replace(/[\u0000-\u001f\u007f\u202a-\u202e\u2066-\u2069【】]/gu,' ')
      .replace(/\s+/gu,' ').trim() || '未命名会话';
    let title='', count=0;
    for (const {segment} of graphemes.segment(full)) {
      if (++count>24 || Buffer.byteLength(title+segment)>96) { title+='…'; break; }
      title+=segment;
    }
    source='【#'+row.code+' '+title+'】';
  }
  const prefix=source+'\n';
  const parts=contents(message).flatMap(part=>{
    if (isFilePart(part)) return [{...part,file:{...part.file,caption:source}}];
    if (typeof part!=='string' || !part.trim()) return [];
    return partsFor(part,MAX_BYTES-Buffer.byteLength(prefix)).map(piece=>prefix+piece);
  });
  if (!parts.length) return '';
  if (parts.length===1 && typeof parts[0]==='string') return parts[0];
  return {type:'response',parts};
}

function cooldown(error) {
  const code = Number(error?.bizCode ?? error?.code);
  // Respect the recipient's preference until the bridge reconnects.
  if ([40034035,40034102,40034105,40054004,40054013,40073004].includes(code)) return Infinity;
  if (code === 40034145 || code === 40034111) {
    const hour = 3600000, day = 24 * hour;
    const chinaToday = Math.floor((Date.now() + 8 * hour) / day) * day - 8 * hour;
    const until = chinaToday + 6 * hour;
    return code === 40034111 && until > Date.now() ? until : chinaToday + day;
  }
  if (error?.httpStatus === 429 || [40034100,40034133,40073001].includes(code)) return Date.now() + 61000;
  return 0;
}

export function createOutbox({send, status = () => {}, interval = 3200}) {
  const queue = [], unread = [];
  let timer, closed = false, busy = false, claim, next = 0, blockedUntil = 0;

  function report(type) {
    // A local UI error must never turn a confirmed delivery into a retry.
    try { status(type); } catch {}
  }

  function remember(items) {
    unread.push(...items);
    // Keep an in-flight passive delivery until its result is known.
    if (unread.length > MAX_PARTS) unread.splice(claim ? 1 : 0, unread.length - MAX_PARTS);
    report('pushFailed');
  }

  async function drain() {
    if (closed || busy || timer || !queue.length) return;
    if (blockedUntil > Date.now()) return remember(queue.splice(0));
    const delay = next - Date.now();
    if (delay > 0) {
      timer = setTimeout(() => { timer = undefined; void drain(); }, delay);
      timer.unref?.();
      return;
    }
    busy = true;
    const item = queue.shift();
    next = Date.now() + interval;
    try {
      await send(item.text);
      if (!closed) report('pushSent');
    } catch (error) {
      if (!closed) {
        blockedUntil = cooldown(error);
        const failed = [item];
        // Do not push the tail of a failed response or retry an ambiguous send.
        while (queue.length && (queue[0].batch === item.batch || blockedUntil > Date.now())) {
          failed.push(queue.shift());
        }
        remember(failed);
      }
    } finally {
      busy = false;
      void drain();
    }
  }

  function publish(message) {
    if (closed) return;
    const batch = Symbol();
    const parts=contents(message).flatMap(p=>isFilePart(p) ? [p] :
      typeof p==='string' && p.trim() ? partsFor(p) : []).map(text=>({batch,text}));
    if (!parts.length) return;
    if (blockedUntil > Date.now()) return remember(parts);
    if (queue.length + parts.length > MAX_PARTS) {
      // Keep an entire reply together if the sender falls behind.
      return remember(parts);
    }
    queue.push(...parts);
    void drain();
  }

  async function take(reply) {
    if (closed) return;
    if (claim) return reply('正在领取上一条，请稍候。');
    if (!unread.length) return reply('没有未读消息。');
    claim = unread[0];
    try {
      const ok = await reply(claim.text);
      if (!closed && ok !== false) unread.shift();
    } finally { claim = undefined; }
  }

  function close() {
    closed = true;
    clearTimeout(timer);
    queue.length = 0;
    unread.length = 0;
  }
  return {publish, pending: () => unread.length, take, close};
}
