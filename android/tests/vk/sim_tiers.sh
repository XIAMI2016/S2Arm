#!/usr/bin/env bash
# 门禁手动：只能 Linux（非 Linux 退 75），要 Mesa lavapipe 并构建 Khronos profiles 层（约 3 分钟，要联网）；由 CI .github/workflows/android-vk.yml 跑（改到安卓 Vulkan 相关目录时 + 每天定时全量）
# 安卓 Vulkan 契约测试的「模拟机型」档（#429）：在 Mesa lavapipe 上用 Khronos VK_LAYER_KHRONOS_profiles
# 只「藏」能力，让 android/tests/vk/run.sh 走到真机上才会走的降级 / 拒绝分支。
# 档的定义在 android/tests/vk/profiles/s2a_sim_tiers.json：只按 Vulkan 规范的特性名 / 格式名手写，不含任何设备报告数据。
#
# 用法：
#   bash android/tests/vk/sim_tiers.sh            # 基线 + 全部模拟档
#   bash android/tests/vk/sim_tiers.sh no_bc ...  # 只跑点名的档（基线照跑）
#   bash android/tests/vk/sim_tiers.sh --list     # 只列这一片要跑什么（每行「档 部分」），不跑
# 环境：
#   S2A_VK_PROFILE_LAYER_DIR  已构建好的 profiles 层目录（含 VkLayer_khronos_profiles.json）；不给就按下面钉的版本构建
#   S2A_VK_PROFILES_CACHE     构建目录（默认 ${XDG_CACHE_HOME:-~/.cache}/s2arm/vk-profiles-<版本>）
#   S2A_SIM_SHARD             只跑一片，CI 按片并行（片的名单在 .github/workflows/android-vk.yml，sim_shard_test.sh 核各片合起来恰好是全部）：
#                               main-<k>of<n>      基线与各档里序号 % n == k 的，跑 run.sh 的主套件（各档「走对分支」的日志判据都在主套件里）
#                               fixtures-<k>of<n>  基线与全部档，跑 run.sh 独立夹具里的第 k/n 份
#                             为什么按部分切、不按档切（12-13）：编译的内容与档无关，按档切时每片都要把全部六百来个目标编一遍，
#                             后端源一改（main 上约四成的轮次）每片先花二十多分钟编译就撞时限；同一份夹具放在同一片里跑完所有档，只编一次
# 退出码：0 全部符合期望；1 有档不符（测试失败）；75 环境不齐（缺系统包 / 层构建不出来），不记成测试失败。
set -euo pipefail

repo=$(cd "$(dirname "$0")/../../.." && pwd)
tiers_json="$repo/android/tests/vk/profiles/s2a_sim_tiers.json"
# Vulkan-Profiles 钉版本（header 1.4.368）。改版本要同时确认各档期望仍成立。
profiles_sha=b502e9b0d7508e06e6300af272548cf0ee32f380
profiles_url=https://github.com/KhronosGroup/Vulkan-Profiles.git

all=(no_bc no_d24 no_vertex_stores no_clip_distance no_int16 no_dual_src_blend no_calibrated_timestamps no_mirror_clamp no_exact16 no_depth_clamp no_vertex_divisor no_custom_border no_minmax ssbo_align_256 no_fmt_filter_blend no_sparse)
list=; if [ "${1:-}" = --list ]; then list=1; shift; fi
want=("$@"); [ ${#want[@]} -gt 0 ] || want=("${all[@]}")
for t in "${want[@]}"; do
    case " ${all[*]} " in *" $t "*) ;; *) echo "未知档：${t}（可用：${all[*]}）" >&2; exit 64 ;; esac
