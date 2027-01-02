import { randomInt, createHash } from 'node:crypto';
import { readFileSync, writeFileSync, existsSync, unlinkSync, mkdirSync, mkdtempSync, rmdirSync } from 'node:fs';
import { join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createInterface } from 'node:readline';
import { QQBot } from '@tencent-connect/qqbot-nodejs';
import { createChat } from './chat.mjs';
import { ask, locateCli } from './codex.mjs';
import { createHub } from './hub.mjs';
import { partsFor, withSource } from './outbox.mjs';
import { contents, isFilePart } from './presentation.mjs';
import { sendMedia } from './qq-media.mjs';
import { isMediaAttachment } from './receive-media.mjs';

// Always address a reply to the sender of this exact inbound private message.
export function privateEvent(m) {
  const from = m?.author?.id;
  const id = m?.messageId;
  if (m?.kind !== 'c2c' || m.rawEventType !== 'C2C_MESSAGE_CREATE' || m.author?.isBot
    || m.replyTarget?.scope !== 'c2c' || !from || typeof from !== 'string'
    || !/^[A-Za-z0-9_-]{1,160}$/.test(from) || m.senderId !== from
    || !id || typeof id !== 'string' || m.replyTarget.targetId !== from || m.replyTarget.msgId !== id) return;
  const attachments=Array.isArray(m.attachments) ? m.attachments.filter(isMediaAttachment) : [];
  return { from, id, text: m.content ?? '', ...(attachments.length?{attachments}:{}) };
}

export function splitText(text) {
  return partsFor(text,1750);
}

export function wireBot(bot, options) {
  const chat = createChat({
    ...options,
    async reply(event, text, independent) {
      const target = { scope:'c2c', targetId:event.address, msgId:event.id };
      const message=independent ? withSource(text) : text;
      const parts=contents(message).flatMap(p=>isFilePart(p)?[p]:splitText(p));
      for (const part of parts.slice(0,4)) {
        if (isFilePart(part)) await sendMedia(bot,target,part.file);
        else await bot.sendText(target,part);
      }
      if (parts.length>4) options.overflow?.({type:'response',parts:parts.slice(4)});
      options.status('sent');
    }
  });
  bot.on('message', (_ctx,m) => {
    const event = privateEvent(m);
    if (event) return chat.receive({ ...event, address:event.from, from:options.mapId?.(event.from) ?? event.from });
  });
  return chat;
}

export function ownerStore(folder, id, sandbox, reset) {
  if (!/^[0-9]{4,18}$/.test(id)) throw new Error('bad config');
  mkdirSync(folder, {recursive:true});
  // Fail before connecting or clearing a binding if this installation cannot save state.
  rmdirSync(mkdtempSync(join(folder, '.check-')));
  const key = join(folder, id + (sandbox ? '-test' : '') + '.owner');
  if (reset && existsSync(key)) unlinkSync(key);
  const hash = str => createHash('sha256').update(id + ':' + str).digest('hex');
  const owner = existsSync(key) ? readFileSync(key, 'utf8').trim() : '';
  if (existsSync(key) && !/^[0-9a-f]{64}$/.test(owner)) throw new Error('bad binding');
  return {owner, hash, saveOwner: value => writeFileSync(key, value, {flag:'wx'})};
}

function run() {
  // The GUI owns this process. Its stdin pipe is also our lifetime signal.
  const input = createInterface({input:process.stdin,crlfDelay:Infinity});
  let bot, chat, hub, closing = false;
  function status(type, details) {
    if (closing) return;
    const extra = type==='pin' ? ' '+details.pin : type==='address' ? ' '+details.address : '';
    process.stdout.write(type + extra + '\n');
  }
  function stop(code = 0) {
    if (closing) return;
    closing = true;
    chat?.close();
    hub?.close();
    bot?.stop();
    input.close();
    setTimeout(() => process.exit(code),150).unref();
    process.exitCode = code;
  }
  function fail(type) { status(type); stop(1); }
  input.on('close', () => stop());
  process.on('SIGINT', () => stop());
  process.on('SIGTERM', () => stop());
  process.on('uncaughtException', () => fail('internalError'));
  process.on('unhandledRejection', () => fail('internalError'));
  input.on('line', line => {
    if (closing || bot || line === 'stop') return stop();
    let cfg, store;
    try {
      cfg = JSON.parse(line);
      if (typeof cfg.appId !== 'string' || !/^[0-9]{4,18}$/.test(cfg.appId) || typeof cfg.appSecret !== 'string'
        || !/^[!-~]{8,256}$/.test(cfg.appSecret)) return fail('configError');
    } catch { return fail('configError'); }
    try { locateCli(); } catch { return fail('cliMissing'); }
    try {
      store = ownerStore(join(process.env.LOCALAPPDATA,'QQCodexPrivate'),cfg.appId,cfg.sandbox,cfg.reset);
    } catch { return fail('saveError'); }
    bot = new QQBot({appId:cfg.appId,appSecret:cfg.appSecret,intents:1<<25,markdownSupport:false,
      ...(cfg.sandbox ? {baseUrl:'https://sandbox.api.sgroup.qq.com'} : {})});
    const up = () => {
      if (closing) return;
      status('online');
      if (!chat) {
        function attach(owner) {
          try {
            hub=createHub({owner,folder:join(process.env.LOCALAPPDATA,'QQCodexPrivate'),
              sandbox:cfg.sandbox,address:cfg.address,hash:store.hash,bot,status});
          } catch { status('threadError'); }
        }
        // Map OpenID to a local digest for storage, keeping the real reply address only in memory.
        chat = wireBot(bot,{
          owner:store.owner, saveOwner:store.saveOwner, status, ask,
          newPin: () => String(randomInt(10000000,100000000)),
          paired(event) { attach(event.from); hub?.confirm(event); },
          overflow(text) { hub?.overflow(text); },
          command(event,text,reply) {
            if (!hub) throw new Error('HUB_UNAVAILABLE');
            return hub.command(event,text,reply);
          },
          mapId:store.hash
        });
        if (store.owner) attach(store.owner);
      }
    };
    bot.on('ready',up);
    bot.on('resumed',up);
    // Terminal failures are reported with a specific cause by start() below.
    bot.on('disconnected', e => { if (e.willReconnect) status('reconnecting'); });
    bot.on('error', () => status('gatewayError'));
    bot.start().then(() => { if (!closing) fail('offline'); }).catch(e => {
      if (e?.closeCode === 4914) return fail('sandboxOnly');
      if (e?.closeCode === 4915) return fail('disabled');
      if (/Token fetch failed|Failed to get access_token/i.test(e?.message)) return fail('authError');
      fail('networkError');
    });
  });
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) run();
