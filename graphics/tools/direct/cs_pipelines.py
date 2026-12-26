#!/usr/bin/env python3
# 直连库全部计算着色器的计算管线归档（出包时离线编，随包放 shaders/direct/pipelines/）：
#   python3 cs_pipelines.py <shaders/direct 目录> <输出 pipelines 目录> --plat ios|macos --os <系统大版本> --arch <GPU 架构> [--arch …] [--cache <目录>] [-j <路数>]
# 为什么：设备上首次派发一个计算着色器、随包没有它的管线时，提交线程现编计算管线（nvn_mtl.m 派发处 par_compute_wait，最多等 DM_NVN_CPSO_WAIT_MS），
#   诊断里一停 5–60 秒。设备侧先查随包归档（pso_archive.h par_bundle_for：<shader_map.tsv 同级>/pipelines/<键>.metalarchive，MTLPipelineOptionFailOnBinaryArchiveMiss），
#   这里把库里每个计算着色器的管线按设备侧同一描述离线编进那个文件，首遇直接命中、不现编。
# 与 11-02 撤掉的「设备上预热全部计算着色器」（pso_seed.py 头注释：怪猎 6663 条、首帧等 64 秒）不是一回事：这里在出包机上用 metal-tt 编，
#   不进 pso_manifest.tsv 的预热行，设备上没有任何预编；没用到的计算着色器只占包里的字节，用到时是一次打开文件（单管线文件约 0.1 ms）。
# 描述 = 设备侧 par_compute_：MTLComputePipelineDescriptor 只设 computeFunction（其余缺省）；函数 = 库段（种类 0，批库多键共用一段）里的 fn_prefix + entry（nvn_mtl.m fnn），
#   与设备 lib_from_pack 读的是同一段字节（归档按描述 + 函数在库里的哈希命中，与库文件里别的函数无关，pso_gen.py 头注释 10-21 实测）。
# 只拿这一个函数的模块出归档：metal-tt 会把交给它的整个库原样装进归档（本机实测：同一个核，单独成库 7.6 KB，放进 40 个核的库 153 KB；动森一支 374 KB → 66 KB），
#   批库一段被上百个键共用时，按整段出每支都背一份整段。metallib 里每个函数各有一个位码模块，函数表 HASH = sha256(模块)；把模块原样取出、metallib 重新包成单函数库，
#   HASH 不变，设备用整段里的同名函数照样命中（本机实测：单函数库出的归档，设备拿 40 函数的库命中）。取不出 / 包出来哈希对不上的，退回按整段出（照样命中，只是大），读数里记「整段」支数。
# 文件名 = 设备侧 par_ckey(cs, 0)：「c」+ sha256(<16 位键>_b) 的前 20 字节十六进制。采样模拟变体（par_ckey fc≠0，库种类 51 _se）不出：设备照旧首遇现编。
# 目标 GPU：--arch 给几个，一个文件里就带几个架构的切片（metal-tt 多 -arch 出胖文件，设备按自己的架构取）。系统版本：--os 大版本，最低版本写 <大版本>.0
#   （本机 macOS 27.2 实测：27.0 / 27.2 都命中，26.0 不命中——同一大版本内通用、跨大版本不通用；同一架构不同大版本放不进一个文件）。
# metal-tt 与 graphics/tools/shbake/pso_chunk.sh 的 Metal 3 分支同一套：Metal 3 脚本格式（alias:<库>#<函数>）、子进程带 DIRHELPER_USER_DIR_SUFFIX（tools/tt_env.sh tt_suffix）、
#   「No available translator」只对这一句退避重试至多 5 次、单支 600 秒超时（超时连同 air-tt 子孙整组杀掉）。S2A_METAL_TT：单测换假工具。
# 缓存（--cache）：键 = 本工具格式号 + 库段 sha256 + 函数名 + 平台 + 大版本 + 架构表 + metal-tt 版本；命中按 APFS 克隆拷出。条目 <缓存>/<两位>/<64 位>.e（放在直连缓存的
#   store/cpso/ 下时由直连缓存回收认得、按最近使用淘汰）。命中刷新修改时间。
# 按内存放行（MemGate，12-18）：路数照旧按核数开线程，每份 metal-tt 开编前按输入位码估它要的内存，在编估值之和不超预算才放行；实测超估值的回写系数。
#   base_pipelines.py 同一套（从这里引用）。
# 超时记账（12-18）：同一缓存键编满 TT_TIMEOUT 被杀的，在缓存条目旁写 <键>.t（内容 = 当时的上限秒数）；下次同输入、同工具版本、上限不比当时长就不再起 metal-tt，
#   这支不随包、设备上首遇现编，打一行黄（一款大型 3D 游戏十几对大片元每次出包各白等 600 秒）。上限放宽后旧标记不算、重新编。
# 输出：标准输出最后一行一句读数；有支编不出 → 照出其余、退出 3（调用方打黄）；参数 / 库读不了 → 退出 1。
import argparse
import atexit
import hashlib
import json
import os
import random
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from repair_compute import Library   # 直连库容器（lib.idx + lib.NNN.pak）的读法，与运行时 lib_pack.inc 同一格式
ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
from pool_workers import cores, available_mb   # 核数 / 进程池路数 / 此刻可用内存唯一来源（tools/pool_workers.py，#1332）
sys.path.insert(0, str(ROOT / 'graphics/tools'))
from spirv_msl import win_args   # Windows 版 Metal 工具的参数改相对路径，全仓一份
from progress import Ticker   # 出包进度（S2A_PROGRESS）：这段原先没有计数，界面停在「刷新各阶段 n/11 · 剩 0 秒」

FORMAT = 'cs-pipelines 2'   # 改了产物形状（描述、文件名、脚本格式）就加一，旧缓存全部不中
REPO = Path(__file__).resolve().parents[3]
# Windows 出包机（pack/orch/oneclick_win.py）：没有 xcrun，Metal 工具在 S2A_METAL_BIN（Windows 版 Metal Developer Tools 的 bin，metal / metallib / metal-tt.exe，
#   与直连库同一套安装）；没有 posix_spawn / 进程组 / clonefile，按普通子进程起、超时杀这一个、普通拷贝（12-02：Windows 出的包原先一份随包管线都没有）
WIN = os.name == 'nt'
LINUX = sys.platform.startswith('linux')


def win_tool(name):
    return Path(os.environ.get('S2A_METAL_BIN') or r'C:\Program Files\Metal Developer Tools\bin') / f'{name}.exe'
