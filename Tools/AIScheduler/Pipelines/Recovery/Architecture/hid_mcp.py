"""One stdio MCP tool for a player bound to a single headless guest.

Each request can observe the current screen or submit one frame-bound input
batch. Only raw input crosses the console. Screens are returned as PNG bytes.
"""
import base64
from hashlib import sha256
import json
from pathlib import Path
import re
import sys


PROTOCOLS = ("2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25")
PNG = b"\x89PNG\r\n\x1a\n"
FINDING_GUIDE = (
    "可随时单独或随输入提交 finding 对象或其 JSON 字符串。"
    "用已看过的帧号 1≤start<end≤当前帧，system 写可能的系统职责，observed 写亲眼观察的变化，"
    "hypothesis 写猜测，check 写待验证问题。四项均须非空单行，不含路径，不重复提交。"
)
CHECKPOINT = "请按 finding 格式记一份阶段观察。证据不足时可以直接继续玩。"


def play_tool(help_text):
    return dict(name="play", description=(
        "空参数 {} 只查看当前画面。传入 frame、goal 和 actions 后发送一批键鼠输入并返回下一张原图。"
        "返回的 frame 是画面编号。若状态为 pending，请用空参数查询，不要重发输入。\n"
        + FINDING_GUIDE + "每完成 10 批输入请记一份阶段观察，证据不足可跳过。"
        "单独记笔记不发送输入。finding 返回 rejected 表示笔记未保存，已发出的输入不要重发。\n" + help_text),
        inputSchema=dict(type="object", additionalProperties=False, properties={
            "frame": dict(type="integer", minimum=1, description="当前画面编号。"),
            "goal": dict(type="string", minLength=1, maxLength=120, description="本次操作的简短标题。"),
            "actions": dict(type="string", description='按时间排列的动作数组，编码成 JSON 字符串。'),
            "finding": dict(description=FINDING_GUIDE, anyOf=[
                dict(type="object", additionalProperties=False,
                     required=["start","end","system","observed","hypothesis","check"],
                     properties=dict(start=dict(type="integer",minimum=1), end=dict(type="integer",minimum=2),
                                     system=dict(type="string",minLength=1,maxLength=120),
                                     **{k:dict(type="string",minLength=1,maxLength=600)
                                        for k in ("observed","hypothesis","check")})),
                dict(type="string", maxLength=16384)])
        }))


def order_from(args, latest=None):
    if not isinstance(args, dict):
        raise ValueError("invalid arguments")
    if not args:
        return None
    if "finding" in args and set(args) <= {"frame","finding"}:
        n = args.get("frame",latest)
        if type(n) is not int or n < 1:
            raise ValueError("no current frame")
        return dict(frame=n, finding=args["finding"])
    if set(args) - {"finding"} != {"frame","goal","actions"}:
        raise ValueError("expected frame, goal, actions")
    n, label, encoded = args["frame"], args["goal"], args["actions"]
    if type(n) is not int or n < 1:
        raise ValueError("invalid frame")
    if not isinstance(label,str) or not 1 <= len(label.strip()) <= 120 or not label.isprintable():
        raise ValueError("invalid title")
    if not isinstance(encoded,str) or len(encoded) > 16384:
        raise ValueError("expected JSON string")
    actions = json.loads(encoded)
    if not isinstance(actions,list) or not actions or not all(isinstance(a,list) and a for a in actions):
        raise ValueError("invalid input sequence")
    order = dict(frame=n, goal=label.strip(), actions=actions)
    if "finding" in args:
        order["finding"] = args["finding"]
    return order


def answer(record, folder, seen):
    frame = record.get("frame")
    status = record["status"]
    meta = dict(frame=frame,status=status,findingGuide=FINDING_GUIDE)
    if record.get("finding") in ("saved","rejected"):
        meta["finding"] = record["finding"]
    content = []
    if record.get("image"):
        if type(frame) is not int or frame < 1:
            raise ValueError("missing frame number")
        path = folder / f"frame-{frame:03d}.png"
        if Path(record["image"]) != path or path.resolve(strict=True) != path or not path.is_file():
            raise ValueError("unexpected screen path")
        raw = path.read_bytes()
        if not raw.startswith(PNG):
            raise ValueError("unexpected image format")
        if frame > 1 and (frame - 1) % 10 == 0 and frame not in seen:
            meta["checkpoint"] = CHECKPOINT
        seen[frame] = sha256(raw).hexdigest()
        content.append(dict(type="image", mimeType="image/png", data=base64.b64encode(raw).decode("ascii")))
    content.insert(0, dict(type="text", text=json.dumps(meta,ensure_ascii=False)))
    return dict(content=content, isError=status in ("error", "failed", "stale"))


def tool_error(message):
    return dict(content=[dict(type="text",text=message)], isError=True)


def serve(name, matches, exchange, help_text, source, destination):
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_-]{0,127}",name):
        raise ValueError("invalid session name")
    folder = Path(matches) / name
    if not folder.is_absolute() or folder.resolve() != folder:
        raise ValueError("invalid session folder")
    # Only images returned over this connection are eligible as evidence.
    seen = {}

    def respond(rid, **payload):
        data = json.dumps(dict(jsonrpc="2.0",id=rid,**payload),ensure_ascii=True)
        destination.write(data.encode("ascii")+b"\n")
        destination.flush()

    def error(rid, code, message):
        respond(rid,error=dict(code=code,message=message))

    for line in source:
        if not line.strip():
            continue
        try:
            req = json.loads(line)
        except (ValueError, RecursionError):
            error(None,-32700,"Parse error")
            continue
        if not isinstance(req,dict) or req.get("jsonrpc")!="2.0" or not isinstance(req.get("method"),str):
            error(None,-32600,"Invalid Request")
            continue
        # Notifications have no reply and must never cause additional input.
        if "id" not in req:
            continue
        rid, method, params = req["id"], req["method"], req.get("params",{})
        if type(rid) not in (int,str):
            error(None,-32600,"Invalid Request")
            continue
        if not isinstance(params,dict):
            error(rid,-32602,"Invalid params")
            continue
        if method=="initialize":
            version = params.get("protocolVersion")
            result = dict(protocolVersion=version if version in PROTOCOLS else PROTOCOLS[-1],
                          capabilities={"tools":{}},serverInfo=dict(name="guest-input",version="1.0.0"))
        elif method=="ping":
            result = {}
        elif method=="tools/list":
            result = dict(tools=[play_tool(help_text)])
        elif method=="tools/call":
            if params.get("name")!="play":
                error(rid,-32602,"Unknown tool")
                continue
            try:
                order = order_from(params.get("arguments",{}), max(seen,default=None))
            except (ValueError, RecursionError):
                result = tool_error("参数无效。可传空对象、单独的 finding 或完整的 frame、goal 和 actions JSON 字符串。"+FINDING_GUIDE)
            else:
                try:
                    extra = {"seen":seen} if order and "finding" in order else {}
                    record = exchange(name,order,timeout=120,**extra)
                    result = answer(record,folder,seen)
                except TimeoutError:
                    result = answer(dict(status="pending",frame=None),folder,seen)
                except ValueError:
                    result = tool_error("帧号、输入或画面校验未通过。用空参数重新查看当前画面。")
                except Exception as exc:
                    # Keep stdio live and never echo local paths, raw arguments or tracebacks.
                    result = tool_error(f"来宾接口暂时不可用（{type(exc).__name__}）。用空参数查询当前状态。")
        else:
            error(rid,-32601,"Method not found")
            continue
        respond(rid,result=result)
