#!/bin/bash
# 门禁覆盖：tools/rust_pin.py tools/plumesign_build.py tools/push_pack.py launchers/macos/bundle_engine.py launchers/windows/bundle_prepare_win.py launchers/linux/bundle_prepare_linux.py launchers/linux/build_portable.sh tests/pc_selfsign_test.sh
# 编 Rust 的地方不吃机器的缺省工具链（12-23：一台发版机 rustup 缺省 stable = 1.100.0，darwin 钉的是 1.94.0）。期望手写，不跑真 cargo：
#   假 rustup 代理：rustc / cargo 按 RUSTUP_TOOLCHAIN 报版本，没设 = 缺省 1.200.0（模拟机器缺省漂到与哪个钉值都不同的版本）
#   ① rust_pin.verify：带 rust_pin.env() → 通（空串）；不带（吃缺省）→ 红，报出 1.200.0 和钉的版本
#   ② plumesign_build.py 在缺省 1.200.0 的机器上：问 rustc 时 RUSTUP_TOOLCHAIN = 钉的版本、不报「Rust 版本」红（改前红 1.200.0）
#   ③ build_portable.sh 的 RUSTC_WANT / RUSTC_PLUMESIGN 取自 rust_pin.py 的 linux 钉值（不另写一份）
#   ⑤ 钉值 = 0.8.5 发版件里各组件实际的编译器（手写：发版件 Rust 程序里 /rustc/<提交> 路径认的版本，
#      Mac s2a-devpush / s2a-selfsign 0ef1bc386 = 1.100.0、Mac plumesign 4a4ef493e = 1.94.0、Windows 三件与 Linux 58cf8f9c3 = 1.99.1）
#   ⑥ Mac 作业层 c.run 起 cargo：env 以 c.env() 为底（带 DEVELOPER_DIR），见文末
#   ④ 全仓库扫：.py（测试除外）/ .sh 里每个起 cargo build / run / vendor / install 的文件都引用 rust_pin（新加编 Rust 的地方忘了钉 → 红）；
#      负对照：造一个起 cargo build 却不引用 rust_pin 的文件，扫描要认出它
set -u; cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "  通 $1"; else echo "  【红】$1"; bad=1; fi; }
PIN=$(python3 tools/rust_pin.py) && PPIN=$(python3 tools/rust_pin.py plumesign) || { echo "✗ 读不出 tools/rust_pin.py 的钉值"; exit 1; }
mkdir "$T/bin"
for t in rustc cargo; do
    printf '#!/bin/sh\necho "%s ${RUSTUP_TOOLCHAIN:-1.200.0} (假)"\necho "%s ${RUSTUP_TOOLCHAIN:-缺省}" >> "%s/asked"\n' "$t" "$t" "$T" > "$T/bin/$t"; chmod +x "$T/bin/$t"
done

