import { constants } from 'node:fs';
import { lstat, open } from 'node:fs/promises';
import { extname, isAbsolute } from 'node:path';
import { getMaxUploadSize, MediaFileType } from '@tencent-connect/qqbot-nodejs';

// The pinned SDK supports 100 MiB files. Use the platform's lower inline
// thresholds and choose one upload type up front, never retry a doubtful send.
const MiB = 1024 * 1024;
const MAX_FILE = Math.min(100 * MiB, getMaxUploadSize(MediaFileType.FILE));
const image = new Set(['.png','.jpg','.jpeg','.gif','.webp','.bmp']);
const video = new Set(['.mp4','.m4v','.mov','.avi','.webm','.mkv']);

function matches(bytes, ext) {
  const tag = (offset, n=4) => bytes.toString('latin1',offset,offset+n);
  if (bytes.length < 12) return false;
  switch (ext) {
    case '.png': return tag(0,8)==='\x89PNG\r\n\x1a\n' && tag(12)==='IHDR';
    case '.jpg': case '.jpeg': return tag(0,3)==='\xff\xd8\xff';
    case '.gif': return ['GIF87a','GIF89a'].includes(tag(0,6));
    case '.webp': return tag(0)==='RIFF' && tag(8)==='WEBP' && ['VP8 ','VP8L','VP8X'].includes(tag(12));
    case '.bmp': return tag(0,2)==='BM' && bytes.length>=26 && bytes.readUInt32LE(10)>=14;
    case '.avi': return tag(0)==='RIFF' && tag(8)==='AVI ';
    case '.webm': case '.mkv': {
      if (tag(0)!=='\x1a\x45\xdf\xa3') return false;
      const header = bytes.subarray(0,4096);
      return header.includes(ext==='.webm' ? 'webm' : 'matroska') && bytes.includes('V_');
    }
    case '.mov': case '.mp4': case '.m4v': {
      if (tag(4)!=='ftyp' || bytes.readUInt32BE(0)<12 || bytes.readUInt32BE(0)>bytes.length) return false;
      // An audio-only MP4 or a HEIF/AVIF image must not be sent as video.
      if (ext==='.mov' ? tag(8)!=='qt  ' : !/^(?:iso.|mp4.|avc1|M4V |dash|MSNV|F4V )$/i.test(tag(8))) return false;
      return bytes.includes('moov') && bytes.includes('vide');
    }
    default: return false;
  }
}

// The caller authorizes the file and recipient. Upload the checked byte snapshot,
// not a second read of a path that might have been replaced in the meantime.
async function snapshot(path) {
  const before = await lstat(path);
  if (!before.isFile()) throw new Error('MEDIA_NOT_FILE');
  const fd = await open(path,constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0));
  try {
    const file = await fd.stat();
    if (!file.isFile() || file.ino!==before.ino || file.dev!==before.dev || file.size<1) throw new Error('MEDIA_INVALID');
    if (file.size>MAX_FILE) throw new Error('MEDIA_TOO_LARGE');
    const bytes = Buffer.alloc(file.size);
    for (let offset=0; offset<bytes.length;) {
      const {bytesRead}=await fd.read(bytes,offset,bytes.length-offset,offset);
      if (!bytesRead) throw new Error('MEDIA_CHANGED');
      offset+=bytesRead;
    }
    const after = await fd.stat();
    if (file.size!==after.size || file.mtimeMs!==after.mtimeMs) throw new Error('MEDIA_CHANGED');
    return bytes;
  } finally { await fd.close(); }
}

export async function sendMedia(bot,target,file) {
  if (target?.scope!=='c2c' || typeof target.targetId!=='string' || !/^[A-Za-z0-9_-]{1,160}$/.test(target.targetId)
    || (target.msgId!==undefined && (typeof target.msgId!=='string' || !target.msgId.trim()))) throw new Error('MEDIA_BAD_TARGET');
  const {path,kind}=file ?? {};
  if (typeof path!=='string' || !isAbsolute(path) || /^[\\/]{2}/.test(path)
    || (process.platform==='win32' && !/^[a-z]:[\\/][^:]+$/i.test(path))) throw new Error('MEDIA_BAD_PATH');
  const ext=extname(path).toLowerCase();
  if (!(kind==='image' ? image.has(ext) : kind==='video' && video.has(ext))) throw new Error('MEDIA_BAD_TYPE');
  let buffer;
  try { buffer=await snapshot(path); }
  catch (error) { throw new Error(error.message==='MEDIA_TOO_LARGE' ? error.message : 'MEDIA_UNREADABLE'); }
  if (!matches(buffer,ext)) throw new Error('MEDIA_BAD_SIGNATURE');
  const fileType = kind==='image' && ext!=='.bmp' && buffer.length<=20*MiB ? MediaFileType.IMAGE
    : ext==='.mp4' && buffer.length<=30*MiB ? MediaFileType.VIDEO : MediaFileType.FILE;
  const peer={scope:'c2c',targetId:target.targetId};
  if (target.msgId) peer.msgId=target.msgId;
  const result=await bot.sendMedia({target:peer,buffer,fileType,fileName:kind+ext,
    ...(file.caption ? {content:file.caption} : {})});
  if (!result?.message?.id) throw new Error('MEDIA_UNCONFIRMED');
  return result.message;
}
