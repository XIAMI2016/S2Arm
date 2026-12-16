#!/usr/bin/env bash
# 门禁只看：runtime/src/* runtime/include/* runtime/rewriter/* platform/* graphics/track/* graphics/nvn/gfx/nvn/* graphics/nvn/gfx/tex/* graphics/nvn/replay/* android/native/* android/codecs/* android/third_party/libadrenotools/* android/core-link/*.cmake android/CMakeLists.txt android/app/src/main/java/org/s2arm/android/NativeBridge.java android/app/src/main/java/org/s2arm/android/TouchInputBridge.java android/tools/ndk_toolchain.sh android/tools/versions.sh android/docker/Dockerfile
# 安卓构建 CMake 实际编的全部源只编不跑（配置约 2 秒、生成文件约 3 秒、本机并行编约 5 秒）：bash tests/android_runtime_build_test.sh
# 起因（11-12）：一笔只改 runtime/src/pack_apply.c 的提交在安卓构建里 -Werror=unused-function 编不过（iOS 专用函数没进平台条件），
#   合入前层没拦住——改 runtime/src 的支不路由到任何安卓原生编译，合进 main 后安卓出包才红。
# 做法：用固定版本的 NDK（android/tools/versions.sh 从 android/docker/Dockerfile 读）与固定版本的 CMake 按出包同一组开关
#   （pack/targets/android/package.py：game 模式、正式构建、VK 引擎 + nvk 新回放层、静态服务层）配置 android/CMakeLists.txt，
#   编译参数与源文件清单一律取 CMake 导出的 compile_commands.json（全部目标、全部条目），不在这里另抄一份，
#   先按 build.ninja 跑 CMake 的生成步（s2a_jni_abi.h、nvn_names_android.c 等），再逐个 -c 编一遍（不链接：静态服务层归档 / 编解码库不在合入前层）。
#   覆盖核对（12-10）：原先只编 Runtime.cmake 的 s2a_android_game_sources（65 个），Vulkan 后端 backend_vulkan.c 等 131 个
#   s2arm_android 自己的源不在里面——发版挑 Mali 诊断改 backend_vulkan.c 时这一步编不到它。现在编的集合必须等于
#   compile_commands 的全部条目（链接探针占位除外），且 Runtime.cmake 列的每个源都在里面，少一个就红。
#   静态服务层用 S2A_ANDROID_LINK_PROBE 代替（CMakeLists 里与 static 分支给 game 源同一组宏 S2A_CS_STATIC=1）。
# 退出：0 全过；1 有文件编不过（打出报错）；75 环境未就绪（缺 NDK / CMake，已登记 tools/contrib_tools.tsv「Android NDK」）。
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd -P); cd "$R"
. android/tools/ndk_toolchain.sh
t0=$(date +%s)

NDK=$(s2a_ndk_resolve) || {
  echo "android_runtime_build：没找到 Android NDK ${S2A_ANDROID_NDK}（ANDROID_NDK_HOME / ANDROID_NDK / ANDROID_NDK_ROOT 都没设，"
  echo "  SDK 下的 ndk/${S2A_ANDROID_NDK} 也找不到，查找顺序见 android/tools/ndk_toolchain.sh 的 s2a_ndk_resolve），没跑（环境未就绪）"
  echo "  装法：$(s2a_sdkmanager_hint)"; exit 75; }
TC=$NDK/build/cmake/android.toolchain.cmake
CC=$(s2a_ndk_clang "$NDK" 29 2> /dev/null) || CC=
if [ ! -f "$TC" ] || [ -z "$CC" ] || [ ! -x "$CC" ]; then
  echo "android_runtime_build：NDK ${NDK} 不完整（缺 build/cmake/android.toolchain.cmake 或 aarch64 clang），没跑（环境未就绪）"; exit 75
fi
# CMake：优先 SDK 里的固定版本（与 NDK 同一个 SDK 根，或 ANDROID_HOME / ANDROID_SDK_ROOT），其次 PATH 上的 cmake + ninja
CMAKE= NINJA=
for d in "$NDK/../../cmake/$S2A_ANDROID_CMAKE/bin" "${ANDROID_HOME:-/nonexistent}/cmake/$S2A_ANDROID_CMAKE/bin" \
         "${ANDROID_SDK_ROOT:-/nonexistent}/cmake/$S2A_ANDROID_CMAKE/bin"; do
  [ -x "$d/cmake" ] && [ -x "$d/ninja" ] && { CMAKE=$d/cmake; NINJA=$d/ninja; break; }
done
if [ -z "$CMAKE" ]; then CMAKE=$(command -v cmake || true); NINJA=$(command -v ninja || true); fi
if [ -z "$CMAKE" ] || [ -z "$NINJA" ]; then
  echo "android_runtime_build：没找到 CMake ${S2A_ANDROID_CMAKE} + ninja（SDK 的 cmake/${S2A_ANDROID_CMAKE}/bin 或 PATH），没跑（环境未就绪）"
  echo "  装法：$(s2a_sdkmanager_hint)"; exit 75
