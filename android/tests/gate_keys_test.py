#!/usr/bin/env python3
"""安卓门禁子项键单测（android/tools/gate_keys.tsv / gate_keys.py / gate_step.sh 的 GATE_ONLY）：
  ① 真 test.sh：每步恰好一个键、没有陈旧规则、生产 / 消费 $out 产物同键、9 键都有步；
  ② gate_step.sh 的 bash 归键与 gate_keys.py 逐步一致（运行时与静态枚举同一口径）；
  ③ 负对照：没登记的步、陈旧规则、产物跨键各自被 check 点名；
  ④ GATE_HOOK_LIST=inputs 本平台有步的键各一行、replay 以外的键输入 = 钩子路由；keys --platform / --all；gate.sh 认不得的键红；
  ④b replay（DEPS_KEYS，12-12）的声明 = 子步脚本 + 脚手架：变异测试脚本、test.sh、它 source 的 tools/_timeout.sh、bash 调的 jdk17.sh、
      ccdeps 包装、脚本里字面量写出的接线表与源文件都在；无关的安卓文件（AudioFocusPolicy.java）、别的键的步脚本、整个路由前缀都不在
      （字面量没写出的 C 依赖靠 ④c 的 .d 进实读补学）
  ④c ccdeps 包装：照 hot_cheap 的样子单源 -c 编 graphics/nvn/replay/rp_exec.c → 编译成功、.d 写到 S2A_CCDEPS_DIR、
      里面有 rp_exec.c 与它 include 的仓库头文件的绝对路径（门禁 step.sh 按仓库根换成相对路径进实读）；没设 S2A_CCDEPS_DIR → 原样透传、不写 .d
  ⑤ GATE_ONLY 运行时：只跑名单里的键的步、没登记的步红、认不得的键红。
在仓库根跑。"""
import os, platform, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
os.chdir(ROOT)
sys.path.insert(0, os.path.join(ROOT, 'android', 'tools'))
import gate_keys as g  # noqa: E402

bad = []
# 门禁按键跑时会把这些导出给钩子（GATE_HOOK_ONLY=app 等），本测起的子进程不能继承：否则和本测自己设的键冲突，按键跑必红
GATE_VARS = ('GATE_ONLY', 'GATE_HOOK_ONLY', 'GATE_HOOK_LIST', 'GATE_SKIP', 'GATE_HOOK_SKIP', 'GATE_CHANGED',
             'S2A_GATE_SUMMARY_DIR', 'S2A_GATE_SUMMARY_FILE')
CLEAN = {k: v for k, v in os.environ.items() if k not in GATE_VARS}


def ok(cond, what, got=''):
    print(('✓ ' if cond else '✗ ') + what + (f'：{got}' if got and not cond else ''))
    if not cond: bad.append(what)


# ① 真表
st, keyed, issues = g.check()
ok(not issues, f'真 test.sh {len(st)} 步每步恰好一个键、无陈旧规则、产物同键', '; '.join(issues[:3]))
ok(len(st) >= 200, f'静态枚举到的步数像样（{len(st)} ≥ 200，枚举没断）')
ok({k for _, k, _ in keyed} == set(g.KEYS), '9 个键都有步')

