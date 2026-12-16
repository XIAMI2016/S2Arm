#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Linux 启动器发版预编件（同 launchers/windows/bundle_prepare_win.py 的口径与目录名，去掉 .exe）：一份同时供出 iPhone 包和安卓包。
在 x86_64 Linux 出包机上（要 clang / clang++ / make / cmake / ninja / cargo，.NET SDK 由 android/cs/build.sh --prepare-sdk 按钉版引导，
改写器另要 S2A_REWRITER_DEPS 或本树 build/rewriter-deps）；发版走 launchers/linux/build_portable.sh，在低 glibc 容器里跑本脚本：
  python3 launchers/linux/bundle_prepare_linux.py <目标>     → <目标>/Binaries/Prepare/（不许已存在：不混旧件）
出包作业设 S2A_PREBUILT_TOOLS=<目标>/Binaries/Prepare 后各使用方直接用预编件、不现编：
  两种包都用：
  romfs/romfs_index                     RomFS 索引（pack/orch/stages.py、services/romfs_index.sh）
  nx_unpack/nx_unpack + .src_digest     解包（oneclick_win.nx_unpack，身份 = nx_unpack_id）
  gamedec/gamedec + .src_digest         游戏自带解码器工具模式（oneclick_win.gamedec，身份 = gamedec_id）
  dsx/libdsx.so                         直连翻译库（graphics/dsx/Makefile 的 linux/libdsx.so）
  codecs/yaz0enc-<哈希>、libyaz0dec_<摘要>、libcrilayla_<摘要>  Yaz0 编 / 解、CRI 解压小库（名字即源码身份，同现编缓存名）
  rewriter/s2a-rewrite + .source        C 改写器（pack/rewriter.py prebuilt_path，.source = 源码指纹）
  安卓包：
  dsh_vklib/dsh_vklib + .src_digest + .vkfpv  安卓直连库的 Vulkan 库工具（graphics/tools/direct/vklib/dsh_vklib.py）
  iPhone 包：
  dsh_batch/dsh_batch + .src_digest + .xfp    Metal 出库
  spvc/…                                spirv-cross 库与命令行（Runtime/s2arm_env.sh 把 cli/bin 放进 PATH）
  astc/、codecs/<glsl_es>、glslang/glslangValidator   Apple TV 贴图与 OpenGL 款离线库
  devpush/s2a-devpush                   把资源包推进手机上的 App 容器
  prepare.json                          逐文件大小 + sha256（同 Windows / Mac 格式）
C# 件是 NativeAOT linux-x64 单文件：玩家机直接执行，不带 .NET 运行时。日志在 <仓库>/build/linux/prepare-logs/。
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "launchers/windows"))
sys.path.insert(0, str(ROOT / "translator"))
sys.path.insert(0, str(ROOT / "tools"))
import bundle_prepare_win as win   # noqa: E402  身份戳 / Vulkan 指纹核对 / 清单写法与 Windows 同一份
from pack.orch import oneclick_win   # noqa: E402
from pool_workers import env_jobs   # noqa: E402  并行路数唯一取法（J / S2A_JOBS，缺省本机核数）
from pack import rewriter   # noqa: E402

LOGS = ROOT / "build/linux/prepare-logs"


def run(args, log, env=None):
    LOGS.mkdir(parents=True, exist_ok=True)
    with open(LOGS / log, "w", encoding="utf-8") as f:
        p = subprocess.run([str(a) for a in args], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT, env=env)
    if p.returncode:
        tail = (LOGS / log).read_text(encoding="utf-8", errors="replace").strip().splitlines()[-5:]
        raise SystemExit(f"【红】{log}：rc={p.returncode}\n" + "\n".join(tail))


def dotnet():
    """钉版 .NET SDK（android/cs/build.sh 与安卓构建同一份：S2A_ANDROID_DOTNET，或按 SHA-512 引导到构建缓存）"""
    p = subprocess.run(["bash", ROOT / "android/cs/build.sh", "--print-dotnet"], capture_output=True, text=True)
    out = p.stdout.strip().splitlines()
    if p.returncode or not out or not os.access(out[-1], os.X_OK):
        raise SystemExit("【红】取不到 .NET SDK（android/cs/build.sh --print-dotnet）：" + (p.stdout + p.stderr).strip()[-400:])
    return out[-1]


def dotnet_publish(dn, project, out, log, aot=True):
    # NativeAOT 单文件（-r linux-x64）。romfs_index 的 PublishAot 写在工程里、不传 -p（同 Windows / Mac：服务层闭包含 netstandard2.0 生成器，全局属性会波及）
    run([dn, "publish", ROOT / project, "-c", "Release", "-nologo", "-r", "linux-x64", "-p:UseSharedCompilation=false",
         *(["-p:PublishAot=true"] if aot else []), "-o", out], log)


