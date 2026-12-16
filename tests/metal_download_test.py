"""Metal 工具链下载（pack/metal/toolchain.py）：断点续传与进度。本机假服务器按字节数断连接；期望按夹具手写。
  ① 每次只给 300 KB 就断（整份 1 MB）→ 自动接着下，4 次请求、断点依次 0 / 300000 / 600000 / 900000，内容正确
  ② 已有前 400 KB → 第一次请求就从 400000 接，进度首个读数也是 400000，末个是 (1000000, 1000000)
  ③ 对方不认断点（回 200 整份）→ 从头写，内容正确，不会把整份接在旧的后面
  ④ 一个字节都下不到 → 连续 6 次后报错，已下的 400 KB 留着；报错写明再来一次会接着下
  ⑤ 内容不对 → 报 SHA-256 不符并删掉，下次从头来
  ⑥ 404 → 不重试，只请求 1 次
  ⑦ 文件已整份在（对方回 416）→ 不重下，直接过
  ⑧ install：下完后解压失败 → 下载件留着；再来一次只核不重下；装好后下载件删掉、别的版本的断点文件、上次解压到一半的目录也删掉
  ⑨ 已有一个在下 → 第二个当场报「已在下载」，不碰断点文件
手动核判据：改前的 toolchain.py 用 --impl 指过来，① 红（12-13 跑过）。"""
import hashlib, importlib.util, os, sys, tempfile, threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
impl = sys.argv[sys.argv.index("--impl") + 1] if "--impl" in sys.argv else ROOT / "pack/metal/toolchain.py"
spec = importlib.util.spec_from_file_location("tc", impl); T = importlib.util.module_from_spec(spec); spec.loader.exec_module(T)
DATA = bytes(i * 7 % 251 for i in range(1_000_000)); SHA = hashlib.sha256(DATA).hexdigest()
seen, mode = [], {}


class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def do_GET(self):
        rng = self.headers.get("Range"); at = int(rng[6:-1]) if rng else 0; seen.append(at)
        if mode.get("code"): self.send_error(mode["code"]); return
        if mode.get("norange"): at = 0
        if at >= len(DATA): self.send_error(416); return
        body = DATA[at:]
        self.send_response(206 if at else 200); self.send_header("Content-Length", str(len(body))); self.end_headers()
        self.wfile.write(body[:mode.get("cut", len(body))]); self.close_connection = True


srv = HTTPServer(("127.0.0.1", 0), H); threading.Thread(target=srv.serve_forever, daemon=True).start()
URL = f"http://127.0.0.1:{srv.server_port}/a.aar"; os.environ["no_proxy"] = "127.0.0.1"
bad = n = 0


def ck(name, ok):
    global bad, n
    n += 1; bad += not ok; print(("通 " if ok else "不通 ") + name)


def get(dst, sha=SHA, **m):
    """→ (报错文字 | None, 进度列表)"""
    seen.clear(); mode.clear(); mode.update(m); prog = []
    try:
        kw = {"wait": lambda s: None} if "wait" in T._download.__code__.co_varnames else {}
        T._download(URL, dst, sha, lambda a, b: prog.append((a, b)), **kw)
        return None, prog
    except (T.ToolchainError, OSError) as e:
        return str(e), prog


with tempfile.TemporaryDirectory() as d:
    d = Path(d); f = d / "a"
    err, _ = get(f, cut=300_000)
    ck(f"① 断了自动接着下（报错 {err}，断点 {seen}）", err is None and seen == [0, 300_000, 600_000, 900_000] and f.read_bytes() == DATA)
    if bad: print("① 不过，后面不跑"); sys.exit(1)
    f.write_bytes(DATA[:400_000]); err, prog = get(f)
    ck(f"② 从已有的断点接，进度从断点报起（{prog[0]} … {prog[-1]}）", err is None and seen == [400_000] and prog[0] == (400_000, 1_000_000) and prog[-1] == (1_000_000, 1_000_000) and f.read_bytes() == DATA)
    f.write_bytes(b"x" * 400_000); err, _ = get(f, norange=True)
    ck("③ 对方不认断点 → 从头写", err is None and f.read_bytes() == DATA)
    f.write_bytes(DATA[:400_000]); err, _ = get(f, cut=0)
    ck(f"④ 没有进展 6 次后放弃、已下的留着（{len(seen)} 次：{err}）", len(seen) == 6 and "continue" in (err or "") and f.stat().st_size == 400_000)
    f.unlink(); err, _ = get(f, sha="0" * 64)
    ck("⑤ 内容不对 → 报错并删掉", "SHA-256" in (err or "") and not f.exists())
    err, _ = get(f, code=404)
    ck("⑥ 404 不重试", err is not None and len(seen) == 1)
    f.write_bytes(DATA); err, _ = get(f)
    ck("⑦ 已整份在 → 不重下", err is None and seen == [1_000_000] and f.read_bytes() == DATA)

    root = d / "metal/toolchain"; part = root.parent / f"download-{SHA[:16]}.aar"; root.parent.mkdir(); (root.parent / "download-old.aar").write_bytes(b"x"); (root.parent / "s2arm-metal-dead").mkdir()
    os.environ["S2A_IPSW"] = "/bin/true"; T._find_one = lambda *a: d; T._extract_minimal = lambda *a: d; step = []
    def go(install):
        T._install = install; seen.clear(); mode.clear()
        try: T.install(root, URL, SHA, "k", unpacking=lambda: step.append(1)); return None
        except (T.ToolchainError, OSError) as e: return str(e)
    def boom(*a): raise T.ToolchainError("boom")
    T._run = lambda *a, **k: None
    e1 = go(boom); kept = part.exists(); e2 = go(lambda *a: None)
    ck(f"⑧ 解压失败留着下载件、再来不重下、装好后清掉（{e1} / {e2}，第二次断点 {seen}）", e1 == "boom" and kept and e2 is None and seen == [1_000_000] and step == [1, 1] and [p.name for p in root.parent.iterdir()] == ["download.lock"])
    with T._only_one(root.parent / "download.lock"):
        e3 = go(lambda *a: None)
    ck(f"⑨ 已有一个在下 → 报已在下载（{e3}）", "already running" in (e3 or "") and not seen)
print(f"Metal 工具链下载：{n - bad}/{n} 通过"); sys.exit(1 if bad else 0)
