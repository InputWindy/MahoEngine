import test from 'node:test';
import assert from 'node:assert/strict';
import { setImmediate as flush } from 'node:timers/promises';
import { createDesktop, finalAnswer } from './desktop.mjs';

const uuid = n => '00000000-0000-4000-9000-' + String(n).padStart(12,'0');
const [A,B,C] = [1,2,3].map(uuid);
const thread = (id, name, extra={}) => ({id,name,source:'vscode',updatedAt:100,...extra});
const page = (data=[], nextCursor=null) => ({data,nextCursor});
const turn = (id, text, time=100500, extra={}) => ({
  id, status:'completed', completedAt:Math.floor(time/1000),
  items:[{type:'agentMessage',phase:'final_answer',text,completedAtMs:time}], ...extra,
});

// No desktop process, QQ account, or local conversation storage is accessed.
function setup(t, ids=[]) {
  t.mock.timers.enable({apis:['setTimeout']});
  const f = {
    settings:{ids,enabled:true,selected:''}, now:100300, saved:[], pushed:[], statuses:[], wakes:[], calls:[],
    list:()=>page([thread(A,'甲'),thread(B,'乙')]),
    history:()=>page(), queue:()=>page(), removed:()=>({deleted:true}),
    add:()=>({queuedSubmission:{id:'q1'}}),
  };
  const server = {
    async request(method, args) {
      f.calls.push([method,args]);
      switch (method) {
        case 'thread/list': return f.list(args);
        case 'thread/turns/list': return f.history(args);
        case 'thread/queue/add': return f.add(args);
        case 'thread/queue/list': return f.queue(args);
        case 'thread/queue/delete': return f.removed(args);
        default: throw Error('unexpected RPC ' + method);
      }
    },
    close() {},
  };
  f.desktop = createDesktop({settings:f.settings,server,
    clock:()=>f.now, persist:()=>f.saved.push([...f.settings.ids]),
    publish:text=>f.pushed.push(text),status:s=>f.statuses.push(s),
    wake:id=>f.wakes.push(id),wakeDelay:1000});
  f.advance = async () => { t.mock.timers.tick(1001); await flush(); };
  f.requests = method => f.calls.filter(([name])=>name===method).map(([,args])=>args);
  t.after(f.desktop.close);
  return f;
}

test('stable codes survive pagination, removed threads, reordered lists and concurrent refreshes', async t => {
  const f=setup(t,[B]);
  f.list = ({cursor}) => cursor ? page([
    thread(A,'重复'),thread(B,'乙',{source:'cli'}),thread(C,'丙',{source:'appServer'}),
  ]) : page([
    thread(A,'甲\n 项目'),thread('bad','bad'),thread(uuid(4),'子任务',{parentThreadId:A}),
    thread(uuid(5),'临时',{ephemeral:true}),thread(uuid(6),'系统',{threadSource:'qq-internal-check'}),
    thread(uuid(7),'子任务',{agentRole:'reviewer'}),thread(uuid(8),'子任务',{attachedToThreadId:A}),
    thread(uuid(9),'其他',{source:'subAgent'}),
    thread(uuid(10),'内部检查',{threadSource:null,originator:'qq_codex_local'}),
  ],'page2');
  const [first,duplicate]=await Promise.all([f.desktop.catalog(),f.desktop.catalog()]);
  assert.deepEqual(first,duplicate);
  assert.deepEqual(first.map(r=>[r.code,r.name]),[['2','甲 项目'],['1','乙'],['3','丙']]);
  assert.deepEqual(f.requests('thread/list').map(r=>r.cursor),[undefined,'page2']);
  assert.ok(f.requests('thread/list').every(r=>r.archived===false && r.currentAccountOnly));
  assert.deepEqual(f.saved,[[B,A,C]]);
  f.list=()=>page([thread(C,'新名字'),thread(A,'甲')]);
  assert.deepEqual((await f.desktop.catalog()).map(r=>r.code),['3','2']);
  await assert.rejects(f.desktop.sendTurn(B,'不应投递'));
  await assert.rejects(f.desktop.latest(B));
  assert.equal(f.requests('thread/queue/add').length,0);
  assert.equal(f.requests('thread/turns/list').length,0);
});

