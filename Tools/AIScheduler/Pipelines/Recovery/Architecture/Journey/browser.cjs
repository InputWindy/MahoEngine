'use strict';
// stdin: {root, cases:[{name,path,steps:[{op,selector,value}]}]}
// Only the packaged static site runs in a tab. No shell, Node module or executable
// is loaded from a candidate. The controller provides a fixed set of UI actions.
const fs = require('node:fs');
const path = require('node:path');
const {randomUUID} = require('node:crypto');
const local = path.resolve(__dirname, '../../../../../../Build/AIScheduler/Tools/node_modules/playwright-core');
const types = new Map(Object.entries({
  html:'text/html;charset=utf-8', css:'text/css;charset=utf-8',
  js:'text/javascript;charset=utf-8', mjs:'text/javascript;charset=utf-8',
  json:'application/json;charset=utf-8',
}));
const security = {
  'Content-Security-Policy':"default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src data:; font-src data:; connect-src 'none'; worker-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
  'Permissions-Policy':'camera=(), microphone=(), geolocation=(), clipboard-read=(), clipboard-write=(), usb=(), serial=(), display-capture=(), payment=()',
  'X-Content-Type-Options':'nosniff','X-DNS-Prefetch-Control':'off','Cache-Control':'no-store',
};
const ensure = (ok,why) => { if(!ok)throw new Error(why); };
const clean = (s,n=250) => String(s).replace(/[\r\n\t ]+/g,' ').trim().slice(0,n);
const errorText = err => clean(String(err.message||err).split('\n')[0].replace(/(?:[a-z]:[\\/]|\/Users\/)\S+/ig,'[local]'),350);
const assertions = new Set(['visible','hidden','text','exact','attr','style','enabled','disabled','value','url','storage','session']);
function validKey(key) {
  return typeof key==='string' && key.startsWith('web/') && key.length<=512
    && key.split('/').every(part=>/^[A-Za-z0-9_][A-Za-z0-9_.-]*$/.test(part) && !part.endsWith('.')
      && !/^(con|prn|aux|nul|com[0-9]|lpt[0-9])(\.|$)/i.test(part));
}
function authorizedFile(file) {
  ensure(file===fs.realpathSync.native(file) && fs.statSync(file).isFile(),'invalid static file');
  return file;
}
function site(root,assets={}) {
  ensure(typeof root==='string' && path.isAbsolute(root) && !/^[/\\]{2}/.test(root),'absolute local root required');
  root=path.resolve(root);
  ensure(fs.realpathSync.native(root)===root && fs.statSync(root).isDirectory(),'invalid site root');
  ensure(!Object.keys(assets).length,'asset mounts are disabled');
  return function read(key,range,head){
    ensure(validKey(key),'invalid path');
    const ext=path.extname(key).slice(1);
    ensure(types.has(ext),'unsupported static type');
    const file=authorizedFile(path.join(root,key));
    const size=fs.statSync(file).size;
    ensure(size<=64*1024*1024,'static file too large');
    let start=0,end=size-1;
    if(range){
      const hit=/^bytes=(\d+)-(\d*)$/.exec(range);
      ensure(hit,'invalid media range');
      start=Number(hit[1]);
      if(hit[2])end=Math.min(Number(hit[2]),end);
      ensure(start<=end && end<size,'invalid media interval');
    }
    const headers={...security,'Accept-Ranges':'bytes','Content-Length':String(end-start+1)};
    if(range)headers['Content-Range']='bytes '+start+'-'+end+'/'+size;
    const body=head?Buffer.alloc(0):fs.readFileSync(file).subarray(start,end+1);
    return {status:range?206:200,headers,contentType:types.get(ext),body};
  };
}

function parts(s){
  const i=s.indexOf('=');
  ensure(i>0,'expected name=value');
  return [s.slice(0,i),s.slice(i+1)];
}

