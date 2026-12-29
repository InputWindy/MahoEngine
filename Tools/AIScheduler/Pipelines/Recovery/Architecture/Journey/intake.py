"""Read-only archive intake. Never execute package contents or keep a source URL."""
from contextlib import contextmanager
from hashlib import sha256
from pathlib import Path, PurePosixPath
import codecs
import http.client
import json
import os
import re
import stat
import tarfile
import tempfile
import urllib.parse
import urllib.request
import zipfile
import zlib


MAX_SOURCE = 16 << 30
MAX_UNPACKED = 32 << 30
MAX_FILE = 8 << 30
MAX_MEMBERS = 100_000
MAX_DESCRIPTOR = 32 << 20
CHUNK = 1 << 20
REPORT_TYPES = frozenset(
    ".md .txt .json .jsonl .csv .tsv .xml .asm .s .lst .ll .h .c .cc .cpp .hpp .cxx .cs".split())
INSTRUCTION_FILES = frozenset({"agents.md", "agents.override.md", "skill.md",
                               "claude.md", "gemini.md", "copilot-instructions.md", "instructions.md"})
PRIVATE = re.compile(r"(?i)(?:^|[/_.-])(?:secret[s]?|password[s]?|credentials?|tokens?|private|api[_-]?keys?|auth|\.env)(?:[/_.-]|$)")
STATIC = re.compile(r"(?i)static|analy[sz]|report|decompil|disasm|disassembl|evidence|research|function|symbol|反编译|反汇编|分析|证据|报告")
AUX = re.compile(r"(?i)^(?:unins(?:tall)?\d*|setup|install|vcredist.*|vc_redist.*|dxsetup|unitycrashhandler.*|crash(?:pad|report|handler).*|redist.*)$")
RESERVED = re.compile(r"(?i)^(?:con|prn|aux|nul|conin\$|conout\$|com[0-9¹²³]|lpt[0-9¹²³]) *(?:\.|$)")


def _check(ok, reason):
    if not ok:
        raise ValueError(reason)


def _https(url):
    parts = urllib.parse.urlsplit(url)
    _check(parts.scheme.lower() == "https" and parts.hostname and parts.username is None,
           "下载地址须使用 HTTPS，且不可包含用户信息")


