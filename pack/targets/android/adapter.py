"""Android target adapter on the existing local job and oneclick pipeline."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import sys

from pack.contracts.validate import ContractError, validate


def check_request(request):
    validate('request', request)
    if request.get('targetId') != 'android' or request.get('operation') != 'android':
        raise ContractError('Android 宿主目标只接受 targetId=android / operation=android。')
    if not all(request.get(k) for k in ('gameId', 'library', 'libraryId')):
        raise ContractError('Android 任务缺少游戏或游戏库身份。')
    system, arch = platform.system(), platform.machine()
    if (system, arch) not in {('Darwin', 'arm64'), ('Linux', 'x86_64'), ('Linux', 'aarch64'), ('Windows', 'AMD64')}:
        raise ContractError('Android 宿主目标需要 Apple Silicon Mac、Linux x64/arm64 或 64 位 Windows。')


HOST_ABI = 'android-arm64'   # s2arm.json / catalogue.json 的 host_abi：手机上的通用 App 只认这个值（拿了 iPhone 的 .s2arm 报 abi_mismatch）
MAIN_IMAGE = 'main.patched.bin'   # 程序主模块：program/ 下的相对路径（手机导入落到版本目录 modules/ 下同名）


def catalogue(c, gid, game, program, pack):
    """安卓 .s2arm 的 program/catalogue.json：字段同 iOS program_pack.catalogue，值换成安卓的——host_abi = android-arm64、
    rewriter_id = 改写约定（资源包 artifact 的 rewriteAbi，即 make_pack.REWRITE_ABI / BootContract.REWRITE_ABI：手机按它判 app_too_old）、
    image = 主模块 main.patched.bin 及其 sha256、team = None（安卓不在手机上签程序）；chain 照 iOS 写本引擎直连库链号（安卓不核）"""
    import core
    import host_update
    import program_pack
    artifact = json.loads((Path(pack) / 'game-build-artifact.json').read_text(encoding='utf-8'))
    h = hashlib.sha256()
    with (Path(program) / MAIN_IMAGE).open('rb') as f:
        for block in iter(lambda: f.read(4 << 20), b''):
            h.update(block)
    cat = dict(schema=program_pack.SCHEMA, title_id=gid, name=game.get('name') or '', display_version=game.get('display') or '',
               host_abi=HOST_ABI, chain=(host_update.engine_compat(c) or {}).get('dmshChain', ''), rewriter_id=artifact['rewriteAbi'],
               image=MAIN_IMAGE, image_sha256=h.hexdigest(), team=None)
    cat.update(core.packed_by(c.engine))
    return cat


def deliver(c, gid, game, out, program, pack, image=None):
    """本轮交付（package.py 的 program/ + pack/）→ 两件套 <out>/<名字>.s2arm + <名字>.img（格式同 iOS export_s2arm）：
    .s2arm = program/（改写模块 + catalogue.json）+ pack/（版本目录根要的派生件、index.tsv、manifest.json、game-build-artifact.json；不含 game.img），
    pack = 资源包 manifest.json 的 index_sha256（同 iOS），signer = None；.img = 资源包里的 game.img 同目录改名（不拷字节）。交付目录用完即删。
    image：game.img 不在 pack/ 里时它在哪（package.py --img-dir 直接写到交付落点那块盘上的）；改名到 <out>/<名字>.img，要与 out 同一挂载（改名不拷字节，跨挂载改名失败照实报错）。
    → (s2arm 路径, img 路径)"""
    import install
    cat = catalogue(c, gid, game, program, pack)
    files = [('program/' + p.relative_to(program).as_posix(), p) for p in sorted(Path(program).rglob('*')) if p.is_file()]
    manifest = json.loads((Path(pack) / 'manifest.json').read_text(encoding='utf-8'))
    s2arm = install.write_s2arm(Path(out) / install.s2arm_name(c, gid), gid, cat, files + install.pack_files(pack), source_sha=cat['image_sha256'],
                                pack_id=manifest['index_sha256'], signer=None)
    img = s2arm.with_suffix('.img')
    os.replace(Path(image) if image else Path(pack) / 'game.img', img)
    shutil.rmtree(Path(program).parent, ignore_errors=True)
    return s2arm, img


def build(c, extra_env=None, on_line=None):
    """extra_env：作业层给的少数 S2A_* 设置（c.env() 会清掉它们）：S2A_ANDROID_ENGINE 预编引擎目录（取 identity.json）、S2A_ANDROID_BANNER 游戏库商店横图。
    on_line：一键出包逐行输出交给它（作业层的里程碑认行器 milestones.OneclickLines，同打 iPhone 包）。
    → {target, s2arm, img, folder, outputBytes}；装到手机由作业层（pack/jobs/android_export.py build_job）接着做"""
    from core import Failure, contained
    from library import require_game, selected_packages
    from ipa import dotnet_sdk, oneclick_result

    with c.lock('execution'):
        c.begin('检查游戏输入')
        gid = c.r.get('gameId') or ''
        game = next((g for g in c.catalog()['games'] if g['id'] == gid), None)
        if not game:
            raise Failure('游戏库里没有这款游戏。')
        require_game(c, game)
        # 发版应用（请求带 engineBundle）、Windows 与 Linux 随包运行时：C# 件随发版预编（S2A_PREBUILT_TOOLS，core.Context.env），运行不要任何 .NET SDK；
        #   只有源码树开发构建才要外部 SDK（同 iPhone 出包 pack/jobs/ipa.py 的判法）
        env = c.env()
        packaged = os.name == 'nt' or bool(c.r.get('engineBundle')) or bool(env.get('S2A_PREBUILT_TOOLS'))
        home, exe = (None, None) if packaged else dotnet_sdk()
        if not exe and not packaged:
            raise Failure('安卓出包需要 .NET 10 SDK，请先在设置中准备环境。', code='dotnet_sdk_missing')
        fonts = c.fonts_dir()
        if fonts is None:
            raise Failure('没有共享字体：指定含 .bfttf 文件的字体目录，或先安装 pack/fonts/requirements.txt 并运行 python3 pack/fonts/make_open_fonts.py <目录> 生成开源替代字体。')
        out = contained(c.library, c.library / 'Android' / gid)
        out.mkdir(parents=True, exist_ok=True)
        events = c.private / 'logs' / (c.task + '-android.events.jsonl')
        events.parent.mkdir(parents=True, exist_ok=True)
        events.write_text('')
        try:
            # 同 iPhone 出包（pack/jobs/ipa.py）：各平台共用解包（游戏库/cache/<程序号>/extract，校验快照对得上就复用），一键出包从这里往下（--from-extract）；
            #   解包后按真构建号查社区补丁 / 金手指（patches.prepare，按出包页「S 级优化」勾选；手机包过滤口径同 iOS），结果经环境交改写阶段（android/tools/make_pack.py）
            from build import ensure_extract
            import patches
            logs = c.private / 'logs' / c.task
            logs.mkdir(parents=True, exist_ok=True)
            extraction = ensure_extract(c, game, selected_packages(game), env, logs, prefetch=True)
            patches.prepare(c, game, extraction, env, target='android')
            c.begin('安卓出包')
            if exe:
                for name in tuple(env):
                    if name.startswith('DOTNET_ROOT_'):
                        env.pop(name)
                env.update(DOTNET=str(exe), DOTNET_ROOT=str(home), DOTNET_MULTILEVEL_LOOKUP='0',
                           PATH=os.pathsep.join(dict.fromkeys([str(exe.parent), str(home), env['PATH']])))
            if packaged and sys.platform == 'darwin':   # Mac 发版应用：自带读取器（NativeAOT 单文件，同 ipa.py），oneclick.sh 见它与 S2A_PREBUILT_TOOLS 就不找 .NET SDK
                from toolchain import reader
                env['S2A_NX_UNPACK'] = str(reader(c))
            env.update({k: v for k, v in (extra_env or {}).items() if k in ('S2A_ANDROID_ENGINE', 'S2A_ANDROID_BANNER')})
            log = c.private / 'logs' / (c.task + '-android.log')
            try:
                if os.name == 'nt' or sys.platform.startswith('linux'):   # Windows / Linux：原生 Python 编排（pack/orch/oneclick_win.py --target android，同 iPhone 的 win_oneclick），从引擎根按包起
                    env.update(S2A_FONTS=str(fonts), S2A_KEYS=str(c.keys))
                    c.run([sys.executable, '-X', 'utf8', '-m', 'pack.orch.oneclick_win', '--from-extract', extraction, '--target', 'android', '--out', out,
                           '--events', events], log, env=env, cwd=c.engine, on_line=on_line)
                else:
                    c.run(['bash', c.engine / 'pack/oneclick/oneclick.sh', '--from-extract', extraction, '--target', 'android', '--keys', c.keys, '--fonts', fonts,
                           '--out', out, '--events', events], log, env=env, on_line=on_line)
            except Failure as error:
                # 一键出包各步日志（seed.log / light.log …，pack/orch/oneclick_win.py Run.sh）和阶段失败留的 roots/.failed/ 都写在 out（游戏库下），
                #   诊断包只收私有日志目录：不拷过去，玩家报的只有「编排中止：[WinError 1]」一句、看不到出错的调用栈（D-H965）
                from library import copy_stage_logs
                try:
                    copy_stage_logs([out, out / 'roots' / '.failed'], c.private / 'logs' / (c.task + '-stages'))
                except OSError:
                    pass   # 诊断附带：拷不成不顶掉本来的失败原因
                # D-N69N：一键出包非 0 退出原先原样抛 tool_exit（「打安卓包失败（退出码 1）」），红行里写满盘等确凿原因玩家看不到；
                #   与打 iPhone 包同一判法（ipa.oneclick_failure：日志确凿根因 → 阶段映射），超时 / 取消等别的码不动
                if error.code != 'tool_exit':
                    raise
                from ipa import oneclick_failure
                raise oneclick_failure(events, None, log) from error
            result = oneclick_result(events) or {}
            if not result.get('ok'):
                raise Failure('安卓出包没有报告本轮交付物。')
            program = contained(out, Path(result['program']))
            pack = contained(out, Path(result['pack']))
            if program.parent != pack.parent or not (program / MAIN_IMAGE).is_file() or not (pack / 'game.img').is_file():
                raise Failure('安卓交付物不完整。')
            c.begin('打包 .s2arm')   # 与 iPhone 导出同一阶段名（翻译表已有）
            s2arm, img = deliver(c, gid, game, out, program, pack)
            return dict(target='android', s2arm=str(s2arm), img=str(img), folder=str(out),
                        outputBytes=s2arm.stat().st_size + img.stat().st_size)
        except (OSError, KeyError, ValueError, ContractError) as error:
            raise Failure('安卓交付物校验失败，请查看任务日志。', code='artifact_invalid') from error
