import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate as nextTurn } from 'node:timers/promises';
import { QQBot } from '@tencent-connect/qqbot-nodejs';
import { dispatchEvent, GatewayEvent } from '@tencent-connect/qqbot-nodejs/protocol';
import { wireBot } from './bridge.mjs';

function offlineBot(t, { owner = 'owner', mapId, answer = '你好，已收到。' } = {}) {
  const requests = [], prompts = [], saved = [];
  // Mock both token issuance and replies. No gateway or real account is used.
  t.mock.method(globalThis, 'fetch', async (url, options) => {
    if (new URL(url).pathname === '/app/getAppAccessToken') {
      return Response.json({ access_token: crypto.randomUUID(), expires_in: 7200 });
    }
    requests.push({ url: String(url), method: options.method, body: JSON.parse(options.body) });
    return Response.json({ id: 'reply-' + requests.length });
  });
  const bot = new QQBot({ appId: 'offline', appSecret: 'offline', markdownSupport: false });
  const chat = wireBot(bot, {
    owner, mapId,
    saveOwner: id => saved.push(id),
    newPin: () => '12345678',
    status() {},
    async ask(history) {
      prompts.push(history);
      return answer;
    },
  });
  t.after(() => { chat.close(); bot.stop(); });

  async function deliver(type, id, user, content) {
    const c2c = type === GatewayEvent.C2C_MESSAGE_CREATE;
    const packet = dispatchEvent(type, {
      id, content, timestamp: new Date().toISOString(),
      author: c2c ? { user_openid: user } : { member_openid: user },
      group_openid: c2c ? undefined : 'group',
    }, 'offline');
    assert.equal(packet.action, 'message');
    // Inject at the pinned SDK's shared gateway/webhook entry, without bot.start().
    await bot.handleInboundMessage(packet.msg);
    await nextTurn();
  }
  const dm = (...args) => deliver(GatewayEvent.C2C_MESSAGE_CREATE, ...args);
  return { deliver, dm, requests, prompts, saved };
}

test('SDK routes only the paired private message, with its original reply ID', async t => {
  const { deliver, dm, requests, prompts } = offlineBot(t);
  await deliver(GatewayEvent.GROUP_MESSAGE_CREATE, 'g1', 'owner', '群聊');
  await deliver(GatewayEvent.GROUP_AT_MESSAGE_CREATE, 'g2', 'owner', '/状态');
  await dm('other', 'stranger', '你好');
  await dm('', 'owner', '没有消息 ID');
  assert.deepEqual(requests, []);
  assert.deepEqual(prompts, []);
  await dm('dm1', 'owner', '测试');
  await dm('dm1', 'owner', '测试');
  assert.deepEqual(prompts, [[{ role: 'user', content: '测试' }]]);
  assert.equal(requests.length, 1);
  const { url, method, body } = requests[0];
  assert.equal(method, 'POST');
  assert.equal(url, 'https://api.sgroup.qq.com/v2/users/owner/messages');
  assert.equal(body.msg_id, 'dm1');
  assert.equal(body.msg_type, 0);
  assert.ok(Number.isInteger(body.msg_seq) && body.msg_seq >= 0 && body.msg_seq <= 65535);
  assert.equal(body.content, '【QQ 独立私聊】\n你好，已收到。');
});

test('SDK only accepts a binding code via C2C and saves the user OpenID', async t => {
  const { deliver, dm, saved, requests, prompts } = offlineBot(t, { owner: '' });
  await deliver(GatewayEvent.GROUP_AT_MESSAGE_CREATE, 'g', 'member', '绑定 12345678');
  await dm('a', 'stranger', '绑定 12345679');
  assert.deepEqual(saved, []);
  assert.deepEqual(requests, []);
  await dm('b', 'owner', '绑定 12345678');
  await dm('c', 'stranger', '绑定 12345678');
  assert.deepEqual(saved, ['owner']);
  assert.deepEqual(prompts, []);
  assert.equal(requests.length, 0);
});

test('SDK sends split Unicode replies to the real peer when the owner ID is mapped', async t => {
  const answer = '🦊'.repeat(1000);
  const mapId = id => 'stored-' + id;
  const { dm, requests } = offlineBot(t, { owner: mapId('owner'), mapId, answer });
  await dm('s1', 'stranger', '你好');
  await dm('s2', 'owner', '请发长文本');
  assert.ok(requests.length > 1);
  for (const { url, body } of requests) {
    assert.equal(url, 'https://api.sgroup.qq.com/v2/users/owner/messages');
    assert.equal(body.msg_id, 's2');
    assert.ok(Buffer.byteLength(body.content) <= 1750);
    assert.ok(body.content.isWellFormed());
  }
  const prefix='【QQ 独立私聊】\n';
  assert.ok(requests.every(r=>r.body.content.startsWith(prefix)));
  assert.equal(requests.map(r => r.body.content.slice(prefix.length)).join(''), answer);
});