fi

T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
# 源文件清单：CMake 自己求值 Runtime.cmake 的函数，一行一个
cat > "$T/list.cmake" << EOF
include("$R/android/core-link/Runtime.cmake")
s2a_android_game_sources(srcs)
list(JOIN srcs "\n" out)
file(WRITE "$T/sources.txt" "\${out}\n")
EOF
"$CMAKE" -P "$T/list.cmake"
# 链接探针源只占 S2A_ANDROID_LINK_PROBE 的位（配置不读内容、这里也不编它）
: > "$T/link_probe.c"
if ! "$CMAKE" -S android -B "$T/b" -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" -DCMAKE_TOOLCHAIN_FILE="$TC" \
     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
     -DS2A_ANDROID_NATIVE_MODE=game -DS2A_ANDROID_VK_ENGINE=ON -DS2ARM_ANDROID_VK_BACKEND=nvk \
     -DS2A_ANDROID_LINK_PROBE="$T/link_probe.c" > "$T/configure.log" 2>&1; then
  cat "$T/configure.log"; echo "android_runtime_build：CMake 配置 android/CMakeLists.txt 失败（见上）"; exit 1
fi

# CMake 的生成步（自定义命令的产物，不含 .util 伪目标）：编之前先生成，否则引它们的源找不到头 / 源文件
"$NINJA" -C "$T/b" -t targets all | awk -F': ' '$2 == "CUSTOM_COMMAND" && $1 !~ /\.util$/ && $1 !~ /^\// { print $1 }' > "$T/gen.txt"
if [ -s "$T/gen.txt" ] && ! xargs "$NINJA" -C "$T/b" < "$T/gen.txt" > "$T/gen.log" 2>&1; then
  cat "$T/gen.log"; echo "android_runtime_build：CMake 生成步失败（见上）"; exit 1
fi
python3 - "$T/b/compile_commands.json" "$T/sources.txt" "$T/obj" "$(s2a_jobs)" "$R" "$T/link_probe.c" << 'PY'
import concurrent.futures as cf, json, os, shlex, subprocess, sys
db, listing, objdir, jobs, root, probe = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5], os.path.realpath(sys.argv[6])
game = [os.path.realpath(l) for l in open(listing).read().split('\n') if l.strip()]
cmds = {}
for e in json.load(open(db)):
    cmds[os.path.realpath(os.path.join(e['directory'], e['file']))] = e
# 要编的 = compile_commands 的全部条目，只去掉链接探针占位（空文件，代替静态服务层）
srcs = sorted(f for f in cmds if f != probe)
# 覆盖核对：Runtime.cmake 列的源都要在里面；编的集合要等于全部条目减探针（少一个就红）
missing = [s for s in game if s not in srcs]
uncovered = sorted(set(cmds) - set(srcs) - {probe})
if not game or not srcs or missing or uncovered:
    if missing: print('android_runtime_build：Runtime.cmake 列的源不在要编的集合里：' + ' '.join(os.path.relpath(s, root) for s in missing))
    if uncovered: print('android_runtime_build：CMake 实际编的源有没编到的：' + ' '.join(os.path.relpath(s, root) for s in uncovered))
    if not game: print('android_runtime_build：Runtime.cmake 清单为空')
    if not srcs: print('android_runtime_build：compile_commands 没有可编的条目')
    sys.exit(1)
os.makedirs(objdir, exist_ok=True)

def build(i_src):
    i, src = i_src
    e = cmds[src]
    argv = e['arguments'] if 'arguments' in e else shlex.split(e['command'])
    k = argv.index('-o')
    argv = argv[:k + 1] + [os.path.join(objdir, f'{i}.o')] + argv[k + 2:]
    p = subprocess.run(argv, cwd=e['directory'], capture_output=True, text=True)
    return src, p.returncode, p.stdout + p.stderr

bad = []
with cf.ThreadPoolExecutor(max(1, jobs)) as ex:
    for src, rc, out in ex.map(build, enumerate(srcs)):
        if rc:
            bad.append(src)
            print(f'── 编不过：{os.path.relpath(src, root)}\n{out.rstrip()}')
if bad:
    print(f'android_runtime_build：{len(bad)}/{len(srcs)} 个文件编不过：' + ' '.join(os.path.relpath(s, root) for s in bad))
    sys.exit(1)
print(f'{len(srcs)} {len(cmds)} {len(game)}', file=open(os.path.join(objdir, 'count'), 'w'))
PY
read -r n all game < "$T/obj/count"
echo "android_runtime_build 单测全过：${n} 个文件（CMake 全部 ${all} 条编译命令减链接探针，含 Runtime.cmake 游戏源 ${game} 个）用 NDK ${S2A_ANDROID_NDK} 编过，用时 $(( $(date +%s) - t0 )) 秒"