# ② bash 归键 = python 归键
rules = g.load_table()
plan = '\n'.join(f'{ln}\t{g.key_of(c, rules)[0]}\t{c}' for ln, c in st) + '\n'
sh = r'''
repo_dir=$PWD; out=/nonexistent-out
source android/tools/gate_step.sh
S2A_GATE_SUMMARY_FILE=/dev/null s2a_gate_keys_init android/tools/gate_keys.tsv || exit 3
n=0; d=0
while IFS=$'\t' read -r ln k c; do
  s2a_gate_key_of "$c" || S2A_GK_KEY=
  [ "$S2A_GK_KEY" = "$k" ] || { echo "不一致 test.sh:$ln py=$k sh=$S2A_GK_KEY"; d=$((d+1)); }
  n=$((n+1))
done
echo "N=$n D=$d"
'''
r = subprocess.run(['bash', '-c', sh], input=plan, capture_output=True, text=True, env=CLEAN)
ok(r.returncode == 0 and f'N={len(st)} D=0' in r.stdout, f'gate_step.sh 归键与 gate_keys.py 逐步一致（{len(st)} 步）', (r.stdout + r.stderr)[-300:])
# 运行时命令带绝对仓库根、真 $out 目录、多行 bash -c：归一化后同键
sh2 = r'''
repo_dir=$PWD; out=/tmp/s2a-android-host-tests.Ab12
source android/tools/gate_step.sh
S2A_GATE_SUMMARY_FILE=/dev/null s2a_gate_keys_init android/tools/gate_keys.tsv || exit 3
s2a_gate_key_of /venv/bin/python3 "$repo_dir/android/tests/nvk_shader_pool_test.py" --withdraw; a=$S2A_GK_KEY
s2a_gate_key_of /venv/bin/python3 "$repo_dir/android/tests/nvk_shader_pool_test.py" --lp-output; b=$S2A_GK_KEY
s2a_gate_key_of bash -c '
    mkdir -p "'"$out"'/fakeapk/lib/arm64-v8a"'; c=$S2A_GK_KEY
echo "$a $b $c"
'''
r = subprocess.run(['bash', '-c', sh2], capture_output=True, text=True, env=CLEAN)
ok(r.stdout.strip() == 'shader-withdraw shader-modes runtime-host', '运行时绝对路径 / $out / 多行命令归一化后归键正确', r.stdout + r.stderr)

# ③ 负对照
print('【负对照开始】')
with tempfile.TemporaryDirectory() as t:
    ts, tsv = os.path.join(t, 'test.sh'), os.path.join(t, 'keys.tsv')
    open(ts, 'w').write('s2a_gate_step "$PY" "$android_dir/tests/a_test.py"\n'
                        's2a_gate_step cc x.c -o "$out/bin-x"\n'
                        's2a_gate_step "$out/bin-x"\n'
                        's2a_gate_step "$PY" "$android_dir/tests/new_test.py"\n')
    open(tsv, 'w').write('rule\tdq\tandroid/tests/a_test.py\nrule\tapp\tx.c -o\nrule\treplay\t$out/bin-x\nrule\tshader-misc\tandroid/tests/gone_test.py\n')
    _, _, iss = g.check(tsv, ts)
    txt = '\n'.join(iss)
    ok('没有规则中' in txt and 'new_test.py' in txt, '负对照：没登记的步被点名', txt)
    ok('gone_test.py' in txt and '一步都没中' in txt, '负对照：陈旧规则被点名', txt)
    ok('生产它的步在 app' in txt, '负对照：$out 产物生产步与消费步跨键被点名', txt)
print('【负对照结束】')

# ④ GATE_HOOK_LIST=inputs：本平台有步的键各一行（dq 键唯一一步在 Linux 块：macOS 列 8 键、Linux 列 9 键），触发前缀 = 钩子路由
r = subprocess.run(['bash', 'android/gate.sh'], capture_output=True, text=True, env=dict(CLEAN, GATE_HOOK_LIST='inputs'))
route = ' '.join(l.split('：', 1)[1].strip() for l in open('android/gate.sh', encoding='utf-8') if l.startswith('# 门禁路由：'))
rows = [l.split('\t') for l in r.stdout.strip().split('\n')]
want_keys = [k for k in g.KEYS if k != 'dq'] if platform.system() == 'Darwin' else list(g.KEYS)   # 手算：test.sh 里 dq 键只有 Linux 块那一步
ok(r.returncode == 0 and [x[0] for x in rows] == want_keys and all(x[1] == route.strip() for x in rows if x[0] not in g.DEPS_KEYS),
   f'GATE_HOOK_LIST=inputs：本平台有步的键各一行（{" ".join(want_keys)}）、replay 以外输入 = 钩子路由（{route.strip()[:80]}…）', r.stdout + r.stderr)
