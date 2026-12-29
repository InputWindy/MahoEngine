'use strict';
// node --test test_browser.cjs. Local fixtures only.
const {test}=require('node:test');
const assert=require('node:assert/strict');
const fs=require('node:fs');
const path=require('node:path');
const {spawnSync}=require('node:child_process');
const os=require('node:os');
const {site}=require('./browser.cjs');

function fixture(t){
  const dir=fs.realpathSync.native(fs.mkdtempSync(path.join(os.tmpdir(),'maho-journey-web-')));
  t.after(()=>fs.rmSync(dir,{recursive:true,force:true}));
  fs.mkdirSync(path.join(dir,'web'));
  fs.writeFileSync(path.join(dir,'web','index.html'),`<!doctype html>
  <meta charset="UTF-8">
  <link rel="stylesheet" href="site.css">
  <input id="word"><select id="choice"><option value="a">A</option><option value="b">B</option></select>
  <button id="next" disabled>进入</button>
  <p id="hint" hidden>ready</p><span id="empty"></span>
  <script src="entry.js"></script>`);
  fs.writeFileSync(path.join(dir,'web','site.css'),'#word{color:red;transition:color .08s} #word:hover{color:blue} #word:active{color:green}');
  fs.writeFileSync(path.join(dir,'web','entry.js'),`
    const next=document.querySelector("#next"), hint=document.querySelector("#hint");
    if(localStorage.getItem("current"))throw new Error("state leaked");
    document.querySelector("#word").onkeydown=e=>{if(e.key==="Enter")next.disabled=false;};
    next.onclick=()=>{
      localStorage.setItem("current",document.querySelector("#choice").value);
      sessionStorage.setItem("flow","yes");
      location.href="second.html";
    };
    setTimeout(()=>hint.hidden=false,10000);
  `);
  fs.writeFileSync(path.join(dir,'web','second.html'),`
    <p id="check" data-stage="2"></p><script src="check.js"></script>`);
  fs.writeFileSync(path.join(dir,'web','check.js'),'document.querySelector("#check").textContent=localStorage.getItem("current");');
  fs.writeFileSync(path.join(dir,'web','error.html'),'<h1>visible</h1><script src="error.js"></script>');
  fs.writeFileSync(path.join(dir,'web','error.js'),'throw new Error("deliberate")');
  fs.writeFileSync(path.join(dir,'web','inline.html'),'<h1>visible</h1><script>document.title="inline"</script>');
  fs.writeFileSync(path.join(dir,'web','legacy.html'),'<h1>visible</h1><script src="/play/menu.js"></script>');
  fs.mkdirSync(path.join(dir,'play'));
  fs.writeFileSync(path.join(dir,'play','menu.js'),'document.title="old"');
  fs.writeFileSync(path.join(dir,'web','missing.html'),'<script src="missing.js"></script><h1>page</h1>');
  fs.writeFileSync(path.join(dir,'web','pad.html'),`
    <div id="pad" style="width:400px;height:300px;transform:scale(.5);transform-origin:top left"></div>
    <div id="log"></div><script src="pad.js"></script>`);
  fs.writeFileSync(path.join(dir,'web','pad.js'),`
      const pad=document.querySelector('#pad'),log=document.querySelector('#log');
      let start=0,moves=0;
      const label=e=>{
        const r=pad.getBoundingClientRect();
        return Math.round(e.clientX-r.left)+','+Math.round(e.clientY-r.top);
      };
      pad.onpointerdown=e=>{start=label(e);moves=0;pad.setPointerCapture(e.pointerId);};
      pad.onpointermove=e=>{if(e.buttons)moves++};
      pad.onpointerup=e=>{log.textContent=start+(moves?' to '+label(e):'');};
    `);
  return dir;
}
const step=(op,selector='',value='')=>({op,selector,value});
const scenario=(name,steps,path='web/index.html')=>({name,path,steps});

