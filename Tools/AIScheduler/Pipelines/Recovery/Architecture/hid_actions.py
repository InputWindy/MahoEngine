"""Guest-only keyboard and pointer frames. The wire carries no shell words."""
from string import ascii_lowercase, digits

MAX_CHARS = 256
MAX_MS = 30000
MAX_ACTIONS = 64

# Names on the wire are three-digit indices into a fixed X11 keysym table.
_X = {k:k for k in ascii_lowercase + digits}
_X.update(dict(esc="Escape", tab="Tab", capslock="Caps_Lock", backspace="BackSpace",
               enter="Return", space="space", insert="Insert", delete="Delete",
               home="Home", end="End", pageup="Prior", pagedown="Next", up="Up",
               left="Left", down="Down", right="Right", printscreen="Print",
               scrolllock="Scroll_Lock", pause="Pause", menu="Menu", numlock="Num_Lock",
               ctrl="Control_L", rctrl="Control_R", shift="Shift_L", rshift="Shift_R",
               alt="Alt_L", ralt="Alt_R", super="Super_L", rsuper="Super_R",
               grave="grave", minus="minus", equal="equal", bracketleft="bracketleft",
               bracketright="bracketright", backslash="backslash", semicolon="semicolon",
               apostrophe="apostrophe", comma="comma", period="period", slash="slash",
               kpadd="KP_Add", kpsubtract="KP_Subtract", kpmultiply="KP_Multiply",
               kpdivide="KP_Divide", kpdecimal="KP_Decimal", kpenter="KP_Enter"))
_X.update({f"f{i}":f"F{i}" for i in range(1,25)})
_X.update({f"kp{i}":f"KP_{i}" for i in range(10)})
_CODES = {name:str(100+i) for i,name in enumerate(_X)}
_ALIASES = {symbol:name for name,symbol in zip(
    "grave minus equal bracketleft bracketright backslash semicolon apostrophe comma period slash".split(),
    "`-=[]\\;',./")}
_ALIASES.update({v.lower():k for k,v in _X.items()})
_ALIASES.update(dict(control="ctrl", lctrl="ctrl", lalt="alt", lshift="shift", win="super",
                     lwin="super", rwin="rsuper", pgup="pageup", pgdn="pagedown",
                     ins="insert", **{"del":"delete"," ":"space"}))
_ALIASES.update({f"numpad{i}":f"kp{i}" for i in range(10)})
HELP = (
    '屏幕 800×600，左上 (0,0)，右下 (799,599)。每次提交非空动作数组，按顺序执行。'
    ' ["move",x,y]，["click",x,y,b]，["down",b]，["up",b]，["drag",x1,y1,x2,y2,b]，'
    '["wheel",n]。b=1 左键、2 中键、3 右键，滚轮正数向上，负数向下，1 到 16 格。'
    ' ["key",键名]，["keydown",键名]，["keyup",键名]，["chord",键名,键名,...]。'
    '按住状态可跨批次，需主动释放。字母不区分大小写，组合键可用 shift。'
    ' ["wait",毫秒]。每批最多 64 项，含按键和点击延时共 30 秒以内，编码最多 256 字符。'
    '键名有 a-z、0-9、F1-F24、kp0-kp9、' +
    "、".join(name for name in _X if len(name)>1 and not name[-1].isdigit())
)

def _int(n,lo,hi):
    if type(n) is not int or not lo<=n<=hi:
        raise ValueError(f"integer required in [{lo}, {hi}]")
    return n

def _key(name):
    if type(name) is not str:
        raise ValueError("key name required")
    name = name.lower()
    key = _ALIASES.get(name,name)
    if key not in _CODES:
        raise ValueError("unknown key")
    return key

def _expanded(action):
    if type(action) is not list or not action or type(action[0]) is not str:
        raise ValueError("expected an action array")
    op,*a = action
    if op=="drag" and len(a)==5:
        x,y,u,v,b=a
        return [["move",x,y],["wait",250],["down",b],["wait",250],
                ["move",u,v],["wait",250],["up",b]]
    if op=="chord" and 2<=len(a)<=8:
        keys=[_key(k) for k in a]
        return ([["keydown",k] for k in keys]+[["wait",250]]+
                [["keyup",k] for k in reversed(keys)])
    if op in ("key","keydown","keyup") and len(a)==1:
        return [[op,_key(a[0])]]
    return [action[:]]

def _atom(a):
    op,*p = a
    if op in ("click","move") and len(p)==(3 if op=="click" else 2):
        x,y = _int(p[0],0,799),_int(p[1],0,599)
        xy = str(100+x)+str(100+y)
        if op=="move":
            return "m"+xy,0
        return "c"+xy+str(_int(p[2],1,3)),600
    if len(p)==1:
        v=p[0]
        if op in ("key","keydown","keyup"):
            return {"key":"k","keydown":"p","keyup":"r"}[op]+_CODES[v],350 if op=="key" else 0
        if op in ("down","up"):
            return op[0]+str(_int(v,1,3)),0
        if op=="wheel" and _int(v,-16,16):
            return ("w4" if v>0 else "w5")+str(abs(v)+10),abs(v)*100
        if op=="wait":
            return "t"+str(10000+_int(v,1,MAX_MS)),v
    raise ValueError("unsupported input or wrong argument count")