done
run_baseline=1
# 一轮十几次 run.sh 共用一份 TBUF 编译链产物（第一次缺了就出，之后复用；run.sh 只在这个变量下复用）
export S2A_TBUF_REUSE=1
# 夹具自带的反证段只在基线跑（12-15；段标记由夹具与 run.sh neg_relabel 打，本脚本自己不做反证）：各档在 run_tier 里设 S2A_SIM_TIER，最重的几个夹具见到它就跳过自己的反证段、打一行「模拟档 X 不重跑」。
#   反证段证的是「断言抓得住改坏」，断言代码与模拟哪一档无关；各档要证的是能力缺口下主路径照样对，由主检查逐档跑、逐档报射程。
#   各档重跑同一批变异只多耗时：libpack-ssbo-window 一档 128 秒里 96 秒是反证段，bc-shadow-sub 57 秒里 46 秒、teximg-pre 52 秒里 51 秒，
#   fixtures-1of8 一片约 35 分钟撞 40 分钟被掐；改后同片 349 秒。门禁、基线、单跑都不设 S2A_SIM_TIER，反证段照跑
# 独立夹具按核数同时跑（fixture_pool.sh）：run.sh 不在门禁里缺省逐个跑，12-14 CI 的 fixtures-3of8 每档约 165 秒、15 遍撞 40 分钟被掐
export S2A_VK_JOBS=${S2A_VK_JOBS:-$(nproc 2>/dev/null || echo 1)}
part=   # 交给 run.sh 的 S2A_VK_PART：空 = 整个默认档
if [ -n "${S2A_SIM_SHARD:-}" ]; then
    if ! [[ "$S2A_SIM_SHARD" =~ ^(main|fixtures)-([0-9]+)of([1-9][0-9]*)$ ]] || [ "${BASH_REMATCH[2]}" -ge "${BASH_REMATCH[3]}" ]; then
        echo "S2A_SIM_SHARD 要写成 main-<k>of<n> 或 fixtures-<k>of<n>（0 <= k < n）：${S2A_SIM_SHARD}" >&2; exit 64
    fi
    part=${BASH_REMATCH[1]} shard_k=${BASH_REMATCH[2]} shard_n=${BASH_REMATCH[3]}
    if [ "$part" = main ]; then   # 基线算第 0 个，各档从 1 起
        picked=()
        for i in "${!want[@]}"; do [ $(((i + 1) % shard_n)) -ne "$shard_k" ] || picked+=("${want[$i]}"); done
        want=(${picked[@]+"${picked[@]}"})
        [ "$shard_k" -eq 0 ] || run_baseline=0
    else
        part=fixtures:$shard_k/$shard_n
    fi
    [ -n "$list" ] || echo "分片 ${S2A_SIM_SHARD}：基线$([ "$run_baseline" -eq 1 ] && echo 跑 || echo 不跑)，档 ${want[*]:-（无）}"
fi
if [ -n "$list" ]; then
    # 独立夹具装箱按条件选用时表的列（run.sh vk_fixture_shard）：基线不设 S2A_SIM_TIER，各档设，逐档列才与实跑一致
    for t in $([ "$run_baseline" -eq 0 ] || echo 基线) ${want[@]+"${want[@]}"}; do
        if [ "$t" = 基线 ]; then parts=$(env -u S2A_SIM_TIER S2A_VK_PART=$part bash "$repo/android/tests/vk/run.sh" --list) || exit 1
        else parts=$(S2A_SIM_TIER=$t S2A_VK_PART=$part bash "$repo/android/tests/vk/run.sh" --list) || exit 1; fi
        for p in $parts; do echo "$t $p"; done
    done
    exit 0
fi

env_missing() { echo "【环境不齐】$*" >&2; exit 75; }

if [ "$(uname -s)" != Linux ]; then env_missing "模拟档只在 Linux（含 WSL）上跑：要 Mesa lavapipe 与 profiles 层"; fi
any() { local p; for p in "$@"; do [ -e "$p" ] && return 0; done; return 1; }
any /usr/share/vulkan/icd.d/lvp_icd*.json "$HOME"/.local/share/vulkan/icd.d/lvp_icd*.json \
    || [ -n "${S2A_LAVAPIPE_ICD:-}" ] || env_missing "缺 lavapipe ICD（apt: mesa-vulkan-drivers）"
any /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json "$HOME"/.local/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json \
    || [ -n "${S2A_VK_LAYER_DIR:-}" ] || env_missing "缺 Khronos validation 层（apt: vulkan-validationlayers）"
for t in cc glslc python3 timeout vulkaninfo; do
    command -v "${t}" >/dev/null || env_missing "缺 ${t}（apt: build-essential glslc python3 coreutils vulkan-tools）"
