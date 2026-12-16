# shellcheck shell=bash
# 收尾行判据（12-15 门禁洞：测试程序在跑任何用例之前就退出 0，门禁照判绿——C# 测试步只看退出码，24 步抽查 14 步如此）。
# need_verdict <ERE> <命令…>：照常跑命令、照常打出输出；命令退出非 0 原样返回；退出 0 还要输出里有一行匹配 ERE（测试程序自己的
#   收尾 / 计数行，带计数的写成「[1-9][0-9]* 项通过、0 项失败」这类），否则打【红】返回 1。环境变量前缀用 env：need_verdict '…' env A=1 "$BIN"
need_verdict() {
    local want=$1 o rc; shift
    o=$("$@" 2>&1) && rc=0 || rc=$?   # 调用方开了 set -e 也要先打出输出再返回
    printf '%s\n' "$o"
    [ "$rc" = 0 ] || return "$rc"
    grep -Eq -- "$want" <<< "$o" && return 0
    echo "【红】退出 0 但输出里没有收尾行（要匹配：${want}）——用例没跑到或提前退出"
    return 1
}
