import { execFile } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { existsSync, readFileSync, writeFileSync, renameSync } from 'node:fs';
import { join } from 'node:path';
import { Server } from './rpc.mjs';
import { present } from './presentation.mjs';
import { withSource } from './outbox.mjs';

const UUID = /^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i;
function openThread(id) {
  if (!UUID.test(id)) throw new Error('INVALID_THREAD');
  // Only an ID returned by the local app-server may enter this link.
  execFile(join(process.env.SystemRoot,'explorer.exe'), ['codex://threads/'+id],
    {windowsHide:true,timeout:10000},()=>{});
}

export function readSettings(folder, scope) {
  if (!/^[a-f0-9]{64}(-test)?$/.test(scope)) throw new Error('BAD_SCOPE');
  const path = join(folder,scope+'.sessions.json');
  const settings = existsSync(path) ? JSON.parse(readFileSync(path,'utf8'))
    : {selected:'', enabled:true, ids:[]};
  if (typeof settings.enabled !== 'boolean' || (settings.selected !== '' && !UUID.test(settings.selected))
    || !Array.isArray(settings.ids) || !settings.ids.every(id=>UUID.test(id))
    || new Set(settings.ids).size!==settings.ids.length) throw new Error('BAD_SETTINGS');
  function persist() {
    const tmp=path+'.tmp';
    writeFileSync(tmp, JSON.stringify({selected:settings.selected,enabled:settings.enabled,ids:settings.ids}));
    renameSync(tmp,path);
  }
  return {settings,persist};
}

function finalItem(turn) {
  if (turn?.status !== 'completed' || !Array.isArray(turn.items)) return;
  const item=turn.items.findLast(i=>i.type==='agentMessage');
  if (!item || (item.phase && item.phase!=='final_answer') || item.moderation?.moderated
    || ['block','hide'].includes(item.moderation?.display?.mode) || typeof item.text!=='string') return;
  return item;
}

export function finalAnswer(turn) {
  const text=finalItem(turn)?.text;
  return text?.trim() ? text : '';
}