def build_glslang(work):
    """OpenGL 款直连库离线翻译要的 glslangValidator（translator/gl_shaders.py 认 GLSLANG）：同 Windows build_cli_win.sh，
    版本与 sha256 只从 graphics/third_party/glslang/build.sh 读，官方 tag 源码包经 android/tools/fetch_source.sh 取（按 sha256 校验），只编命令行目标。"""
    text = (ROOT / "graphics/third_party/glslang/build.sh").read_text(encoding="utf-8")
    m = re.search(r"^VER=([^;\s]+); *SHA=([0-9a-f]{64})", text, re.M)
    if not m:
        raise SystemExit("【红】graphics/third_party/glslang/build.sh 里读不出 VER / SHA")
    ver, sha = m.groups()
    url = f"https://github.com/KhronosGroup/glslang/archive/refs/tags/{ver}.tar.gz"
    fetch = subprocess.run(["bash", "-c", 'source "$1" && s2a_source_fetch "$2" "$3" "$4"', "_",
                            str(ROOT / "android/tools/fetch_source.sh"), f"glslang-{ver}.tar.gz", url, sha],
                           capture_output=True, text=True, cwd=ROOT)
    if fetch.returncode:
        raise SystemExit("【红】取不到 glslang 源码包：" + (fetch.stdout + fetch.stderr).strip()[-500:])
    tgz = fetch.stdout.strip().splitlines()[-1]
    shutil.rmtree(work, ignore_errors=True)
    (work / "src").mkdir(parents=True)
    subprocess.run(["tar", "-xzf", tgz, "-C", str(work / "src"), "--strip-components", "1"], check=True)
    run(["cmake", "-S", work / "src", "-B", work / "build", "-G", "Ninja" if shutil.which("ninja") else "Unix Makefiles",
         "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++", "-DBUILD_SHARED_LIBS=OFF",
         "-DENABLE_HLSL=OFF", "-DENABLE_OPT=OFF", "-DENABLE_GLSLANG_BINARIES=ON", "-DGLSLANG_TESTS=OFF", "-DBUILD_EXTERNAL=OFF",
         "-DENABLE_PCH=OFF", "-DGLSLANG_ENABLE_INSTALL=OFF"], "glslang-cmake.log")
    run(["cmake", "--build", work / "build", "--target", "glslang-standalone", "-j", str(env_jobs("J", "S2A_JOBS"))], "glslang-build.log")
    exe = next((p for p in (work / "build").rglob("glslangValidator") if p.is_file()), None)
    if exe is None:
        raise SystemExit("【红】glslang 构建完没找到 glslangValidator")
    have = subprocess.run([str(exe), "--version"], capture_output=True, text=True).stdout.splitlines()[:1]
    if not have or not re.fullmatch(rf"Glslang Version: \d+:{re.escape(ver)}", have[0].strip()):
        raise SystemExit(f"【红】编出的 glslangValidator 版本不对：{have}")
    return exe


