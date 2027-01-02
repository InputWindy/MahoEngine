import { createOutbox } from './outbox.mjs';
import { createCommands } from './commands.mjs';
import { createDesktop, readSettings } from './desktop.mjs';
import { join } from 'node:path';
import { isFilePart } from './presentation.mjs';
import { sendMedia } from './qq-media.mjs';
import { receiveMedia } from './receive-media.mjs';
import { previewVideo } from './video-preview.mjs';

export function createHub({folder,owner,sandbox,address,hash,bot,status,
  makeDesktop=createDesktop,interval=3200,receive=receiveMedia,preview=previewVideo}) {
  const {settings,persist}=readSettings(folder,owner+(sandbox?'-test':''));
  const mediaFolder=join(folder,'media',owner+(sandbox?'-test':''));
  let target='',closed=false,paused=!settings.enabled,monitorError=false,lastFailed=false;
  const waiting=[];
  const verified = value => typeof value==='string' && /^[A-Za-z0-9_-]{1,160}$/.test(value)
    && hash(value)===owner;
  if (verified(address)) target=address;
  function sync() {
    if (closed) return;
    status(!settings.enabled ? 'pushPaused' : !target ? 'needAddress' :
      monitorError ? 'threadError' : lastFailed ? 'pushFailed' : 'pushReady');
  }
  const box=createOutbox({
    async send(text) {
      if (closed || !settings.enabled || !verified(target)) throw new Error('NOT_VERIFIED');
      const peer={scope:'c2c',targetId:target};
      const result=isFilePart(text)?await sendMedia(bot,peer,text.file):await bot.sendText(peer,text);
      if (!result?.id) throw new Error('NOT_CONFIRMED');
    },
    status(type) {
      lastFailed=type==='pushFailed';
      if (!closed && settings.enabled) status(type);
    },interval
  });
  const desk=makeDesktop({
    settings,persist,mediaFolder,
    publish(text) {
      if (closed || !settings.enabled) return;
      if (target) box.publish(text);
      else { if (waiting.length===32) waiting.shift(); waiting.push(text); }
    },
    status(type) { monitorError=type==='threadError'; sync(); },
  });
  const handle=createCommands({
    settings,persist,catalog:desk.catalog,sendTurn:desk.sendTurn,latest:desk.latest,stop:desk.stop,
    take:box.take,
    onFailure() { monitorError=true; sync(); },
    health() {
      return [
        monitorError?'Codex 会话连接异常。':'QQ 已连接。',
        settings.enabled ? (lastFailed ? '主动推送失败，请检查 QQ 机器人主动消息权限。':'已开启全部本机会话的新回复推送。') : '已暂停主动推送。',
        '未送达 '+box.pending()+' 段，发 /未读 领取。'
      ].join('\n');
    },
    onChange() {
      if (paused===!settings.enabled) return;
      paused=!settings.enabled;
      desk.reset();
      if (paused) waiting.length=0;
      sync();
    }
  });
  function confirm(event) {
    if (closed || event.from!==owner || !verified(event.address)) return false;
    if (!target) {
      target=event.address;
      status('address',{address:target});
      sync();
      if (settings.enabled && event.text?.trim()!=='/推送 关') {
        for (const text of waiting) box.publish(text);
      }
      waiting.length=0;
    }
    return true;
  }
  sync();
  desk.start();
  return {
    confirm,
    overflow(text) { if (settings.enabled && verified(target)) box.publish(text); },
    async command(event,text,reply) {
      if (!confirm(event)) return true;
      return handle(text,reply,event.attachments?.length ? async()=>{
        try {
          const files=await receive(event.attachments,mediaFolder);
          if (!files.length || closed) throw new Error('MEDIA_EMPTY');
          for (const f of files) if (f.kind==='video') f.frames=await preview(f);
          if (closed) throw new Error('CLOSED');
          event.media=files;
          return files;
        } catch {
          if (!closed) status('mediaError');
          return null;
        }
      } : undefined);
    },
    close() {
      closed=true; target=''; waiting.length=0;
      box.close(); desk.close();
    }
  };
}
