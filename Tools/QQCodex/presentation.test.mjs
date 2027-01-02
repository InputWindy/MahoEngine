import test from 'node:test';
import assert from 'node:assert/strict';
import { link, mkdir, mkdtemp, readFile, readdir, realpath, rmdir, symlink, unlink, writeFile } from 'node:fs/promises';
import { join, dirname } from 'node:path';
import { pathToFileURL } from 'node:url';
import { contents, isFilePart, present } from './presentation.mjs';

// Fake media headers suffice here. Encoding and transport are tested separately.
const png=Buffer.from('89504e470d0a1a0a0000000d49484452','hex');
const mp4=Buffer.from('000000186674797069736f6d00000200','hex');
const media=(path,kind='image')=>({type:'media',file:{path,kind}});
const response=(...parts)=>({type:'response',parts});
const generated=(id,fields)=>({type:'imageGeneration',status:'completed',id,...fields});

async function fixture(t) {
  const base=await realpath(await mkdtemp(join(import.meta.dirname,'.qq-test-present-')));
  const cwd=join(base,'project'), sibling=join(base,'project-copy'), folder=join(base,'out');
  const dirs=[base,cwd,sibling,folder];
  t.after(async()=>{
    for(const dir of dirs.reverse()) {
      for(const entry of await readdir(dir,{withFileTypes:true})) {
        if(entry.isDirectory() || (process.platform==='win32' && entry.isSymbolicLink())) await rmdir(join(dir,entry.name));
        else await unlink(join(dir,entry.name));
      }
      await rmdir(dir);
    }
  });
  for(const dir of dirs.slice(1)) await mkdir(dir);
  async function file(name,bytes=png,root=cwd) {
    const path=join(root,name);
    await writeFile(path,bytes,{flag:'wx'});
    return path;
  }
  const calls=[];
  async function render(text,fields={},result={}) {
    return present({
      row:{id:'thread',cwd},turn:{id:'turn',items:[],...fields},text,folder,
      server:{async request(method,params){calls.push({method,params});return result;}},
    });
  }
  return {cwd,sibling,folder,file,calls,render};
}

test('unmodified text, remote links, missing paths, fenced and escaped examples stay in the answer', async t=>{
  const {render,file,calls}=await fixture(t);
  await file('example.png');
  const text=[
    '  原始缩进与换行。  ','',
    '![remote](https://example.invalid/example.png)',
    '[video](http://example.invalid/example.mp4)',
    '[missing](absent.mp4)',
    '~~~md','![](example.png)','~~~',
    '```markdown','![code](example.png)','```',
    '`![inline](example.png)`','\\[escaped](example.png)',
    '```','![unfinished](example.png)','',
  ].join('\r\n');
  assert.equal(await render(text),text);
  assert.deepEqual(calls,[]);
  assert.deepEqual(contents(text),[text]);
  assert.equal(isFilePart(text),false);
});

test('explicit image and video links with spaces, parentheses, Chinese names and encoded paths stay ordered',async t=>{
  const {render,file}=await fixture(t);
  const image=await file('场景（白天） (第 1 版).png');
  const video=await file('短片 (完成版).mp4',mp4);
  const text='开头\n![图](场景（白天） (第 1 版).png)\n说明\n[短片](<'+video+'>)\n尾声';
  const result=await render(text);
  assert.deepEqual(result,response('开头\n',media(image),'\n说明\n',media(video,'video'),'\n尾声'));
  assert.deepEqual(contents(result).filter(isFilePart),[media(image),media(video,'video')]);
  assert.deepEqual(await render('[视频]('+pathToFileURL(video).href+')'),response(media(video,'video')));
});

test('one local file repeated in Markdown and the completed image history is sent once',async t=>{
  const {render,file,calls}=await fixture(t);
  const path=await file('同 一张图.png');
  const text='![图](同 一张图.png)\n[下载]('+pathToFileURL(path).href+')\n![复制]('+path.replaceAll('\\','/')+')';
  const result=await render(text,{items:[generated('item-a',{savedPath:path})]});
  assert.deepEqual(result,response(media(path)));
  assert.deepEqual(calls,[]);
});

test('sibling paths, traversal, hidden files, non-media, empty files and linked files are not uploaded',async t=>{
  const {cwd,sibling,file,render}=await fixture(t);
  const other=await file('outside.png',png,sibling);
  const hidden=await file('.hidden.png');
  const doc=await file('doc.txt');
  const empty=await file('empty.png',Buffer.alloc(0));
  const hardlink=join(cwd,'linked.png');
  await link(other,hardlink);
  await symlink(sibling,join(cwd,'redirect'),process.platform==='win32'?'junction':'dir');
  const refs=[other,pathToFileURL(other).href,hidden,doc,empty,hardlink,'../project-copy/outside.png',
    '%2e%2e/project-copy/outside.png','redirect/outside.png'];
  const text=refs.map(path=>'[test]('+path+')').join('\n');
  assert.equal(await render(text),text);
});

test('completed image-only replies work from items and metadata, ignoring failed, unrelated and input images',async t=>{
  const {render,file,calls}=await fixture(t);
  const a=await file('one.png'),b=await file('two.png'),excluded=await file('excluded.png');
  const items=[
    generated('a',{savedPath:a}), generated('failure',{savedPath:excluded,failure:{code:'failed'}}),
    generated('unfinished',{savedPath:excluded,status:'inProgress'}),
    {type:'imageView',path:excluded},
    {type:'userMessage',content:[{type:'localImage',path:excluded}]},
    {type:'commandExecution',text:'![example]('+excluded+')'},
  ];
  const record={type:'generatedImage',status:'completed',savedPath:b};
  const metadata={data:[
    {turnId:'other',sourceItemId:'wrong',record:{...record,savedPath:excluded}},
    {turnId:'turn',sourceItemId:'b',record},
  ]};
  assert.deepEqual(await render('',{items,metadata}),response(media(a),media(b)));
  assert.deepEqual(calls,[]);
});

test('deferred generated image uses its own source key, validates bytes and never fetches remote URLs',async t=>{
  const {render,folder,calls}=await fixture(t);
  const imageRef={turnId:'turn',itemId:'a',index:0,sourceKey:'expected'};
  const items=[generated('a',{imageRef})];
  const result=await render('',{items},{result:'data:image/png;base64,'+png.toString('base64')});
  assert.deepEqual(calls,[{method:'thread/images/read',params:{
    threadId:'thread',turnId:'turn',itemId:'a',index:0,sourceKey:'expected',
  }}]);
  assert.equal(result.parts.length,1);
  const file=result.parts[0].file;
  assert.equal(file.kind,'image');
  assert.equal(dirname(file.path),folder);
  assert.deepEqual(await readFile(file.path),png);
  assert.equal(await render('仅正文',{items},{url:'https://example.invalid/output.png'}),'仅正文');
  assert.equal(await render('仅正文',{items},{result:mp4.toString('base64')}),'仅正文');
  assert.equal(await render('仅正文',{items:[generated('wrong',{imageRef})]}),'仅正文');
  assert.equal(calls.length,3);
});
