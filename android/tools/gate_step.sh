#!/usr/bin/env bash
# Gate-only child isolation: preserve the failing child's first red, not red
# negative controls printed by earlier successful children.
# 按字符截前 N 个（同 tools/gate.sh 的 cutc，12-15 补到这里）：原先 cut -c1-N / ${x:0:N} 在 GNU cut 与 C 区域设置下按字节截，
#   汉字落在截断点就切成半个字，失败子项摘要带着坏字节进门禁回执与守望日志，按 UTF-8 读的 awk / sed 整个退出、红集合读成空
s2a_gate_cutc() { perl -CS -ne "chomp; print substr(\$_, 0, $1), qq(\n)"; }

s2a_gate_init() {
    S2A_GATE_SUMMARY_DIR=$(mktemp -d "${TMPDIR:-/tmp}/s2a-android-gate-summary.XXXXXXXX")
    S2A_GATE_SUMMARY_FILE="$S2A_GATE_SUMMARY_DIR/failure"
    export S2A_GATE_SUMMARY_DIR S2A_GATE_SUMMARY_FILE
}

# 说明行（s2a_gate_note）也占摘要位（gate.sh 里「🔴 找不到 JDK」之类说明后紧跟 exit 1，它就是红因），但只是「暂占」：
#   之后有子项返回非零，以那一步的诊断为准（11-07：gate-host 上安卓钩子返回 75，摘要却是更早一条「W2 … 未运行（仅 Linux）」说明，
#   真正返回 75 那一步的诊断被盖掉，门禁和维护者都看不到原因）。子项红之后的说明不覆盖子项红
s2a_gate_note() {
    printf '%s\n' "$1" >&2
    if [ -n "${S2A_GATE_SUMMARY_FILE:-}" ] && [ ! -s "$S2A_GATE_SUMMARY_FILE" ]; then
        printf '%s\n' "$1" > "$S2A_GATE_SUMMARY_FILE"
        : > "$S2A_GATE_SUMMARY_FILE.note"
    fi
}

# 子项键（android/tools/gate_keys.tsv）：test.sh 定好 $out / $repo_dir 后调一次。门禁里（有摘要目录）或设了 GATE_ONLY 时启用：
#   每步按表归键，没登记的步 = 红（新步要同笔在表里加 rule）；GATE_ONLY=<键…> 时名单外的键的步不跑。直接跑 test.sh、不设 GATE_ONLY：什么都不做
s2a_gate_keys_init() {
    S2A_GK_ON=
    [ -n "${S2A_GATE_SUMMARY_FILE:-}" ] || [ -n "${GATE_ONLY:-}" ] || return 0
    local tsv=$1 kind k frag
    S2A_GK_K=(); S2A_GK_F=(); S2A_GK_RUN=0; S2A_GK_SKIP=0
    while IFS=$'\t' read -r kind k frag; do
        [ "$kind" = rule ] || continue
        S2A_GK_K+=("$k"); S2A_GK_F+=("$frag")
    done < "$tsv"
    [ "${#S2A_GK_K[@]}" -gt 0 ] || { s2a_gate_note "【红】安卓门禁子项键表 ${tsv} 读不出规则"; return 1; }
    for k in ${GATE_ONLY:-}; do
        case " ${S2A_GK_K[*]} " in *" $k "*) ;; *) s2a_gate_note "【红】安卓门禁 GATE_ONLY 键 ${k} 认不得（见 android/tools/gate_keys.tsv）"; return 1;; esac
    done
    S2A_GK_ON=1
}

