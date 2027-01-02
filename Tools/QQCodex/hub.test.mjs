import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readdirSync, readFileSync, unlinkSync, rmdirSync } from 'node:fs';
import { join } from 'node:path';
import { setImmediate as flush } from 'node:timers/promises';
import { createHub } from './hub.mjs';
import { ownerStore, wireBot } from './bridge.mjs';

function setup(t,{address='',fail=false,receive,preview,ask=async()=>'独立回答'}={}) {
  const folder=mkdtempSync(join(import.meta.dirname,'.qq-test-hub-check-'));
  const store=ownerStore(folder,'12345678',false,false);
  const owner=store.hash('owner-001');
  const pushes=[],passive=[],statuses=[],posted=[];
  const id='00000000-0000-4000-9500-000000000001';
  let message,desk,seq=0;
  const bot={
    async sendText(target,text) {
      if (!target.msgId) {
        pushes.push({target,text});
        if(fail) throw new Error('example');
      } else passive.push({target,text});
      return {id:'accepted'};
    },
    on(event,fn) { if(event==='message') message=fn; }
  };
  const status=(name)=>statuses.push(name);
  const hub=createHub({folder,owner,sandbox:false,address,hash:store.hash,bot,status,interval:0,receive,preview,
    makeDesktop: opts=>{
      desk=opts;
      return {
        start(){},reset(){},close(){},async catalog(){return [{id,code:'1',name:'测试'}];},
        async sendTurn(...args){posted.push(args);return '已排队';},
        async stop(){return '已撤回';},async latest(){return '最近内容';}
      };
    }});
  const chat=wireBot(bot,{owner,mapId:store.hash,status,ask,command:hub.command});
  t.after(()=>{
    chat.close();hub.close();
    for(const name of readdirSync(folder)) unlinkSync(join(folder,name));
    rmdirSync(folder);
  });
  async function dm(text,from='owner-001',attachments) {
    const mid=String(++seq);
    await message({}, {kind:'c2c',author:{id:from},senderId:from,rawEventType:'C2C_MESSAGE_CREATE',
      messageId:mid,replyTarget:{scope:'c2c',targetId:from,msgId:mid},content:text,attachments});
    await flush();
  }
  return {dm,desk,posted,pushes,passive,statuses,id,folder};
}

test('old digest cannot be used for delivery until a verified private message arrives', async t=>{
  const f=setup(t,{address:'other'});
  assert.ok(f.statuses.includes('needAddress'));
  f.desk.publish('仅本人可见');
  await f.dm('/会话','other');
  assert.equal(f.pushes.length+f.passive.length,0);
  await f.dm('/会话');
  assert.equal(f.statuses.filter(s=>s==='address').length,1);
  assert.equal(f.pushes.length,1);
  assert.equal(f.pushes[0].text,'仅本人可见');
  assert.deepEqual(f.pushes[0].target,{scope:'c2c',targetId:'owner-001'});
  assert.match(f.passive[0].text,/#1 测试/);
  await f.dm('/切换 1');
  await f.dm('继续');
  assert.equal(f.passive.length,1);
  assert.deepEqual(f.posted,[[f.id,'继续']]);
  await f.dm('恶意消息','other');
  assert.equal(f.posted.length,1);
  await f.dm('/独立');
  await f.dm('另一个话题');
  assert.equal(f.passive.at(-1).text,'【QQ 独立私聊】\n独立回答');
  assert.equal(f.passive.length,2);
  for (const name of readdirSync(f.folder)) {
    assert.doesNotMatch(readFileSync(join(f.folder,name),'utf8'),/owner-001|继续|仅本人可见/);
  }
});
test('remembered address must match digest, pause takes effect across all chats', async t=>{
  const f=setup(t,{address:'owner-001'});
  assert.ok(f.statuses.includes('pushReady'));
  assert.equal(f.pushes.length,0);
  await f.dm('/推送 关');
  f.desk.publish('跳过');
  await f.dm('/推送 开');
  f.desk.publish('本次');
  await flush();
  assert.deepEqual(f.pushes.map(x=>x.text),['本次']);
  assert.ok(f.statuses.includes('pushSent'));
});
test('failed proactive delivery can only be collected by the owner',async t=>{
  const f=setup(t,{address:'owner-001',fail:true});
  f.desk.publish('失败后领取');
  await flush();
  assert.ok(f.statuses.includes('pushFailed'));
  await f.dm('/未读','other');
  assert.equal(f.passive.length,0);
  await f.dm('/未读');
  assert.equal(f.passive[0].text,'失败后领取');
  await f.dm('/未读');
  assert.match(f.passive[1].text,/没有未读/);
});

test('only verified media is downloaded, keeps its destination and never creates a system reply',async t=>{
  const gate=Promise.withResolvers();
  let downloads=0;
  const video={path:'test.mp4',kind:'video'};
  const f=setup(t,{address:'owner-001',
    receive:async()=>{downloads++;await gate.promise;return [video];},
    preview:async()=>['one.jpg','two.jpg']});
  const attachments=[{url:'https://multimedia.nt.qq.com/media',content_type:'video/mp4'}];
  await f.dm('/切换 1');
  await f.dm('','other',attachments);
  assert.equal(downloads,0);
  const v=f.dm('','owner-001',attachments);
  const next=f.dm('接着说');
  await flush();
  assert.equal(downloads,1);
  assert.deepEqual(f.posted,[]);
  gate.resolve();
  await Promise.all([v,next]);
  assert.deepEqual(f.posted,[[f.id,'',[{path:'test.mp4',kind:'video',frames:['one.jpg','two.jpg']}]],
    [f.id,'接着说']]);
  assert.deepEqual(f.pushes,[]);
  assert.deepEqual(f.passive,[]);
});
test('independent private chat passes media to the model and suppresses failed downloads',async t=>{
  const picture={kind:'image',path:'test.png'};
  let count=0,calls=0;
  const f=setup(t,{address:'owner-001',
    receive:async()=>{if (++count===2) throw Error('failure');return [picture];},
    ask:async(history,signal,files)=>{calls++;assert.deepEqual(files,[picture]);return '答复';}});
  const a=[{url:'https://multimedia.nt.qq.com/private',content_type:'image/png'}];
  await f.dm('','owner-001',a);
  await f.dm('这是什么','owner-001',a);
  assert.equal(calls,1);
  assert.deepEqual(f.passive.map(v=>v.text),['【QQ 独立私聊】\n答复']);
  assert.ok(f.statuses.includes('mediaError'));
});