test('filters non-final, non-public, uncompleted and non-assistant items', () => {
  for (const status of ['interrupted','inProgress','failed']) {
    assert.equal(finalAnswer(turn('x','不可见',100500,{status})),'');
  }
  const items = [
    {type:'userMessage',text:'user'}, {type:'reasoning',text:'reasoning'},
    {type:'commandExecution',text:'command'}, {type:'mcpToolCall',text:'tool'},
    {type:'agentMessage',phase:'commentary',text:'进度'},
    {type:'agentMessage',text:'隐藏',moderation:{moderated:true}},
    ...['block','hide'].map(mode=>({type:'agentMessage',text:'隐藏',moderation:{display:{mode}}})),
  ];
  for (const item of items) {
    assert.equal(finalAnswer({status:'completed',items:[item]}),'');
  }
  assert.equal(finalAnswer({status:'completed',items:[...items,...turn('ok',' 可见 ').items]}),' 可见 ');
  assert.equal(finalAnswer({status:'completed',items:[{type:'agentMessage',text:'旧格式'}]}),'旧格式');
  assert.equal(finalAnswer({status:'completed'}),'');
  assert.equal(finalAnswer({status:'completed',items:[
    {type:'agentMessage',text:'不应回退到较早消息'},
    {type:'agentMessage',phase:'final_answer',text:'隐藏',moderation:{moderated:true}},
  ]}),'');
});

test('poll orders both threads, skips history and duplicate pages, accepts new completions in the same second', async t => {
  const f=setup(t);
  const head = [turn('shared','第二条',100600),turn('earlier','第一条',100400)];
  f.history = ({threadId,cursor}) => {
    if (threadId===B) return page([turn('shared','中间',100500)]);
    if (!cursor) return page(head,'turn2');
    return page([head.at(-1),turn('past','启动前',100200),turn('old','旧消息',99000)]);
  };
  await Promise.all([f.desktop.poll(), f.desktop.poll()]);
  assert.deepEqual(f.pushed,['【#1 甲】\n第一条','【#2 乙】\n中间','【#1 甲】\n第二条']);
  head.unshift(turn('later','新消息',100850));
  f.now=104300;
  await f.desktop.poll();
  await f.desktop.poll();
  assert.equal(f.pushed.length,4);
  assert.equal(f.pushed.at(-1),'【#1 甲】\n新消息');
  assert.ok(f.requests('thread/turns/list').some(r=>r.cursor==='turn2'));
});

test('latest can cross pages without causing a notification, disabled monitoring does not replay on reset', async t => {
  const f=setup(t);
  f.history = ({cursor}) => cursor ? page([turn('old','早先的答复',98000)]) :
    page([turn('running','未完成',100650,{status:'inProgress'}),turn('tool','',100600,{items:[{type:'tool'}]})],'more');
  assert.equal(await f.desktop.latest(B),'【#2 乙】\n早先的答复');
  assert.equal(f.pushed.length,0);
  f.settings.enabled=false;
  f.history=()=>page([turn('off','暂停期间',101000)]);
  await f.desktop.poll();
  f.now=102000;
  f.settings.enabled=true;
  f.desktop.reset();
  await f.desktop.poll();
  assert.equal(f.pushed.length,0);
});

test('poll failure in one thread does not block others or re-send delivered answers on retry', async t => {
  const f=setup(t);
  f.history=({threadId})=>{if (threadId===A) throw Error('temporary'); return page([turn('a','乙消息')]);};
  await assert.rejects(f.desktop.poll());
  assert.deepEqual(f.pushed,['【#2 乙】\n乙消息']);
  f.history=({threadId})=>page([turn('a',threadId===A?'甲消息':'乙消息')]);
  await f.desktop.poll();
  assert.deepEqual(f.pushed,['【#2 乙】\n乙消息','【#1 甲】\n甲消息']);
});