done
any /usr/lib/*/libvulkan.so /usr/lib/libvulkan.so || env_missing "缺 Vulkan 加载器开发包（apt: libvulkan-dev）"

layer_dir=${S2A_VK_PROFILE_LAYER_DIR:-}
if [ -z "$layer_dir" ]; then
    for t in git cmake ninja c++; do
        command -v "${t}" >/dev/null || env_missing "构建 profiles 层缺 ${t}（apt: git cmake ninja-build build-essential）"
    done
    python3 -c 'import jsonschema, pyparsing' 2>/dev/null || env_missing "构建 profiles 层缺 Python 模块（apt: python3-jsonschema python3-pyparsing）"
    [ -f /usr/include/json/json.h ] || [ -f /usr/include/jsoncpp/json/json.h ] || env_missing "构建 profiles 层缺 jsoncpp（apt: libjsoncpp-dev）"
    src=${S2A_VK_PROFILES_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/s2arm/vk-profiles-${profiles_sha:0:12}}
    # 两份 sim_tiers 同时首次构建同一缓存目录会互相踩：持锁构建，拿到锁再看一次（别人可能刚建好）
    command -v flock >/dev/null || env_missing "缺 flock（apt: util-linux）"
    mkdir -p "$(dirname "$src")"
    exec 9>"$src.lock"; flock 9
    if [ ! -f "$src/build/layer/VkLayer_khronos_profiles.json" ]; then
        echo "构建 VK_LAYER_KHRONOS_profiles @ ${profiles_sha:0:12} → $src"
        {
            mkdir -p "$src" && cd "$src" &&
            { [ -d .git ] || git init -q; } &&
            git fetch -q --depth 1 "$profiles_url" "$profiles_sha" &&
            git checkout -q FETCH_HEAD &&
            cmake -S . -B build -G Ninja -D CMAKE_BUILD_TYPE=Release -D BUILD_TESTS=OFF -D UPDATE_DEPS=ON >build.log 2>&1 &&
            cmake --build build -j"$(nproc)" >>build.log 2>&1
        } || { tail -20 "$src/build.log" >&2 2>/dev/null || true; env_missing "profiles 层构建失败（见上面的构建日志尾部；常见原因：没网拉不到依赖）"; }
        cd "$repo"
    fi
    flock -u 9; exec 9>&-
    layer_dir=$src/build/layer
fi
[ -f "$layer_dir/VkLayer_khronos_profiles.json" ] || env_missing "$layer_dir 下没有 VkLayer_khronos_profiles.json"

out=$(mktemp -d "${TMPDIR:-/tmp}/s2a-vk-sim.XXXXXX")
# 退出码非 0（红 / 环境不齐）时留下整个目录（各档 run.sh 原始日志、宿主档、展开后的模拟档），最后一行打路径；只有全绿才删
trap 'rc=$?; if [ "$rc" -eq 0 ]; then rm -rf "$out"; else echo "日志留在：${out}（退出码 ${rc}）" >&2; fi' EXIT
# 每次在自己的检出里跑（两片同检出并行会互删 build/ 下的夹具、互写 dotnet 产物；见 sim_tree.sh）
. "$repo/android/tests/vk/sim_tree.sh"
src_repo=$repo
sim_tree_make "$src_repo" "$out/tree" || { echo "【红】建独立检出失败（$src_repo → $out/tree）" >&2; exit 1; }
# 独立检出不论红绿都拆（源码副本，不是日志）；日志目录照上面的规则留
trap 'rc=$?; sim_tree_drop "$src_repo" "$out/tree"; if [ "$rc" -eq 0 ]; then rm -rf "$out"; else echo "日志留在：${out}（退出码 ${rc}）" >&2; fi' EXIT
repo=$out/tree; tiers_json="$repo/android/tests/vk/profiles/s2a_sim_tiers.json"
# 调用方开了编译缓存（CI：s2a_ccache_on "$PWD"）→ 改指独立检出：ccache 按 CCACHE_BASEDIR 把路径改成相对，换了检出照样命中原检出编过的
if [ -n "${CCACHE_BASEDIR:-}" ] && [ "$CCACHE_BASEDIR" = "$src_repo" ]; then
    . "$repo/tools/cc_cache.sh"; s2a_ccache_on "$repo"
fi
if [ -n "$SIM_TREE_REV" ]; then echo "独立检出：${repo}（${SIM_TREE_REV:0:12}$([ "$SIM_TREE_REV" = "$(git -C "$src_repo" rev-parse HEAD)" ] || echo '，含未提交改动')）"
else echo "独立目录：${repo}（${src_repo} 不是 git 检出，整树拷贝、不含 build/）"; fi
prof_dir=$out/profiles
mkdir -p "$prof_dir"
# 手写档只列要藏的格式；格式表其余部分按宿主 lavapipe 自己的补全（见 sim_profile.py）。
icd=${S2A_LAVAPIPE_ICD:-}
if [ -z "$icd" ]; then
    for f in "$HOME"/.local/share/vulkan/icd.d/lvp_icd*.json /usr/share/vulkan/icd.d/lvp_icd*.json; do
        [ -f "$f" ] && { icd=$f; break; }
    done
fi
VK_DRIVER_FILES=$icd VK_ICD_FILENAMES=$icd VK_INSTANCE_LAYERS= vulkaninfo --json -o "$out/host.json" >"$out/vulkaninfo.log" 2>&1 \
    || { cat "$out/vulkaninfo.log" >&2; env_missing "vulkaninfo --json 在 lavapipe 上跑不出宿主档"; }
python3 "$repo/android/tests/vk/sim_profile.py" "$out/host.json" "$tiers_json" "$prof_dir/s2a_sim_tiers.json" \
    || { echo "【红】展开模拟档失败" >&2; exit 1; }

fails=0
red() { echo "【红】$1：$2" >&2; fails=$((fails + 1)); }
has() { grep -qF -- "$2" "$1"; }
# 日志里各遍整套的检查数之和（t_backend_vk 汇总行「共 N 项检查」，一次 run.sh 跑好几遍整套）。绿要同时报射程：一项没判就是红
checks() { sed -n 's/.*处不符，共 \([0-9][0-9]*\) 项检查.*/\1/p' "$1" | awk '{ s += $1 } END { print s + 0, NR }'; }

