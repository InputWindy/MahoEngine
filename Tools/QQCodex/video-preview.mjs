import { execFile } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { lstat, open, unlink, writeFile } from 'node:fs/promises';
import { dirname, join, parse } from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

// PyPI imageio-ffmpeg 0.8.2 Windows x64. Use only this bundled executable.
const run = promisify(execFile);
const exe = fileURLToPath(new URL('./vendor/imageio_ffmpeg/binaries/ffmpeg-win-x86_64-v9.0.2.exe',import.meta.url));
const maxSize = 100 * 1024 * 1024;

async function container(path) {
  if (typeof path !== 'string' || !/^[a-z]:[\\/][^:\0]+$/i.test(path)) return;
  const ext = parse(path).ext.toLowerCase();
  if (!['.mp4','.mov','.webm'].includes(ext)) return;
  const info = await lstat(path);
  if (!info.isFile() || info.size < 12 || info.size > maxSize) return;
  const source = await open(path,'r');
  const header = Buffer.alloc(12);
  try { await source.read(header,0,12,0); }
  finally { await source.close(); }
  if (ext === '.webm') return header.readUInt32BE(0) === 0x1a45dfa3 ? 'matroska' : undefined;
  return header.toString('ascii',4,8)==='ftyp' ? 'mov' : undefined;
}

export async function previewVideo(file) {
  const saved=[];
  try {
    if (file?.kind !== 'video') return [];
    const path=file.path;
    const format=await container(path);
    if (!format) return [];
    const start=Date.now();
    const input=[
      '-hide_banner','-nostdin','-nostats','-max_alloc','67108864',
      '-filter_threads','1','-threads','2','-max_pixels','16777216',
      '-protocol_whitelist','file','-f',format,
      ...(format==='mov'?['-enable_drefs','0','-use_absolute_path','0']:[]),
      '-i',path,'-map','0:V:0','-an','-sn','-dn','-map_metadata','-1',
    ];
    const invoke=(args)=>run(exe,args,{
      cwd:dirname(exe),windowsHide:true,shell:false,encoding:'buffer',
      maxBuffer:2*1024*1024,timeout:Math.max(1,Math.min(7000,start+24000-Date.now())),
      env:{SystemRoot:process.env.SystemRoot,TEMP:process.env.TEMP,TMP:process.env.TMP},
    });
    const {stderr}=await invoke(['-loglevel','info',...input,'-c:v','copy','-frames:v','0','-f','null','-']);
    const match=/^\s*Duration: (\d+):(\d{2}):(\d{2}(?:\.\d+)?)/m.exec(stderr.toString('utf8'));
    const duration=match ? (+match[1])*3600+(+match[2])*60+(+match[3]) : 0;
    if (!Number.isFinite(duration) || duration > 24*3600) return [];
    const positions=duration>0 ? [0.125,0.375,0.625,0.875].map(f=>f*duration) : [0];
    const prefix=parse(path).name+'-preview-'+randomBytes(6).toString('hex')+'-';
    for (const seconds of positions) {
      if (Date.now()-start>=24000) break;
      const {stdout}=await invoke([
        '-loglevel','error','-ss',seconds.toFixed(3),...input,
        '-vf',"scale=w='min(960,iw)':h='min(720,ih)':force_original_aspect_ratio=decrease:force_divisible_by=2:reset_sar=1",
        '-frames:v','1','-c:v','mjpeg','-pix_fmt','yuvj420p','-threads','1','-q:v','4','-f','image2pipe','pipe:1',
      ]);
      if (!stdout.length) continue;
      if (stdout.length<4 || stdout.readUInt16BE(0)!==0xffd8 || stdout.readUInt16BE(stdout.length-2)!==0xffd9) throw Error('JPEG');
      const frame=join(dirname(path),prefix+(saved.length+1)+'.jpg');
      await writeFile(frame,stdout,{flag:'wx',mode:0o600});
      saved.push(frame);
    }
    return saved;
  } catch {
    await Promise.allSettled(saved.map(path=>unlink(path)));
    return [];
  }
}
