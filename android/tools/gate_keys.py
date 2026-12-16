#!/usr/bin/env python3
"""安卓门禁子项键：android/test.sh 的每个 s2a_gate_step 归一个键，门禁把 9 个键拆成 9 个子步并行跑。
在仓库根跑：
  python3 android/tools/gate_keys.py keys    → 9 个键，一行一个
  python3 android/tools/gate_keys.py plan    → test.sh 行号<TAB>键<TAB>步（静态枚举）
  python3 android/tools/gate_keys.py check   → 自检：每步恰好一个键、没有陈旧规则、生产 / 消费 $out 产物同键、9 键都有步
  python3 android/tools/gate_keys.py inputs  → 每键一行「键<TAB>输入…」（gate.sh GATE_HOOK_LIST=inputs 交门禁算各子步的键）
运行时归键在 android/tools/gate_step.sh（s2a_gate_key_of），与这里的 key_of 同一口径，单测逐步核两边一致。
各键的输入不分开声明，都是整个钩子路由（android/gate.sh「# 门禁路由：」）：11-26 Linux 门禁机按文件访问时间实测各键读到的仓库文件，
  文本闭包要补齐 test.sh 步外代码、host_link 按通配补链、cmake 路径模板、MSBuild 自动读的根配置等才不漏，补齐后公共前置的闭包
  已覆盖 android/ 1649 个文件中的 1635 个——不漏的声明下任何 android/ 改动都是 9 键全跑，按键挑输入省不下东西，只增加漏跑风险。
  例外 DEPS_KEYS（12-12，replay）：子步全是纯宿主 C 的变异测试 / 回放核心测试，不读 $out、不碰 cmake / MSBuild；近 48 小时 138 笔
  触发它的合入里只有 43 笔碰到它编的源。声明只写「子步脚本 + 钩子脚手架（test.sh / gate.sh 及其 source / bash 调的脚本）」，由这里从脚本解析出来；
  C 依赖由 android/tools/ccdeps 包装在编译时写 .d、Python 读的文件由门禁实读采到，门禁「实读补学」并进键（按钩子脚本版本只增不减；
  加了新依赖的那笔必然改到已在键里的文件、先触发一跑、跑完即学进），不手抄名单。"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
TABLE = os.path.join(HERE, 'gate_keys.tsv')
TEST_SH = 'android/test.sh'
KEYS = ('shader-withdraw', 'shader-modes', 'shader-misc', 'dq', 'runtime-host', 'runtime-core', 'replay', 'link-compiler', 'app')


def load_table(path=TABLE):
    rules = []
    for n, l in enumerate(open(path, encoding='utf-8'), 1):
        l = l.rstrip('\n')
        if not l.strip() or l.startswith('#'): continue
        a = l.split('\t')
        if a[0] == 'rule' and len(a) == 3 and a[1] in KEYS and a[2]: rules.append((a[1], a[2], n))
        else: sys.exit(f'【红】gate_keys.tsv:{n} 认不得：{l!r}（rule<TAB>键<TAB>片段；键只认 {" ".join(KEYS)}）')
    return rules


def _open_quote(s):
    """s 末尾是否还在引号里（单引号里不认转义、双引号里认 \\）"""
    q, i = None, 0
    while i < len(s):
        c = s[i]
        if q is None:
            if c == '#' and (i == 0 or s[i - 1].isspace()): return False   # 行内注释
            if c == '\\': i += 2; continue
            if c in '"\'': q = c
        elif q == '"' and c == '\\': i += 2; continue
        elif c == q: q = None
        i += 1
    return q is not None


def steps(path=TEST_SH):
    return [(ln, c) for ln, c, _ in steps_plat(path)]


_PLAT_IF = re.compile(r'^if \[ "\$\(uname -s\)" = (Linux|Darwin) \]; then$')


def steps_plat(path=TEST_SH):
    """test.sh 里静态写出的每个 s2a_gate_step：(行号, 归一化命令)。续行与跨行引号拼起来、整行注释与 here 文档正文跳过、引号去掉、
    $android_dir/ → android/、$repo_dir/ → 仓库根相对；与 gate_step.sh 运行时的归一化（绝对仓库根前缀去掉、$out 写回字面）对得上"""
    L = open(path, encoding='utf-8').read().split('\n')
    out, buf, start, heredoc = [], '', 0, None
    stack = []   # 每层 if：所在平台（Linux / Darwin；不是平台判断的 if 继承外层）；if 里出现 else / elif → 那层平台不定（None，两边都算）
    for i, l in enumerate(L, 1):
        if heredoc is not None:
            if l.strip() == heredoc: heredoc = None
            continue
        if not buf: start = i
        buf = (buf + ' ' + l.strip()) if buf else l
        if buf.endswith('\\'): buf = buf[:-1]; continue
        if _open_quote(buf): continue   # 引号跨行（bash -c '…多行…'）：接着拼
        s = buf.strip(); buf = ''
        if s.startswith('#'): continue
        plat = stack[-1] if stack else None
        mp = _PLAT_IF.match(s)
        if mp: stack.append(mp.group(1)); continue
        if re.match(r'^if\b.*;\s*then$', s): stack.append(plat); continue
        if s == 'else' or s.startswith('elif '):
            if stack: stack[-1] = None
            continue
        if s == 'fi':
            if stack: stack.pop()
            continue
        plat = stack[-1] if stack else None
        m = re.search(r"<<-?\s*['\"]?(\w+)['\"]?", s)
        if m: heredoc = m.group(1)
        for m in re.finditer(r's2a_gate_step\s+(.*)', s):
            t = m.group(1).replace('"', '').replace("'", '')
            t = re.sub(r'\$\{?android_dir\}?/', 'android/', t)
            t = re.sub(r'\$\{?repo_dir\}?/', '', t)
            t = re.sub(r'\s*;;\s*$', '', t)
            out.append((start, ' '.join(t.split()), plat))
    return out


DEPS_KEYS = ('replay',)
SCAFFOLD = ('android/gate.sh', 'android/test.sh', 'android/tools/gate_step.sh', 'android/tools/gate_keys.py', 'android/tools/gate_keys.tsv',
            'android/tools/ccdeps/cc', 'android/tools/ccdeps/clang', 'android/tools/ccdeps/gcc')
_SRC = re.compile(r'(?:^|[\s;&|(])(?:source|\.|bash)\s+"?((?:\$\{?(?:android_dir|repo_dir)\}?/|android/|tools/)[^"\s;)|&]+)')


def sh_closure(paths):
    """脚本闭包：.sh 里 source / . / bash 调的仓库内脚本（$android_dir/ → android/、$repo_dir/ → 根），递归；只留存在的文件。
    钩子脚手架（test.sh / gate.sh / gate_step.sh）里 s2a_gate_step 那几行是各键的步、不跟（只跟它自己 source 的与步外 bash 调的，如 jdk17.sh）"""
    out, todo = set(), list(paths)
    while todo:
        f = todo.pop()
        if f in out or not os.path.isfile(f): continue
        out.add(f)
        if f.endswith('.sh'):
            text = open(f, encoding='utf-8', errors='replace').read()
            if f in SCAFFOLD: text = '\n'.join(l for l in text.split('\n') if 's2a_gate_step' not in l)
            for m in _SRC.finditer(text):
                t = re.sub(r'\$\{?android_dir\}?/', 'android/', m.group(1)); t = re.sub(r'\$\{?repo_dir\}?/', '', t)
                todo.append(t)
    return out


def key_inputs(key, rules=None):
    """DEPS_KEYS 里的键：该键各步命令里的 .py / .sh 脚本 + 钩子脚手架，连同它们 source / bash 调的脚本（sh_closure）→ 排好序的路径表；
    别的键 → None（用整个钩子路由）"""
    if key not in DEPS_KEYS: return None
    rules = rules or load_table()
    scripts = [t for _, c, _ in steps_plat() if key_of(c, rules)[0] == key for t in c.split() if t.endswith(('.py', '.sh'))]
    # 子步脚本里以字面量写出、仓库里存在的文件（编出来的测试程序读的表，如 docs/直连_Vulkan回放接线表.tsv：不经 Python、不经编译器，实读采不到）
    lit = {m for f in scripts if os.path.isfile(f) for m in re.findall(r"""['"]([\w./+\u4e00-\u9fff-]+\.\w+)['"]""", open(f, encoding='utf-8', errors='replace').read())
           if '/' in m and os.path.isfile(m)}
    return sorted(sh_closure([*SCAFFOLD, *scripts]) | lit)