# $1 档名（空 = 基线，不挂层）$2 日志；其余参数是额外环境变量
# 失败时打什么：CI 日志只留这里打的。run.sh 一次跑好几遍整套（缺省 / 两级回放开 / 备忘关…），出错的用例行（FAIL 文件:行）
# 往往在日志中段，末尾 40 行只剩汇总「红（N 处不符）」看不出是哪条（11-17 run 44072797348）。先打全日志里的 FAIL / 【红】行
# （带日志行号，最多 40 条），再打末尾 40 行。
show_fail() {
    # FAIL 行单独先打：绿的整套本来就有十来条预期的【红】（驱动缺特性的具名跳过），混在一起取前 40 条会把真正的 FAIL 挤掉。
    echo "  日志：${1}；FAIL 行（行号:内容，最多 40 条）：" >&2
    local hits; hits=$(grep -nE '^FAIL ' "$1" || true)
    if [ -n "$hits" ]; then printf '%s\n' "$hits" | head -40 >&2; else echo "    （没有 FAIL 行）" >&2; fi
    echo "  【红】行（最多 40 条）：" >&2
    hits=$(grep -n '【红】' "$1" || true)
    if [ -n "$hits" ]; then printf '%s\n' "$hits" | head -40 >&2; else echo "    （没有【红】行）" >&2; fi
    echo "  末尾 40 行：" >&2
    tail -40 "$1" >&2
}
run_tier() {
    local tier=$1 log=$2; shift 2
    set -- "$@" S2A_VK_PART="$part"
    local capabilities=SIMULATE_FEATURES_BIT,SIMULATE_FORMATS_BIT
    [ "$tier" != ssbo_align_256 ] || capabilities+=,SIMULATE_PROPERTIES_BIT
    set +e
    if [ -z "$tier" ]; then
        (cd "$repo" && env "$@" bash android/tests/vk/run.sh) >"$log" 2>&1
    else
        (cd "$repo" && env S2A_SIM_TIER="$tier" S2A_VK_PROFILE_LAYER_DIR="$layer_dir" \
            VK_KHRONOS_PROFILES_PROFILE_DIRS="$prof_dir" \
            VK_KHRONOS_PROFILES_PROFILE_NAME="VP_S2A_SIM_$tier" \
            VK_KHRONOS_PROFILES_SIMULATE_CAPABILITIES="$capabilities" \
            VK_KHRONOS_PROFILES_DEBUG_REPORTS=DEBUG_REPORT_ERROR_BIT \
            "$@" bash android/tests/vk/run.sh) >"$log" 2>&1
    fi
    local rc=$?
    set -e
    if grep -q "PROFILES ERROR" "$log"; then
        red "${tier:-基线}" "profiles 层报错，档没有按定义生效："
        grep "PROFILES ERROR" "$log" | head -5 >&2
    fi
    return $rc
}

