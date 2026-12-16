#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_res.c graphics/nvn/tests/t_grmu_gland_unlock.c
# Step 2D8-D（nvk_gland_unlock + nvk_sample_pin_lf）：
#   plain + TSan + ASan/UBSan 全套并发边界（GL_LANDING × {mark_gpu_written, sample_pin, gland_explicit 全/半覆盖, gland_note, drop_pool, reset}）+ 负对照。
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"; tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT; cd "$repo"
python3 - "$repo" "$tmp" <<'PY'
import os, re, subprocess, sys
repo, D = sys.argv[1:]; os.chdir(repo); cc = os.environ.get('CC', 'cc')
def die(s): print('【红】' + s); sys.exit(1)
mk = open('runtime/tests/mk/nvn_replay.mk').read()
core = re.search(r'^NVN_REPLAY_CORE := (.*?)\n(?=[^ \t])', mk, re.M | re.S)[1].replace('\\\n', ' ').replace('$(NVN_REPLAY_DIR)', 'graphics/nvn/replay').split()
weak = subprocess.check_output([sys.executable, 'tools/weak_link_decl.py', 'flags', 'replay'], text=True).split() if sys.platform == 'darwin' else []
I = ['-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay', '-Igraphics/nvn/tests']
F = ['-O1', '-g', '-w', '-DS2A_TEST_TS_ALLOC', '-DS2A_TEST_SEL_MEMO', '-DS2A_TEST_GRMU_UNLOCK', '-std=c11', '-D_DEFAULT_SOURCE']
def build(srcs, out, san=None):
    subprocess.run([cc, *F, *(['-fsanitize=' + san] if san else []), *I, *srcs, 'graphics/nvn/tests/t_grmu_gland_unlock.c', 'graphics/nvn/tests/nvn_clear_view_unused.c', *weak, '-lm', '-lpthread', '-o', out], check=True)
def run(b, timeout=180):
    try:
        r = subprocess.run([b], capture_output=True, text=True, timeout=timeout)
        return r.returncode == 0, r.stdout + r.stderr[-500:]
    except subprocess.TimeoutExpired:
        return False, 'TIMEOUT'

for san in (None, 'thread', 'address,undefined'):
    b = D + '/t_' + (san or 'plain').replace(',', '_')
    build(core, b, san)
    ok, out = run(b)
    if not ok: die('grmu_gland_unlock（%s）：%s' % (san or '不带消毒器', out[-600:]))
    print('%s：%s' % (san or '不带消毒器', ' | '.join(l for l in out.splitlines() if l.startswith(('sample_pin', '✓')))), flush=True)

print('【负对照开始】', flush=True)
src = open('graphics/nvn/replay/rp_res.c').read()
M = [
    ('撤回 gland_unlock 默认开', 'nvn_plat_flag("nvk_gland_unlock", 1)', 'nvn_plat_flag("nvk_gland_unlock", 0)', None),
    ('撤回 gland_explicit 等 GL_LANDING', 'while (gland_has_landing_overlap(a, e)) pthread_cond_wait(&g_gland_cv, &g_rmu);', '/* mut: skip wait */', None),
    ('撤回 rp_res_reset 等在途 GL_LANDING', 'while (g_gland_landing_n) pthread_cond_wait(&g_gland_cv, &g_rmu);', '/* mut: skip reset wait */', None),
    ('撤回 sample_pin_lf 无锁快路', 'nvn_plat_flag("nvk_sample_pin_lf", 1)', 'nvn_plat_flag("nvk_sample_pin_lf", 0)', None),
]
for name, a, b, san in M:
    if src.count(a) != 1: die('负对照锚点失效：' + name)
    open(D + '/rp_res.c', 'w').write(src.replace(a, b))
    build([D + '/rp_res.c' if x.endswith('/rp_res.c') else x for x in core], D + '/m', san)
    ok, _ = run(D + '/m', timeout=30)
    if ok: die('负对照没变红：' + name)
print('负对照 %d 个都红' % len(M)); print('【负对照结束】')
PY
echo 'grmu_gland_unlock_test 全过'