# ④b replay 的声明
rp = dict(rows).get('replay', '').split()
need = ['graphics/nvn/tests/hot_cheap_mutation_test.py', 'android/tests/tbuf_replay_core_test.py', 'android/test.sh', 'android/gate.sh',
        'android/tools/gate_step.sh', 'tools/_timeout.sh', 'android/tools/jdk17.sh', 'android/tools/ccdeps/cc',
        'docs/直连_Vulkan回放接线表.tsv', 'graphics/nvn/replay/rp_exec.c']   # 后两项：hot_cheap 脚本里字面量写出的测试程序读表与源文件
miss = [x for x in need if x not in rp]
ok(not miss, 'replay 声明含子步脚本与脚手架（变异测试、test.sh、source / bash 调的脚本、ccdeps）', ' '.join(miss))
leak = [x for x in ('android/app/src/main/java/org/s2arm/android/AudioFocusPolicy.java', 'android/core-link/provider-tests/run.sh', 'android/', 'graphics/') if x in rp]
ok(not leak, 'replay 声明不含无关安卓文件、别的键的步脚本、整段路由前缀', ' '.join(leak))
ok(all(os.path.isfile(x) for x in rp), f'replay 声明 {len(rp)} 项都是仓库里存在的文件', ' '.join(x for x in rp if not os.path.isfile(x))[:200])
# ④c ccdeps 包装
with tempfile.TemporaryDirectory() as td:
    env = dict(CLEAN, S2A_CCDEPS_DIR=td, PATH=os.path.join(ROOT, 'android/tools/ccdeps') + os.pathsep + CLEAN.get('PATH', ''))
    inc = [f'-I{os.path.join(ROOT, x)}' for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay')]
    obj = os.path.join(td, 'rp_exec.o')
    r = subprocess.run(['cc', '-O0', '-std=c11', '-D_DEFAULT_SOURCE', '-w', *inc, '-c', 'graphics/nvn/replay/rp_exec.c', '-o', obj], capture_output=True, text=True, env=env)
    deps = ' '.join(open(os.path.join(td, f)).read() for f in os.listdir(td) if f.endswith('.d'))
    ok(r.returncode == 0 and os.path.exists(obj), 'ccdeps 包装照原样编出目标文件', r.stderr[-300:])
    ok(os.path.join(ROOT, 'graphics/nvn/replay/rp_exec.c') in deps and os.path.join(ROOT, 'graphics/nvn/replay/') in deps.replace('rp_exec.c', '')
       and os.path.join(ROOT, 'graphics/nvn/gfx/nvn/') in deps, '.d 写到 S2A_CCDEPS_DIR、含 rp_exec.c 与它 include 的仓库头文件（绝对路径）', deps[:300])
with tempfile.TemporaryDirectory() as td:
    env = dict(CLEAN, PATH=os.path.join(ROOT, 'android/tools/ccdeps') + os.pathsep + CLEAN.get('PATH', ''))
    env.pop('S2A_CCDEPS_DIR', None)
    obj = os.path.join(td, 'rp_exec.o')
    r = subprocess.run(['cc', '-O0', '-std=c11', '-D_DEFAULT_SOURCE', '-w', *inc, '-c', os.path.join(ROOT, 'graphics/nvn/replay/rp_exec.c'), '-o', obj], capture_output=True, text=True, env=env, cwd=td)
    ok(r.returncode == 0 and os.path.exists(obj) and not [f for f in os.listdir(td) if f.endswith('.d')], '没设 S2A_CCDEPS_DIR：原样透传、不写 .d', r.stderr[-200:])
for plat, want in (('Linux', list(g.KEYS)), ('Darwin', [k for k in g.KEYS if k != 'dq'])):
    got = subprocess.run([sys.executable, 'android/tools/gate_keys.py', 'keys', '--platform', plat], capture_output=True, text=True).stdout.split()
    ok(got == want, f'keys --platform {plat}：{" ".join(want)}', ' '.join(got))
got = subprocess.run([sys.executable, 'android/tools/gate_keys.py', 'keys', '--all'], capture_output=True, text=True).stdout.split()
ok(got == list(g.KEYS), 'keys --all：全部 9 键（认键校验用）', ' '.join(got))
# 反证：dq 那步挪出 Linux 块 → Darwin 列表必须多出 dq（平台判定确实生效，不是写死排除 dq）
print('【负对照开始】')
with tempfile.TemporaryDirectory() as td:
    src = open(g.TEST_SH, encoding='utf-8').read()
    blk = 'if [ "$(uname -s)" = Linux ]; then\n    s2a_gate_step bash "$android_dir/tests/run_dq_queue.sh"\nfi\n'
    ok(src.count(blk) == 1, '反证锚点：test.sh 里 dq 步在 Linux 块')
    alt = os.path.join(td, 'test.sh'); open(alt, 'w', encoding='utf-8').write(src.replace(blk, 's2a_gate_step bash "$android_dir/tests/run_dq_queue.sh"\n'))
    have = {g.key_of(c, g.load_table())[0] for _, c, pl in g.steps_plat(alt) if pl is None or pl == 'Darwin'}
    ok('dq' in have, '反证：dq 步不在平台块时 Darwin 也列 dq', ' '.join(sorted(have)))
print('【负对照结束】')
r = subprocess.run(['bash', 'android/gate.sh'], capture_output=True, text=True, env=dict(CLEAN, GATE_ONLY='no-such-key'))
ok(r.returncode != 0 and '认不得' in r.stderr, 'gate.sh：认不得的 GATE_ONLY 键 → 红', r.stdout + r.stderr)

# ⑤ GATE_ONLY 运行时（没登记的步 / 认不得的键按设计报红：反证段）
print('【负对照开始】')
fix = r'''
set -e
repo_dir=$PWD; out=$(mktemp -d)
source android/tools/gate_step.sh
s2a_gate_keys_init "$1" || exit 7
s2a_gate_step echo RAN-A android/tests/run_dq_queue.sh
s2a_gate_step echo RAN-B android/tests/PlaytimeTest-fixture
s2a_gate_step echo RAN-C "$2"
echo "RUN=$S2A_GK_RUN SKIP=$S2A_GK_SKIP"
'''
with tempfile.TemporaryDirectory() as t:
    tsv = os.path.join(t, 'k.tsv')
    open(tsv, 'w').write('rule\tdq\tandroid/tests/run_dq_queue.sh\nrule\tapp\tPlaytimeTest-fixture\nrule\tapp\tregistered-c\n')
    env = dict(CLEAN, GATE_ONLY='dq')
    env.pop('S2A_GATE_SUMMARY_FILE', None)
    r = subprocess.run(['bash', '-c', fix, 'x', tsv, 'registered-c'], capture_output=True, text=True, env=env)
    ok(r.returncode == 0 and 'RAN-A' in r.stdout and 'RAN-B' not in r.stdout and 'RAN-C' not in r.stdout and 'RUN=1 SKIP=2' in r.stdout,
       'GATE_ONLY=dq 只跑 dq 的步（1 跑 2 跳）', r.stdout + r.stderr)
    r = subprocess.run(['bash', '-c', fix, 'x', tsv, 'stray-step'], capture_output=True, text=True, env=env)
    ok(r.returncode != 0 and '没有登记子项键' in r.stderr and 'RAN-C' not in r.stdout, '没登记的步 → 红、不跑', r.stdout + r.stderr)
    env['GATE_ONLY'] = 'no-such-key'
    r = subprocess.run(['bash', '-c', fix, 'x', tsv, 'registered-c'], capture_output=True, text=True, env=env)
    ok(r.returncode == 7 and '认不得' in r.stderr and 'RAN-' not in r.stdout, '认不得的 GATE_ONLY 键 → 红、一步不跑', r.stdout + r.stderr)
    env.pop('GATE_ONLY')
    r = subprocess.run(['bash', '-c', fix, 'x', tsv, 'stray-step'], capture_output=True, text=True, env=env)
    ok(r.returncode == 0 and r.stdout.count('RAN-') == 3, '不设 GATE_ONLY、不在门禁里（直接跑 test.sh）：不归键、全部照跑', r.stdout + r.stderr)

print('【负对照结束】')
print(f'期望 全部符合 → 真结果 {"全部符合" if not bad else f"{len(bad)} 项不符：" + "；".join(bad)}')
sys.exit(1 if bad else 0)