# 一步的键：命令去掉仓库根前缀、$out 写回字面、空白压成一个空格后，表里第一条片段是它子串的规则（与 gate_keys.py key_of 同一口径）
s2a_gate_key_of() {
    local c="$*" i
    c=${c//"$repo_dir"\//}; c=${c//"$out"/'$out'}; c=${c//$'\n'/ }; c=${c//$'\t'/ }
    while [[ $c == *'  '* ]]; do c=${c//'  '/ }; done
    for i in "${!S2A_GK_F[@]}"; do
        if [[ $c == *"${S2A_GK_F[$i]}"* ]]; then S2A_GK_KEY=${S2A_GK_K[$i]}; return 0; fi
    done
    S2A_GK_KEY=; S2A_GK_CMD=$c; return 1
}

s2a_gate_step() {
    if [ -n "${S2A_GK_ON:-}" ]; then
        if ! s2a_gate_key_of "$@"; then
            s2a_gate_note "【红】安卓门禁步没有登记子项键：$(printf '%s\n' "$S2A_GK_CMD" | s2a_gate_cutc 160)（在 android/tools/gate_keys.tsv 加 rule 行）"
            # 跑完全部再汇总：没登记记一红（整步判红），这一步照跑、不挡后面的步；S2A_GATE_STOP_FIRST=1 或没开摘要目录时照旧当场停
            [ -n "${S2A_GATE_SUMMARY_DIR:-}" ] && [ "${S2A_GATE_STOP_FIRST:-0}" != 1 ] || return 1
            [ -s "$S2A_GATE_SUMMARY_DIR/first_rc" ] || echo 1 > "$S2A_GATE_SUMMARY_DIR/first_rc"
            printf '✗ 子项键没登记：%s\n' "$(printf '%s\n' "$S2A_GK_CMD" | s2a_gate_cutc 160)" >> "$S2A_GATE_SUMMARY_DIR/failed"
            echo red >> "$S2A_GATE_SUMMARY_DIR/steps"
            if s2a_gate_par_on; then S2A_GATE_NOKEY=1 s2a_gate_par_spawn "$@"; return 0; fi
            S2A_GATE_NOKEY=1 s2a_gate_run_one serial "$@"; return $?
        fi
        if [ -n "${GATE_ONLY:-}" ] && [[ " $GATE_ONLY " != *" $S2A_GK_KEY "* ]]; then S2A_GK_SKIP=$((S2A_GK_SKIP + 1)); return 0; fi
        S2A_GK_RUN=$((S2A_GK_RUN + 1))
    fi
    # 没开摘要目录（没调 s2a_gate_init）的调用方保留原样的输出与退出语义。android/test.sh 直接运行时会自己 init（12-12），走下面的汇总。
    if [ -z "${S2A_GATE_SUMMARY_FILE:-}" ]; then "$@"; return $?; fi
    if s2a_gate_par_on; then s2a_gate_par_spawn "$@"; return 0; fi
    s2a_gate_run_one serial "$@"
}

# 一个子项：serial = 输出边跑边打（tee）；par = 写自己的日志、跑完持锁整段打出（并行时不交错），收尾记账也持锁
s2a_gate_run_one() {
    local mode=$1; shift
    local log rc first last cmd
    local -a status
    log=$(mktemp "$S2A_GATE_SUMMARY_DIR/step.XXXXXXXX")
    rc=0
    if [ "$mode" = par ]; then
        "$@" > "$log" 2>&1 || rc=$?
        s2a_gate_par_lock
        cat "$log"
    else
        "$@" 2>&1 | tee "$log" || {
            status=("${PIPESTATUS[@]}")
            rc=${status[0]}
            [ "$rc" -ne 0 ] || rc=${status[1]}
        }
    fi
    if [ "$rc" -ne 0 ]; then
        # 失败子项自己的红行（反证段【负对照开始】…【负对照结束】不算）：结尾成段给 tools/gate.sh 的红步摘要（11-23：摘要原先 grep 整份日志，
        #   通过的子项按设计打的负对照红行——provider 缺导出场景、save_atomic 变异、caps_shape 策略反证——把真红 demand 计时挤成了第 5 条）
        cmd="$*"; cmd=${cmd//"$PWD"\//}   # 仓库根前缀去掉：沙箱路径每次不同，带着它守望签名就不稳
        { printf '✗ 子项 %s（rc=%s）\n' "$cmd" "$rc" | s2a_gate_cutc 200
          awk '/【负对照开始】/ { n = 1; next } /【负对照结束】/ { n = 0; next } !n' "$log" |
            grep -a -E '^(不通|✗|FAIL: |FAIL|ERROR: |RED)|AssertionError|【红】|🔴|: error:' | head -8 | s2a_gate_cutc 200 || true; } >> "$S2A_GATE_SUMMARY_DIR/failed"   # 没有红行（set -e / pipefail 下 grep 退 1）不能中断收尾
    fi
    if [ "$rc" -ne 0 ]; then
        # 红步留完整证据（12-02：门禁只留一行摘要，apk-loader 红了 1462 秒看不出是超时还是挂起）：本子项末 200 行 + 退出码，汇总时成段打出
        { printf '【子项输出末 200 行开始】%s（rc=%s）\n' "$(printf '%s\n' "$*" | s2a_gate_cutc 160)" "$rc"
          tail -200 "$log"; echo '【子项输出末 200 行结束】'; } >> "$S2A_GATE_SUMMARY_DIR/tails"
    fi
    if [ "$rc" -ne 0 ] && { [ ! -s "$S2A_GATE_SUMMARY_FILE" ] || [ -e "$S2A_GATE_SUMMARY_FILE.note" ]; }; then
        rm -f "$S2A_GATE_SUMMARY_FILE.note"
        first=$(awk '/【负对照开始】/ { n = 1; next } /【负对照结束】/ { n = 0; next } !n' "$log" | grep -m1 -E '【红】|🔴' || true)
        if [ -z "$first" ]; then
            last=$(grep -v '^[[:space:]]*$' "$log" | tail -1 || true)
            first="【红】安卓门禁子项失败（rc=${rc}，${1##*/}）：${last:-无诊断输出}"
        fi
        printf '%s\n' "$first" > "$S2A_GATE_SUMMARY_FILE"
    fi
    rm -f "$log"
    # 跑完全部再汇总（12-02：遇红即停让红项「修一处露一处」，caps_shape → GS 变异 → apk-loader 三轮才看全）：
    #   门禁里子项失败记下后返回 0、接着跑后面的子项；s2a_gate_finish 见到记过失败就把整步判红。S2A_GATE_STOP_FIRST=1 回到遇红即停
    #   整步退出码 = 第一个失败子项的退出码（同遇红即停时：75 = 环境没就绪等约定照旧）
    # 汇总行的分母（一步一行；没登记子项键的步进来前已记过一红，S2A_GATE_NOKEY）
    if [ -n "${S2A_GATE_NOKEY:-}" ]; then :; elif [ "$rc" -ne 0 ]; then echo red >> "$S2A_GATE_SUMMARY_DIR/steps"; else echo ok >> "$S2A_GATE_SUMMARY_DIR/steps"; fi
    if [ "$rc" -ne 0 ] && [ ! -s "$S2A_GATE_SUMMARY_DIR/first_rc" ]; then echo "$rc" > "$S2A_GATE_SUMMARY_DIR/first_rc"; fi
    if [ "$mode" = par ]; then s2a_gate_par_unlock; return 0; fi
    if [ "$rc" -ne 0 ] && [ "${S2A_GATE_STOP_FIRST:-0}" != 1 ]; then return 0; fi
    return "$rc"
}

# 子步并行（12-12：android［replay］33 个子步全串行、零空档，1799 秒里 24 核的门禁 Linux 机只用 0.8 核）。
#   开的条件：门禁里（有摘要目录）、test.sh 设了可并行的键 S2A_GATE_PAR_KEYS、本次 GATE_ONLY 的键全在其中（这次要跑的每一步都可并行，
#   不会和要先后跑的别的键混在一起）、并发 S2A_GATE_PAR_N > 1。直接跑 test.sh / 不设 GATE_ONLY / 混了别的键 → 照旧串行。
#   同一脚本的子步（命令里第一个 .py / .sh，如 tbuf_facts_test.py 有无 --withdraw 两遍共用 build/tbuf-facts-test）排同一条道串行；
#   S2A_GATE_STOP_FIRST 在并行里不生效（跑完全部再汇总，同缺省）。s2a_gate_finish 先等全部子步再判
S2A_GATE_PAR_PIDS=(); S2A_GATE_PAR_LANES=()
s2a_gate_par_on() {
    [ "${S2A_GATE_PAR_N:-1}" -gt 1 ] 2> /dev/null && [ -n "${GATE_ONLY:-}" ] && [ -n "${S2A_GATE_PAR_KEYS:-}" ] && [ -n "${S2A_GATE_SUMMARY_FILE:-}" ] || return 1
    local k
    for k in $GATE_ONLY; do [[ " $S2A_GATE_PAR_KEYS " == *" $k "* ]] || return 1; done
}

# 并发数 = min(门禁领到的核, 硬上限, 可用内存的一半 ÷ 单个子步峰值 MB)，至少 1；可用内存读不出 → 1（宁可串行，不压垮机器）
#   用法：s2a_gate_par_n <门禁核数> <硬上限> <单个子步峰值 MB>
s2a_gate_par_n() {
    local cores=${1:-1} cap=${2:-1} peak=${3:-0} avail= n
    if [ -r /proc/meminfo ]; then avail=$(awk '/^MemAvailable:/ {print int($2 / 1024)}' /proc/meminfo)
    elif command -v vm_stat > /dev/null 2>&1; then
        avail=$(vm_stat | awk '/page size of/ {ps = $8} /Pages free/ {f = $3} /Pages inactive/ {i = $3} /Pages speculative/ {s = $3}
            END {gsub(/\./, "", f); gsub(/\./, "", i); gsub(/\./, "", s); if (ps) print int((f + i + s) * ps / 1048576)}')
    fi
    case $avail$peak in ''|*[!0-9]*) echo 1; return;; esac
    [ "$peak" -gt 0 ] || { echo 1; return; }
    n=$(( avail / 2 / peak )); [ "$n" -le "$cores" ] || n=$cores; [ "$n" -le "$cap" ] || n=$cap; [ "$n" -ge 1 ] || n=1
    echo "$n"
}

s2a_gate_par_lock() { until mkdir "$S2A_GATE_SUMMARY_DIR/.par_lock" 2> /dev/null; do sleep 0.05; done; }
s2a_gate_par_unlock() { rmdir "$S2A_GATE_SUMMARY_DIR/.par_lock" 2> /dev/null || true; }

s2a_gate_par_reap() {   # 去掉已结束的子步
    local i np=() nl=()
    for i in "${!S2A_GATE_PAR_PIDS[@]}"; do
        if kill -0 "${S2A_GATE_PAR_PIDS[$i]}" 2> /dev/null; then np+=("${S2A_GATE_PAR_PIDS[$i]}"); nl+=("${S2A_GATE_PAR_LANES[$i]}")
        else wait "${S2A_GATE_PAR_PIDS[$i]}" 2> /dev/null || true; fi
    done
    S2A_GATE_PAR_PIDS=(${np[@]+"${np[@]}"}); S2A_GATE_PAR_LANES=(${nl[@]+"${nl[@]}"})
}

s2a_gate_par_spawn() {
    local lane= a i
    for a in "$@"; do case $a in *.py|*.sh) lane=$a; break;; esac; done
    for i in "${!S2A_GATE_PAR_PIDS[@]}"; do   # 同一条道还在跑：等它跑完再起
        [ -n "$lane" ] && [ "${S2A_GATE_PAR_LANES[$i]}" = "$lane" ] && { wait "${S2A_GATE_PAR_PIDS[$i]}" 2> /dev/null || true; }
    done
    s2a_gate_par_reap
    while [ "${#S2A_GATE_PAR_PIDS[@]}" -ge "$S2A_GATE_PAR_N" ]; do sleep 0.2; s2a_gate_par_reap; done
    s2a_gate_run_one par "$@" &
    S2A_GATE_PAR_PIDS+=("$!"); S2A_GATE_PAR_LANES+=("$lane")
}

s2a_gate_par_wait() {
    local p
    for p in ${S2A_GATE_PAR_PIDS[@]+"${S2A_GATE_PAR_PIDS[@]}"}; do wait "$p" 2> /dev/null || true; done
    S2A_GATE_PAR_PIDS=(); S2A_GATE_PAR_LANES=()
}

s2a_gate_finish() {
    local rc=$1
    trap - EXIT
    s2a_gate_par_wait   # 并行子步全部跑完、记完账再判
    # 子项失败被记下、整套照常跑完（见 s2a_gate_step 末尾）：最后一步绿也按第一个失败子项的退出码判红
    if [ "$rc" -eq 0 ] && [ -s "$S2A_GATE_SUMMARY_DIR/first_rc" ]; then rc=$(cat "$S2A_GATE_SUMMARY_DIR/first_rc"); fi
    # 射程：跑了几步、红几步（没登记子项键也算一红）；红的步名在下面的失败子项摘要里
    local n_all=0 n_red=0
    if [ -s "$S2A_GATE_SUMMARY_DIR/steps" ]; then n_all=$(grep -c . "$S2A_GATE_SUMMARY_DIR/steps"); n_red=$(grep -c '^red$' "$S2A_GATE_SUMMARY_DIR/steps" || true); fi
    printf '安卓单测汇总：跑了 %s 步，红 %s 步（退出码 %s）\n' "$n_all" "$n_red" "$rc"   # 标准输出：成功时标准错误保持为空（gate_failure_summary_test）
    if [ "$rc" -ne 0 ]; then
        if [ -s "$S2A_GATE_SUMMARY_DIR/failed" ]; then   # tools/gate.sh red_view 只取这一段做红步摘要
            # 各失败子项的末 200 行放在摘要段里、行首「  ┊ 」：tools/gate.sh red_view 只取这一段，show 把「  ┊」行原样带进门禁存档（至多 400 行）
            { echo '【失败子项摘要开始】'; cat "$S2A_GATE_SUMMARY_DIR/failed"
              [ ! -s "$S2A_GATE_SUMMARY_DIR/tails" ] || sed 's/^/  ┊ /' "$S2A_GATE_SUMMARY_DIR/tails"
              echo '【失败子项摘要结束】'; } >&2
        fi
        if [ -s "$S2A_GATE_SUMMARY_FILE" ]; then
            cat "$S2A_GATE_SUMMARY_FILE" >&2
        else
            printf '【红】安卓门禁失败（rc=%s；子项没有诊断输出）\n' "$rc" >&2
        fi
    fi
    rm -rf "$S2A_GATE_SUMMARY_DIR"
    exit "$rc"
}