export function createDesktop({settings,persist,publish,status,server=new Server(),mediaFolder,
  wake=openThread,clock=Date.now,interval=4000,wakeDelay=17000}) {
  const codes=new Map(settings.ids.map((id,i)=>[id,String(i+1)]));
  const submissions = new Map();
  const seen = new Set();
  const inspected = new Map();
  const timers = new Set();
  let started=clock(), closed=false, timer, current, activeScan, failing=false;

  async function load() {
    let cursor;
    const rows=[], found=new Set();
    const originalLength=codes.size;
    do {
      const page=await server.request('thread/list',{currentAccountOnly:true,archived:false,
        useStateDbOnly:true,sortKey:'updated_at',sortDirection:'desc',limit:100,cursor});
      for (const t of page.data) {
        if (!UUID.test(t.id) || found.has(t.id) || t.ephemeral || t.parentThreadId ||
          t.attachedToThreadId || t.agentRole || t.threadSource==='qq-internal-check' ||
          t.originator==='qq_codex_local' ||
          !['vscode','cli','appServer'].includes(t.source)) continue;
        found.add(t.id);
        if (!codes.has(t.id)) codes.set(t.id,String(codes.size+1));
        const name=(t.name||'未命名会话').replace(/\s+/gu,' ').trim();
        rows.push({id:t.id,name,code:codes.get(t.id),updated:t.updatedAt,cwd:t.cwd});
      }
      cursor=page.nextCursor;
    } while(cursor && !closed);
    if (closed) throw new Error('CLOSED');
    if (codes.size!==originalLength || settings.ids.length!==codes.size) {
      settings.ids=[...codes.keys()];
      persist();
    }
    return rows;
  }
  function catalog() {
    if (closed) throw new Error('CLOSED');
    return current ??= load().finally(()=>{current=null;});
  }
  async function turns(id,limit=5,cursor) {
    return server.request('thread/turns/list',{threadId:id,limit,sortDirection:'desc',
      itemsView:'summary',deferImages:true,cursor});
  }
  async function response(row,turn) {
    if (turn.status!=='completed' || !Array.isArray(turn.items)) return '';
    const last=turn.items.findLast(i=>i.type==='agentMessage');
    if (last?.moderation?.moderated || ['hide','block'].includes(last?.moderation?.display?.mode)) return '';
    const text=finalAnswer(turn);
    return withSource(await present({row,turn,text,server,folder:mediaFolder}),row);
  }
  async function latest(id) {
    const row=(await catalog()).find(t=>t.id===id);
    if (!row) throw new Error('UNAVAILABLE');
    let cursor;
    do {
      const page=await turns(id,8,cursor);
      for (const turn of page.data) {
        const answer=await response(row,turn);
        if (answer) return answer;
      }
      cursor=page.nextCursor;
    } while(cursor && !closed);
    return '该会话还没有已完成的文字回复。';
  }
  async function queued(id,submission) {
    let cursor;
    do {
      const page=await server.request('thread/queue/list',{threadId:id,limit:100,cursor});
      if (page.data.some(q=>q.id===submission)) return true;
      cursor=page.nextCursor;
    } while(cursor && !closed);
    return false;
  }
  async function sendTurn(id,text,files=[]) {
    const row=(await catalog()).find(t=>t.id===id);
    if (closed || !row || !UUID.test(id)) throw new Error('UNAVAILABLE');
    if ((!text.trim() && !files.length) || text.length>4000) throw new Error('INVALID_MESSAGE');
    const input=text ? [{type:'text',text}] : [];
    for (const f of files) {
      if (f.kind==='image') input.push({type:'localImage',path:f.path});
      if (f.kind==='video') {
        input.push({type:'text',text:'视频附件（原文件在本机）\n'+f.path+
          (f.frames?.length?'\n附有按时间顺序抽取的 '+f.frames.length+' 帧画面。':'')});
        for (const path of f.frames??[]) input.push({type:'localImage',path});
      }
    }
    if (!input.length) throw new Error('EMPTY_MESSAGE');
    const result=await server.request('thread/queue/add',{threadId:id,clientUserMessageId:randomUUID(),
      input});
    const q=result?.queuedSubmission?.id;
    if (!q) throw new Error('NOT_CONFIRMED');
    submissions.set(id,q);
    const task=setTimeout(async()=>{
      timers.delete(task);
      try {
        if (closed || submissions.get(id)!==q) return;
        if (!await queued(id,q)) {
          if (submissions.get(id)===q) submissions.delete(id);
          return;
        }
        // Unloaded chats need the desktop to open them. Never resubmit the message.
        if ((await catalog()).some(t=>t.id===id) && !closed && submissions.get(id)===q) wake(id);
      } catch { if (!closed) status('threadError'); }
    },wakeDelay);
    task.unref(); timers.add(task);
  }
  async function stop(id) {
    const q=submissions.get(id);
    if (q && await queued(id,q)) {
      const r=await server.request('thread/queue/delete',{threadId:id,queuedSubmissionId:q});
      if (r.deleted) {
        if (submissions.get(id)===q) submissions.delete(id);
        return '已撤回最近一条尚未执行的 QQ 消息。';
      }
    }
    return '没有可撤回的排队消息。正在运行的任务请在电脑端停止。';
  }
  async function inspect(row,from) {
    const arrivals=[];
    let cursor;
    do {
      const page=await turns(row.id,5,cursor);
      let older=false;
      for (const turn of page.data) {
        if (turn.status!=='completed') continue;
        const end=Number(turn.completedAt)*1000;
        if (!end) continue;
        if (end+999 < from) { older=true; break; }
        const item=finalItem(turn);
        const when=Number(item?.completedAtMs) || end;
        if (when<started || seen.has(row.id+':'+turn.id)) continue;
        const message=await response(row,turn);
        if (message) arrivals.push({when,key:row.id+':'+turn.id,text:message});
      }
      cursor=older ? null : page.nextCursor;
    } while(cursor && !closed);
    return arrivals;
  }
  async function scan() {
    if (closed || !settings.enabled) return;
    const since=started, now=clock();
    const rows=await catalog(), arrivals=[];
    let failed=false;
    for (const row of rows) {
      if (closed || since!==started || !settings.enabled) return;
      const prior=inspected.get(row.id);
      if (row.updated*1000+999<since || (prior?.updated===row.updated && prior.at>row.updated*1000+9000)) continue;
      try {
        arrivals.push(...await inspect(row,Math.max(since,(prior?.at??since)-12000)));
        inspected.set(row.id,{updated:row.updated,at:now});
      } catch { failed=true; }
    }
    if (closed || since!==started || !settings.enabled) return;
    for (const entry of arrivals.sort((a,b)=>a.when-b.when)) {
      if (seen.has(entry.key)) continue;
      seen.add(entry.key);
      if (seen.size>4096) seen.delete(seen.values().next().value);
      publish(entry.text);
    }
    if (failed) throw new Error('MONITOR_FAILED');
  }
  function poll() {
    return activeScan ??= scan().finally(()=>{activeScan=null;});
  }
  async function loop() {
    try { await poll(); if (failing && !closed) status('recovered'); failing=false; }
    catch { if (!closed && !failing) status('threadError'); failing=true; }
    if (!closed) { timer=setTimeout(loop,interval); timer.unref(); }
  }
  function reset() { started=clock(); inspected.clear(); }
  function close() {
    closed=true; clearTimeout(timer);
    for (const t of timers) clearTimeout(t);
    server.close();
  }
  return {catalog,latest,sendTurn,stop,close,poll,reset,start:loop};
}
