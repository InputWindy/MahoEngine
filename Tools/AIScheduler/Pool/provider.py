"""One bounded inference per reservation. No account copying or implicit provider fallback."""
import http.client
import json
import os
import re
import subprocess

DEFAULT_KEY="MAHO_AI_API_KEY"

def unique(items):
    result=dict(items)
    if len(result)!=len(items):
        raise ValueError("duplicate JSON key")
    return result

def encode(value):
    return json.dumps(value,ensure_ascii=False,sort_keys=True,allow_nan=False,separators=(",",":"))

def parse(data):
    return json.loads(data,object_pairs_hook=unique)

class ProviderError(RuntimeError):
    """Only short non-sensitive diagnostics may be attached to a task."""

class Provider:
    def __init__(self,kind,model=None,key_env=DEFAULT_KEY,exe=None,timeout=150):
        if kind not in ("codex","openai") or not 15<=timeout<=240:
            raise ValueError("Invalid model provider or timeout")
        if model is not None and (not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._:-]{0,95}",model)
                                  or model.startswith(("sk-","sess-"))):
            raise ValueError("Expected a model identifier")
        if not re.fullmatch(r"[A-Z][A-Z0-9_]{1,63}",key_env):
            raise ValueError("Expected the name of a key environment variable")
        if kind=="openai" and not model:
            raise ValueError("API mode needs an explicit model")
        self.kind,self.model,self.key_env=kind,model,key_env
        self.exe,self.timeout=exe,timeout

    def preflight(self):
        if self.kind=="openai":
            if not os.environ.get(self.key_env,"").strip():
                raise ProviderError("Missing environment variable "+self.key_env)
        elif not self.exe or not self.exe.is_absolute() or not self.exe.is_file():
            raise ProviderError("Codex CLI executable unavailable")

    def invoke(self,work,prompt,schema):
        self.preflight()
        if len(prompt.encode())>128*1024:
            raise ProviderError("Prompt exceeds 128 KiB")
        try:
            if self.kind=="codex":
                answer,usage=self.cli(work,prompt,schema)
            else:
                answer,usage=self.api(prompt,schema)
        except (OSError,ValueError,KeyError,IndexError,TypeError,AttributeError):
            raise ProviderError("Invalid provider response or local I/O failure") from None
        if not isinstance(answer,dict) or not isinstance(usage,dict):
            raise ProviderError("Expected an object from the model")
        usage={k:v for k,v in usage.items() if k in ("input_tokens","output_tokens","cached_input_tokens")
               and type(v) is int and v>=0}
        return answer,{"provider":self.kind,"model":self.model or "cli-default","usage":usage}

    def cli(self,work,prompt,schema):
        # Run beside the native batch, using its private, empty work directory.
        # subprocess.run closes stdin, and on timeout kills and waits for the CLI.
        out=work/"final.json"
        fmt=work/"format.json"
        if out.exists() or out.is_symlink() or fmt.exists() or fmt.is_symlink():
            raise ProviderError("Attempt is not fresh")
        with fmt.open("x",encoding="utf8") as f:
            f.write(encode(schema))
        cmd=[self.exe,"exec","--sandbox","read-only","--ignore-user-config","--cd",work,
             "--skip-git-repo-check","--ephemeral","--web-search","disabled","--no-read-memories",
             "--no-subagents","--effort","low","--json","--output-schema",fmt,"--output-last-message",out]
        if self.model:
            cmd.extend(["--model",self.model])
        try:
            p=subprocess.run(cmd+["-"],input=prompt.encode(),stdout=subprocess.PIPE,stderr=subprocess.PIPE,
                cwd=work,creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0),timeout=self.timeout)
        except subprocess.TimeoutExpired:
            raise ProviderError("Codex timed out") from None
        if p.returncode:
            detail=" (access denied)" if b"os error 5" in p.stderr else ""
            raise ProviderError("Codex exit "+str(p.returncode)+detail)
        events=[parse(line) for line in p.stdout.splitlines() if line.strip()]
        if not events or events[-1].get("type")!="turn.completed" or any(
            e.get("type") in ("error","turn.failed") or e.get("item",{}).get("type") in
            ("command_execution","mcp_tool_call","web_search","file_change","collab_tool_call") for e in events):
            raise ProviderError("Missing completion or unexpected tool activity")
        if out.is_symlink() or not out.is_file() or out.stat().st_size>64*1024:
            raise ProviderError("Missing or invalid final answer")
        return parse(out.read_bytes()),events[-1].get("usage") or {}

    def api(self,prompt,schema):
        # Only the explicitly selected OpenAI endpoint. Do not follow redirects.
        client=http.client.HTTPSConnection("api.openai.com",timeout=self.timeout)
        body={"model":self.model,"store":False,"tools":[],"input":prompt,"max_output_tokens":3200,
              "text":{"format":{"type":"json_schema","name":"result","schema":schema,"strict":True}}}
        try:
            client.request("POST","/v1/responses",body=encode(body).encode(),headers={
                "Content-Type":"application/json","Authorization":"Bearer "+os.environ[self.key_env]})
            response=client.getresponse()
            if response.status!=200:
                raise ProviderError("API status "+str(response.status))
            data=response.read(1024*1024+1)
            if len(data)>1024*1024:
                raise ProviderError("Oversized API response")
            doc=parse(data)
        except (OSError,http.client.HTTPException,ValueError):
            raise ProviderError("API transport or JSON error") from None
        finally:
            client.close()
        output=doc.get("output",[])
        if doc.get("status")!="completed" or any(x["type"] not in ("message","reasoning") for x in output):
            raise ProviderError("Incomplete response or unexpected tool activity")
        parts=[part for x in output if x["type"]=="message" for part in x["content"]]
        if len(parts)!=1 or parts[0].get("type")!="output_text":
            raise ProviderError("Expected exactly one text result")
        return parse(parts[0]["text"]),doc.get("usage") or {}
