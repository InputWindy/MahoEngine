"""Read-only local observer. Serve only a published snapshot, never the staging area."""
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
import mimetypes
import re
from urllib.parse import urlsplit,unquote
from .project import STATE,HERE,ENTRY,read,valid,encode,identity

PORT=18775
INDEX=STATE/"journey.json"
WEB_CSP="default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src data:; font-src data:; connect-src 'none'; worker-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"


def preview_host(port):
    # Each package gets its own browser origin, even when the same board is reused.
    return f"{STATE.name[:32]}.{STATE.name[32:]}.localhost:{port}"


def published(state):
    """Only expose the accepted tree, never the empty tree or a previous project's release."""
    head=state.get("head")
    if (state.get("projectId")!=STATE.name or state.get("entry")!=ENTRY or head==state.get("base") or
            not isinstance(head,str) or not re.fullmatch(r"[a-f0-9]{64}",head)):
        return None
    root=STATE/"trees"/head
    entry=root/ENTRY
    if entry.is_file() and entry.resolve()==entry:
        return root


def player():
    snapshot=STATE/"play/observations.json"
    if not snapshot.exists():return {},None
    data=read(snapshot)
    if data.get("projectId")!=STATE.name:return {},None
    name=data["session"]
    if not re.fullmatch(r"hid-\d+-\d+",name):return {},None
    count=data["frames"]
    folder=STATE/"play"/name
    img=folder/f"frame-{count:03}.png"
    if not img.is_file():
        images=sorted(folder.glob("frame-*.png"))
        img=images[-1] if images else None
    summary=dict(session=name,status=data["status"],frames=count,observations=len(data["observations"]),
                 action=data["actions"][-1]["goal"] if data["actions"] else "",
                 frame=name+"-"+img.name if img else "")
    return summary,img


def status():
    planned=INDEX.is_file()
    state=read(INDEX) if planned else dict(projectId=STATE.name,status="等待首次试玩",tickets=[],route=[])
    if state.get("projectId")!=STATE.name:
        state=dict(status="工单所属项目不一致，已隔离",tickets=[],route=[])
    state["project"]=identity(STATE)
    state["paused"]=(STATE/"pause.request").exists()
    state.setdefault("calls",0)
    state["preview"]="/"+ENTRY if published(state) else None
    state["player"]=player()[0]
    if not planned and state["player"]:
        observation=state["player"]
        state["status"]={"running":"正在试玩","failed":"试玩中断"}.get(
            observation["status"],"已采集观察，等待规划" if observation["observations"] else "等待补充试玩观察")
    if (STATE/"service.json").exists():
        live=read(STATE/"service.json")
        if live.get("projectId")==STATE.name:
            state["service"]=live
            state["calls"]=live.get("calls",state.get("calls",0))
            if live.get("message") and state.get("projectId"):state["status"]=live["message"]
    state.pop("checks",None)
    state.pop("histories",None)
    return state


class Observer(BaseHTTPRequestHandler):
    def log_message(self,*args):pass

    def do_HEAD(self):self.do_GET(True)
    def do_GET(self,head=False):
        key=unquote(urlsplit(self.path).path)[1:]
        host=self.headers.get("Host","")
        preview=preview_host(self.server.server_port)
        board=host==f"127.0.0.1:{self.server.server_port}"
        if not board and (host!=preview or not valid(key)):return self.send_error(403)
        if self.headers.get("Sec-Fetch-Site")=="cross-site" and not (
                host==preview and key==ENTRY and self.headers.get("Sec-Fetch-Mode")=="navigate"):
            return self.send_error(403)
        if key=="state.json":
            raw=encode(status()).encode()
            mime="application/json"
        else:
            path=None
            if key in ("","board.html"):path=HERE/"board.html"
            elif key=="frame.png":path=player()[1]
            elif valid(key) and INDEX.exists():
                root=published(read(INDEX))
                if root and board and key==ENTRY:
                    self.send_response(302)
                    self.send_header("Cache-Control","no-store")
                    self.send_header("Location",f"http://{preview}/{ENTRY}")
                    self.end_headers()
                    return
                if root and not board:path=root/key
            if not path or not path.is_file() or path.resolve()!=path:return self.send_error(404)
            raw=path.read_bytes()
            mime=mimetypes.guess_type(str(path))[0] or "application/octet-stream"
            if path.suffix in (".js",".mjs"):mime="text/javascript"
        a,b=0,len(raw)-1
        part=re.fullmatch(r"bytes=(\d+)-(\d*)",self.headers.get("Range",""))
        if part:
            a=int(part[1]);b=min(int(part[2] or b),b)
            if a>b:return self.send_error(416)
        self.send_response(206 if part else 200)
        if part:self.send_header("Content-Range",f"bytes {a}-{b}/{len(raw)}")
        if key in ("","board.html"):
            csp="default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"
        else:
            csp=WEB_CSP
        self.send_header("Content-Security-Policy",csp)
        self.send_header("X-DNS-Prefetch-Control","off")
        self.send_header("Permissions-Policy","camera=(), microphone=(), geolocation=(), clipboard-read=(), clipboard-write=(), usb=(), serial=(), display-capture=(), payment=()")
        self.send_header("Cache-Control","no-store")
        self.send_header("Cross-Origin-Resource-Policy","same-origin")
        self.send_header("X-Content-Type-Options","nosniff")
        self.send_header("Accept-Ranges","bytes")
        self.send_header("Content-Type",mime+("; charset=utf-8" if mime.startswith("text/") else ""))
        self.send_header("Content-Length",str(b-a+1))
        self.end_headers()
        if not head:self.wfile.write(raw[a:b+1])


def server():
    return ThreadingHTTPServer(("127.0.0.1",PORT),Observer)