TT_TIMEOUT = 600   # 单次 metal-tt 上限（秒）


def ckey(key):
    """设备侧 par_ckey(cs, 0)：cs->key 是「<16 位键>_b」，sha256 取前 20 字节十六进制，前缀 c"""
    return 'c' + hashlib.sha256((key + '_b').encode()).hexdigest()[:40]


def container(direct):
    """shaders/direct 下的 Metal 库容器 b-<链>（不是安卓的 b-<链>-vk）：只认一份"""
    cs = [p for p in sorted(direct.glob('b-*')) if p.is_dir() and not p.name.endswith('-vk') and (p / 'lib.idx').is_file()]
    if len(cs) != 1:
        raise SystemExit(f'【红】{direct} 下 Metal 库容器应有 1 份，实有 {len(cs)} 份：{[p.name for p in cs]}')
    return Library(cs[0])


def compute_keys(direct, lib):
    """shader_map.tsv 第 3 列为 compute 的键，且库里有它的反射（种类 1）与库段（种类 0）；去重升序"""
    want = set()
    for line in (direct / 'shader_map.tsv').read_text(encoding='utf-8').splitlines():
        c = line.split('\t')
        if len(c) >= 4 and c[2] == 'compute' and len(c[3]) == 16:
            want.add(c[3])
    have = [k for k in sorted(want) if (int(k, 16), 0) in lib.records and (int(k, 16), 1) in lib.records]
    return have, len(want) - len(have)


def function_constant_tags(b):
    """metallib 每个函数的常量表 → {函数名: CNST 字节}。公开元数据区（头偏移 0x28 / 0x30）逐函数一段：u32 长度 + 标签串，CNST 标签 = u16 个数 + 各常量；
    顺序同函数表。设备按 functionConstantsDictionary.count 判（spec_probe_fn），这里按 CNST 个数判。读不了 → ValueError"""
    if len(b) < 88 or b[:4] != b'MTLB':
        raise ValueError('不是 metallib')
    flo, _, po, ps = struct.unpack_from('<4Q', b, 24)
    n = struct.unpack_from('<I', b, flo)[0]; p = flo + 4; names = []

    def tags(q, end):
        t = {}
        while q + 4 <= end:
            tag = b[q:q + 4]; q += 4
            if tag == b'ENDT': return t
            ln = struct.unpack_from('<H', b, q)[0]; t[tag] = b[q + 2:q + 2 + ln]; q += 2 + ln
        raise ValueError('标签串没有 ENDT')
    for _ in range(n):
        sz = struct.unpack_from('<I', b, p)[0]; names.append(tags(p + 4, p + sz)[b'NAME'].rstrip(b'\0').decode('utf-8', 'replace')); p += sz
    out, p = {}, po
    for nm in names:
        sz = struct.unpack_from('<I', b, p)[0]; t = tags(p + 4, p + 4 + sz)
        out[nm] = t.get(b'CNST', b''); p += 4 + sz
    if p != po + ps:
        raise ValueError('公开元数据与函数表对不上')
    return out


# 与 nvn_mtl.m 的 LBN_FC / set_native_lod 一致。设备有原生偏置且本函数声明了
# 这个布尔常量时，默认计算入口有两种状态。其他常量仍按着色器默认值特化。
LBN_FC = 106


def compute_mode(cnst):
    """0 无常量，1 缺省特化，2 另有原生采样偏置。CNST 每条为 NUL 结尾的名字、类型、索引和必填位。"""
    if not cnst: return 0
    count = struct.unpack_from('<H', cnst)[0]
    if not count: return 0
    pos = 2
    for _ in range(count):
        pos = cnst.index(b'\0', pos) + 1
        ty, idx, _required = struct.unpack_from('<BHB', cnst, pos)
        if ty == 53 and idx == LBN_FC: return 2   # MTLDataTypeBool
        pos += 4
    return 1


def compute_script(path, name, mode):
    """有常量的入口必须先特化。归档里分别放未赋值、显式开启两条，设备按它实际使用的常量查。"""
    alias = 'alias:L#' + name
    libs = {'paths': [{'label': 'L', 'path': path}]}
    refs = [alias]
    if mode:
        items = [{'label': 'defaults', 'function': alias, 'constant_values': []}]
        if mode == 2:
            cv = {'id_type': 'FunctionConstantIndex', 'id': {'data': LBN_FC},
                  'value_type': 'ConstantBool', 'value': {'data': True}}
            items.append({'label': 'native', 'function': alias, 'constant_values': [cv]})
        libs['specialized_functions'] = items
        refs = ['alias:' + it['label'] + '#' + name for it in items]
    return {'generator': 'MetalFramework', 'version': [0, 1, 0], 'libraries': libs,
            'pipelines': {'render_pipelines': [], 'compute_pipelines': [{'compute_function': r} for r in refs]}}


def lib_functions(b):
    """metallib 函数表 → {函数名: (HASH 十六进制, 位码模块起点, 长度)}；不是 metallib / 越界 → ValueError。
    头：MTLB、版本与平台字段，偏移 24 起 4 对（u64 偏移、u64 长度）：函数表、公开元数据、私有元数据、位码；函数表 = u32 个数 + 每个函数 u32 长度 + 标签串
    （4 字节标签 + u16 长度 + 值，ENDT 结束）：NAME 名字、HASH 32 字节、OFFT 三个 u64（第三个 = 位码区内偏移）、MDSZ 模块长度"""
    if len(b) < 88 or b[:4] != b'MTLB':
        raise ValueError('不是 metallib')
    flo, _, _, _, _, _, bco, bcs = struct.unpack_from('<8Q', b, 24)
    n = struct.unpack_from('<I', b, flo)[0]; p = flo + 4; out = {}
    for _ in range(n):
        end = p + struct.unpack_from('<I', b, p)[0]; q = p + 4; f = {}
        while q + 4 <= end:
            tag = b[q:q + 4]; q += 4
            if tag == b'ENDT': break
            ln = struct.unpack_from('<H', b, q)[0]; f[tag] = b[q + 2:q + 2 + ln]; q += 2 + ln
        if b'NAME' in f and b'OFFT' in f and b'MDSZ' in f:
            o = struct.unpack_from('<3Q', f[b'OFFT'])[2]; sz = struct.unpack_from('<Q', f[b'MDSZ'])[0]
            if o + sz > bcs or bco + o + sz > len(b):
                raise ValueError('函数位码越界')
            out[f[b'NAME'].rstrip(b'\0').decode('utf-8', 'replace')] = (f.get(b'HASH', b'').hex(), bco + o, sz)
        p = end
    return out



