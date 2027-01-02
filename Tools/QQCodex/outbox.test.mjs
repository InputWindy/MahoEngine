import {test} from 'node:test';
import assert from 'node:assert/strict';
import {setImmediate as flush} from 'node:timers/promises';
import {createOutbox,withSource} from './outbox.mjs';

test('every chunk and attachment retains its originating thread through unread delivery',async t=>{
  const row={code:'9',name:'项目\n 测试'};
  const input='🌈一段较长的文字'.repeat(180);
  const image={type:'media',file:{kind:'image',path:'photo.png'}};
  const video={type:'media',file:{kind:'video',path:'film.mp4'}};
  const msg=withSource({type:'response',parts:[input,image,video]},row);
  row.name='后来改名';
  const box=setup(t,()=>{throw Error('temporary');});
  box.publish(msg);
  await flush();
  const recovered=[];
  while(box.pending())await box.take(async value=>{recovered.push(value)});
  const prefix='【#9 项目 测试】\n';
  const text=recovered.slice(0,-2);
  assert.ok(text.length>1);
  assert.ok(text.every(part=>part.startsWith(prefix)&&Buffer.byteLength(part)<=1500));
  assert.equal(text.map(part=>part.slice(prefix.length)).join(''),input);
  assert.deepEqual(recovered.slice(-2).map(p=>p.file.caption),['【#9 项目 测试】','【#9 项目 测试】']);
  assert.equal(image.file.caption,undefined);
  assert.equal(withSource('',row),'');
});

function setup(t, handler, interval = 0) {
  const sent = [], statuses = [];
  const box = createOutbox({
    send: async text => { sent.push(text); await handler?.(text, sent.length); },
    status: (...args) => statuses.push(args),
    interval
  });
  t.after(box.close);
  return {...box,sent,statuses};
}

test('sequential and throttled, including slow requests and shutdown', async t => {
  t.mock.timers.enable({apis:['Date','setTimeout']});
  let release;
  const box = setup(t, (_,i) => i === 1 ? new Promise(r => {release = r;}) : undefined, 3200);
  for (const s of ['a','b','c','d']) box.publish(s);
  t.mock.timers.tick(4000);
  assert.deepEqual(box.sent, ['a']);
  release();
  await flush();
  assert.deepEqual(box.sent, ['a','b']);
  t.mock.timers.tick(3199);
  assert.equal(box.sent.length,2);
  t.mock.timers.tick(1);
  await flush();
  assert.deepEqual(box.sent, ['a','b','c']);
  box.close();
  box.publish('ignored');
  t.mock.timers.tick(3200);
  await flush();
  assert.deepEqual(box.sent, ['a','b','c']);
  assert.deepEqual(box.statuses, Array(3).fill(['pushSent']));
});

test('parts preserve grapheme clusters and the first delivered part stays delivered', async t => {
  const box = setup(t, (_,i) => { if (i === 2) throw Error('private'); });
  const emoji = '👨‍👩‍👧‍👧';
  const input = emoji.repeat(180);
  box.publish(input);
  await flush();
  assert.equal(box.sent.length,2);
  assert.deepEqual(box.statuses,[['pushSent'],['pushFailed']]);
  const delivered = [box.sent[0]];
  while (box.pending()) await box.take(async text => { delivered.push(text); });
  assert.equal(delivered[1],box.sent[1]);
  for (const part of delivered) {
    assert.ok(Buffer.byteLength(part) <= 1500);
    assert.equal(part.split(emoji).join(''),'');
  }
  assert.equal(delivered.join(''),input);
});

test('user opt-out suppresses further sends and preserves unread until reply succeeds', async t => {
  const box = setup(t, () => { throw {bizCode:40054013}; });
  box.publish('first');
  box.publish('second');
  await flush();
  box.publish('third');
  assert.deepEqual(box.sent,['first']);
  assert.equal(box.pending(),3);
  await assert.rejects(box.take(async () => { throw Error('failed'); }));
  await box.take(async () => false);
  assert.equal(box.pending(),3);
  const got = [];
  const receive = async text => {got.push(text);};
  await Promise.all([box.take(receive),box.take(receive)]);
  assert.equal(box.pending(),2);
  await box.take(receive);
  await box.take(receive);
  await box.take(receive);
  assert.deepEqual(got,['first','正在领取上一条，请稍候。','second','third','没有未读消息。']);
});

test('temporary rate limit expires without replaying failed messages', async t => {
  t.mock.timers.enable({apis:['Date','setTimeout']});
  const box = setup(t, (_,i) => { if (i === 1) throw {bizCode:40034100}; });
  box.publish('a');
  await flush();
  box.publish('b');
  t.mock.timers.tick(61000);
  box.publish('c');
  await flush();
  assert.deepEqual(box.sent,['a','c']);
  assert.equal(box.pending(),2);
});

test('the unread backlog stays bounded, then close discards it', async t => {
  const box = setup(t, () => { throw {bizCode:40034035}; });
  box.publish('first');
  await flush();
  for (let n = 0; n < 300; n++) box.publish(String(n));
  assert.equal(box.pending(),128);
  await box.take(async text => {assert.equal(text,'172');});
  box.close();
  assert.equal(box.pending(),0);
  await box.take(async () => {assert.fail('closed');});
});