# 档 → 期望。每档都核两件事：层确实藏掉了能力（日志里的路由 / 能力行），代码走对了分支（run.sh 退出码）。
check_tier() {
    local tier=$1 log="$out/$1.log" rc=0 ex=
    case "$tier" in   # 这几档靠去掉设备扩展来模拟
        no_calibrated_timestamps) ex=VK_KHR_calibrated_timestamps,VK_EXT_calibrated_timestamps ;;
        no_vertex_divisor) ex=VK_KHR_vertex_attribute_divisor,VK_EXT_vertex_attribute_divisor ;;
        no_mirror_clamp) ex=VK_KHR_sampler_mirror_clamp_to_edge ;;
        no_exact16) ex=VK_EXT_4444_formats ;;
        no_custom_border) ex=VK_EXT_custom_border_color ;;
        no_minmax) ex=VK_EXT_sampler_filter_minmax ;;
    esac
    run_tier "$tier" "$log" ${ex:+VK_KHRONOS_PROFILES_EXCLUDE_DEVICE_EXTENSIONS="$ex"} || rc=$?
    case "$part/$tier" in
        fixtures:*) [ "$rc" -eq 0 ] || red "$tier" "run.sh 独立夹具 rc=${rc}" ;;
        *) check_main "$tier" "$log" "$rc" ;;
    esac
    report "$tier" "$log"
}
# 主套件（或整个默认档）那一份：run.sh 退出码 + 日志里的路由 / 能力 / 拒绝行
check_main() {
    local tier=$1 log=$2 rc=$3
    case "$tier" in
        ssbo_align_256)
            [ "$rc" -eq 0 ] || red ssbo_align_256 "run.sh rc=${rc}，期望回放与校验层通过"
            has "$log" "minStorageBufferOffsetAlignment=256 " || red ssbo_align_256 "没有观察到模拟对齐 256"
            has "$log" "PASS replay storage buffer window: align 256," || red ssbo_align_256 "256 对齐回放像素 / 范围检查未通过" ;;
        no_bc)
            [ "$rc" -eq 0 ] || red no_bc "run.sh rc=${rc}，期望契约绿"
            has "$log" "vk BC route: native=0x0000 compute=0xffff" || red no_bc "没看到 BC 全走计算解码（native=0x0000 compute=0xffff）" ;;
        no_d24)
            [ "$rc" -eq 0 ] || red no_d24 "run.sh rc=${rc}，期望契约绿、0 条 validation"
            has "$log" "vk depth route: D24S8->D32S8 X8D24->D32" || red no_d24 "没看到 D24 换 D32 存储（#422）" ;;
        no_vertex_stores)
            [ "$rc" -eq 0 ] || red no_vertex_stores "run.sh rc=${rc}，期望发行宏下仍建得了设备、契约绿"
            has "$log" "vertexPipelineStoresAndAtomics=0" || red no_vertex_stores "层没藏住 vertexPipelineStoresAndAtomics"
            has "$log" "【红】设备没启用 vertexPipelineStoresAndAtomics" || red no_vertex_stores "没看到顶点阶段写存储按特性点名报红（#1072）"
            has "$log" "C1072a 缺特性时 UNSUPPORTED 并点名特性" || red no_vertex_stores "C1072a 没跑完" ;;
        no_clip_distance)
            [ "$rc" -eq 0 ] || red no_clip_distance "run.sh rc=${rc}，期望契约绿、0 条 validation"
            has "$log" "shaderClipDistance=0 shaderCullDistance=0" || red no_clip_distance "层没藏住 shaderClipDistance / shaderCullDistance"
            has "$log" "【红】设备没启用 shaderClipDistance" || red no_clip_distance "没看到写裁剪距离按特性点名报红（#1072）"
            has "$log" "C1072a 缺特性时 UNSUPPORTED 并点名特性" || red no_clip_distance "C1072a 没跑完" ;;
        no_int16)
            [ "$rc" -eq 0 ] || red no_int16 "run.sh rc=${rc}，期望没有 shaderInt16 也建得了设备、契约绿、0 条 validation（#1340）"
            has "$log" "C1340 16 位整数按程序要求：设备 shaderInt16=0" || red no_int16 "层没藏住 shaderInt16"
            has "$log" "C1340 缺 shaderInt16 时声明 Int16 的模块具名拒收，不声明的照常建" || red no_int16 "C1340 没跑完" ;;
        no_dual_src_blend)
            [ "$rc" -eq 0 ] || red no_dual_src_blend "run.sh rc=$rc"
            has "$log" "C69 双源混合：设备 dualSrcBlend=0" || red no_dual_src_blend "C69 没在缺 dualSrcBlend 的设备上跑（应按规定报 UNSUPPORTED）" ;;
        no_calibrated_timestamps)
            [ "$rc" -eq 0 ] || red no_calibrated_timestamps "run.sh rc=$rc"
            has "$log" "calibrated_timestamps=0" || red no_calibrated_timestamps "层没去掉校准时间戳扩展（期望走完成点兜底）" ;;
        no_vertex_divisor)
            [ "$rc" -eq 0 ] || red no_vertex_divisor "run.sh rc=$rc"
            has "$log" "vk vertex divisor: enabled=0" || red no_vertex_divisor "层没去掉 KHR/EXT vertex_attribute_divisor"
            has "$log" "C977b 实例除数：本设备没有可用的 KHR/EXT vertex_attribute_divisor，除数 2 具名 UNSUPPORTED" || red no_vertex_divisor "C977b 没在缺除数扩展的设备上具名报 UNSUPPORTED（不能静默退回每实例一次）" ;;
        no_mirror_clamp)
            [ "$rc" -eq 0 ] || red no_mirror_clamp "run.sh rc=${rc}，期望契约绿"
            has "$log" "C976m 镜像夹取：设备 mirror_clamp_to_edge=0" || red no_mirror_clamp "层没去掉 VK_KHR_sampler_mirror_clamp_to_edge"
            has "$log" "C976m 没有扩展：MIRROR_CLAMP_TO_EDGE 建采样器 rc=-1002（sampler_mirror_clamp_to_edge" || red no_mirror_clamp "缺扩展时 MIRROR_CLAMP_TO_EDGE 没回 UNSUPPORTED（#976：不静默换别的环绕）" ;;
        no_exact16)
            [ "$rc" -eq 0 ] || red no_exact16 "run.sh rc=${rc}，期望契约绿（16 位打包格式走退回格式 + 通道补偿）"
            has "$log" "vk packed16 route: 4444=0" || red no_exact16 "层没去掉 VK_EXT_4444_formats"
            for f in RGBA4 RGB565 A1BGR5; do
                grep -qE "C975 ${f}：设备 路由 vk=[0-9]+ 通道补偿=1" "$log" || red no_exact16 "C975 ${f} 没在设备路由上走退回格式"
                has "$log" "C975 ${f} 渲染目标：退回格式具名拒绝" || red no_exact16 "C975 ${f} 当渲染目标没具名报红"
            done ;;
        no_custom_border)
            [ "$rc" -eq 0 ] || red no_custom_border "run.sh rc=${rc}，期望契约绿"
            has "$log" "C976b 自定义边框色：设备 custom_border=0" || red no_custom_border "层没去掉 VK_EXT_custom_border_color"
            # 缺扩展时就近取内置三档照常建采样器、不丢绘制（bc62c3a81，Pura X / Maleoon 920 实例），具名黄色计数 sampler_border_color_nearest 由 t_backend_vk C976b 核
            has "$log" "C976b 没有扩展：自定义边框色就近建采样器 rc=0" || red no_custom_border "缺扩展时自定义边框色没有就近建成采样器（bc62c3a81：不再回 UNSUPPORTED 丢绘制）" ;;
        no_minmax)
            [ "$rc" -eq 0 ] || red no_minmax "run.sh rc=$rc"
            has "$log" "vk sampler minmax: enabled=0" || red no_minmax "层没去掉 VK_EXT_sampler_filter_minmax"
            has "$log" "C976r 没有扩展：min 归约建采样器 rc=-1002（sampler_reduction_min：" || red no_minmax "C976r 没在缺扩展的设备上具名报 UNSUPPORTED" ;;
        no_fmt_filter_blend)
            [ "$rc" -eq 0 ] || red no_fmt_filter_blend "run.sh rc=$rc"
            has "$log" "sim fmt caps: RGBA16 filter=0 R32F blend=0" || red no_fmt_filter_blend "后端没如实报 RGBA16 不能过滤 / R32F 不能混合（核心据此退最近点 / 关混合）" ;;
        no_sparse)
            [ "$rc" -eq 0 ] || red no_sparse "run.sh rc=${rc}，缺稀疏驻留仍应建得了设备"
            grep -qE "vk sparse: binding=.* image2D=0 .* enabled=0 alias_enabled=0" "$log" || red no_sparse "未观察到稀疏特性关闭" ;;
        no_depth_clamp)
            [ "$rc" -eq 0 ] || red no_depth_clamp "run.sh rc=${rc}，缺 depthClamp 仍应建得了设备、契约绿"
            has "$log" "vk depthClamp: 设备不支持深度夹取，要夹深度的绘制按不夹照画" || red no_depth_clamp "没看到设备对缺 depthClamp 的具名说明（D-BYB9 / D-7QBR）" ;;
        *) echo "未知档：${tier}（可用：${all[*]}）" >&2; exit 64 ;;
    esac
}
# 一档（或基线）判完打一行：绿要带射程——主套件报检查数，独立夹具报个数
report() {
    local tier=$1 log=$2 t=$((SECONDS - start)) n p fx=
    read -r n p < <(checks "$log")
    if [[ "$part" == fixtures:* ]]; then
        fx=$(sed -n 's/^独立夹具 .*：跑了 \([0-9][0-9]*\) 个，红 [0-9][0-9]* 个.*$/\1/p' "$log")
        [ "${fx:-0}" -gt 0 ] || red "$tier" "一个独立夹具都没跑（日志里没有「跑了 N 个」）"
    else
        [ "$n" -gt 0 ] || red "$tier" "一项检查都没判（日志里没有「共 N 项检查」）"
    fi
    # 12-17 各夹具实测用时常打进 job 日志（一档一行，名=秒，空格分隔）：按耗时装箱分片的用时表由脚本从这些行生成，不靠人手
    if [ "$part" != main ] && grep -q '^夹具用时 [0-9]*s：' "$log"; then   # 不分片整跑也含独立夹具，一样打
        echo "夹具用时表｜${tier}｜$(sed -n 's/^夹具用时 \([0-9][0-9]*\)s：\(.*\)$/\2=\1/p' "$log" | tr '\n' ' ' | sed 's/ $//')"
    fi
    if [ "$fails" -ne "$before" ]; then show_fail "$log"
    elif [ -n "$fx" ]; then echo "【绿】${tier}（${t}s，独立夹具 ${fx} 个$(sed -n 's/^独立夹具 .*\(，不适用 [0-9][0-9]* 个\)$/\1/p' "$log")）"
    else echo "【绿】${tier}（${t}s，检查 ${n} 项 / 整套 ${p} 遍）"; fi
}


if [ "$run_baseline" -eq 1 ]; then
    start=$SECONDS; before=$fails
    rc=0; run_tier "" "$out/baseline.log" || rc=$?
    if [ "$rc" -eq 2 ] && grep -q "找不到" "$out/baseline.log"; then
        cat "$out/baseline.log" >&2; env_missing "run.sh 找不到依赖（见上）"
    fi
    [ "$rc" -eq 0 ] || red 基线 "run.sh rc=$rc"
    report 基线 "$out/baseline.log"
fi

for tier in ${want[@]+"${want[@]}"}; do
    start=$SECONDS; before=$fails
    check_tier "$tier"
done

if [ "$fails" -ne 0 ]; then echo "【红】模拟机型档：$fails 处不符" >&2; exit 1; fi
echo "【绿】模拟机型档：$([ "$run_baseline" -eq 1 ] && echo '基线 + ')${want[*]:-（本片无档）} 全部符合期望（profiles 层 ${profiles_sha:0:12}）"