o=$(cd tools && env -u RUSTUP_TOOLCHAIN python3 -c 'import os, sys, rust_pin
c = sys.argv[1]; e = dict(os.environ)
print("带钉值=" + repr(rust_pin.verify(c, rust_pin.env(e)))); print("吃缺省=" + rust_pin.verify(c, e))' "$T/bin/cargo" 2>&1)
ck "① 带 rust_pin.env() → verify 通（${o%%$'\n'*}）" 'grep -qx "带钉值='"''"'" <<< "$o"'
ck "① 吃缺省 → verify 红，报出 1.200.0 与钉的 $PIN" 'grep -q "^吃缺省=Rust 版本 1.200.0.*钉的是 $PIN" <<< "$o"'

: > "$T/asked"
o=$(env -u RUSTUP_TOOLCHAIN PATH="$T/bin:$PATH" python3 tools/plumesign_build.py "$T/w" --src "$T/没有这个源码目录" 2>&1)
ck "② plumesign_build 问 rustc 时按 plumesign 钉的 $PPIN 走（问到：$(head -1 "$T/asked")）" '[ "$(head -1 "$T/asked")" = "rustc $PPIN" ]'
ck "② 缺省 1.200.0 的机器上不报「Rust 版本」红" '! grep -q "Rust 版本" <<< "$o"'

w=$(ROOT=. ; eval "$(grep '^rust_pin_of() {\|^RUSTC_WANT=\$(rust_pin_of' launchers/linux/build_portable.sh)"; echo "$RUSTC_WANT $RUSTC_PLUMESIGN")
ck "③ build_portable.sh 的 RUSTC_WANT / RUSTC_PLUMESIGN（${w}）= rust_pin.py linux 的 engine / plumesign 钉值" '[ "$w" = "$(python3 tools/rust_pin.py engine linux) $(python3 tools/rust_pin.py plumesign linux)" ]'

PYRX='^[^#]*("cargo"|\bcargo)\s*,\s*"(build|run|vendor|install)"'
SHRX='^[^#]*(\bcargo|\$CARGO"?|\$\{CARGO\}"?)\s+(-q\s+)?(build|run|vendor|install)\b'
scan() {   # scan <根> → 起 cargo 却不引用 rust_pin 的文件
    ( cd "$1" && { git ls-files '*.py' | grep -vE '(^|/)(tests|Tests)/|_test\.py$' | xargs grep -lE "$PYRX" 2> /dev/null
                   git ls-files '*.sh' | grep -vx 'tests/rust_pin_test.sh' | xargs grep -lE "$SHRX" 2> /dev/null; } \
      | while read -r f; do grep -q rust_pin "$f" || echo "$f"; done )
}
n=$( { git ls-files '*.py' | grep -vE '(^|/)(tests|Tests)/|_test\.py$' | xargs grep -lE "$PYRX"; git ls-files '*.sh' | grep -vx 'tests/rust_pin_test.sh' | xargs grep -lE "$SHRX"; } 2> /dev/null | wc -l | tr -d ' ')
miss=$(scan .)
ck "④ 起 cargo 的 ${n} 个文件都引用 rust_pin（漏的：${miss:-无}）" '[ "$n" -ge 6 ] && [ -z "$miss" ]'
echo "【负对照开始】"
git init -q "$T/neg" && printf 'import subprocess\nsubprocess.run(["cargo", "build", "--release"])\n' > "$T/neg/b.py" && printf 'cargo build --release\n' > "$T/neg/b.sh" && git -C "$T/neg" add -A
neg=$(scan "$T/neg" | sort | tr '\n' ' ')
ck "④ 负对照：不引用 rust_pin 的 b.py / b.sh 被认出（${neg}）" '[ "$neg" = "b.py b.sh " ]'
echo "【负对照结束】"

for row in "engine darwin 1.100.0" "engine win32 1.99.1" "engine linux 1.99.1" "plumesign darwin 1.94.0" "plumesign win32 1.99.1" "plumesign linux 1.99.1"; do
    read -r cp pl real <<< "$row"; g=$(python3 tools/rust_pin.py "$cp" "$pl")
    ck "⑤ $cp / ${pl}：钉 ${g}，0.8.5 发版实际 ${real}" '[ "$g" = "$real" ]'
done

# ⑥ Mac 作业层：c.run 起 cargo 的环境以 c.env() 为底（12-24 Mac 发版构建 KeyError DEVELOPER_DIR：进程环境只有 S2A_DEVELOPER_DIR）。
#   期望手写：假作业层 env() 给 DEVELOPER_DIR=/假/Xcode、JOBONLY=1；进程环境去掉 DEVELOPER_DIR → 结果两者都在、RUSTUP_TOOLCHAIN = 钉值
o=$(env -u DEVELOPER_DIR S2A_DEVELOPER_DIR=/假/Xcode python3 -c 'import sys; sys.path[:0] = ["launchers/macos", "tools"]
import bundle_engine, rust_pin
class C:
    def env(self): return {"DEVELOPER_DIR": "/假/Xcode", "S2A_DEVELOPER_DIR": "/假/Xcode", "JOBONLY": "1"}
e = bundle_engine.rust_job_env(C(), rust_pin); print(e.get("DEVELOPER_DIR"), e.get("JOBONLY"), e.get("RUSTUP_TOOLCHAIN"))' 2>&1 | tail -1)
ck "⑥ Mac 编 devpush / selfsign 的 env 带作业层 DEVELOPER_DIR 与钉值（读到：${o}）" '[ "$o" = "/假/Xcode 1 $PIN" ]'
ck "⑥ bundle_engine.py 不再用以进程环境为底的 rust_pin.env()" '! grep -q "rust_pin\.env()" launchers/macos/bundle_engine.py'

[ $bad = 0 ] && echo "Rust 钉版：全通" || { echo "Rust 钉版：有不通"; exit 1; }
