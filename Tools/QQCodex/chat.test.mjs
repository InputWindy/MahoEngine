import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createChat } from './chat.mjs';

function setup(t, overrides = {}) {
  const statuses = [], answers = [], prompts = [], saved = [];
  let counter = 0, code = 0;
  const chat = createChat({
    owner: 'me',
    newPin: () => String(++code).padStart(8, '0'),
    saveOwner: id => saved.push(id),
    ask: async history => { prompts.push(history); return 'ok'; },
    reply: async ({ from }, text) => { answers.push([from, text]); },
    status: (...args) => statuses.push(args),
    ...overrides,
  });
  t.after(chat.close);
  const say = (text, from = 'me', id = String(++counter)) => chat.receive({ text, from, id });
  return { ...chat, statuses, answers, prompts, saved, say };
}

test('binding is explicit, atomic, and refuses other senders and duplicates', async t => {
  const { statuses, answers, prompts, saved, say } = setup(t, { owner: '' });
  assert.deepEqual(statuses, [['pin', { pin: '00000001' }]]);
  await say('00000001');
  await say('绑定 00000002');
  await say('绑定 00000001', '');
  await say('/帮助');
  assert.deepEqual(answers, []);
  await Promise.all([say('绑定 00000001', 'me', 'a'), say('绑定 00000001', 'other')]);
  await say('绑定 00000001', 'me', 'a');
  await say('/状态', 'other');
  await say('hi', 'other');
  assert.deepEqual(saved, ['me']);
  assert.deepEqual(statuses[1], ['paired']);
  assert.deepEqual(answers,[]);
  assert.deepEqual(prompts, []);
  await say('hi', 'me', 'b');
  await say('hi', 'me', 'b');
  assert.equal(prompts.length, 1);
});

test('PIN renews, per-sender limit expires, and pairing stops renewal', async t => {
  t.mock.timers.enable({ apis: ['Date', 'setTimeout'] });
  const { say, saved, statuses } = setup(t, { owner: '' });
  t.mock.timers.tick(300_000);
  assert.deepEqual(statuses.at(-1), ['pin', { pin: '00000002' }]);
  for (let n = 0; n < 5; n++) await say('绑定 00000001');
  await say('绑定 00000002');
  assert.deepEqual(saved, []);
  t.mock.timers.tick(60_000);
  await say('绑定 00000002');
  assert.deepEqual(saved, ['me']);
  t.mock.timers.tick(300_000);
  assert.deepEqual(statuses.at(-1), ['paired']);
});

test('failed owner write leaves access closed and replaces PIN', async t => {
  const { say, answers, statuses, prompts } = setup(t, {
    owner: '', saveOwner() { throw Error('sensitive'); },
  });
  await say('绑定 00000001');
  await say('hello');
  assert.deepEqual(answers, []);
  assert.deepEqual(prompts, []);
  assert.deepEqual(statuses.slice(-2), [['pin', { pin: '00000002' }], ['saveError']]);
});

test('only completed recent rounds are kept, and /新建 clears history', async t => {
  const { say, prompts } = setup(t);
  await say('/帮助');
  await say('/状态');
  await say('x'.repeat(4001));
  await say(null);
  await say('绑定 12345678');
  assert.deepEqual(prompts, []);
  for (let n = 1; n <= 8; n++) await say('问题' + n);
  assert.equal(prompts.at(-1).length, 13);
  assert.deepEqual(prompts.at(-1).slice(0, 2), [
    { role: 'user', content: '问题2' }, { role: 'assistant', content: 'ok' },
  ]);
  await say('/新建');
  await say('现在呢？');
  assert.deepEqual(prompts.at(-1), [{ role: 'user', content: '现在呢？' }]);
});

test('busy, stop, reset and close never allow stale answers through', async t => {
  const jobs = [];
  const { say, answers, close } = setup(t, {
    ask: (history, signal) => new Promise(resolve => jobs.push({ resolve, signal, history })),
  });
  const first = say('first');
  await say('/状态');
  assert.match(answers.at(-1)[1], /正在回答/);
  await say('wait');
  assert.equal(answers.length,1);
  await say('/停止', 'other');
  assert.equal(jobs[0].signal.aborted, false);
  await say('/停止');
  assert.equal(jobs[0].signal.aborted, true);
  const second = say('second');
  jobs[0].resolve('stale');
  await first;
  await say('/新建');
  assert.equal(jobs[1].signal.aborted, true);
  jobs[1].resolve('stale');
  await second;
  const third = say('third');
  assert.deepEqual(jobs[2].history, [{ role: 'user', content: 'third' }]);
  close();
  assert.equal(jobs[2].signal.aborted, true);
  jobs[2].resolve('stale');
  await third;
  await say('closed');
  assert.equal(jobs.length, 3);
  assert.ok(!answers.some(([, text]) => text === 'stale'));
});

test('errors do not expose diagnostics or poison the next request', async t => {
  const inputs = [], sent = [];
  const { say, statuses } = setup(t, {
    async ask(history) {
      inputs.push(history);
      if (inputs.length === 1) throw Error('sensitive');
      return 'ok';
    },
    async reply(event, text) {
      if (event.text === 'second') throw Error('sensitive');
      sent.push(text);
    },
  });
  await say('first');
  await say('second');
  await say('third');
  assert.deepEqual(inputs.at(-1), [{ role: 'user', content: 'third' }]);
  assert.deepEqual(statuses.filter(([name]) => name.endsWith('Error')), [['askError'], ['replyError']]);
  assert.doesNotMatch(JSON.stringify([statuses, sent]), /sensitive/);
  assert.equal(sent.at(-1), 'ok');
  assert.deepEqual(sent,['ok']);
});

test('typing while a reply is pending yields consecutive answers with no notices',async t=>{
  const first=Promise.withResolvers();
  const {say,answers}=setup(t,{ask:async history=>history.length===1?first.promise:'第二条'});
  const job=say('a');
  await say('b');
  assert.deepEqual(answers,[]);
  first.resolve('第一条');
  await job;
  await new Promise(resolve=>setImmediate(resolve));
  assert.deepEqual(answers,[['me','第一条'],['me','第二条']]);
});
