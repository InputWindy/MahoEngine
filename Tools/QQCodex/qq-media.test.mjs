import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtemp, writeFile, unlink, rmdir, truncate } from 'node:fs/promises';
import { join } from 'node:path';
import { QQBot } from '@tencent-connect/qqbot-nodejs';
import { sendMedia } from './qq-media.mjs';

const peer={scope:'c2c',targetId:'test-owner'};
const png=Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jRZkAAAAASUVORK5CYII=','base64');
const mp4=Buffer.from('\0\0\0\x14ftypisom\0\0\0\0mp41\0\0\0\x0cmoovvide','latin1');

async function fixture(t,ext,bytes,kind='image') {
  const folder=await mkdtemp(join(import.meta.dirname,'.qq-test-send-test-'));
  const path=join(folder,'假数据'+ext);
  await writeFile(path,bytes);
  t.after(async()=>{await unlink(path);await rmdir(folder);});
  return {path,kind};
}

test('real SDK uploads synthetic image/video and sends native C2C cards through mocked HTTP',async t=>{
  const calls=[];
  t.mock.method(globalThis,'fetch',async (url,opts)=>{
    const path=new URL(url).pathname;
    if (path==='/app/getAppAccessToken') return Response.json({access_token: crypto.randomUUID(),expires_in:7200});
    calls.push([path,JSON.parse(opts.body)]);
    if (path.endsWith('/files')) return Response.json({file_info:'fake',file_uuid:'offline',ttl:10});
    return Response.json({id:'ack'});
  });
  const bot=new QQBot({appId:'offline',appSecret:'offline'});
  t.after(()=>bot.stop());
  for (const [ext,bytes,kind,type,msgId] of [
    ['.PNG',png,'image',1,undefined],['.mp4',mp4,'video',2,'reply-id'],
    ['.mov',Buffer.from('\0\0\0\x0cftypqt  moovvide','latin1'),'video',4,undefined],
  ]) {
    const file=await fixture(t,ext,bytes,kind);
    if (type!==4) file.caption='【#2 设计稿】';
    const msg=await sendMedia(bot,{...peer,msgId},file);
    assert.equal(msg.id,'ack');
    assert.equal(calls.length,2);
    const [[upload,u],[send,s]]=calls.splice(0);
    assert.equal(upload,'/v2/users/test-owner/files');
    assert.equal(send,'/v2/users/test-owner/messages');
    assert.equal(u.file_type,type);
    assert.equal(u.file_data,bytes.toString('base64'));
    assert.equal(u.srv_send_msg,false);
    assert.equal(u.file_name,type===4?'video.mov':undefined);
    assert.equal(s.msg_type,7);
    assert.equal(s.msg_id,msgId);
    assert.deepEqual(s.media,{file_info:'fake'});
    assert.equal(s.content,type===4?undefined:'【#2 设计稿】');
  }
});

test('never transmit mismatched, unsupported, nonlocal, or oversized input',async t=>{
  const bot={sendMedia: t.mock.fn()};
  const input=await fixture(t,'.png',mp4);
  await assert.rejects(sendMedia(bot,peer,input),/MEDIA_BAD_SIGNATURE/);
  await assert.rejects(sendMedia(bot,peer,{...input,kind:'video'}),/MEDIA_BAD_TYPE/);
  await assert.rejects(sendMedia(bot,peer,{path:'https://example.invalid/a.png',kind:'image'}),/MEDIA_BAD_PATH/);
  await assert.rejects(sendMedia(bot,{scope:'group',targetId:'other'},input),/MEDIA_BAD_TARGET/);
  await assert.rejects(sendMedia(bot,peer,await fixture(t,'.txt',png)),/MEDIA_BAD_TYPE/);
  await truncate(input.path,100*1024*1024+1);
  await assert.rejects(sendMedia(bot,peer,input),/MEDIA_TOO_LARGE/);
  assert.equal(bot.sendMedia.mock.callCount(),0);
});

test('files over inline limits are generic attachments without local names or unsolicited text',async t=>{
  const file=await fixture(t,'.mp4',mp4,'video');
  await truncate(file.path,30*1024*1024+1);
  let sent=0;
  await sendMedia({async sendMedia(opts){
    ++sent;
    assert.equal(opts.fileType,4);
    assert.equal(opts.fileName,'video.mp4');
    assert.equal(opts.buffer.length,30*1024*1024+1);
    assert.equal(opts.localPath,undefined);
    assert.equal(opts.content,undefined);
    return {message:{id:'ok'}};
  }},peer,file);
  assert.equal(sent,1);
});

test('uncertain deliveries are never retried or converted into extra messages',async t=>{
  const input=await fixture(t,'.png',png);
  const sent=t.mock.fn(async()=>({message:{}}));
  await assert.rejects(sendMedia({sendMedia:sent},peer,input),/MEDIA_UNCONFIRMED/);
  assert.equal(sent.mock.callCount(),1);
  const error=Object.assign(new Error('offline'),{bizCode:40034100,httpStatus:429});
  await assert.rejects(sendMedia({async sendMedia(){throw error;}},peer,input),e=>e===error);
});