def single_fn_lib(b, fn):
    """从整段 metallib 逐字节切出只含 fn 的单函数库 → bytes；库里没有 fn / 模块 sha256 对不上函数表 HASH / 形状不认得 → ValueError。
    函数表项原样（HASH、名字、类型、版本都不动），只把 OFFT 三个偏移改成 0；公开 / 私有元数据取这个函数那一片，位码模块原样。
    不经 xcrun metallib：12-09 Xcode 27.1 的 metallib（32023.921.6）重包时把模块里的 producer 串改写成自己的版本（直连库是 32023.850.1 出的），
      HASH 随之变了，设备拿原库按 HASH 查归档就不命中；校验不过只能退回整段库，而 metal-tt 对整段库里私有元数据偏移非 0 的函数报
      「cannot find private metadata at offset N」（一款 23 对里只出 2 对）"""
    if len(b) < 88 or b[:4] != b'MTLB':
        raise ValueError('不是 metallib')
    flo, fls, pubo, pubs, prvo, prvs, bco, bcs = struct.unpack_from('<8Q', b, 24)
    if flo != 88 or bco + bcs != len(b) or not flo + fls <= pubo <= prvo <= bco:
        raise ValueError('metallib 区段排布不认得')
    n = struct.unpack_from('<I', b, flo)[0]; p = flo + 4; offs, hit = [], None
    for _ in range(n):
        ln = struct.unpack_from('<I', b, p)[0]; q, end = p + 4, p + ln; f = {}
        while q + 4 <= end:
            tag = b[q:q + 4]; q += 4
            if tag == b'ENDT': break
            tl = struct.unpack_from('<H', b, q)[0]; f[tag] = (q + 2, b[q + 2:q + 2 + tl]); q += 2 + tl
        if b'OFFT' not in f or b'MDSZ' not in f or b'NAME' not in f:
            raise ValueError('函数表项缺 NAME / OFFT / MDSZ')
        o = struct.unpack_from('<3Q', f[b'OFFT'][1]); offs.append(o)
        if f[b'NAME'][1].rstrip(b'\0').decode('utf-8', 'replace') == fn:
            hit = (p, ln, f[b'OFFT'][0], o, struct.unpack_from('<Q', f[b'MDSZ'][1])[0], f.get(b'HASH', (0, b''))[1].hex())
        p = end
    if not hit:
        raise ValueError(f'库里没有函数 {fn}')
    ep, ln, op, (po, qo, mo), sz, h = hit
    mod = b[bco + mo:bco + mo + sz]
    if len(mod) != sz or hashlib.sha256(mod).hexdigest() != h:
        raise ValueError('模块 sha256 与函数表 HASH 不符')
    nxt = lambda i, at, total: min([o[i] for o in offs if o[i] > at] + [total])   # 这个函数那一片元数据到下一个函数的起点（或区段末尾）为止
    pub, prv = b[pubo + po:pubo + nxt(0, po, pubs)], b[prvo + qo:prvo + nxt(1, qo, prvs)]
    entry = bytearray(b[ep:ep + ln]); entry[op - ep:op - ep + 24] = bytes(24)
    fl = struct.pack('<I', 1) + bytes(entry); gap = b[flo + fls:pubo]   # 函数表后到公开元数据前的扩展头结尾（ENDT），原样
    o_pub = flo + len(fl) + len(gap); o_prv = o_pub + len(pub); o_bc = o_prv + len(prv); total = o_bc + len(mod)
    return b[:16] + struct.pack('<Q', total) + struct.pack('<8Q', flo, len(fl), o_pub, len(pub), o_prv, len(prv), o_bc, len(mod)) + fl + gap + pub + prv + mod

def tt_command(plat):
    sdk = 'iphoneos' if plat == 'ios' else 'macosx'
    if os.environ.get('S2A_METAL_TT'):
        return [os.environ['S2A_METAL_TT']], os.environ['S2A_METAL_TT'], 'fake'
    path = str(win_tool('metal-tt')) if WIN and win_tool('metal-tt').is_file() else '' if WIN else \
        subprocess.run(['xcrun', '-sdk', sdk, '-f', 'metal-tt'], capture_output=True, text=True).stdout.strip()
    if WIN and not path:
        raise SystemExit(f'【红】Windows Metal 开发工具里没有 metal-tt.exe（{win_tool("metal-tt")}）')
    if not path:
        raise SystemExit(f'【红】xcrun -sdk {sdk} 找不到 metal-tt（要完整的 Xcode）')
    ver = subprocess.run([path, '-version'], capture_output=True, text=True).stdout.strip().splitlines()
    return [path], path, ver[0] if ver else '?'


def tt_suffix(path):
    if WIN:   # 查询缓存后缀是 macOS DIRHELPER 的事（tools/tt_env.sh），Windows 没有
        return ''
    p = subprocess.run(['bash', '-c', '. "$1" && tt_suffix "$2"', '_', str(REPO / 'tools/tt_env.sh'), path], capture_output=True, text=True)
    if p.returncode or not p.stdout.strip():
        raise SystemExit(p.stderr.strip() or '【红】tt_env：取不到 metal-tt 查询缓存后缀')
    return p.stdout.strip()


def tt_env(ttpath, ttver):
    """metal-tt 子进程的环境。Windows：它起的 applegpu-nt.exe 打不开带非 ASCII 字符的临时目录（12-13 Windows 出包机实测：工作目录是中文照过，TEMP 是中文就报
    「cannot execute air-nt.exe」、一份不出；带空格没事）。出包时 TEMP 跟产物目录或用户名走，带中文 / 全角的换成一个纯英文的临时目录，进程退出时删"""
    if ttver == 'fake':
        return dict(os.environ)
    env = dict(os.environ, DIRHELPER_USER_DIR_SUFFIX=tt_suffix(ttpath))
    if WIN and not tempfile.gettempdir().isascii():
        for base in (os.environ.get('ProgramData'), os.path.join(os.environ.get('SystemRoot') or r'C:\Windows', 'Temp'), os.environ.get('PUBLIC')):
            try: d = tempfile.mkdtemp(prefix='s2a-metal-', dir=base) if base and base.isascii() else None
            except OSError: continue
            if d:
                atexit.register(shutil.rmtree, d, True); env.update(TEMP=d, TMP=d)
                return env
        print('【黄】临时目录带非英文字符，又建不出纯英文的临时目录：随包管线多半编不成', file=sys.stderr)
    return env


