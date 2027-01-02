import { mkdir, realpath, stat, writeFile } from 'node:fs/promises';
import { homedir } from 'node:os';
import { fileURLToPath } from 'node:url';
import { isAbsolute, relative, resolve, join, extname, sep, parse } from 'node:path';
import { createHash } from 'node:crypto';

export const isFilePart = p => p?.type==='media' && ['image','video'].includes(p.file?.kind);
export function contents(message) {
  return message?.type==='response' ? message.parts : [message];
}

const images = new Set(['.png','.jpg','.jpeg','.webp','.gif','.bmp']);
const videos = new Set(['.mp4','.mov','.m4v','.webm','.mkv','.avi']);
function inside(root,path) {
  const distance=relative(root,path);
  return distance && !isAbsolute(distance) && distance!=='..' && !distance.startsWith('..'+sep);
}
const localDrive=p=>isAbsolute(p) && !/^[\\/]{2}/.test(p)
  && (process.platform!=='win32' || /^[a-z]:[\\/][^:]+$/i.test(p));

async function localFile(raw,roots,cwd) {
  if (typeof raw!=='string' || !raw || raw.length>4096) return;
  try {
    let p=raw.trim().replace(/^\\\\\?\\(?=[A-Za-z]:\\)/,'');
    if (/^file:/i.test(p)) p=fileURLToPath(p);
    else {
      if (/^[a-z]+:\/\//i.test(p)) return;
      p=decodeURIComponent(p);
    }
    if (process.platform==='win32') p=p.replace(/^\/(?=[a-z]:\/)/i,'');
    if (/[\0\r\n]/.test(p) || /^[\\/]{2}/.test(p) || /(^|[\\/])\.\.([\\/]|$)/.test(p)) return;
    if (!isAbsolute(p)) {
      if (!cwd || !localDrive(cwd) || p.includes(':')) return;
      p=resolve(cwd,p);
    }
    if (!localDrive(p)) return;
    p=resolve(p);
    const ext=extname(p).toLowerCase();
    const kind=images.has(ext)?'image':videos.has(ext)?'video':null;
    if (!kind) return;
    for (const root of roots) {
      if (!inside(root,p) || relative(root,p).split(sep).some(piece=>piece.startsWith('.'))) continue;
      const [home,canonical] = await Promise.all([realpath(root),realpath(p)]);
      if (!localDrive(canonical) || !inside(home,canonical) ||
        relative(home,canonical).split(sep).some(piece=>piece.startsWith('.')) ||
        extname(canonical).toLowerCase()!==ext) continue;
      const s=await stat(canonical);
      if (s.isFile() && s.nlink===1 && s.size>0 && s.size<=100*1024*1024) {
        return {type:'media',file:{path:canonical,kind}};
      }
    }
  } catch { /* A missing local link remains readable as text. */ }
}

async function materialize(result,folder) {
  if (!folder || typeof result!=='string' || result.length>30*1024*1024) return;
  const data=result.replace(/^data:image\/(?:png|jpe?g|webp);base64,/i,'');
  if (!/^[a-z0-9+/]+={0,2}$/i.test(data)) return;
  const bytes=Buffer.from(data,'base64');
  const ext=bytes.subarray(0,8).toString('hex')==='89504e470d0a1a0a' ? '.png'
    : bytes.subarray(0,3).toString('hex')==='ffd8ff' ? '.jpg'
    : bytes.toString('ascii',0,4)==='RIFF' && bytes.toString('ascii',8,12)==='WEBP' ? '.webp' : '';
  if (!ext) return;
  const path=join(folder,createHash('sha256').update(bytes).digest('hex')+ext);
  await mkdir(folder,{recursive:true});
  try { await writeFile(path,bytes,{flag:'wx',mode:0o600}); }
  catch(e) { if (e.code!=='EEXIST') throw e; }
  return path;
}

// Only explicit media links in the final assistant answer and completed generated
// images qualify. Never scan user input, process output, draft text or imageView.
export async function present({row,turn,text,server,folder}) {
  const home=homedir();
  const root=row.cwd?.replace(/^\\\\\?\\(?=[A-Za-z]:\\)/,'');
  const roots=[root,join(home,'.codex','generated_images'),join(home,'.codex','visualizations'),folder]
    .filter(r=>r && localDrive(r) && r!==parse(r).root && r!==home);
  const parts=[], added=new Set();
  function add(part) {
    const key=process.platform==='win32'?part.file.path.toLowerCase():part.file.path;
    if (!added.has(key)) { parts.push(part); added.add(key); }
  }
  // Markdown paths with spaces or one nested pair of parentheses. Ignore code examples.
  const syntax=/\x60{3}[\s\S]*?(?:\x60{3}|$)|\x60{2}[\s\S]*?(?:\x60{2}|$)|\x60[^\x60\n]*\x60|~~([\s\S]*?)~~|(!?)\[([^\]\n]*)\]\((<[^>\n]+>|(?:[^()\n]|\([^()\n]*\)){1,4096})\)/gu;
  let offset=0;
  for (const match of text.matchAll(syntax)) {
    if (!match[4] || match.index>0 && text[match.index-1]==='\\') continue;
    const ref=match[4].replace(/^<|>$/g,'');
    const file=await localFile(ref,roots,root);
    if (!file) continue;
    const before=text.slice(offset,match.index);
    if (before.trim()) parts.push(before);
    add(file);
    offset=match.index+match[0].length;
  }
  const tail=text.slice(offset);
  if (tail.trim()) parts.push(tail);

  const generated=new Map();
  for (const item of turn.items??[]) {
    if (item.type==='imageGeneration' && item.status==='completed' && !item.failure)
      generated.set(item.id,item);
  }
  for (const m of turn.metadata?.data??[]) {
    const item=m.record;
    if (item?.type!=='generatedImage' || item.status!=='completed' || item.failure || m.turnId!==turn.id) continue;
    const id=m.sourceItemId;
    if (!generated.has(id)) generated.set(id,item);
  }
  for (const [id,item] of generated) {
    try {
      let file=await localFile(item.savedPath,roots,root);
      if (!file && folder) {
        let data=item.result;
        const ref=item.imageRef;
        if (!data && id && (!ref || (ref.turnId===turn.id && ref.itemId===id))) {
          const result=await server.request('thread/images/read',{threadId:row.id,turnId:turn.id,itemId:id,
            index:0,...(ref?.sourceKey?{sourceKey:ref.sourceKey}:{})});
          data=result.result ?? result.url;
        }
        const path=await materialize(data,folder);
        file=await localFile(path,roots,root);
      }
      if (file?.file.kind==='image') add(file);
    } catch { /* A missing image must not suppress other parts of the reply. */ }
  }
  return added.size ? {type:'response',parts} : text;
}