// A point uses visible CSS pixels from the element's bounding rectangle.
// Scaled operations additionally supply the width and height of their source image.
async function pointer(page,loc,op,value){
  const drag=op.startsWith('drag'), scaled=op.endsWith('Scaled');
  const tokens=value.split(',').map(s=>s.trim());
  ensure(tokens.length===(drag?4:2)+(scaled?2:0)&&tokens.every(s=>/^\d+(?:\.\d+)?$/.test(s)),
    'invalid '+op+' coordinates');
  const points=tokens.map(Number);
  ensure(points.every(n=>Number.isFinite(n)&&n<1e6),'coordinate out of bounds');
  await loc.waitFor({state:'visible'});
  await loc.scrollIntoViewIfNeeded();
  const rect=await loc.boundingBox();
  ensure(rect && rect.width>0 && rect.height>0,'pointer target not visible');
  const [w,h]=scaled?points.splice(-2):[rect.width,rect.height];
  const viewport=page.viewportSize();
  function point(x,y){
    ensure(x<w&&y<h,'coordinate outside target ('+w+' x '+h+')');
    // A pixel in a raster observation denotes a cell, not its leading edge.
    // Fractional inputs are already sub-pixel positions. CSS coordinates are unchanged.
    const center=n=>scaled&&Number.isInteger(n)?n+0.5:n;
    const px=rect.x+(center(x)/w)*rect.width,py=rect.y+(center(y)/h)*rect.height;
    ensure(px>=0 && py>=0 && px<viewport.width && py<viewport.height,'coordinate outside viewport');
    return [px,py];
  }
  const from=point(points[0],points[1]);
  const hit=()=>loc.evaluate((el,[x,y])=>{
    const target=document.elementFromPoint(x,y);
    return target && el.contains(target) && !target.closest('[inert],:disabled');
  },from);
  const deadline=Date.now()+4800;
  while(!await hit()){
    ensure(Date.now()<deadline,'coordinate covered or inactive');
    await page.waitForTimeout(80);
  }
  if(!drag)return page.mouse.click(...from);
  const to=point(points[2],points[3]);
  await page.mouse.move(...from);
  await page.mouse.down();
  try{
    await page.mouse.move(...to,{steps:12});
  }finally{
    await page.mouse.up();
  }
}