# 子进程一律不走 fork（11-20 本机实测：18 路线程池里每对起 3 个子进程——metallib 包库、metal-tt、cp 克隆——fork 要复制整个大进程且持全局锁，
#   同一时刻只能起一个，平均每次 300 ms；一款大作冷编 1200 对 100 秒里 metal-tt 只占线程时间的 36%，同时在跑的 metal-tt 中位 5 个）。
#   posix_spawn 不复制父进程（单独起 12 ms 量级，不互相排队）：工具按绝对路径直接起（不经 xcrun 再转一手），克隆用 clonefile 进程内做。
_TOOLS, _TMU = {}, threading.Lock()


def sdk_tool(sdk, name):
    """xcrun -sdk <sdk> -f <name> 的绝对路径（每个工具只问一次）；找不到退回 ['xcrun', '-sdk', sdk, name]"""
    with _TMU:
        if (sdk, name) not in _TOOLS and WIN:
            _TOOLS[(sdk, name)] = [str(win_tool(name))]
        if (sdk, name) not in _TOOLS:
            p = subprocess.run(['xcrun', '-sdk', sdk, '-f', name], capture_output=True, text=True).stdout.strip()
            _TOOLS[(sdk, name)] = [p] if p else ['xcrun', '-sdk', sdk, name]
        return _TOOLS[(sdk, name)]


def run_tool(argv):
    """跑一个短工具、收输出：argv[0] 是绝对路径时 subprocess 走 posix_spawn（close_fds=False：本进程的描述符缺省都不继承，PEP 446）"""
    return subprocess.run(argv, capture_output=True, close_fds=False)


# 工具级失败：metal-tt 不认这个目标（系统大版本 / 架构），和哪支函数无关（12-12 Windows 出包机实测：Metal 32023.850 对 iOS 27 当场报
#   「Architectures not supported for deployment target 'iOS 27.0': 'applegpu_g18p'」）。原先照旧逐支起 metal-tt、支支同样失败，一款中型游戏白跑 26–45 分钟、什么都不出。
#   撞上一次就置 TOOL_STOP，之后的 run_tt 不再起进程、直接按同一原因返回；按函数的普通失败（编不过、超时）照旧逐支处理。
#   工具不认目标里的某个架构同属此类（12-20 Windows 出包机实测：iOS 27 目标带 applegpu_g19p，metal-tt 报「invalid architecture 'applegpu_g19p'」，2022 对逐对白跑约 3 分钟）
TOOL_LEVEL = ('not supported for deployment target', 'Unsupported deployment target', 'invalid architecture')
TOOL_STOP = threading.Event(); TOOL_WHY = []
FAIL_MU = threading.Lock()


def fail_record(path, what, rc, text):
    """没编成的这一份的完整输出追加进 path（--fail-log，出包阶段给；只落失败的）：读数行和出包日志只留每份最后一行的前 160 字，
    12-24 玩家版出包一对 metal-tt 退出 1、只剩「applegpu-nt command failed」，定不了因。一份一段：「=== 什么：退出 rc」+ 原样输出 + 空行。
    path 为空、或这份根本没起进程（NotRun：工具级停下后，原因只在读数行报一次）→ 不记"""
    if not path or isinstance(text, NotRun):
        return
    body = str(text).rstrip() or '（无输出）'
    with FAIL_MU, open(path, 'a', encoding='utf-8', errors='replace') as f:
        f.write(f'=== {what}：退出 {rc}\n{body}\n\n')


def tool_level(text):
    return any(s in text for s in TOOL_LEVEL)


class NotRun(str):
    """run_tt 没起进程时回的原因（工具级停下之后）：不是这一份自己的输出，失败落盘不逐份重记"""


def run_tt(argv, env, log):
    """跑一次 metal-tt（新会话 = 新进程组，posix_spawn 起、输出直接写 log）；600 秒超时整组杀。→ (退出码, 输出)
    工具级失败（TOOL_LEVEL）撞上过就不再起进程，回 (1, NotRun(那句原话))"""
    if TOOL_STOP.is_set():
        return 1, NotRun(TOOL_WHY[0] if TOOL_WHY else 'metal-tt 不认这个目标')
    rc, text = _run_tt(argv, env, log)
    if rc and tool_level(text) and not TOOL_STOP.is_set():
        TOOL_WHY.append((text.strip().splitlines() or [''])[-1][:200]); TOOL_STOP.set()
    return rc, text


# Windows 绕开 metal-tt 的查询锁（12-14 Windows 出包机实测，32 核）：metal-tt 每跑一次都先查「装了哪些翻译器、各支持什么」，拿一把每用户一份的锁、
#   把 %LOCALAPPDATA%\air-config\default-queries.cache 整份重写（内容不变也写）。单跑 0.9 秒里它占 0.6 秒；并行的全排在这把锁后面，16–32 路每份均摊 0.6–1.0 秒，
#   一款五千多对的大作基础管线要一个多小时，机器却闲着。真正编的是它随后起的 applegpu-nt（每个架构一次）、air-lipo（多架构时）、air-pack（metal-tt -verbose 打印的就是这几条）：
#   直接照样起就互不排队：同一份计算脚本 32 路每份均摊 0.017 秒；真库 150 对 × 4 个架构 4 路 72 秒、16 路 29 秒，剩下的是翻译器真在编。
#   每个目标（脚本种类、平台版本、架构）头一份两种都出、内容相同（tt_core）才对其余的直调；工具包布局不认得、内容对不上就照旧走 metal-tt。直调没成的那一份也交回 metal-tt，报错是它的原话
_DIRECT, _DMU = {}, threading.Lock()   # 目标 → 翻译器所在目录，None = 不直调
DIRECT_MISS = []   # 直调没成、退回 metal-tt 的原因（每次一条）：退回原先不打日志，12-20 查 Windows 出包变慢时只能看进程猜走的哪条路


def direct_line(what):
    """直调退回读数（进出包日志）：没退回过 → []"""
    if not DIRECT_MISS: return []
    return [f'【黄】{what}直调翻译器 {len(DIRECT_MISS)} 次没成、退回 metal-tt（首个原因：{DIRECT_MISS[0]}）']


def nt_dir(tt):
    """<工具包>/bin/metal-tt.exe 是外壳 → 真工具所在的 <工具包>/metal/<版本>/bin；认不出来 → None"""
    ds = [p.parent for p in Path(tt).parent.parent.glob('metal/*/bin/applegpu-nt.exe')]
    return ds[0] if len(ds) == 1 and all((ds[0] / f'{n}.exe').is_file() for n in ('air-lipo', 'air-pack')) else None


