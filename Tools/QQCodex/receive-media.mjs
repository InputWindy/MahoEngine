import { randomUUID } from 'node:crypto';
import { mkdir, open, rename, unlink } from 'node:fs/promises';
import { isAbsolute, join } from 'node:path';

const MiB = 1024 * 1024;
const limits = {image:20 * MiB, video:100 * MiB};
const maxBatch = 120 * MiB;
const timeout = 120_000;
const types = new Map([
  ['image/jpeg','image'], ['image/jpg','image'], ['image/png','image'],
  ['image/x-png','image'], ['image/gif','image'], ['image/webp','image'],
  ['video/mp4','video'], ['video/quicktime','video'], ['video/webm','video'],
  ['video/x-m4v','video'], ['application/mp4','video']
]);

function kindOf(a) {
  if (typeof a?.url !== 'string' || !a.url) return;
  const type = String(a.content_type ?? '').split(';',1)[0].trim().toLowerCase();
  if (types.has(type)) return types.get(type);
  if (type && type !== 'application/octet-stream' && type !== 'binary/octet-stream') return;
  // A name is only a hint. It is never part of a path or forwarded to Codex.
  if (/\.(?:jpe?g|png|gif|webp)$/i.test(a.filename)) return 'image';
  if (/\.(?:mp4|mov|m4v|webm)$/i.test(a.filename)) return 'video';
}

export function isMediaAttachment(a) { return Boolean(kindOf(a)); }

function qqUrl(raw) {
  if (raw.length > 16384 || /[\x00-\x20\\]/.test(raw)) throw new Error('MEDIA_URL');
  const url = new URL(raw.startsWith('//') ? 'https:' + raw : raw);
  if (url.protocol !== 'https:' || url.username || url.password || url.port ||
      !(/^(?:[a-z0-9-]+\.)*multimedia\.nt\.qq\.com(?:\.cn)?$/.test(url.hostname)
        || url.hostname === 'grouppro.grouppro.qq.com'
        || /^(?:gchat|c2cpicdw|c2cpicdown|p)\.qpic\.cn$/.test(url.hostname))) {
    throw new Error('MEDIA_URL');
  }
  return url;
}

function mediaType(header) {
  const ascii = (a,b) => header.toString('latin1',a,b);
  if (header.length >= 24 && header.readUInt32BE(0) === 0x89504e47 &&
      header.readUInt32BE(4) === 0x0d0a1a0a && ascii(12,16) === 'IHDR') return ['image/png','png'];
  if (header.length >= 4 && header.readUIntBE(0,3) === 0xffd8ff) return ['image/jpeg','jpg'];
  if (header.length >= 10 && /^GIF8[79]a$/.test(ascii(0,6))) return ['image/gif','gif'];
  if (header.length >= 16 && ascii(0,4) === 'RIFF' && ascii(8,12) === 'WEBP' &&
      ['VP8 ','VP8L','VP8X'].includes(ascii(12,16))) return ['image/webp','webp'];
  if (header.length >= 16 && ascii(4,8) === 'ftyp') {
    const brand = ascii(8,12);
    if (brand === 'qt  ') return ['video/quicktime','mov'];
    if (/^(?:isom|iso[2-9]|mp4[12]|avc1|dash|M4V |MSNV)$/i.test(brand)) return ['video/mp4','mp4'];
  }
  if (header.length >= 12 && header.readUInt32BE(0) === 0x1a45dfa3 &&
      header.includes(Buffer.from([0x42,0x82,0x84,0x77,0x65,0x62,0x6d]))) return ['video/webm','webm'];
  throw new Error('MEDIA_TYPE');
}

async function download({url,kind}, folder, budget, signal) {
  const limit = Math.min(limits[kind],budget.left);
  if (limit <= 0) throw new Error('MEDIA_LIMIT');
  const res = await fetch(url,{redirect:'error',credentials:'omit',referrerPolicy:'no-referrer',
    headers:{'accept-encoding':'identity'},signal});
  if (res.status !== 200 || res.redirected || !res.body ||
      Number(res.headers.get('content-length')) > limit) {
    await res.body?.cancel();
    throw new Error('MEDIA_RESPONSE');
  }
  const stem = randomUUID();
  const tmp = join(folder,stem+'.part');
  let file, created=false;
  try {
    file = await open(tmp,'wx',0o600);
    created = true;
    const head = Buffer.alloc(256);
    let size = 0;
    for await (const bytes of res.body) {
      signal.throwIfAborted();
      if (size+bytes.length > limit) throw new Error('MEDIA_LIMIT');
      if (size < head.length) head.set(bytes.subarray(0,head.length-size),size);
      size += bytes.length;
      await file.writeFile(bytes);
    }
    signal.throwIfAborted();
    const [mime,ext] = mediaType(head.subarray(0,size));
    if (!mime.startsWith(kind+'/')) throw new Error('MEDIA_MISMATCH');
    await file.close();
    file = null;
    const name = stem+'.'+ext;
    const path = join(folder,name);
    await rename(tmp,path);
    created = false;
    budget.left -= size;
    return {path,kind,mime,name};
  } finally {
    await file?.close().catch(()=>{});
    if (created) await unlink(tmp).catch(()=>{});
  }
}

// At most two active transfers across all messages, ordered within each message.
let active=0;
const pending=[];
async function acquire() {
  if (active<2) { active++; return; }
  if (pending.length>=6) throw new Error('MEDIA_BUSY');
  await new Promise(resolve=>pending.push(resolve));
}
function release() {
  if (pending.length) pending.shift()();
  else active--;
}

// The caller authenticates the sender before invoking this function. Never pass
// signed download links, attachment metadata or arbitrary fetch errors onwards.
export async function receiveMedia(attachments, folder) {
  if (!attachments?.length) return [];
  const accepted = attachments.filter(isMediaAttachment);
  if (!accepted.length) return [];
  if (accepted.length>6 || !isAbsolute(folder) || /^[\\/]{2}/.test(folder)) throw new Error('MEDIA_INPUT');
  await acquire();
  const files=[];
  const controller=new AbortController();
  const timer=setTimeout(()=>controller.abort(),timeout);
  timer.unref();
  try {
    let total=0;
    const requests = accepted.map(a=>{
      const kind=kindOf(a);
      const size=Number(a.size ?? 0);
      total += size;
      if (!Number.isSafeInteger(size) || size<0 || size>limits[kind] || total>maxBatch)
        throw new Error('MEDIA_LIMIT');
      return {url:qqUrl(a.url),kind};
    });
    await mkdir(folder,{recursive:true,mode:0o700});
    const budget={left:maxBatch};
    for (const request of requests) {
      files.push(await download(request,folder,budget,controller.signal));
    }
    return files;
  } catch {
    controller.abort();
    await Promise.all(files.map(f=>unlink(f.path).catch(()=>{})));
    throw new Error('MEDIA_RECEIVE_FAILED');
  } finally {
    clearTimeout(timer);
    release();
  }
}