test('browser: user interactions, bounded clock, failure context and separate storage',t=>{
  const root=fixture(t);
  const complete=[
    step('visible','#word'),step('disabled','#next'),step('hidden','#hint'),step('exact','#empty',''),
    step('hover','#word'),step('style','#word','color=rgb(0, 0, 255)'),
    step('down','#word'),step('style','#word','color=rgb(0, 128, 0)'),
    step('up'),step('hover','#choice'),step('style','#word','color=rgb(255, 0, 0)'),
    step('fill','#word','agent'),step('value','#word','agent'),step('key','','Enter'),
    step('enabled','#next'),step('select','#choice','b'),step('wait','','11000'),
    step('text','#hint','ready'),step('click','#next'),step('url','','/web/second.html'),
    step('text','#check','b'),step('attr','#check','data-stage=2'),
    step('storage','','current=b'),step('session','flow','yes')];
  const cases=[
    scenario('transition',complete),scenario('isolated',complete),
    scenario('failed check',[step('attr','#next','value=unrelated')]),
    scenario('script error',[step('visible','h1')],'web/error.html'),
    scenario('missing script',[step('visible','h1')],'web/missing.html'),
    scenario('actions only',[step('click','#word')]),
    scenario('invalid action',[step('visible','#next'),step('eval')]),
    scenario('bad path',[step('visible','#next')],'../index.html'),
    scenario('inline blocked',[step('visible','h1')],'web/inline.html'),
    scenario('legacy blocked',[step('visible','h1')],'web/legacy.html'),
  ];
  const result=spawnSync(process.execPath,[path.join(__dirname,'browser.cjs')],{
    input:JSON.stringify({root,cases}),encoding:'utf8',timeout:45000,windowsHide:true,
  });
  assert.equal(result.status,0,result.stderr);
  const report=JSON.parse(result.stdout);
  assert.equal(report.ok,false);
  assert.deepEqual(report.cases.map(c=>c.ok),[true,true,false,false,false,false,false,false,false,false],result.stdout);
  assert.equal(report.cases[0].steps,complete.length);
  assert.equal(report.cases[0].assertions,15);
  assert.ok(report.cases[2].controls.some(c=>c.selector==='#next'));
  assert.match(report.cases[3].error,/deliberate/);
  assert.match(report.cases[4].error,/missing.js/);
  assert.match(report.cases[8].error,/inline/i);
  assert.match(report.cases[9].error,/menu.js/);
});

test('site: only web/ files, without legacy assets or mounts',t=>{
  const dir=fixture(t),read=site(dir);
  const original=read('web/index.html');
  assert.equal(original.status,200);
  assert.equal(read('web/index.html','bytes=0-7').body.toString(),'<!doctyp');
  assert.equal(read('web/index.html','bytes=8-').status,206);
  assert.throws(()=>read('web/index.html','bytes=10-1'));
  assert.throws(()=>read('../index.html'));
  assert.throws(()=>read(path.resolve(dir,'web','index.html')));
  assert.throws(()=>read('web/application.exe'));
  assert.throws(()=>read('play/menu.js'),/invalid path/);
  assert.throws(()=>read('menu/index.js'),/invalid path/);
  assert.throws(()=>read('web/../play/menu.js'),/invalid path/);
  assert.throws(()=>site(dir,{'Saved/recordings/clip.webm':path.join(dir,'web','index.html')}));
  assert.throws(()=>site(dir,{'unknown.html':path.join(dir,'web','index.html')}));
});

test('pointer coordinates follow the visible box and scaled canvas, exact is strict',async t=>{
  const root=fixture(t);
  const {run}=require('./browser.cjs');
  const onPad=(name,steps)=>scenario(name,steps,'web/pad.html');
  const cases=[
    onPad('coordinate exercise',[
      step('clickAt','#pad','10,15'),step('exact','#log','10,15'),
      step('clickScaled','#pad','400,300,800,600'),step('exact','#log','100,75'),
      step('drag','#pad','10,12,100,110'),step('exact','#log','10,12 to 100,110'),
      step('dragScaled','#pad','80,40,160,100,800,600'),step('exact','#log','20,10 to 40,25')]),
    onPad('outside',[step('clickAt','#pad','200,1'),step('visible','#pad')]),
    onPad('bad dimension',[step('clickScaled','#pad','0,1,0,2'),step('visible','#pad')]),
    onPad('not exact',[step('clickAt','#pad','10,15'),step('exact','#log','10')]),
    onPad('extra whitespace',[step('clickAt','#pad','10,15'),step('exact','#log','10,15 ')]),
  ];
  const result=await run({root,cases});
  assert.deepEqual(result.cases.map(c=>c.ok),[true,false,false,false,false],JSON.stringify(result));
  assert.equal(result.cases[0].assertions,4);
});