class _Redirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        _https(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


@contextmanager
def _source(source):
    address = os.fspath(source)
    parts = urllib.parse.urlsplit(address)
    if parts.scheme.lower() == "https":
        _https(address)
        try:
            with urllib.request.build_opener(_Redirect()).open(address, timeout=60) as response:
                _https(response.geturl())
                _check(int(response.headers.get("Content-Length", 0)) <= MAX_SOURCE, "压缩包过大")
                yield response
        except (OSError, http.client.HTTPException, ValueError):
            raise ValueError("无法完整下载 HTTPS 压缩包，请检查地址和文件大小") from None
    else:
        if parts.scheme.lower() == "file":
            _check(parts.netloc.lower() in ("", "localhost") and not parts.query and not parts.fragment,
                   "file URI 必须指向本地压缩包")
            address = urllib.request.url2pathname(parts.path)
        else:
            _check(not parts.scheme or re.match(r"^[A-Za-z]:[\\/]", address), "仅支持本地路径、file URI 或 HTTPS 地址")
        _check(not address.startswith(("\\\\", "//")), "不支持网络共享路径")
        path = Path(address).expanduser()
        _check(path.is_file() and path.stat().st_size <= MAX_SOURCE, "本地压缩包不存在或过大")
        with path.open("rb") as stream:
            yield stream


def _digest(stream, output=None):
    digest, total = sha256(), 0
    while data := stream.read(CHUNK):
        total += len(data)
        _check(total <= MAX_SOURCE, "压缩包过大")
        digest.update(data)
        if output is not None:
            output.write(data)
    _check(total > 0, "压缩包为空")
    return digest.hexdigest()


def _path(raw):
    while raw.startswith("./"):
        raw = raw[2:]
    raw = raw.removesuffix("/")
    parts = raw.split("/")
    _check(len(parts) <= 64 and len(raw) <= 2048 and all(
        part and not part.endswith((" ", ".")) and not RESERVED.match(part)
        and not re.search(r'[\x00-\x1f\\:*?"<>|\ud800-\udfff]', part)
        for part in parts), "压缩包包含非法路径")
    return raw


def _members(source):
    """Pass the names and streams to the same validator, without extractall or shell tools."""
    if zipfile.is_zipfile(source):
        with zipfile.ZipFile(source) as archive:
            for item in archive.infolist():
                mode = stat.S_IFMT(item.external_attr >> 16)
                _check(item.orig_filename == item.filename and not item.flag_bits & 1
                       and not item.external_attr & 0x400 and
                       mode in (0, stat.S_IFDIR if item.is_dir() else stat.S_IFREG),
                       "ZIP 不能含链接、特殊文件、非法文件名或加密项")
                if item.is_dir():
                    yield item.filename, 0, None
                else:
                    with archive.open(item) as data:
                        yield item.filename, item.file_size, data
    else:
        with tarfile.open(source, mode="r|*") as archive:
            for item in archive:
                _check(item.isdir() or (item.isreg() and not item.issparse()), "TAR 只允许目录与普通文件")
                if item.isdir():
                    yield item.name, 0, None
                else:
                    with archive.extractfile(item) as data:
                        yield item.name, item.size, data


def _regular(path):
    info = path.lstat()
    _check(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and path.resolve() == path,
           "项目包含重定向路径或非独立文件")
    return info.st_size


def _tree(source, root, *, create):
    """Extract once or compare every file against the digest-bound original archive."""
    names, dirs, files, total = {}, set(), set(), 0
    if create:
        root.mkdir()
    _check(root.is_dir() and root.resolve() == root, "解包目录不存在或被重定向")
    for i, (raw, size, stream) in enumerate(_members(source), 1):
        _check(i <= MAX_MEMBERS, "压缩包条目过多")
        if stream is None and raw in (".", "./"):
            continue
        name = _path(raw)
        key = name.casefold()
        _check(key not in names or (stream is None and names[key] == name and name in dirs),
               "压缩包有同名文件或大小写冲突")
        names[key] = name
        total += size
        _check(0 <= size <= MAX_FILE and total <= MAX_UNPACKED, "解包结果超出大小上限")
        target = root/name
        components = name.split("/")
        for length in range(1, len(components)+(stream is None)):
            directory = "/".join(components[:length])
            if directory not in dirs:
                _check(directory not in files and names.setdefault(directory.casefold(),directory)==directory,
                       "压缩包包含文件与目录冲突")
                _check(len(names) <= MAX_MEMBERS,"压缩包路径过多")
                if create:
                    (root/directory).mkdir()
                _check((root/directory).resolve() == root/directory and (root/directory).is_dir(),
                       "解包目录异常或名称冲突")
                dirs.add(directory)
        if stream is None:
            continue
        _check(name not in dirs and target.resolve() == target, "包内文件路径冲突")
        files.add(name)
        if not create:
            _check(_regular(target) == size, "解包文件长度已变化")
        with target.open("xb" if create else "rb") as out:
            received = 0
            while block := stream.read(CHUNK):
                received += len(block)
                _check(received <= size, "文件长度与归档不符")
                if create:
                    out.write(block)
                else:
                    _check(out.read(len(block)) == block, "解包文件内容已变化")
            _check(received == size, "归档成员被截断")
    _check(files, "压缩包内没有文件")
    expected = files | dirs
    for directory in ("", *dirs):
        for item in (root/directory).iterdir():
            _check(item.relative_to(root).as_posix() in expected, "解包目录存在额外文件")
    return files


def _kind(path):
    name = path.name.casefold()
    if name in INSTRUCTION_FILES:
        return None
    suffix = path.suffix.casefold()
    with path.open("rb") as stream:
        sample = stream.read(4096)
    if (suffix == ".exe" and sample.startswith(b"MZ")) or sample.startswith(b"\x7fELF"):
        return "app"
    if suffix not in REPORT_TYPES or not sample.strip() or b"\0" in sample:
        return None
    try:
        codecs.getincrementaldecoder("utf-8-sig")().decode(sample)
    except UnicodeDecodeError:
        return None
    return "report"


def _describe(root, files, key):
    config, prefix = {}, ""
    common = os.path.commonprefix([min(files),max(files)])
    manifests = [f for f in files if PurePosixPath(f).name.casefold() == "journey.json"
                 and common.startswith(f[:-len("journey.json")])]
    if manifests:
        path = root/manifests[0]
        prefix = manifests[0][:-len("journey.json")]
        _check(path.stat().st_size <= 1 << 20, "journey.json 过大")
        config = json.loads(path.read_text(encoding="utf-8-sig"))
        _check(isinstance(config, dict), "journey.json 需要对象格式")

    apps, texts = [], []
    for name in sorted(files):
        if name in manifests:
            continue
        kind = _kind(root/name)
        if kind == "app":
            apps.append(name)
        if kind == "report" and not PRIVATE.search(name) and not any(p.startswith(".") for p in name.split("/")):
            texts.append(name)
    if "entry" in config:
        _check(isinstance(config["entry"],str), "entry 应为包内相对路径")
        entry = prefix + _path(config["entry"])
        _check(entry in apps, "清单入口不存在或不是可识别的程序")
    else:
        choices = [n for n in apps if not AUX.match(PurePosixPath(n).stem)]
        _check(choices, "没有找到游戏主程序，请检查可执行文件或 journey.json 的 entry")
        _check(len(choices) == 1, "存在多个可执行文件，请在包内 journey.json 指定 entry")
        entry = choices[0]
    title = config.get("title",PurePosixPath(entry).stem)
    _check(isinstance(title,str) and title.strip() and len(title) <= 160 and
           not re.search(r"[\x00-\x1f/\\]",title), "项目标题无效")
    if "reports" in config:
        selection = config["reports"]
        _check(isinstance(selection,list) and all(isinstance(t,str) for t in selection),
               "reports 应为报告或报告目录相对路径数组")
        requested = {prefix + _path(item) for item in selection}
        found, reports = set(), []
        for item in texts:
            matches = {name for name in [item, *map(str,PurePosixPath(item).parents)] if name in requested}
            if matches:
                found.update(matches)
                reports.append(item)
        _check(found == requested, "reports 包含不存在或不可读的报告")
    else:
        reports = [n for n in texts if STATIC.search(n)] or [
            n for n in texts if PurePosixPath(n).stem.lower() not in
            ("license","licence","changelog","settings","config","package","preferences","journey")]
    _check(reports, "找不到可读的 UTF-8 静态分析报告")
    return dict(id=key,sha256=key,title=title.strip(),entry=entry,reports=reports)


def _inspect(source, root, key, *, create):
    try:
        files = _tree(source,root,create=create)
        return _describe(root,files,key)
    except (zipfile.BadZipFile, tarfile.TarError, EOFError, zlib.error, NotImplementedError):
        raise ValueError("压缩包格式无效、损坏或不受支持") from None


def verify(state):
    """Do not trust a mutable descriptor to enumerate or authenticate the payload."""
    state = Path(state).absolute()
    _check(re.fullmatch("[0-9a-f]{64}",state.name) and state.is_dir() and state.resolve()==state,
           "无效的项目目录")
    source = state/"source.archive"
    _check(_regular(source)<=MAX_SOURCE and _regular(state/"project.json")<=MAX_DESCRIPTOR, "归档无效")
    with source.open("rb") as fp:
        _check(_digest(fp)==state.name,"压缩包摘要与项目不符")
    descriptor = _inspect(source,state/"package",state.name,create=False)
    _check(json.loads((state/"project.json").read_bytes())==descriptor, "项目描述与原始归档不符")
    return descriptor


def prepare(source, projects):
    """Publish only complete, validated imports. Re-import never resets the workspace."""
    parent = Path(projects).absolute()
    _check(parent.resolve()==parent,"项目根目录被重定向")
    parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=parent,prefix=".import-") as tmp:
        stage=Path(tmp)/"project"
        stage.mkdir()
        archive=stage/"source.archive"
        with _source(source) as fp, archive.open("xb") as out:
            key=_digest(fp,out)
        state=parent/key
        if state.exists():
            verify(state)
            return state
        descriptor=_inspect(archive,stage/"package",key,create=True)
        text=json.dumps(descriptor,ensure_ascii=False,indent=2)
        _check(len(text.encode("utf8"))<=MAX_DESCRIPTOR,"报告路径过多，请在 journey.json 指定报告目录")
        (stage/"project.json").write_text(text,encoding="utf8")
        (stage/"pause.request").touch()
        try:
            stage.rename(state)
        except OSError:
            if not state.is_dir():
                raise
            verify(state)
        return state
