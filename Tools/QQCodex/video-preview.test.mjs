import { test } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtemp, readdir, readFile, rmdir, unlink, writeFile } from 'node:fs/promises';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { previewVideo } from './video-preview.mjs';

const exe=fileURLToPath(new URL('./vendor/imageio_ffmpeg/binaries/ffmpeg-win-x86_64-v9.0.2.exe',import.meta.url));
const ff=(...args)=>execFileSync(exe,['-hide_banner','-nostdin','-loglevel','error',...args],
  {windowsHide:true,shell:false,timeout:15000});

async function workdir(t) {
  const folder=await mkdtemp(join(import.meta.dirname,'.qq-test-preview-'));
  t.after(async()=>{
    for(const name of await readdir(folder)) await unlink(join(folder,name));
    await rmdir(folder);
  });
  return folder;
}

test('preview rejects other types, remote paths, playlists and damaged files',async t=>{
  const folder=await workdir(t);
  const path=join(folder,'bad.mp4');
  await writeFile(path,'#EXTM3U\n#EXTINF:2,\nmissing.ts\n');
  const networkPath=fileURLToPath('file://example.invalid/share/sample.mp4',{windows:true});
  for(const f of [null,{path,kind:'image'},{path,kind:'video'},{path:'https://example.invalid/a.mp4',kind:'video'},
    {path:networkPath,kind:'video'}]) assert.deepEqual(await previewVideo(f),[]);
  await writeFile(path,'0000ftypisom-invalid');
  assert.deepEqual(await previewVideo({path,kind:'video'}),[]);
  assert.deepEqual(await readdir(folder),['bad.mp4']);
});

for (const ext of ['mp4','mov','webm']) test('offline silent '+ext+' gives four ordered JPEG samples',async t=>{
  const folder=await workdir(t);
  const path=join(folder,'顺序 画面.'+ext);
  const inputs=['red','lime','blue','white'].flatMap(c=>['-f','lavfi','-i','color=c='+c+':s=128x96:r=10:d=1']);
  ff(...inputs,'-filter_complex','[0:v][1:v][2:v][3:v]concat=n=4:v=1:a=0[out]','-map','[out]','-an',
    '-threads','1','-c:v',ext==='webm'?'libvpx-vp9':'libx264',path);
  const files=await previewVideo({path,kind:'video'});
  assert.equal(files.length,4);
  for(const [i,frame] of files.entries()){
    const buf=await readFile(frame);
    assert.ok(frame.startsWith(join(folder,'顺序 画面-preview-')));
    assert.ok(frame.endsWith('-'+(i+1)+'.jpg'));
    assert.equal(buf.readUInt16BE(0),0xffd8);
    assert.equal(buf.readUInt16BE(buf.length-2),0xffd9);
    const color=ff('-protocol_whitelist','file','-i',frame,'-vf','scale=1:1','-pix_fmt','rgb24','-frames:v','1','-f','rawvideo','pipe:1');
    assert.equal(color.length,3);
    for(let j=0;j<3;j++) assert.ok(j===i||i===3 ? color[j]>200 : color[j]<40);
  }
});