def bundle(target):
    tools = Path(target).resolve() / "Binaries/Prepare"
    if tools.exists():
        raise SystemExit(f"【红】{tools} 已存在：换个空目标，不混旧件")
    for k in ("S2A_PREBUILT_TOOLS", "S2A_REWRITER_C", "S2A_REWRITER_BUNDLED", "NXFMT_YAZ0LIB", "NXFMT_YAZ0"):
        os.environ.pop(k, None)   # 编的是本仓库源码的现编件，不许被覆盖变量换成别的
    os.environ["PathMap"] = "%s=/_/" % ROOT   # 发布进包的 .NET 程序集不带出包机路径（同 Windows / Mac）
    dn = dotnet()
    # dsh_vklib 指纹（dsh_vklib.py fp_source）、translator/dmsh_chain.py 都按 DOTNET / PATH 找 SDK：钉成同一份
    os.environ.update(DOTNET=dn, PATH=os.pathsep.join([str(Path(dn).parent), os.environ.get("PATH", "")]),
                      DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    stage = ROOT / "build/linux/prepare"
    shutil.rmtree(stage, ignore_errors=True)
    stage.mkdir(parents=True)
    tools.mkdir(parents=True)

    dotnet_publish(dn, "services/romfs_index/romfs_index.csproj", stage / "romfs", "romfs.log", aot=False)
    win.copy_exe(stage / "romfs", tools / "romfs", "romfs_index")

    # Vulkan 库工具：摘要与 VkFp.V 按本仓库源码写下，自报全指纹与源码合算的对不上当场停（同 Windows vklib_stamp）
    import dmsh_chain
    dotnet_publish(dn, "graphics/tools/direct/vklib/S2A.DshVkLib.csproj", stage / "dsh_vklib", "dsh_vklib.log")
    win.copy_exe(stage / "dsh_vklib", tools / "dsh_vklib", "dsh_vklib")
    win.vklib_stamp(tools / "dsh_vklib", tools / "dsh_vklib/dsh_vklib", dmsh_chain.xlate_fp(), dotnet_exe=dn)

    dotnet_publish(dn, "pack/nx_unpack/nx_unpack.csproj", stage / "nx_unpack", "nx_unpack.log")
    win.copy_exe(stage / "nx_unpack", tools / "nx_unpack", "nx_unpack")
    win.stamp(tools / "nx_unpack", oneclick_win.nx_unpack_id())

    dotnet_publish(dn, "pack/gamedec/gamedec.csproj", stage / "gamedec", "gamedec.log")
    win.copy_exe(stage / "gamedec", tools / "gamedec", "gamedec")
    win.stamp(tools / "gamedec", oneclick_win.gamedec_id())

    (tools / "dsx").mkdir()
    built = ROOT / "build/dsx/linux/libdsx.so"
    run(["make", "-s", "-j", str(env_jobs("J", "S2A_JOBS")), "-C", ROOT / "graphics/dsx", f"ROOT={ROOT}", built], "dsx.log")
    shutil.copy2(built, tools / "dsx/libdsx.so")

    # Yaz0 编 / 解、CRI：调使用方自己的现编函数（同一命令行、同一名字），编不出就红（使用方那边是悄悄退回纯 Python / 只写字面量）
    (tools / "codecs").mkdir()
    sys.path.insert(0, str(ROOT / "graphics/widen/scan")); sys.path.insert(0, str(ROOT / "graphics/tools")); sys.path.insert(0, str(ROOT / "graphics/tools/shbake"))
    import ui_lyt, nxfmt, nxsh_extract
    ui_lyt.yaz0_pack(b"prepare encoder" * 8, b"Yaz0" + bytes(12))
    if not ui_lyt._ENC or not os.path.isfile(ui_lyt._ENC):
        raise SystemExit("【红】Yaz0 编码器编不出（graphics/widen/scan/yaz0enc.c，要 clang 或 CC）")
    shutil.copy2(ui_lyt._ENC, tools / "codecs" / ui_lyt.yaz0enc_name())
    lib = nxfmt._compile_lib()
    if not lib:
        raise SystemExit("【红】Yaz0 解码库编不出（graphics/tools/yaz0dec.c，要 cc / clang）")
    shutil.copy2(lib, tools / "codecs" / os.path.basename(lib))
    lib = nxsh_extract.cri_compile()   # 编不出 CalledProcessError / FileNotFoundError 当场红
    shutil.copy2(lib, tools / "codecs" / os.path.basename(lib))

    exe = rewriter.c_path()   # 要 S2A_REWRITER_DEPS（Capstone / LZ4 固定依赖）与 cmake
    (tools / "rewriter").mkdir()
    shutil.copy2(exe, tools / "rewriter/s2a-rewrite")
    (tools / "rewriter/s2a-rewrite.source").write_text(rewriter.source_digest() + "\n", encoding="utf-8")

    # ---- iPhone 包专用 ----
    dotnet_publish(dn, "graphics/tools/direct/dsh/batch/dsh_batch.csproj", stage / "dsh_batch", "dsh_batch.log")
    win.copy_exe(stage / "dsh_batch", tools / "dsh_batch", "dsh_batch")
    import dsh_batch
    win.stamp(tools / "dsh_batch", dsh_batch.src_digest(str(ROOT / "graphics/tools/direct/dsh/batch/dsh_batch.csproj")))
    xfp = subprocess.run([str(tools / "dsh_batch/dsh_batch"), "--xfp"], capture_output=True, text=True, check=True).stdout.strip()
    if xfp != dmsh_chain.xlate_fp():
        raise SystemExit(f"【红】预编 dsh_batch 自报翻译器指纹 {xfp}，本仓库源码合算 {dmsh_chain.xlate_fp()}")
    (tools / "dsh_batch/.xfp").write_text(xfp + "\n", encoding="utf-8")

    import spvc_inproc
    spvc = tools / "spvc"
    (spvc / "cli/bin").mkdir(parents=True)
    shutil.copy2(spvc_inproc.lib_path(), spvc / spvc_inproc.LIB)
    cli = Path(spvc_inproc.cli_path())
    shutil.copy2(cli, spvc / "cli/bin" / spvc_inproc.CLI)
    shutil.copy2(cli.parent.parent / "versions.json", spvc / "cli/versions.json")
    win.stamp(spvc, spvc_inproc.prebuilt_id())

    # 与 Windows 的 Binaries/Prepare/devpush/s2a-devpush.exe 同一个名字（tools/push_pack.py devpush_path 按平台取）
    run(["cargo", "build", "--release", "--locked", "--manifest-path", ROOT / "pack/devpush/Cargo.toml"], "devpush.log")
    win.copy_exe(ROOT / "pack/devpush/target/release", tools / "devpush", "s2a-devpush")

    from pack import astc_pack
    import gl_shaders
    (tools / "astc").mkdir()
    shutil.copy2(astc_pack.build_tool(str(stage / "astc")), tools / "astc" / astc_pack.lib_name())
    shutil.copy2(gl_shaders.es_tool(), tools / "codecs" / gl_shaders.es_name())
    (tools / "glslang").mkdir()
    shutil.copy2(build_glslang(stage / "glslang"), tools / "glslang/glslangValidator")

    files = win.write_manifest(tools)
    shutil.rmtree(stage, ignore_errors=True)
    return tools, files


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 1 or argv[0].startswith("-"):
        raise SystemExit(__doc__)
    tools, files = bundle(argv[0])
    for rel, (size, sha) in files.items():
        print(f"{size}\t{sha}\t{rel}")
    print(f"🟢 预编件 {len(files)} 个文件 → {tools}（清单 prepare.json）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