def route():
    """android/gate.sh 全部「# 门禁路由：」行拼起来（同 gate.sh 原先 sed | tr）"""
    return ' '.join(l[len('# 门禁路由：'):].strip() for l in open('android/gate.sh', encoding='utf-8') if l.startswith('# 门禁路由：'))


def key_of(cmd, rules):
    for k, frag, n in rules:
        if frag in cmd: return k, n
    return None, None


PROD = re.compile(r'(?:-o|-d|--out|-B|mkdir -p)\s+(\$out/[\w.-]+)')
USE = re.compile(r'\$out/[\w.-]+')


def check(tsv=TABLE, test_sh=TEST_SH):
    rules = load_table(tsv)
    bad, used, keyed = [], set(), []
    st = steps(test_sh)
    for ln, cmd in st:
        k, n = key_of(cmd, rules)
        if not k: bad.append(f'test.sh:{ln} 没有规则中：{cmd[:120]}')
        else: used.add(n); keyed.append((ln, k, cmd))
    for k, frag, n in rules:
        if n not in used: bad.append(f'gate_keys.tsv:{n} 规则「{frag}」（{k}）一步都没中')   # 被更前面的规则全吃掉也算
    have = {k for _, k, _ in keyed}
    bad += [f'键 {k} 没有任何步' for k in KEYS if k not in have]
    prod = {}
    for ln, k, cmd in keyed:
        for m in PROD.finditer(cmd): prod.setdefault(m.group(1), set()).add(k)
    for ln, k, cmd in keyed:
        for u in set(USE.findall(cmd)):
            u2 = u
            while u2 not in prod and '-' in u2: u2 = u2.rsplit('-', 1)[0]   # $out/gs-path-test-debug ← -o $out/gs-path-test-debug 一类
            pk = prod.get(u) or prod.get(u2)
            if pk and k not in pk:
                bad.append(f'test.sh:{ln}（{k}）用到 {u}，生产它的步在 {"/".join(sorted(pk))}：只跑 {k} 时前置产物缺')
    return st, keyed, bad


