import { spawn } from 'node:child_process';
import { createInterface } from 'node:readline';
import { childEnvironment, findDesktop } from './codex.mjs';

export class Server {
  constructor(onEvent=()=>{}) {
    this.onEvent = onEvent;
    this.pending = new Map();
    this.seq = 0;
  }
  async start() {
    if (this.ready) return this.ready;
    return this.ready = this.connect().catch(e => { this.close(); throw e; });
  }
  async connect() {
    // Keep RPC on the desktop distribution's protocol and storage version.
    const exe = findDesktop();
    if (!exe) throw new Error('DESKTOP_MISSING');
    const p = this.proc = spawn(exe, ['app-server','--stdio'], {
      cwd:process.env.LOCALAPPDATA, windowsHide:true, env:childEnvironment(), stdio:['pipe','pipe','ignore']
    });
    const end = () => { if (p === this.proc) this.close(); };
    p.on('error',end);
    p.on('exit',end);
    p.stdin.on('error',end);
    const reader = createInterface({input:p.stdout,crlfDelay:Infinity});
    reader.on('line', line => {
      if (p !== this.proc) return;
      let v;
      try { v=JSON.parse(line); } catch { return; }
      if (v.method) {
        if (v.id != null) {
          // An approval, credential, or tool prompt must never be accepted automatically.
          this.write({id:v.id,error:{code:-32601,message:'Interactive approval unavailable in QQ'}});
          return;
        }
        try { this.onEvent(v.method,v.params); } catch {}
        return;
      }
      const req = this.pending.get(v.id);
      if (req) {
        clearTimeout(req.timer); this.pending.delete(v.id);
        if (v.error) req.reject(new Error('RPC_'+v.error.code));
        else req.resolve(v.result);
      }
    });
    await this.call('initialize',{clientInfo:{name:'qq_codex_local',title:'QQ Codex',version:'2.0.0'},
      capabilities:{experimentalApi:true}},30000);
    this.write({method:'initialized'});
  }
  write(v) { this.proc.stdin.write(JSON.stringify(v)+'\n'); }
  call(method,params,timeout=15000) {
    return new Promise((resolve,reject) => {
      if (!this.proc || this.proc.killed) return reject(new Error('DISCONNECTED'));
      const id=++this.seq;
      const timer = setTimeout(() => { this.pending.delete(id); reject(new Error('RPC_TIMEOUT')); },timeout);
      this.pending.set(id,{resolve,reject,timer});
      this.write({method,id,params});
    });
  }
  async request(method,params,timeout) {
    await this.start();
    return this.call(method,params,timeout);
  }
  close() {
    const p=this.proc;
    this.ready=null;
    this.proc=null;
    for (const req of this.pending.values()) { clearTimeout(req.timer); req.reject(new Error('DISCONNECTED')); }
    this.pending.clear();
    if (p) {
      p.stdin.end();
      setTimeout(()=>{if (p.exitCode === null && !p.killed) p.kill();},1800).unref();
    }
  }
}