def tt_target(argv):
    """metal-tt 命令行 → (架构表, 平台, 版本, 脚本, 输出)"""
    archs = tuple(argv[i + 1] for i, x in enumerate(argv) if x == '-arch')
    i = next(i for i, x in enumerate(argv) if x.endswith('-version-min'))
    return archs, argv[i][1:-len('-version-min')], argv[i + 1], argv[i + 2], argv[argv.index('-o') + 1]


def nt_direct(d, argv, env, log, out):
    """照 metal-tt 的步骤直接起翻译器与打包器，结果写 out（log 同目录下的文件名）→ 成没成"""
    archs, plat, ver, script, _ = tt_target(win_args(argv, log.parent))
    work, parts = log.parent, [f'{log.stem}.nt{i}' for i in range(len(archs))]
    cmds = [['applegpu-nt', '-arch', x, '-platform_version', plat, ver, ver, '-sysroot', '\\', '-N', script, '-o', p] for x, p in zip(archs, parts)]
    if len(parts) > 1:
        cmds.append(['air-lipo', '-create', *parts, '-output', f'{log.stem}.fat'])
    whole = f'{log.stem}.fat' if len(parts) > 1 else parts[0]
    cmds.append(['air-pack', whole] + [x for k in ('metallibs', 'descriptors', 'reflections', 'sources') for x in (f'-pack-{k}', 'internal')] + ['-o', out])
    try:
        for c in cmds:
            rc = subprocess.run([str(d / f'{c[0]}.exe'), *c[1:]], env=env, cwd=work, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=TT_TIMEOUT).returncode
            if rc:
                DIRECT_MISS.append(f'{c[0]} 退出 {rc}'); return False
        if (work / out).is_file() and (work / out).stat().st_size > 0:
            return True
        DIRECT_MISS.append(f'{c[0]} 没出产物'); return False
    except (OSError, subprocess.TimeoutExpired) as e:
        DIRECT_MISS.append(f'{c[0]} {type(e).__name__}: {e}'[:200]); return False
    finally:
        for p in {*parts, whole}: (work / p).unlink(missing_ok=True)


def tt_core(b):
    """归档去掉每跑一次都变的部分再比：带特化函数时翻译器写进随机临时名 specialize-xxxxxx.metallib 和由它算出的 UUID，目录表又按 UUID 排序、条目先后跟着变；
    metal-tt 自己连出两遍也这样不同（12-14 实测 9 份里 8 份）。抹掉名字和 UUID，再按 8 字节字不计次序地比：代码差一个字节仍是不同"""
    for u in set(re.findall(rb'(?:UUID\x10\0|\x1b\0\0\0\x18\0\0\0)(.{16})', b, re.S)): b = b.replace(u, bytes(16))
    b = re.sub(rb'specialize-[0-9a-f]{6}\.metallib', b'specialize-xxxxxx.metallib', b)
    return sorted(b[i:i + 8] for i in range(0, len(b), 8))


def win_tt(argv, env, log):
    """Windows 上出一份：先直调，没成 / 不能直调就 metal-tt。→ (退出码, 输出)"""
    out = Path(tt_target(argv)[4]); key = (*tt_target(argv)[:3], Path(tt_target(argv)[3]).suffix)
    with _DMU:
        if key not in _DIRECT:
            rc, text = win_run(argv, env, log)
            if rc == 0:
                d, probe = nt_dir(argv[0]), log.with_suffix('.probe')
                same = bool(d) and nt_direct(d, argv, env, log, probe.name) and tt_core(probe.read_bytes()) == tt_core(out.read_bytes())
                if not d: DIRECT_MISS.append('工具包布局认不出（metal/<版本>/bin 下要恰有一份 applegpu-nt / air-lipo / air-pack）')
                elif not same and probe.is_file(): DIRECT_MISS.append('直调产物与 metal-tt 的内容对不上')
                probe.unlink(missing_ok=True); _DIRECT[key] = d if same else None
            return rc, text
    if _DIRECT[key] and nt_direct(_DIRECT[key], argv, env, log, out.name):
        return 0, ''
    return win_run(argv, env, log)


def win_run(argv, env, log):
    """起一次 metal-tt.exe：普通子进程，超时杀它（它自己起的 applegpu-nt / air-nt 随它退出）；脚本、输出、日志都在同一个临时目录，按相对路径给（win_args；12-13 游戏名带空格时一对都没编成）"""
    with open(log, 'wb') as f:
        try:
            rc = subprocess.run(win_args(argv, log.parent), env=env, cwd=log.parent, stdout=f, stderr=subprocess.STDOUT, timeout=TT_TIMEOUT).returncode
        except subprocess.TimeoutExpired:
            rc = 124
    text = log.read_bytes().decode('utf-8', 'replace')
    if rc == 124:
        text += f'\ncs_pipelines: metal-tt ran past {TT_TIMEOUT} s, killed'; log.write_text(text)
    return rc, text