def main_keys():
    import platform as _pf
    rules = load_table()
    have = {key_of(c, rules)[0] for _, c, pl in steps_plat() if pl is None or pl == _pf.system()}
    return [k for k in KEYS if k in have]


def main(argv):
    cmd = argv[0] if argv else ''
    if cmd == 'keys':
        # 缺省只列本平台至少有一步的键（12-03：dq 键唯一一步在 Linux 块里，macOS 门禁按全 9 键拆子步，dq 子步 0 步判红）；
        #   --platform Linux|Darwin 指定平台；--all 列全部（认键校验用：认得但本平台没步的键照样认得）
        if argv[1:] == ['--all']:
            print('\n'.join(KEYS)); return 0
        import platform as _pf
        want = argv[2] if len(argv) == 3 and argv[1] == '--platform' else _pf.system()
        rules = load_table()
        have = {key_of(c, rules)[0] for _, c, pl in steps_plat() if pl is None or pl == want}
        print('\n'.join(k for k in KEYS if k in have)); return 0
    if cmd == 'inputs':
        rules, r = load_table(), route()
        for k in main_keys():
            ks = key_inputs(k, rules)
            print(f'{k}\t{r if ks is None else " ".join(ks)}')
        return 0
    if cmd == 'plan':
        rules = load_table()
        for ln, c in steps(): print(f'{ln}\t{key_of(c, rules)[0] or "?"}\t{c}')
        return 0
    if cmd == 'check':
        st, keyed, bad = check()
        for b in bad: print('【红】' + b)
        n = {k: sum(1 for _, kk, _ in keyed if kk == k) for k in KEYS}
        print(f'期望 {len(st)} 步每步恰好一个键、规则无陈旧、产物同键 → 真结果 {"全符" if not bad else f"{len(bad)} 处不符"}（'
              + ' '.join(f'{k}={n[k]}' for k in KEYS) + '）')
        return 1 if bad else 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
