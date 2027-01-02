import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createCommands } from './commands.mjs';

function setup(overrides = {}) {
  const rows = Array.from({ length: 10 }, (_, i) => ({
    id: 'thread-' + i, name: 'Demo 项目 ' + i, code: String(40 + i),
  }));
  const settings = { selected: '', enabled: true };
  const turns = [], changes = [], saved = [], stopped = [], seen = [];
  const handle = createCommands({
    settings,
    catalog: async () => [...rows],
    sendTurn: async (id, text) => { turns.push([id, text]); return '已发'; },
    latest: async id => { seen.push(id); return '结果'; },
    stop: async id => { stopped.push(id); return '已停'; },
    take: async reply => reply('一条未读'),
    persist: () => saved.push({ ...settings }),
    onChange: () => changes.push({ ...settings }),
    health: () => (settings.enabled ? '推送开' : '推送关') + '，未读 1',
    ...overrides,
  });
  async function say(text) {
    const replies = [];
    const handled = await handle(text, async message => { replies.push(message); });
    if (replies.length) assert.equal(handled,true);
    assert.ok(replies.length <= 1);
    return replies[0] ?? (handled ? null : undefined);
  }
  return { handle, rows, settings, turns, changes, saved, stopped, seen, say };
}

test('independent messages fall through, while status, push, help and unread are handled', async () => {
  const { say, settings, turns, changes, saved } = setup();
  assert.equal(await say('普通文字'), undefined);
  assert.equal(await say('/停止'), undefined);
  assert.match(await say('/当前'), /独立/);
  assert.match(await say('/帮助'), /切换/);
  assert.match(await say('/状态'), /未读 1/);
  assert.match(await say('/推送'), /推送开/);
  assert.equal(await say('/推送 关'), null);
  assert.equal(settings.enabled, false);
  assert.equal(await say('/推送 开'), null);
  assert.equal(saved.length, 2);
  assert.deepEqual(saved, changes);
  assert.equal(await say('/未读'), '一条未读');
  assert.deepEqual(turns, []);
});

test('numeric codes are distinct from page position and survive reordering', async () => {
  const { say, rows, settings, turns, stopped, seen } = setup();
  assert.match(await say('/会话'), /#47/);
  assert.doesNotMatch(await say('/会话'), /#48/);
  assert.match(await say('/会话 2'), /#49/);
  assert.match(await say('/会话 3'), /共 2 页/);
  assert.match(await say('/搜索 DEMO 项目 9'), /#49/);
  assert.match(await say('/搜索 无结果'), /没有/);
  assert.equal(await say('/切换 49'), null);
  rows.reverse();
  assert.equal(settings.selected, 'thread-9');
  assert.match(await say('/当前'), /#49/);
  assert.match(await say('/状态'), /未读 1/);
  assert.equal(await say('/最近'), '结果');
  assert.equal(await say('/最近 42'), '结果');
  assert.deepEqual(seen, ['thread-9', 'thread-2']);
  assert.equal(await say('/发 41 你好\n世界'), null);
  assert.equal(await say('#42 另一条'), null);
  assert.equal(await say('继续'), null);
  assert.equal(await say('# 标题\n内容'), null);
  assert.equal(await say('/停止'), null);
  assert.deepEqual(stopped, ['thread-9']);
  assert.deepEqual(turns, [
    ['thread-1', '你好\n世界'], ['thread-2', '另一条'], ['thread-9', '继续'],
    ['thread-9','# 标题\n内容'],
  ]);
});

test('unavailable selections and malformed commands fail closed', async () => {
  const { say, turns, stopped, rows, seen } = setup();
  await say('/切换 42');
  for (const text of ['/x', '/停止 3', '/会话 0', '/发 43', '#43', '/推送 是', '/最近 xx', '／foo']) {
    assert.ok(await say(text));
  }
  rows.splice(2, 1);
  assert.equal(await say('不会误发'),null);
  for (const text of ['/停止', '/最近', '/切换 999', '#42 内容']) {
    assert.match(await say(text), /不可用|找不到/);
  }
  assert.deepEqual(turns, []);
  assert.deepEqual(stopped, []);
  assert.deepEqual(seen, []);
  assert.equal(await say('/独立'), null);
  assert.equal(await say('私聊'), undefined);
  await say('/切换 40');
  assert.equal(await say('/新建'), undefined);
  assert.equal(await say('仍为私聊'), undefined);
});

test('consecutive commands respect incoming order', async () => {
  const { say, turns } = setup();
  await Promise.all([say('/切换 41'), say('一'), say('/切换 43'), say('二')]);
  assert.deepEqual(turns, [['thread-1', '一'], ['thread-3', '二']]);
});

test('failed persistence restores settings and internal errors remain private', async () => {
  const fail = () => { throw new Error('sensitive'); };
  const { say, settings, changes } = setup({ persist: fail, sendTurn: fail, take: fail });
  for (const text of ['/切换 42', '/推送 关', '#43 一条消息', '/未读']) {
    assert.doesNotMatch((await say(text)) ?? '', /sensitive/);
  }
  assert.deepEqual(settings, { selected: '', enabled: true });
  assert.deepEqual(changes, []);
});

test('never retry a failed reply, even while taking unread messages', async () => {
  const { handle, say } = setup();
  let attempts = 0;
  await assert.rejects(handle('/未读', async () => { attempts++; throw Error('network'); }));
  assert.equal(attempts, 1);
  assert.equal(await say('/未读'), '一条未读');
});

test('status keeps push and unread information if the catalog is offline', async () => {
  const { say, settings, turns } = setup({ catalog: async () => { throw Error('sensitive'); } });
  settings.selected = 'thread-1';
  assert.match(await say('/状态'), /未读 1/);
  assert.equal(await say('请勿转到其他会话'),null);
  assert.deepEqual(turns, []);
});
