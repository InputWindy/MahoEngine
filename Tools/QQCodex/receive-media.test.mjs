import {test} from 'node:test';
import assert from 'node:assert/strict';
import {mkdtemp,readdir,readFile,rmdir,unlink} from 'node:fs/promises';
import {join} from 'node:path';
import {pathToFileURL} from 'node:url';
import {isMediaAttachment, receiveMedia} from './receive-media.mjs';

const url='https://multimedia.nt.qq.com.cn/download?sig=private';
const image={url,content_type:'image/jpeg',filename:'../../secret.png'};
const video={url:'//abc.multimedia.nt.qq.com/v',content_type:'video/mp4'};
const png=Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jRZkAAAAASUVORK5CYII=','base64');
const mp4=Buffer.from('000000146674797069736f6d0000000169736f6d','hex');

async function fixture(t,fetch) {
  const dir=await mkdtemp(join(import.meta.dirname,'.qq-test-download-check-'));
  t.mock.method(globalThis,'fetch',fetch);
  t.after(async()=>{
    for(const file of await readdir(dir)) await unlink(join(dir,file));
    await rmdir(dir);
  });
  return dir;
}

test('media is selected by type, not by arbitrary attachment filenames',()=>{
  assert.ok(isMediaAttachment(image));
  assert.ok(isMediaAttachment({...video,content_type:'video/quicktime'}));
  assert.ok(isMediaAttachment({...image,content_type:'application/octet-stream'}));
  for(const a of [{},null,{...image,url:''},{...image,content_type:'audio/wav'},
    {...image,content_type:'text/html'},{...image,content_type:'image/svg+xml'}]) assert.equal(isMediaAttachment(a),false);
});

test('mixed attachments preserve order, protocol relative URLs use TLS and magic determines the random extension',async t=>{
  const requests=[];
  const dir=await fixture(t,async(target,opts)=>{
    requests.push([target,opts]);
    const bytes=requests.length===1 ? png : mp4;
    return new Response(new ReadableStream({start(c) {
      c.enqueue(bytes.subarray(0,2)); c.enqueue(bytes.subarray(2)); c.close();
    }}));
  });
  const files=await receiveMedia([image,{...image,content_type:'audio/wav'},video],dir);
  assert.deepEqual(files.map(f=>[f.kind,f.mime]),[['image','image/png'],['video','video/mp4']]);
  for(const [i,f] of files.entries()){
    assert.match(f.name,/^[a-f0-9-]{36}\.(png|mp4)$/);
    assert.equal(f.path,join(dir,f.name));
    assert.deepEqual(await readFile(f.path),i===0?png:mp4);
    const [u,opts]=requests[i];
    assert.equal(u.protocol,'https:');
    assert.equal(opts.redirect,'error');
    assert.equal(opts.credentials,'omit');
    assert.equal(opts.headers.authorization,undefined);
    assert.ok(opts.signal instanceof AbortSignal);
  }
  assert.equal((await readdir(dir)).length,2);
});

test('reject foreign locations, redirections, excessive sizes and counts',async t=>{
  let hits=0;
  const dir=await fixture(t,async()=>{hits++;return Response.redirect('https://example.org');});
  const withUser = new URL('https://multimedia.nt.qq.com.cn/p');
  withUser.username = 'fixture';
  const localFile = pathToFileURL(join(dir, 'fixture.png'));
  for (const u of ['http://multimedia.nt.qq.com.cn/test',localFile.href,'https://example.com/qpic.cn',
    'https://multimedia.nt.qq.com.example.com/pic',withUser.href,
    'https://multimedia.nt.qq.com:1234/p','//localhost/pic']) {
    await assert.rejects(receiveMedia([{...image,url:u}],dir),/MEDIA_RECEIVE_FAILED/);
  }
  await assert.rejects(receiveMedia([{...image,size:20*1024**2+1}],dir));
  await assert.rejects(receiveMedia([{...video,size:100*1024**2+1}],dir));
  await assert.rejects(receiveMedia(Array(2).fill({...video,size:61*1024**2}),dir));
  await assert.rejects(receiveMedia(Array(7).fill(image),dir));
  assert.equal(hits,0);
  await assert.rejects(receiveMedia([image],dir));
  assert.equal(hits,1);
  assert.deepEqual(await readdir(dir),[]);
});

test('failure clears all earlier files, avoids leaking URLs and rejects unexpected bytes',async t=>{
  const answers=[png,'<html>unexpected</html>',mp4,new Error('signed link '+url)];
  const dir=await fixture(t,async()=>{
    const x=answers.shift();
    if(x instanceof Error)throw x;
    return new Response(x);
  });
  for (const batch of [[image,video],[image],[image]]) {
    await assert.rejects(receiveMedia(batch,dir),err=>err.message==='MEDIA_RECEIVE_FAILED' && !err.cause);
    assert.deepEqual(await readdir(dir),[]);
  }
});

test('streaming limit is enforced even without the declared size',async t=>{
  const dir=await fixture(t,async()=>new Response(new ReadableStream({
    start(c){c.enqueue(png); c.enqueue(new Uint8Array(20*1024**2)); c.close();}
  })));
  await assert.rejects(receiveMedia([image],dir));
  assert.deepEqual(await readdir(dir),[]);
});

test('concurrent messages share two network slots',async t=>{
  let busy=0,peak=0;
  const dir=await fixture(t,async()=>{
    busy++; peak=Math.max(peak,busy);
    await new Promise(resolve=>setTimeout(resolve,10));
    busy--;
    return new Response(png);
  });
  const results=await Promise.all(Array.from({length:4},()=>receiveMedia([image],dir)));
  assert.equal(peak,2);
  assert.equal(new Set(results.flat().map(f=>f.path)).size,4);
});