async function perform(page,{op,selector='',value=''}){
  ensure(typeof selector==='string' && typeof value==='string' && selector.length<500 && value.length<=2048,'invalid step strings');
  if(op==='wait'){
    ensure(/^\d+$/.test(value) && +value<=60000,'invalid wait duration');
    await page.clock.runFor(+value);
    return;
  }
  if(op==='url'){
    ensure(value.trim() && page.url().includes(value),'unexpected URL '+new URL(page.url()).pathname);
    return;
  }
  if(op==='storage'||op==='session'){
    const [key,want]=selector?[selector,value]:parts(value);
    const actual=await page.evaluate(([local,key])=>(local?localStorage:sessionStorage).getItem(key),[op==='storage',key]);
    ensure(actual===want,'storage mismatch for '+key);
    return;
  }
  if(op==='key'&&!selector){
    ensure(value && value.length<=50,'invalid key');
    await page.keyboard.press(value);
    return;
  }
  if(op==='up')return page.mouse.up();
  ensure(selector.trim() && !selector.includes('>>'),'expected a CSS selector');
  const loc=page.locator('css='+selector);
  if(op==='hover')return loc.hover();
  if(op==='down'){
    await loc.hover();
    return page.mouse.down();
  }
  if(op==='click')return loc.click({button:value==='right'?'right':'left'});
  if(['clickAt','clickScaled','drag','dragScaled'].includes(op))return pointer(page,loc,op,value);
  if(op==='key')return loc.press(value);
  if(op==='fill')return loc.fill(value);
  if(op==='select')return loc.selectOption({value});
  ensure(assertions.has(op),'unknown operation '+op);
  if(op==='hidden'){
    await loc.waitFor({state:'hidden'});
    return;
  }
  if(op==='exact' && value===''){
    // An emptied status label often has zero width. It must still exist and be empty.
    await loc.waitFor({state:'attached'});
    ensure((await loc.textContent())==='','expected empty text on '+selector);
    return;
  }
  await loc.waitFor({state:'visible'});
  if(op==='visible')return;
  if(op==='enabled'||op==='disabled'){
    ensure((await loc.isEnabled())===(op==='enabled'),selector+' is not '+op);
  }else if(op==='text'||op==='exact'){
    const text=await loc.innerText();
    ensure(op==='exact'?text===value:value.trim()&&text.includes(value),
      'text mismatch on '+selector+': '+clean(text,100));
  }else if(op==='value'){
    const result=await loc.inputValue();
    ensure(result===value,'value mismatch on '+selector+': '+clean(result,80));
  }else if(op==='style'){
    const [prop,want]=parts(value);
    // Playwright advances the JS clock separately from Chrome's CSS transitions.
    // Sample the settled property on the rendered element without changing page state.
    const deadline=Date.now()+2500;
    let result;
    while(true){
      const state=await loc.evaluate((el,key)=>{
        const value=getComputedStyle(el).getPropertyValue(key);
        const pending=el.getAnimations().some(a=>a.transitionProperty===key &&
          (a.pending||a.playState==='running'));
        return {value,pending};
      },prop);
      result=state.value;
      if(!state.pending)break;
      ensure(Date.now()<deadline,'CSS transition did not settle: '+prop);
      await page.waitForTimeout(40);
    }
    ensure(result && result===want,'style '+prop+' mismatch: '+clean(result,80));
  }else if(op==='attr'){
    const [attr,want]=parts(value);
    const result=await loc.getAttribute(attr);
    ensure(result===want,'attribute '+attr+' mismatch: '+clean(result,80));
  }
}

async function controls(page){
  return page.locator('button:visible,a:visible,input:visible,textarea:visible,select:visible,[role=button]:visible,[data-control]:visible')
    .evaluateAll(list=>list.slice(0,25).map(el=>{
      const ctrl=el.getAttribute('data-control');
      return {tag:el.localName,selector:el.id?'#'+el.id.slice(0,80):ctrl?'[data-control="'+ctrl.slice(0,60)+'"]':'',
        label:(el.getAttribute('aria-label')||el.getAttribute('title')||el.textContent||'').trim().replace(/\s+/g,' ').slice(0,72),
        disabled:Boolean(el.disabled)};
    }));
}