def _run_tt(argv, env, log):
    _PEAK.mb = None
    if WIN:   # Windows 量不到子进程树峰值：只按估值放行，不回写
        return win_tt(argv, env, log)
    fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    proc = None
    try:
        if LINUX:   # Linux 随包 Python（python-build-standalone，按旧 glibc 编）的 posix_spawn 不带 setsid（NotImplementedError）；CPython 在 Linux 上
            #   subprocess 走 vfork + exec，同样不复制父进程。新会话同 setsid，超时照旧整组杀
            proc = subprocess.Popen(argv, env=env, stdout=fd, stderr=fd, start_new_session=True)
            pid = proc.pid   # 下面照样 wait4 收它（要资源用量），收完把退出码交回 Popen，它不再自己收
        else:
            pid = os.posix_spawnp(argv[0], argv, env, setsid=True, file_actions=[(os.POSIX_SPAWN_DUP2, fd, 1), (os.POSIX_SPAWN_DUP2, fd, 2)])
    finally:
        os.close(fd)
    late = []

    def kill():
        # 进程组信号唯一入口 tools/safe_killpg.sh（tests/killpg_lint_test.sh 守）；字样 = 本次 metal-tt 的脚本路径（组长命令行里必有，组号被复用时对不上、不杀）
        late.append(1)
        subprocess.run(['bash', '-c', 'source "$1"; safe_killpg KILL "$2" "$3"', '_', str(ROOT / 'tools/safe_killpg.sh'), str(pid), str(argv[-3])],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    tm = threading.Timer(TT_TIMEOUT, kill); tm.daemon = True; tm.start()
    try:
        _, st, ru = os.wait4(pid, 0)   # 资源用量里的峰值常驻 = 它和它已收掉的子孙里最大的那个（真正吃内存的是孙进程 applegpu-nt；macOS 单位字节、Linux KB）
        rc = os.waitstatus_to_exitcode(st)
        if proc: proc.returncode = rc
        # 只信正常退出的：被信号杀的（超时整组 KILL、崩溃）来不及收子进程，峰值只剩它自己几 MB，不是这一份的真实用量 → 记「量不到」
        #   （12-18 一款大型 3D 游戏 13 对大片元：applegpu-nt 4.3 GB 编满 600 秒被杀，wait4 只报 3 MB）
        _PEAK.mb = ru.ru_maxrss / (1024 if LINUX else 1048576) if os.WIFEXITED(st) else None
    finally:
        tm.cancel()
    text = log.read_bytes().decode('utf-8', 'replace')
    if late:
        text += f'\ncs_pipelines: metal-tt ran past {TT_TIMEOUT} s, process group killed'; rc = 124
        log.write_text(text)
    return rc, text


# ---- 按内存放行（12-18） ----
# 为什么：一款大型 3D 游戏 Mac 出包，拉取基础管线这一段进程树足迹到 16.9 GB 被看守停掉。吃内存的是 metal-tt 起的苹果 GPU 后端编译器 applegpu-nt：
#   5348 对里 13 对片元是 0.52–0.87 MB 位码的大函数，单份 2.2–3.9 GB；普通对单份 99–134 MB（Mac 实机实测：wait4 子树峰值常驻 / 进程足迹）。
#   原先路数按核数开（stage_direct_cpso.sh 当时量的是 metal-tt 自己约 4 MB，没量到子进程），十几份大的又在出包顺序里挨着，同时开编就爆；
#   8–16 GB 内存的 Mac 照样会换页或被杀。
# 估值 = max(底数, 系数 × 位码 MB)（MB），口径同回写用的 wait4 峰值常驻：小函数按底数，大函数按系数。实测：普通对 99–134 MB → 底数 160；
#   大对片元 0.88 MB 位码 applegpu-nt 常驻 4.3–4.47 GB 还在涨（编满 600 秒被杀）→ 约 5 GB/MB，系数取 5632 留余量。
#   估值偏大只会少放几份（变慢），偏小才可能超；每份编完拿 wait4 的峰值比估值，超了就把对应那一项抬到实测（估值由底数定的抬底数，由系数定的抬系数），
#   当场生效，有 --cache 就回写 <缓存>/mem_fit.json（只抬不降，下次开局读进来），并打一行黄给出包日志。计算管线（cs）没单独标定过，起步值同上、靠回写校准。
# 放行规则（同 dsh/batch/Admit.cs）：没有在编的一定放行（一份再大也要编完，单份超预算就独占）；有在编时，排在最前的等待者放得下才放行，
#   别的等待者插队要给最前那个留够它的估值（不让小的把大的饿死）。
# 预算：S2A_PSO_MEM_MB 给了就用它（验收 / 门禁按固定预算）；否则开工时本机可用内存（pool_workers.available_mb）减 1 GB 余量，至少 1 GB，读不到按 4 GB。
FIT = {'base': (160.0, 5632.0), 'cs': (160.0, 5632.0)}   # 种类 → (底数 MB, 系数 MB 每 MB 位码)
_PEAK = threading.local()   # 本线程上一次 _run_tt 的子树峰值常驻（MB）；None = 量不到（Windows）


def tt_timed_out(cf):
    """缓存条目 cf 同键上次编满上限被杀、且当时的上限不比现在短 → True（这次不再编）；没给缓存 / 没标记 / 读不了 → False"""
    if not cf: return False
    try: return int(cf.with_suffix('.t').read_text()) >= TT_TIMEOUT
    except (OSError, ValueError): return False


def mark_timeout(cf):
    """cf 同键这次编满上限被杀：写 <键>.t，内容是这次的上限秒数（原子换入）；没给缓存不记"""
    if not cf: return
    t = cf.with_suffix('.t'); t.parent.mkdir(parents=True, exist_ok=True)
    tmp = t.with_name(f'{t.name}.tmp{os.getpid()}.{threading.get_ident()}'); tmp.write_text(str(TT_TIMEOUT)); os.replace(tmp, t)


def mem_budget_mb():
    try:
        v = int(os.environ.get('S2A_PSO_MEM_MB') or 0)
    except ValueError:
        v = 0
    if v > 0:
        return v
    av = available_mb()
    return 4096 if av is None else max(1024, av - 1024)


class MemGate:
    def __init__(self, kind, cache=None, budget=None):
        self.kind, self.path = kind, (Path(cache) / 'mem_fit.json' if cache else None)
        self.floor, self.k = FIT[kind]
        f = self._load()
        self.floor, self.k = max(self.floor, f.get('floor', 0)), max(self.k, f.get('k', 0))
        self.fit0 = (self.floor, self.k)
        self.budget = float(budget if budget is not None else mem_budget_mb())
        self.cv = threading.Condition(); self.used = 0.0; self.live = 0; self.queue = []
        self.most, self.over = 0.0, []   # 同时在编估值之和的最高值；实测超估值的份（实测 MB、估值 MB、位码字节）

    def _load(self):
        try:
            f = json.loads(self.path.read_text(encoding='utf-8')).get(self.kind) or {}
            return {k: float(f[k]) for k in ('floor', 'k') if k in f}
        except (AttributeError, OSError, ValueError, TypeError):
            return {}

    def est(self, nbytes):
        return max(self.floor, self.k * nbytes / 1048576)

    def _ok(self, me, e):
        """按排队先后放行：排在前面、此刻放得下的先开编；放不下的给它留出位置（取前面最大的一份，封顶预算），后面的只能在留位之外开编。
        只给排头留位时，排头是小份、第二位是大份，后面的小份会越过大份（负载高时几份同时编完尤甚），大份被拖到很后面"""
        if not self.live:
            return self.queue[0] is me
        res = 0.0
        for x in self.queue:
            if x is me:
                return self.used + e + res <= self.budget
            if self.used + x[0] + res <= self.budget:
                return False   # 前面有放得下的：它先开编，开完 notify_all 再轮到这里
            res = max(res, min(x[0], self.budget))
        return False

    def run(self, nbytes, fn):
        """估值放得下才调 fn()（里面跑 metal-tt）；编完按本线程量到的峰值校估值"""
        me = [self.est(nbytes)]; e = me[0]
        with self.cv:
            self.queue.append(me)
            while not self._ok(me, e):
                self.cv.wait()
            del self.queue[next(i for i, x in enumerate(self.queue) if x is me)]   # 按身份删：两份估值相同的等待者值也相同
            self.used += e; self.live += 1; self.most = max(self.most, self.used); self.cv.notify_all()
        _PEAK.mb = None
        try:
            return fn()
        finally:
            peak = getattr(_PEAK, 'mb', None)
            with self.cv:
                self.used -= e; self.live -= 1
                if peak and peak > e:
                    self._learn(nbytes, peak, e)
                self.cv.notify_all()

    def _learn(self, nbytes, peak, e):
        self.over.append((peak, e, nbytes))
        mb = nbytes / 1048576
        if self.k * mb <= self.floor or not mb:
            self.floor = max(self.floor, peak)
        else:
            self.k = max(self.k, peak / mb)
        if not self.path:
            return
        try:   # 读合并只抬不降、临时文件改名：同一缓存别的出包同时写也不丢别人的那一项
            self.path.parent.mkdir(parents=True, exist_ok=True)
            try:
                d = json.loads(self.path.read_text(encoding='utf-8'))
            except (OSError, ValueError):
                d = {}
            if not isinstance(d, dict): d = {}
            o = d.get(self.kind) if isinstance(d.get(self.kind), dict) else {}
            d[self.kind] = {'floor': max(self.floor, float(o.get('floor', 0))), 'k': max(self.k, float(o.get('k', 0)))}
            tmp = self.path.with_name(f'{self.path.name}.{os.getpid()}.{threading.get_ident()}')
            tmp.write_text(json.dumps(d, ensure_ascii=False), encoding='utf-8'); os.replace(tmp, self.path)
        except OSError:
            pass

    def line(self, what):
        """汇总：放行读数一行，估值偏低时再一行黄（进出包日志）"""
        out = [f'{what}按内存放行：预算 {self.budget:.0f} MB、同时在编估值最高 {self.most:.0f} MB；估值 = max({self.floor:.0f} MB, {self.k:.0f} MB × 位码 MB)']
        if self.over:
            p, e, b = max(self.over)
            out.append(f'【黄】{what}有 {len(self.over)} 份实测内存超过估值（最多实测 {p:.0f} MB / 估 {e:.0f} MB，位码 {b} 字节）：底数 {self.fit0[0]:.0f} → {self.floor:.0f} MB、'
                       f'系数 {self.fit0[1]:.0f} → {self.k:.0f}' + (f'，已回写 {self.path}' if self.path else '（没给 --cache，只本次生效）'))
        return out


_LIBC = []


def _clonefile(src, dst):
    if WIN:
        return False
    if not _LIBC:
        import ctypes
        try:
            f = ctypes.CDLL(None, use_errno=True).clonefile; f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]; f.restype = ctypes.c_int
        except (AttributeError, OSError):
            f = None
        _LIBC.append(f)
    return bool(_LIBC[0]) and _LIBC[0](os.fsencode(src), os.fsencode(dst), 0) == 0