def _compile(actions):
    if type(actions) is not list or not 1<=len(actions)<=MAX_ACTIONS:
        raise ValueError("expected 1 to 64 actions")
    steps=[]
    parts=[]
    elapsed=0
    for action in actions:
        for a in _expanded(action):
            code,ms=_atom(a)
            steps.append(a)
            parts.append(code)
            elapsed+=ms
    wire="i"+"".join(parts)+"z"
    if len(wire)>MAX_CHARS or elapsed>MAX_MS or len(steps)>MAX_ACTIONS:
        raise ValueError("input batch too long, split it")
    return wire,steps

def encode(actions):
    return _compile(actions)[0]

def physical(actions):
    return _compile(actions)[1]

# A single xdotool process executes the entire vector. Parse every field
# before issuing any events. Offset decimal numbers avoid shell octal syntax.
def shell_driver():
    cases="\n".join(f"          {_CODES[k]}) hid_key={v} ;;" for k,v in _X.items())
    return _DRIVER.replace("@KEYS@",cases)

_DRIVER=r'''
play_inputs() {
  local hid_rest hid_tail hid_step hid_key hid_op hid_x hid_y hid_b hid_n hid_t hid_ms hid_count
  [ "$#" -eq 1 ] && [ "${#1}" -le 256 ] || return 1
  case "$1" in *[!a-z0-9]*) return 1 ;; i?*z) ;; *) return 1 ;; esac
  hid_rest=${1#i}
  hid_rest=${hid_rest%z}
  hid_count=0
  hid_ms=0
  set --
  while [ -n "$hid_rest" ]; do
    hid_count=$((hid_count+1))
    [ "$hid_count" -le 64 ] || return 1
    hid_tail=${hid_rest#?}
    hid_op=${hid_rest%"$hid_tail"}
    hid_rest=$hid_tail
    case "$hid_op" in
      m|c)
        case "$hid_rest" in [1-8][0-9][0-9][1-6][0-9][0-9]*) ;; *) return 1 ;; esac
        hid_tail=${hid_rest#???}
        hid_x=${hid_rest%"$hid_tail"}
        hid_rest=${hid_tail#???}
        hid_y=${hid_tail%"$hid_rest"}
        set -- "$@" mousemove "$((hid_x-100))" "$((hid_y-100))"
        if [ "$hid_op" = c ]; then
          case "$hid_rest" in [123]*) ;; *) return 1 ;; esac
          hid_tail=${hid_rest#?}
          hid_b=${hid_rest%"$hid_tail"}
          hid_rest=$hid_tail
          hid_ms=$((hid_ms+600))
          set -- "$@" sleep 0.25 mousedown "$hid_b" sleep 0.25 mouseup "$hid_b" sleep 0.10
        fi ;;
      d|u)
        case "$hid_rest" in [123]*) ;; *) return 1 ;; esac
        hid_tail=${hid_rest#?}
        hid_b=${hid_rest%"$hid_tail"}
        hid_rest=$hid_tail
        if [ "$hid_op" = d ]; then set -- "$@" mousedown "$hid_b"
        else set -- "$@" mouseup "$hid_b"; fi ;;
      w)
        case "$hid_rest" in [45][12][0-9]*) ;; *) return 1 ;; esac
        hid_tail=${hid_rest#?}
        hid_b=${hid_rest%"$hid_tail"}
        hid_rest=${hid_tail#??}
        hid_n=${hid_tail%"$hid_rest"}
        [ "$hid_n" -ge 11 ] && [ "$hid_n" -le 26 ] || return 1
        hid_ms=$((hid_ms+(hid_n-10)*100))
        set -- "$@" click --repeat "$((hid_n-10))" --delay 100 "$hid_b" ;;
      k|p|r)
        case "$hid_rest" in [0-9][0-9][0-9]*) ;; *) return 1 ;; esac
        hid_tail=${hid_rest#???}
        hid_step=${hid_rest%"$hid_tail"}
        hid_rest=$hid_tail
        case "$hid_step" in
@KEYS@
          *) return 1 ;;
        esac
        case "$hid_op" in
          p) set -- "$@" keydown "$hid_key" ;;
          r) set -- "$@" keyup "$hid_key" ;;
          k) hid_ms=$((hid_ms+350))
             set -- "$@" keydown "$hid_key" sleep 0.25 keyup "$hid_key" sleep 0.10 ;;
        esac ;;
      t)
        case "$hid_rest" in [1-4][0-9][0-9][0-9][0-9]*) ;; *) return 1 ;; esac
        hid_tail=${hid_rest#?????}
        hid_n=${hid_rest%"$hid_tail"}
        hid_rest=$hid_tail
        [ "$hid_n" -gt 10000 ] || return 1
        hid_ms=$((hid_ms+hid_n-10000))
        hid_t=${hid_n%???}
        set -- "$@" sleep "$((hid_t-10)).${hid_n#??}" ;;
      *) return 1 ;;
    esac
    [ "$hid_ms" -le 30000 ] || return 1
  done
  xdotool "$@"
}
'''