test('queue routes the exact input once, wakes only while it remains queued, and revokes by submission ID', async t => {
  const f=setup(t);
  f.queue=({cursor})=>cursor ? page([{id:'q1'}]) : page([{id:'else'}],'tail');
  assert.equal(await f.desktop.sendTurn(B,'继续\n处理'),undefined);
  await f.advance();
  assert.deepEqual(f.wakes,[B]);
  const requests=f.requests('thread/queue/add');
  assert.equal(requests.length,1);
  assert.equal(requests[0].threadId,B);
  assert.deepEqual(requests[0].input,[{type:'text',text:'继续\n处理'}]);
  assert.ok(requests[0].clientUserMessageId);
  await f.desktop.stop(A);
  assert.equal(f.requests('thread/queue/delete').length,0);
  await f.desktop.stop(B);
  await f.desktop.stop(B);
  assert.deepEqual(f.requests('thread/queue/delete'),[{threadId:B,queuedSubmissionId:'q1'}]);
  assert.deepEqual(f.statuses,[]);
});

test('consumed, revoked, unavailable and closed submissions never wake or resubmit', async t => {
  const f=setup(t);
  await f.desktop.sendTurn(A,'已消费');
  await f.advance();
  f.queue=()=>page([{id:'q1'}]);
  await f.desktop.sendTurn(A,'撤回');
  await f.desktop.stop(A);
  await f.advance();
  await f.desktop.sendTurn(B,'归档');
  f.list=()=>page([thread(A,'甲')]);
  await f.advance();
  await f.desktop.sendTurn(A,'退出');
  f.desktop.close();
  await f.advance();
  assert.deepEqual(f.wakes,[]);
  assert.equal(f.requests('thread/queue/add').length,4);
  assert.equal(f.requests('thread/queue/delete').length,1);
});

test('finishing an earlier revocation cannot remove a later submission for the same thread', async t => {
  const f=setup(t);
  const pending=Promise.withResolvers();
  let count=0;
  f.add=()=>({queuedSubmission:{id:'q'+(++count)}});
  f.queue=()=>page([{id:'q1'},{id:'q2'}]);
  f.removed=({queuedSubmissionId})=>queuedSubmissionId==='q1'?pending.promise:{deleted:true};
  await f.desktop.sendTurn(A,'第一条');
  const first=f.desktop.stop(A);
  await flush();
  await f.desktop.sendTurn(A,'第二条');
  pending.resolve({deleted:true});
  await first;
  await f.desktop.stop(A);
  await f.advance();
  assert.deepEqual(f.requests('thread/queue/delete').map(v=>v.queuedSubmissionId),['q1','q2']);
  assert.deepEqual(f.wakes,[]);
});

test('reset during a pending poll drops the superseded result', async t => {
  const f=setup(t);
  const pending=Promise.withResolvers();
  f.history=()=>pending.promise;
  const stale=f.desktop.poll();
  await flush();
  f.now=101500;
  f.desktop.reset();
  pending.resolve(page([turn('a','暂停前',100500)]));
  await stale;
  assert.deepEqual(f.pushed,[]);
});

test('multi-media submission queues original photo, video location and frames in one turn',async t=>{
  const f=setup(t);
  await f.desktop.sendTurn(B,'看一下',[
    {kind:'image',path:'pic.png'},
    {kind:'video',path:'movie.mp4',frames:['01.jpg','02.jpg']}
  ]);
  const [{input}]=f.requests('thread/queue/add');
  assert.deepEqual(input.map(i=>i.type),['text','localImage','text','localImage','localImage']);
  assert.match(input[2].text,/movie\.mp4/);
  assert.deepEqual(input.filter(i=>i.type==='localImage').map(i=>i.path),['pic.png','01.jpg','02.jpg']);
});