def put_same(tmp, dst):
    """临时件改名到 dst；只给「目标名定死了内容」的地方用（名字是内容哈希 / 缓存键）。Windows 上目标正被别的线程或 metal-tt 读着就不许覆盖（WinError 5 / 32）：
    目标已在 = 同一份内容先到了，删掉自己的临时件、用现成的（12-13：两条线程同切一个函数，整步基础管线作废、包里一份都没有）。目标不在照抛"""
    try:
        os.replace(tmp, dst)
    except PermissionError:
        if not dst.is_file(): raise
        tmp.unlink(missing_ok=True)


def clone(src, dst, put=os.replace):
    # 临时件名带进程号 + 线程号：base_pipelines / 本工具用线程池并发出管线，两路碰上同一缓存键时同写一个目标；只带进程号时同进程两条线程共用一个临时件，
    #   先改名的一条把它挪走，后一条 os.replace 报 FileNotFoundError，整阶段软失败、包里一份管线都没有（Ori 2 出包实例）。各写各的临时件，改名原子，后到的覆盖先到的、内容相同
    tmp = dst.with_name(dst.name + f'.{os.getpid()}.{threading.get_ident()}.tmp')
    if not _clonefile(src, tmp):   # APFS 克隆（进程内 clonefile，不起 cp 子进程）；别的文件系统 / 没有这个调用退回普通拷贝
        shutil.copyfile(src, tmp)
    put(tmp, dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('direct', type=Path); ap.add_argument('out', type=Path)
    ap.add_argument('--plat', choices=('ios', 'macos'), required=True); ap.add_argument('--os', type=int, required=True)
    ap.add_argument('--arch', action='append', required=True); ap.add_argument('--cache', type=Path)
    ap.add_argument('-j', type=int, default=cores())
    ap.add_argument('--fail-log', type=Path, help='没编成的每支完整输出追加进这个文件（出包阶段写在产物根、不进包；诊断包和完成页带上）')
    a = ap.parse_args()
    archs = sorted(set(a.arch))
    lib = container(a.direct)
    keys, nolib = compute_keys(a.direct, lib)
    argv0, ttpath, ttver = tt_command(a.plat)
    env = tt_env(ttpath, ttver)
    a.out.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='cs_pipelines.', dir=a.out.parent))
    try:
        # 每支：函数名、它在段里的位码模块（能取出且 sha256 = 函数表 HASH 才算），取不出的整段按内容去重写一次
        jobs, segs, fntab, modes = [], {}, {}, {}
        for k in keys:
            data = lib.read(int(k, 16), 0)
            sh = hashlib.sha256(data).hexdigest()
            j = json.loads(lib.read(int(k, 16), 1)); fn = (j.get('fn_prefix') or '') + j['entry']
            if sh not in fntab:
                try: fntab[sh] = lib_functions(data)
                except (ValueError, struct.error): fntab[sh] = {}
                try: modes[sh] = {name: compute_mode(v) for name, v in function_constant_tags(data).items()}
                except (KeyError, ValueError, struct.error): modes[sh] = {}   # 未知库格式仍交原来的脚本尝试
            mode = modes[sh].get(fn, 0)
            h, o, sz = fntab[sh].get(fn, ('', 0, 0))
            mod = data[o:o + sz] if sz else b''
            if mod and hashlib.sha256(mod).hexdigest() == h:
                jobs.append((k, 'm' + h, fn, mod, mode))
            else:
                if sh not in segs: segs[sh] = work / f'{sh}.metallib'; segs[sh].write_bytes(data)
                jobs.append((k, 's' + sh, fn, None, mode))
        tv = ['-arch'] * (2 * len(archs)); tv[1::2] = archs
        flag = f'-{a.plat}-version-min'
        stat, mu = {'hit': 0, 'built': 0, 'whole': 0, 'fail': [], 'skip': []}, threading.Lock()
        gate = MemGate('cs', a.cache)
        nb = lambda job: len(job[3]) if job[3] else lib.records[int(job[0], 16), 0][2]   # 交给 metal-tt 的位码：单函数模块，取不出就整段
        jobs.sort(key=lambda job: gate.est(nb(job)))   # 小的先编、大的排后：大的扎堆时按预算错开，小的不被它们挡住

        def note(k, v):
            with mu:
                if k in ('fail', 'skip'): stat[k].append(v)
                else: stat[k] += 1

        def single(k, fn, h):
            """单函数库：从库段逐字节切出（single_fn_lib，不经 metallib 重包），核切出的函数表里同名函数 HASH 不变；不成返回 None"""
            ml = work / f'{h}.metallib'
            if ml.is_file(): return ml
            try:
                b = single_fn_lib(lib.read(int(k, 16), 0), fn)
                if lib_functions(b).get(fn, ('',))[0] != h: return None
            except (ValueError, struct.error):
                return None
            tmp = work / f'{h}.{threading.get_ident()}.metallib'; tmp.write_bytes(b); put_same(tmp, ml); return ml

        def one(job):
            k, ident, fn, mod, mode = job
            dst = a.out / f'{ckey(k)}.metalarchive'
            ck = hashlib.sha256('\n'.join([FORMAT, ident, fn, str(mode), a.plat, str(a.os), ' '.join(archs), ttver]).encode()).hexdigest()
            cf = a.cache / ck[:2] / f'{ck}.e' if a.cache else None
            if cf and cf.is_file() and cf.stat().st_size:
                clone(cf, dst); os.utime(cf); note('hit', 1); return
            libf = single(k, fn, ident[1:]) if mod else None
            if not libf:   # 取不出单函数模块：按整段出（照样命中，归档背整段）
                sh = hashlib.sha256(lib.read(int(k, 16), 0)).hexdigest()
                with mu:
                    if sh not in segs: segs[sh] = work / f'{sh}.metallib'; segs[sh].write_bytes(lib.read(int(k, 16), 0))
                libf = segs[sh]; note('whole', 1)
                ck = hashlib.sha256('\n'.join([FORMAT, 's' + sh, fn, str(mode), a.plat, str(a.os), ' '.join(archs), ttver]).encode()).hexdigest()
                cf = a.cache / ck[:2] / f'{ck}.e' if a.cache else None
            if tt_timed_out(cf):
                os.utime(cf.with_suffix('.t')); note('skip', k); return
            script = work / f'{k}.mtlp-json'
            script.write_text(json.dumps(compute_script(libf.name if WIN else str(libf), fn, mode)))
            tmp = work / f'{k}.bin'
            for n in range(6):
                rc, text = gate.run(libf.stat().st_size, lambda: run_tt(argv0 + tv + [flag, f'{a.os}.0', str(script), '-o', str(tmp)], env, work / f'{k}.log'))
                if rc == 0 or n == 5 or 'No available translator' not in text: break
                time.sleep(0.2 * (n + 1) + random.random() * 0.2)
            if rc == 124: mark_timeout(cf)
            if rc or not tmp.is_file() or not tmp.stat().st_size:
                fail_record(a.fail_log, f'计算管线 {k}（{a.plat} {a.os}.0，{" ".join(archs)}；metal-tt）', rc, text)
                note('fail', (k, rc, text.strip().splitlines()[-1][:160] if text.strip() else '无输出')); return
            if cf:
                cf.parent.mkdir(parents=True, exist_ok=True); clone(tmp, cf, put_same)
            os.replace(tmp, dst); note('built', 1)

        tk = Ticker('直连库·计算管线', len(jobs))
        with ThreadPoolExecutor(max(1, a.j)) as ex:
            for f in as_completed([ex.submit(one, job) for job in jobs]): f.result(); tk.step()   # 按完成先后计：一支编得久，计数不停在它前面
    finally:
        shutil.rmtree(work, ignore_errors=True)
    files = [a.out / f'{ckey(k)}.metalarchive' for k in keys]
    size = sum(p.stat().st_size for p in files if p.is_file())
    ok = len(keys) - len(stat['fail']) - len(stat['skip'])
    if TOOL_STOP.is_set():   # 工具级：只报一句，不逐支列
        print(f'【黄】计算管线这一步停了：这台的 Metal 工具出不了 {a.plat} {a.os}.0 这个目标（{TOOL_WHY[0] if TOOL_WHY else "?"}），其余 {len(stat["fail"]) - 1} 支没再试', file=sys.stderr)
    for x in gate.line('计算管线') + direct_line('计算管线'):
        print(x, file=sys.stderr if x.startswith('【黄】') else sys.stdout)
    if stat['skip']:
        print(f'【黄】计算管线 {len(stat["skip"])} 支同输入、同工具版本上次编满 {TT_TIMEOUT} 秒被杀，这次不再编（不随包，设备上首遇现编）：{" ".join(sorted(stat["skip"])[:8])}', file=sys.stderr)
    for k, rc, why in ([] if TOOL_STOP.is_set() else stat['fail'][:8]):
        print(f'【黄】计算管线 {k} 没编成（metal-tt 退出 {rc}）：{why}', file=sys.stderr)
    print(f'计算管线归档：计算着色器 {len(keys)} 支（表里有、库里缺 {nolib} 支不算），出 {ok} 支（缓存命中 {stat["hit"]}、现编 {stat["built"]}，其中按整段库出 {stat["whole"]}）、'
          f'失败 {len(stat["fail"])} 支' + (f'、上次超时跳过 {len(stat["skip"])} 支' if stat['skip'] else '') + '；' f'{a.plat} {a.os}.0 × {len(archs)} 个架构（{" ".join(archs)}）；共 {size} 字节，每支 {size // ok if ok else 0} 字节')
    return 3 if stat['fail'] or stat['skip'] else 0


if __name__ == '__main__':
    sys.exit(main())
