import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmdirSync, unlinkSync, writeFileSync, existsSync } from 'node:fs';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { privateEvent, ownerStore, splitText } from './bridge.mjs';
import { childEnvironment } from './codex.mjs';

test('owner persists as a digest, separate per app and sandbox, corrupt data fails closed', t => {
  const folder = mkdtempSync(join(import.meta.dirname,'.qq-test-binding-test-'));
  const key = join(folder,'123456.owner');
  t.after(() => { if (existsSync(key)) unlinkSync(key); rmdirSync(folder); });
  const set = ownerStore(folder,'123456',false);
  const mapped = set.hash('owner');
  assert.notEqual(mapped,'owner');
  set.saveOwner(mapped);
  assert.throws(() => set.saveOwner('other'));
  assert.equal(ownerStore(folder,'123456',false).owner,mapped);
  assert.equal(ownerStore(folder,'123456',true).owner,'');
  assert.equal(ownerStore(folder,'654321',false).owner,'');
  assert.throws(() => ownerStore(folder,'../other',false,true));
  writeFileSync(key,'malformed');
  assert.throws(() => ownerStore(folder,'123456',false));
  assert.equal(ownerStore(folder,'123456',false,true).owner,'');
});

test('private sender and reply address must agree', () => {
  const ev = {kind:'c2c',rawEventType:'C2C_MESSAGE_CREATE',author:{id:'peer'},senderId:'peer',
    messageId:'m',replyTarget:{scope:'c2c',targetId:'peer',msgId:'m'},content:'test'};
  assert.deepEqual(privateEvent(ev),{from:'peer',id:'m',text:'test'});
  for (const change of [{author:{id:'peer',isBot:true}},{senderId:'other'},
    {replyTarget:{...ev.replyTarget,msgId:'x'}},{replyTarget:{...ev.replyTarget,targetId:'other'}},
    {kind:'group'}, {rawEventType:'GROUP_MESSAGE_CREATE'}]) {
    assert.equal(privateEvent({...ev,...change}),undefined);
  }
});

test('codex subprocess environment excludes QQ secrets and unrelated variables', t => {
  const marker = 'PRIVATE_QQ_TEST_MARKER';
  process.env[marker] = 'should-not-be-forwarded';
  t.after(() => {delete process.env[marker];});
  assert.equal(childEnvironment()[marker],undefined);
  assert.equal(childEnvironment().OPENAI_API_KEY,undefined);
});

test('bridge entry point rejects incomplete credentials before attempting any connection', () => {
  const p = spawnSync(process.execPath,['bridge.mjs'],{
    cwd:new URL('.',import.meta.url), input:'{"appId":"123456","appSecret":"bad"}\n',
    windowsHide:true, encoding:'utf8', timeout:5000
  });
  assert.equal(p.status,1);
  assert.equal(p.stdout.trim(),'configError');
  assert.equal(p.stderr,'');
});

test('long answers split without adding labels or truncating content', () => {
  const parts = splitText('夏'.repeat(4000));
  assert.ok(parts.length>4);
  assert.equal(parts.join(''),'夏'.repeat(4000));
  assert.ok(parts.every(part=>Buffer.byteLength(part)<=1750));
});