async function verify(browser,read,test){
  const report={name:typeof test?.name==='string'?test.name:'',ok:false,error:'',steps:0,assertions:0};
  const origin='https://'+randomUUID()+'.invalid';
  let ctx,page,timer;
  try{
    ensure(report.name.trim() && validKey(test.path.split(/[?#]/)[0]),'invalid case name or path');
    ensure(Array.isArray(test.steps)&&test.steps.length>0&&test.steps.length<=160,'invalid step count');
    ensure(test.steps.some(s=>assertions.has(s.op)),'at least one assertion required');
    ctx=await browser.newContext({offline:true,acceptDownloads:false,serviceWorkers:'block',permissions:[],
      viewport:{width:1366,height:800}});
    ctx.setDefaultTimeout(5500);
    page=await ctx.newPage();
    const failure=Promise.withResolvers();
    failure.promise.catch(()=>{});
    const fail=e=>failure.reject(e instanceof Error?e:new Error(String(e)));
    ctx.on('page',other=>{fail('popup forbidden');other.close().catch(()=>{});});
    page.on('download',download=>{fail('download forbidden');download.cancel().catch(()=>{});});
    page.on('dialog',d=>{fail('dialog forbidden');d.dismiss().catch(()=>{});});
    page.on('pageerror',fail);
    page.on('crash',()=>fail('browser page crashed'));
    page.on('framenavigated',frame=>{
      if(frame!==page.mainFrame()||new URL(frame.url()).origin!==origin)fail('unexpected navigation');
    });
    page.on('console',msg=>{
      if(msg.type()==='error')fail('console: '+clean(msg.text(),180));
    });
    await ctx.route('**/*',async route=>{
      const req=route.request();
      try{
        const url=new URL(req.url());
        ensure(url.origin===origin && !url.username && !url.password && ['GET','HEAD'].includes(req.method()),'unexpected request');
        if(url.pathname==='/favicon.ico')return await route.fulfill({status:204});
        const key=decodeURIComponent(url.pathname.slice(1));
        await route.fulfill(read(key,req.headers().range,req.method()==='HEAD'));
      }catch(err){
        fail('route '+clean(new URL(req.url()).pathname,120)+' rejected: '+errorText(err));
        await route.abort().catch(()=>{});
      }
    });
    const run=async()=>{
      await page.clock.install({time:new Date('2026-01-01T00:00:00Z')});
      await page.goto(origin+'/'+test.path,{waitUntil:'load',timeout:12000});
      for(const step of test.steps){
        await perform(page,step);
        report.steps++;
        if(assertions.has(step.op))report.assertions++;
      }
      // Flush route failures and page errors from the final UI action.
      await page.waitForTimeout(100);
      ensure(new URL(page.url()).origin===origin,'left the test origin');
    };
    timer=setTimeout(()=>fail('case timeout'),45000);
    await Promise.race([run(),failure.promise]);
    report.ok=true;
  }catch(err){
    report.error='step '+(report.steps+1)+': '+errorText(err);
    if(page&&!page.isClosed()){
      report.path=clean(new URL(page.url()).pathname,120);
      report.controls=await Promise.race([controls(page).catch(()=>[]),new Promise(resolve=>setTimeout(()=>resolve([]),600))]);
    }
  }finally{
    clearTimeout(timer);
    if(ctx)await ctx.close().catch(()=>{});
  }
  return report;
}

function dependencies(){
  const executablePath=process.env.CHROME_EXE||[process.env.ProgramFiles,process.env['ProgramFiles(x86)'],process.env.LOCALAPPDATA]
    .filter(Boolean).map(base=>path.join(base,'Google','Chrome','Application','chrome.exe')).find(p=>fs.existsSync(p));
  ensure(executablePath&&fs.existsSync(executablePath)&&fs.statSync(executablePath).isFile(),'Chrome unavailable (CHROME_EXE)');
  const core=require.resolve(process.env.PLAYWRIGHT_CORE||(fs.existsSync(local)?local:'playwright-core'));
  return {core,executablePath};
}
async function run({root,assets,cases}){
  const read=site(root,assets);
  ensure(Array.isArray(cases)&&cases.length&&cases.length<=48,'expected 1 to 48 cases');
  const {core,executablePath}=dependencies();
  const {chromium}=require(core);
  const browser=await chromium.launch({headless:true,chromiumSandbox:true,
    executablePath,
    args:['--disable-background-networking','--disable-sync','--no-first-run','--disable-extensions','--disable-threaded-animation',
      '--host-resolver-rules=MAP * ~NOTFOUND','--force-webrtc-ip-handling-policy=disable_non_proxied_udp']});
  const results=[];
  try{
    for(const test of cases)results.push(await verify(browser,read,test));
    return {ok:results.every(r=>r.ok),cases:results};
  }finally{await browser.close();}
}
module.exports={run,site,dependencies};
if(require.main===module&&process.argv[2]==='--preflight'){
  try{dependencies();}catch(err){console.error(errorText(err));process.exitCode=2;}
}else if(require.main===module){
  Promise.resolve().then(()=>run(JSON.parse(fs.readFileSync(0,'utf8'))))
    .catch(err=>({ok:false,error:errorText(err),cases:[]}))
    .then(result=>process.stdout.write(JSON.stringify(result)+'\n'));
}
