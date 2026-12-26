#!/usr/bin/env python3
"""Windows 签名装机交给玩家自己装的 Impactor（11-04 维护者：「让玩家自己装 impactor，做好引导和体验」）：启动器与命令行共用的这一层。
我们不自己做签名、不改苹果组件；11-07 起发版启动器随包带 Impactor + plumesign（BUNDLED），玩家零跳转；源码树 / 命令行仍找玩家自己放的。
11-18 起随包的是自编版：上游 v2.7.3 源码 + launchers/windows/third_party/impactor/patches/（tools/plumesign_build.py 编），
只改 anisette 服务器的选择（默认服务器被 Apple 以 -23782 拒绝的账号才换备用服务器，见 patches/README.md）。
这一层：找到 / 核对 Impactor、出包后在资源管理器里选中 ipa、分步引导、把 Impactor 报错翻成共用错误码。
Linux 不打开 Impactor 的窗口：Apple ID 登录、签名、装机全走随包 plumesign 的命令行（apple_login.py 的 appleLogin 作业 +
  install_win.install_app），启动器只留自己那一个窗口。随包因此只要 plumesign（PLUMESIGN_LINUX），AppImage 可带可不带。

  python -m pack.jobs.impactor status [--online]   装没装、版本对不对（--online 再问 GitHub 最新版）；一行 JSON
  python -m pack.jobs.impactor download             用缺省浏览器打开实测版本的官方发布页
  python -m pack.jobs.impactor reveal <ipa>         资源管理器里选中出好的 ipa（Mac：访达）
  python -m pack.jobs.impactor guide [--ipa <ipa>]  生成并打开分步引导页（pack/jobs/impactor_guide.json → 本机临时 HTML）
  python -m pack.jobs.impactor explain "<报错原文>"  Impactor / 侧载工具报错 → 共用错误码 + 处理办法（pack/jobs/errors.py）

实测口径（11-04 Windows 出包机 + 测试设备2）：Impactor v2.7.2 缺省设置签装（11-17 升 v2.7.3：相对 2.7.2 只改登录时 anisette 头的大小写与 Mac 设备号两处，签名与权限代码未动，玩家反馈 2.7.3 登录恢复），可用内存 8177 MB（保住「提高内存上限」）；同版本经 Wi-Fi 自动续签后仍 8177 MB。"""
import glob, json, os, re, subprocess, sys, tempfile, urllib.request, webbrowser

H = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, H)
from errors import recovery   # noqa: E402

TESTED = '2.7.3'
RELEASE_PAGE = f'https://github.com/claration/impactor/releases/tag/v{TESTED}'
LATEST_API = 'https://api.github.com/repos/claration/impactor/releases/latest'
PRODUCT = 'plumeimpactor'
# 随 Windows 启动器下发的 Impactor 与 plumesign（11-07 维护者：「能不能随咱们安装包下发，而不是让玩家再去跳转一次下载」，取代 11-04「不内置」）：
#   11-18 起是自编版（OWN_BUILD）：上游 v{TESTED} + patches/，tools/plumesign_build.py 在 Windows 实机按钉死的 Rust 版本编（可重复出同样的产物），
#   SHA-256 钉在 BUNDLED；launchers/windows/bundle_win.py 打包时从自编产物缓存取、核哈希、不符拒打（不再从官方发布页下：官方原版没有补丁）。
#   放在启动器目录（作业请求 resources）下 BUNDLE_DIR；许可（MIT + 内嵌 apple-codesign 的 MPL-2.0）、补丁与来源说明同目录。升级走我们发版
BUNDLE_DIR = 'ThirdParty/Impactor'
IMPACTOR_EXE = 'Impactor-windows-x86_64-portable.exe'
PLUMESIGN_EXE = 'plumesign-windows-x86_64.exe'
BUNDLED = {IMPACTOR_EXE: 'a3b4294693533ba5c90cd68a0574174b337faf8997dcf256e26bacfcacb7d98d',   # 自编 v2.7.3-s2a9（Windows 实机，rustc 1.99.1；补丁 0001～0009；s2a9：0009 开通各步苹果回错误页时记原文、重试，#3024）
           PLUMESIGN_EXE: 'b2a5cd93cbad2f37e5f453653a907fa9ad171158537e7fc9087bfa2c12cdb544'}   # s2a9 重编（0009 开通重试；0008 只改设备查找，Windows 照编）
# Linux 启动器不打开 Impactor 的窗口：Apple ID 登录、签名、装机全走 plumesign 命令行（apple_login.py 的 appleLogin 作业 +
#   install_win.install_app），窗口只留启动器自己那一个。随包因此只要 plumesign；Impactor 的 AppImage 可带可不带（带 = 诊断页的兜底出口）。
#   自带产物同一套自编 v2.7.3-s2a9 的 Linux 目标：AppImage 构建在低 glibc 容器里从钉住的源码现编（launchers/linux/build_portable.sh），不钉二进制摘要
IMPACTOR_LINUX = 'Impactor-linux-x86_64.AppImage'
PLUMESIGN_LINUX = 'plumesign-linux-x86_64'
# Mac 启动器随包同版 plumesign（0.6.0 通用壳：Mac 的 Apple ID 改用它登录、签名，自管私钥，免费团队也能签程序库）。
#   自编 v2.7.3-s2a9 通用版（补丁 0001～0009；0006 按公钥复用证书，导入的 SideStore 证书也认，#2015；0007 多个团队时不弹选单）（Mac 实机，rustc 1.94.0，固定目标目录）；Mac 发版要公证，随包时由 sign_release.sh 用我们的开发者身份重签外层签名，内容不改
PLUMESIGN_MAC = 'plumesign-macos-universal'
BUNDLED_MAC = {PLUMESIGN_MAC: 'aca1d1fb1b9176a50c0847c6a222fa8d7b3c2caa4684825cb7f5df4440c6b637'}
PLUME_HOME_ENV = 'S2A_PLUME_HOME'   # 设了就是 plumesign 的数据目录（XDG_CONFIG_HOME，下面 PlumeImpactor/）：Mac 通用壳放启动器私有目录，不碰玩家 ~/.config
OWN_BUILD = 's2a9'   # 自编版号（补丁或 Rust 版本变了加一，产物缓存目录 v{TESTED}-{OWN_BUILD}）
SOURCE_TREE = f'https://github.com/claration/impactor/tree/v{TESTED}'
# 自编产物的固定来源：我们公开仓的一个 Release（标签 impactor-v{TESTED}-{OWN_BUILD}，预发布、不进「最新版」，附补丁原文与许可）。
#   打包时本机缓存没有（或哈希不对）就从这里下，按 BUNDLED / BUNDLED_MAC 钉的 SHA-256 校验，不符直接失败；缓存只是加速，任何一台机器都能打包
OWN_RELEASE_TAG = f'impactor-v{TESTED}-{OWN_BUILD}'
OWN_RELEASE = f'https://github.com/jhaizhou-ops/S2Arm/releases/download/{OWN_RELEASE_TAG}/'


class OwnBuildError(Exception):
    pass


FETCH_TRIES = 3   # 固定来源下载的次数：11-18 出 Mac 候选时 GitHub 下到 20181775 / 21075552 字节断开，一次失败整次出包就红


def _download(url, dest):
    """一次下载（超时同 core.download；重试由 own_artifact 的循环管）"""
    from core import download
    return download(url, dest, tries=1)


def own_artifact(name, want, cache, fetch=None):
    """自编产物 name（SHA-256 应为 want）→ 缓存里核过的那份路径。缓存有且哈希对 → 直接用；否则从 OWN_RELEASE 下到缓存（先写 .part，核对了再换上）。
    下不来 / 下来的哈希不对 → OwnBuildError（说清哪个地址、拿到的哈希是多少），不退回别的来源"""
    import hashlib
    cache = os.path.abspath(cache); os.makedirs(cache, exist_ok=True)
    src = os.path.join(cache, name)
    digest = lambda f: hashlib.sha256(open(f, 'rb').read()).hexdigest()   # noqa: E731
    if os.path.isfile(src) and digest(src) == want:
        return src
    url, part = OWN_RELEASE + name, src + '.part'
    for attempt in range(1, FETCH_TRIES + 1):   # 网络中途断开 / 超时没数据重下；每次都从头写 .part
        try:
            (fetch or _download)(url, part)
            break
        except OSError as e:
            if os.path.exists(part):
                os.remove(part)   # 断在半路的半截文件不留
            if attempt == FETCH_TRIES:
                raise OwnBuildError(f'本机缓存没有 {name}（{cache}），从固定来源 {url} 下了 {FETCH_TRIES} 次都没下全：{e}') from e   # 非玩家句（只在打包机上）
    got = digest(part)
    if got != want:
        os.remove(part)
        raise OwnBuildError(f'从 {url} 下到的 {name} SHA-256 是 {got}，钉的是 {want}：来源上的文件和代码钉的不是同一份，拒打')   # 非玩家句（只在打包机上）
    os.replace(part, src)
    return src


def bundled(resources):
    """启动器随包的 Impactor / plumesign → {'impactor': 路径, 'plumesign': 路径}；没给启动器目录（源码树开发、命令行）→ None；给了但缺件 → {}（安装包不完整）。
    按目录里实际有哪一套认（Windows 两份 / Linux 只有 plumesign，Impactor 的 AppImage 可带可不带 / Mac 只有 plumesign）：
    同一目录不会有两套，不按运行平台分——单测在 Linux 上模拟 Windows 的包也能认。"""
    if not resources: return None
    d = os.path.join(resources, *BUNDLE_DIR.split('/'))
    win = {k: os.path.join(d, n) for k, n in (('impactor', IMPACTOR_EXE), ('plumesign', PLUMESIGN_EXE))}
    if all(os.path.isfile(v) for v in win.values()): return win
    lin = {k: os.path.join(d, n) for k, n in (('impactor', IMPACTOR_LINUX), ('plumesign', PLUMESIGN_LINUX))}
    lin = {k: v for k, v in lin.items() if os.path.isfile(v)}
    if lin.get('plumesign'): return lin   # Linux：窗口不打开，只要有 plumesign 就算齐
    mac = os.path.join(d, PLUMESIGN_MAC)   # Mac 启动器只带 plumesign（0.6.0 通用壳）
    return {'plumesign': mac} if os.path.isfile(mac) else {}


def data_base(appdata=None):
    """plumesign 数据目录的上一级（同版 v2.7.2 apps/plumesign/src/main.rs get_data_path：Windows %APPDATA%，别的系统 $XDG_CONFIG_HOME 或 ~/.config）；
    S2A_PLUME_HOME 设了就用它（作业起 plumesign 时同样把它给 XDG_CONFIG_HOME，见 install_win.plumesign_env）"""
    return (appdata or os.environ.get(PLUME_HOME_ENV) or os.environ.get('APPDATA') or os.environ.get('XDG_CONFIG_HOME')
            or os.path.join(os.path.expanduser('~'), '.config'))


def plume_env():
    """起 plumesign 的环境（同 install_win.plumesign_env）：日志级别固定 info；S2A_PLUME_HOME 设了就给 XDG_CONFIG_HOME"""
    env = dict(os.environ, RUST_LOG='info')
    if os.environ.get(PLUME_HOME_ENV): env['XDG_CONFIG_HOME'] = os.environ[PLUME_HOME_ENV]
    return env


def logged_in(appdata=None):
    """Impactor / plumesign 共用的账号存档（%APPDATA%\\PlumeImpactor\\accounts.json，Impactor 源码 plume_store AccountStore）里有没有 Apple ID"""
    base = data_base(appdata)
    try:
        with open(os.path.join(base, 'PlumeImpactor', 'accounts.json'), encoding='utf-8') as f: return bool(json.load(f).get('accounts'))
    except (OSError, ValueError, AttributeError): return False

def _store(appdata=None):
    base = data_base(appdata)
    try:
        with open(os.path.join(base, 'PlumeImpactor', 'accounts.json'), encoding='utf-8') as f: store = json.load(f)
        return store if isinstance(store, dict) and isinstance(store.get('accounts') or {}, dict) else {}
    except (OSError, ValueError): return {}


def unselected_accounts(appdata=None):
    """存了 Apple ID、却没有选中的那个（selected_account 空或指向已删的账号）→ 存着的邮箱列表；选中正常 / 没存账号 → []。
    同版 v2.7.2 源码 plume_store AccountStore::accounts_remove：删掉的正是选中的那个时只把 selected_account 置空、不改选别的，
    plumesign 签名就报「No account selected」（D-ZM37）。我们自己的过期处理也教玩家「移除账号再添加」，多账号时就会落到这里"""
    store = _store(appdata)
    accounts = store.get('accounts') or {}
    return [] if not accounts or store.get('selected_account') in accounts else sorted(accounts)


def select_only_account(exe, appdata=None):
    """账号存档里只存了一个 Apple ID 却没选中：用官方 plumesign account switch <邮箱>（同版 v2.7.2 commands/account.rs）替玩家选上，
    不自己改 Impactor 的存档。只有一个 = 没有歧义、选它就是玩家要的；存了多个不替玩家挑（装机前清单与失败原因让玩家在 Impactor 里选）。
    → 选上的邮箱；不需要 / 选不上 → None（照旧往下签，plumesign 失败按原文归码）"""
    left = unselected_accounts(appdata)
    if len(left) != 1 or not exe: return None
    try: subprocess.run([exe, 'account', 'switch', left[0]], capture_output=True, timeout=60, env=plume_env())
    except (OSError, subprocess.SubprocessError): return None
    return left[0] if not unselected_accounts(appdata) else None


_USE_TEAM = None   # 这次作业改用的团队（use_team）


def use_team(team):
    """这次作业里 selected_team 改答 team（None = 照账号存档）。手机上的 S2Arm 是另一个团队装的、账号又进得去那个团队时用（install.keep_installed_team）：
    包名、证书、App ID、程序包签名、plumesign --team 都从 selected_team 来，只改这一处就全程一致。不写账号存档"""
    global _USE_TEAM
    _USE_TEAM = team


def selected_account(appdata=None):
    """账号存档里当前选中的账号（邮箱）；读不到 → None"""
    got = _store(appdata).get('selected_account')
    return got if isinstance(got, str) and got else None


def selected_team(appdata=None):
    """账号存档里当前选中账号的团队号（accounts.json 的 selected_account → accounts[账号].team_id）；这次作业改用了别的团队（use_team）→ 那个；读不到 → None"""
    if _USE_TEAM and appdata is None: return _USE_TEAM
    base = data_base(appdata)
    try:
        with open(os.path.join(base, 'PlumeImpactor', 'accounts.json'), encoding='utf-8') as f: store = json.load(f)
        team = (store.get('accounts') or {}).get(store.get('selected_account') or '', {}).get('team_id')
        return team if isinstance(team, str) and re.fullmatch(r'[A-Za-z0-9]{10}', team) else None
    except (OSError, ValueError, AttributeError): return None

# Impactor / 侧载工具界面上的报错原文 → 共用错误码（顺序即优先级；处理办法在 pack/jobs/errors.py RECOVERY）
EXPLAIN = (
    (r'-80046', 'login_identity_rejected'),
    # 验证码被苹果接受、重登又要码（自编 plumesign / Impactor 补丁 0002 停下时的标记）：同属苹果不信任这台电脑的登录身份
    (r's2a_2fa_repeat', 'login_identity_rejected'),
    # 连不上签名要用的 anisette 服务器（#3fc02b，Windows 玩家 3 次上传：「Anisette error … dns error … 不知道这样的主机。 (os error 11001)」）：
    #   Impactor v2.7.2 的 omnisette 本机取不到就走远程 v3，地址写死 mac-ani.jkcoxson.com（3rdparty/omnisette/src/lib.rs DEFAULT_ANISETTE_URL_V3）。原先落到 device_install_failed，建议写「检查设备连接」，方向全错
    (r'anisette error[\s\S]{0,600}?(?:dns error|os error 1100[1-4]|client error \(connect\)|error sending request|connection (?:refused|reset)|timed out)', 'signing_server_unreachable'),
    # 连上了但回来的不是登录辅助服务器的正常回应（D-G3PT / #2050，mac 0.6.8 一位玩家 10 次：「Anisette error: Request Error error decoding response body …
    #   expected value at line 1 column 1」= 回来的不是 JSON；「Provisioning socket error HTTP error: 502 Bad Gateway」= 服务器或中间的代理回 5xx）：
    #   同一台服务器同一个处理办法（检查网络 / 代理、再试），原先落 job_failed、把 serde 原句「2: expected value at line 1 column 1」直接上屏
    (r'anisette error[\s\S]{0,600}?(?:error decoding response body|provisioning socket error|http error: 5\d\d)', 'signing_server_unreachable'),
    # 远程 Anisette 返回异常响应时，旧版 plumesign/omnisette 可能把请求错误变成 Rust panic；仍应归到签名辅助服务器不可达，不能把 panic 细节直接显示给玩家。
    (r'panicked at 3rdparty/omnisette/src/remote_anisette_v3\.rs:[0-9]+:[0-9]+:[\s\S]{0,500}?note: run with [`\']rust_backtrace=1', 'signing_server_unreachable'),
    # 保存的 Apple ID 会话过期（Apple 开发者接口 1100「Your session has expired. Please log in.」，plumesign 恢复会话时报，玩家反馈 v0.2.7）：
    #   要在 Impactor 里重新登录；原先落到 device_install_failed，建议写「检查设备连接与包的有效性」，把玩家往错的方向引
    # 连不上苹果自己的服务器（登录 gsa.apple.com、签名 developerservices2.apple.com）：网络问题，不是 Apple ID 的问题（#edc5f5 拆分）
    (r'error sending request for url \(https?://[^\s)]*\bapple\.com', 'apple_server_unreachable'),
    # 苹果服务器回了 5xx（D-KF34 / #1798，Mac 0.6.1 plumesign 登录 10 次：「HTTP request error 503 attempting to connect to https://gsa.apple.com/grandslam/GsService2」）：
    #   请求到了、被苹果那边拒（限流 / 出口被拒 / 服务暂时不可用），账号密码还没到校验；同属「不是 Apple ID 的问题」。原先落 job_failed、英文原句上屏
    #   11-20 定因（D-6NB2 / D-KRNJ）：这不是网络问题——苹果 GSA 边缘层拒收 X-Mme-Client-Info 系统名写 macOS; 的请求，一律 503，换网络、换 anisette 服务器都一样；
    #   随包 plumesign 补丁 0002 曾这样拼（s2a4 起改 Mac OS X;）。单列 apple_login_refused，不再叫玩家换网络 / 换 DNS
    (r'http request error 5\d\d attempting to connect to https?://[^\s]*\bapple\.com', 'apple_login_refused'),
    # -29004「possible environment mismatch」(provisioning 层、核账号前被拒)：Apple 一侧的临时拒绝，和 503 同性质
    #   (账号前被拒，换网络 / DNS 没用)，同一台电脑过一阵再试可能成功。留这条分类兜底：
    #   按 apple_login_refused 给玩家普通提示，不把 SRP 英文原句上屏
    (r'-29004|possible environment mismatch', 'apple_login_refused'),
    # Apple ID 在多个团队里、没定下用哪个（补丁 0007 的 plumesign 说清这一句；D-QH77）：和登录过期无关，叫玩家重新登录没用
    (r's2a_team_not_chosen', 'apple_team_not_chosen'),
    (r's2a_no_team', 'apple_no_team'),   # 账号一个团队都没有：旧 plumesign 也走那个选单、报同一句 not a terminal（dialoguer 先判没终端、再判列表空），新的说清
    # 同一件在旧 plumesign（没有补丁 0007）上的样子：恢复会话成功之后它要弹选单问团队（0 个或多个都弹），启动器没给终端 →「Restoring session for …」后「IO error: not a terminal」
    #   （上游 v2.7.3 account.rs teams()：恰好 1 个团队直接用，否则弹）。原先当登录过期（D-G8Z8，0.6.2），玩家重新登录多少次都一样
    #   只认「恢复会话」后面紧跟的这句：登录作业里多手机号选号的 not a terminal 由 apple_login.NO_TERMINAL 先认（不经过恢复会话）
    (r'restoring session for[^\n]*\n(?:[^\n]*\n){0,3}?[^\n]*not a terminal', 'apple_team_not_chosen'),
    (r's2a_prompt_no_terminal', 'signing_tool_prompted'),   # 补丁 0007：选手机 / 选 App 的选单没有终端（启动器都给了 --udid，走不到）
    (r'developer api error 1100\b|\b1100\b[^\n]{0,40}session|session has expired|please log ?in again', 'apple_session_expired'),
    # 还没登录 / 存了账号却没选中（D-ZM37 plumesign 原文「No account selected. Please login first」）：原先归「登录已过期」，
    #   对从没登录成功过的玩家措辞不对（#edc5f5）。添加即选中（v2.7.2 accounts_add 设 selected_account）；只存了一个的在签名前已替玩家选上（select_only_account）
    (r'no account selected|please log ?in first|not logged in', 'apple_not_signed_in'),
    # D-7VBE：手机装机时说签名证书已失效（installd 0xe8008018）：别的工具新建 / 撤销证书把这张顶掉，或手机日期时间不对。排最前，原文里的「verification failed」不让别的条先吃
    (r'0xe8008018|identity used to sign the executable is no longer valid', 'signing_identity_invalid'),
    # 验证码不对排在「incorrect」前：苹果这句是「Incorrect verification code」（-21669），原先先命中账号密码那条，玩家被叫去重输密码
    # 2fa 要整词（D-EH49：Windows 签名日志里着色器文件名 092fae66…_b.json 的十六进制撞上裸 2fa，真报错「device does not have pairing file」被判成验证码不对）
    (r'-21669|verification code|two.?factor|\b2fa\b', 'two_factor_wrong'),
    # -22406「Enter the correct password for this Apple Account」（D-W2VH，Mac 0.6.1 plumesign）：同是密码不对，原先没认出、玩家看到英文原句
    (r'-2097\d|-20101|-22406|incorrect|entered incorrectly|enter the correct password', 'apple_id_wrong'),
    (r'unknown error occured while reading the file|unknown error occurred while reading the file|zip64', 'ipa_needs_repack'),
    (r'name for this app is invalid', 'ipa_needs_repack'),
    # 免费 Apple ID 两个上限分开报（依据同 pack/jobs/install.py SIGN_ERRORS 注释）：说「App ID」/ 9120 的是 7 天 10 个包名额度，
    #   删 App 不退；说「apps」装满的是设备同时 3 个自签 App，删一个就行。前者先判，后者的「apps」不吃「app id(s)」。
    (r'app id limit|\b10 app ids\b|maximum number of app ids|(?:error|code)\D{0,20}\b9120\b', 'free_appid_limit'),
    (r'maximum number of (installed )?apps\b|\b3 apps\b', 'free_app_limit'),   # 11-06 plumesign 原文是「maximum number of installed apps」
    (r'(?:error|code)\D{0,20}\b9401\b|app id with identifier[^\n]{0,120}is not available', 'app_id_taken'),
    # 共享组标识也被占（#2370 kun152：plumesign 原文「Developer API error 35 … An Application Group with Identifier 'group.<包名>.<团队>' is not available」）：
    #   同 9401 是标识在苹果那边已被占用，归 app_id_taken（装机层据此换新包名重签；原先落到 device_install_failed）
    (r'application group with identifier[^\n]{0,160}is not available', 'app_id_taken'),
    (r'mismatchedapplicationidentifierentitlement|application-identifier entitlement string[^\n]{0,240}does not match', 'app_other_signer'),   # 同 install.SIGN_ERRORS（文本已转小写）
    (r'developer mode', 'developer_mode_required'),
    (r'device is locked|passcode|unlock', 'device_locked'),
    # 苹果设备服务里没有这台的配对记录（#1198 plumesign 原文「unexpected response from device: missing PairRecordData in pair record response」）：
    #   也是没配好对，原先落到 device_install_failed、建议成「检查设备连接与包」
    (r'pairing|not paired|invalidhostid|trust|pair ?record', 'device_pairing_required'),
    (r'no device|not connected|usbmux', 'device_not_connected'),
    (r'not a terminal', 'signing_tool_prompted'),   # 上面都没认出、又在要终端：签名工具停在要人选的地方，不落进 device_install_failed（「检查设备连接」）。排最后，不抢更具体的
)


def explain(text):
    t = (text or '').lower()
    for pat, code in EXPLAIN:
        if re.search(pat, t): return code
    return 'device_install_failed'


# 签名辅助（anisette）服务器坏了还是这台电脑的网络不通（12-19 D-BA48：mac-ani.jkcoxson.com 对所有人回 502，提示却叫玩家查网络）。
#   Impactor 的原话分不清这两种（DNS 失败、超时、回来的不是 JSON 都有），所以失败后探一次：服务器回了正常的 client_info → 只是一时没连上（照旧说查网络、再试）；
#   回错误 / 不是 JSON / 不回应、而苹果的服务器能连上 → 服务器故障（signing_server_down，不叫玩家查网络）；两头都连不上 → 这台电脑的网络（照旧）
ANISETTE_V3 = 'https://mac-ani.jkcoxson.com'   # 随包 Impactor 的缺省服务器（omnisette DEFAULT_ANISETTE_URL_V3）；补丁 0001 换过备用服务器的，以报错原文里的地址为准
NET_CONTROL = 'https://www.apple.com/library/test/success.html'   # 对照：苹果自家的连通性探测页，签名本来也要连苹果


def _reach(url, timeout):
    """→ (HTTP 状态码, 正文前 64 KB)；连不上 / 超时 → None"""
    import urllib.error
    import urllib.request
    try:
        with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'S2Arm'}), timeout=timeout) as r:
            return r.status, r.read(65536)
    except urllib.error.HTTPError as e:
        return e.code, b''
    except (OSError, ValueError):
        return None


def anisette_probe(text='', timeout=8, reach=_reach):
    """→ 'ok'（服务器回了正常的 client_info）/ 'down'（回错误、不是 JSON，或不回应而苹果能连上）/ 'network'（两头都连不上）"""
    m = re.search(r'(https://[a-z0-9.-]+)/v3/', text or '', re.I)
    got = reach((m.group(1) if m else ANISETTE_V3) + '/v3/client_info', timeout)
    if got is None:
        return 'down' if reach(NET_CONTROL, timeout) is not None else 'network'
    status, body = got
    try:
        ok = status == 200 and isinstance(json.loads(body), dict)
    except ValueError:
        ok = False
    return 'ok' if ok else 'down'


def refine_server(code, text='', probe=None):
    """连不上签名辅助服务器（signing_server_unreachable）时探一次，服务器故障改报 signing_server_down；别的码原样（不探）。
    probe 缺省在调用时取模块里的 anisette_probe（测试替换它就生效）"""
    return 'signing_server_down' if code == 'signing_server_unreachable' and (probe or anisette_probe)(text) == 'down' else code


def exe_version(path):
    """→ (产品名, 版本)；读不了 → (None, None)。Windows 读 PE 版本资源；其它平台不读。"""
    if os.name != 'nt' or not os.path.isfile(path): return None, None
    import ctypes
    from ctypes import wintypes as w
    v = ctypes.WinDLL('version')
    n = v.GetFileVersionInfoSizeW(path, None)
    if not n: return None, None
    buf = ctypes.create_string_buffer(n)
    if not v.GetFileVersionInfoW(path, 0, n, buf): return None, None
    p, ln = ctypes.c_void_p(), w.UINT()
    if not v.VerQueryValueW(buf, '\\VarFileInfo\\Translation', ctypes.byref(p), ctypes.byref(ln)) or ln.value < 4: return None, None
    lang, cp = ctypes.cast(p.value, ctypes.POINTER(ctypes.c_ushort * 2)).contents
    out = {}
    for k in ('ProductName', 'ProductVersion'):
        if v.VerQueryValueW(buf, f'\\StringFileInfo\\{lang:04x}{cp:04x}\\{k}', ctypes.byref(p), ctypes.byref(ln)) and ln.value:
            out[k] = ctypes.wstring_at(p.value, ln.value).rstrip('\0')
    return out.get('ProductName'), out.get('ProductVersion')


def candidates():
    """可能的 Impactor 位置：S2A_IMPACTOR 指定 > 安装版（卸载登记）> 桌面 / 下载里的免安装版"""
    if os.environ.get('S2A_IMPACTOR'): yield os.environ['S2A_IMPACTOR']
    if os.name == 'nt':
        import winreg
        for root, sub in ((winreg.HKEY_CURRENT_USER, r'Software\Microsoft\Windows\CurrentVersion\Uninstall'),
                          (winreg.HKEY_LOCAL_MACHINE, r'Software\Microsoft\Windows\CurrentVersion\Uninstall')):
            try: k = winreg.OpenKey(root, sub)
            except OSError: continue
            for i in range(winreg.QueryInfoKey(k)[0]):
                try:
                    s = winreg.OpenKey(k, winreg.EnumKey(k, i))
                    if 'impactor' not in str(winreg.QueryValueEx(s, 'DisplayName')[0]).lower(): continue
                    for name in ('DisplayIcon', 'InstallLocation'):
                        try:
                            val = str(winreg.QueryValueEx(s, name)[0]).split(',')[0].strip('"')
                            yield from (glob.glob(os.path.join(glob.escape(val), '*.exe')) if os.path.isdir(val) else [val])
                        except OSError: pass
                except OSError: continue
    home = os.path.expanduser('~')
    for d in ('Desktop', 'Downloads', os.path.join('OneDrive', 'Desktop')):
        yield from sorted(glob.glob(os.path.join(glob.escape(os.path.join(home, d)), '*mpactor*.exe')), reverse=True)


def status(online=False, resources=None):
    """resources = 启动器目录（发版）：只认随包那份——在 = 实测版本就绪；缺 = 安装包不完整（impactor_missing，给重装，不再给下载页）。
    没给（源码树 / 命令行）：照旧找玩家自己放的 Impactor"""
    b = bundled(resources)
    if b:   # 随包那份不在就接着找玩家自己装的，都认
        # Linux 只带 plumesign（不打开 Impactor 窗口）：那一端的「签名工具」就是它，path 报它
        return {'tested': TESTED, 'download': None, 'path': b.get('impactor') or b.get('plumesign'), 'version': TESTED, 'bundled': True, 'verdict': 'ok', 'code': None}
    found = None
    for c in candidates():
        name, ver = exe_version(c)
        if name and name.lower() == PRODUCT: found = (c, ver); break
    r = {'tested': TESTED, 'download': RELEASE_PAGE, 'path': None, 'version': None}
    if not found:
        r.update(verdict='missing', code='impactor_missing')
    else:
        r.update(path=found[0], version=found[1])
        r.update(verdict='ok', code=None) if found[1] == TESTED else r.update(verdict='untested', code='impactor_version_untested')
    if online:
        try:
            with urllib.request.urlopen(urllib.request.Request(LATEST_API, headers={'Accept': 'application/vnd.github+json'}), timeout=10) as f:
                r['latest'] = json.load(f).get('tag_name', '').lstrip('v') or None
        except Exception as e:   # 查不到最新版不影响判定（判定只看实测版本）
            r['latest'] = None; r['latest_error'] = type(e).__name__
    if r['code']: r['next'] = recovery(r['code'], packaged=False)   # 不随包：源码树 / 命令行的说法（自己放 Impactor）
    return r


def reveal(ipa):
    ipa = os.path.abspath(ipa)
    if not os.path.isfile(ipa): raise FileNotFoundError(ipa)
    if os.name == 'nt': subprocess.Popen(['explorer', '/select,', ipa])
    elif sys.platform == 'darwin': subprocess.Popen(['open', '-R', ipa])
    else: subprocess.Popen(['xdg-open', os.path.dirname(ipa)])


def guide_html(ipa=None, st=None, lang='zh-Hans'):
    """分步引导页（单文件、无外链脚本）：步骤与文案取 impactor_guide.json，状态行按当前机器填"""
    with open(os.path.join(H, 'impactor_guide.json'), encoding='utf-8') as f: g = json.load(f)
    esc = lambda s: (s or '').replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;')
    st = st or status()
    head = {'ok': g['status']['ok'], 'untested': g['status']['untested'], 'missing': g['status']['missing']}[st['verdict']][lang]
    head = head.format(version=st.get('version') or '', tested=TESTED)
    rows = []
    for i, s in enumerate(g['steps'], 1):
        items = ''.join(f'<li>{esc(x)}</li>' for x in s['do'][lang])
        note = f'<p class="note">{esc(s["note"][lang])}</p>' if s.get('note') else ''
        rows.append(f'<section><h2>{i}. {esc(s["title"][lang])}</h2><ol>{items}</ol>{note}</section>')
    errs = ''.join(f'<tr><td><code>{esc(e["match"])}</code></td><td>{esc(e["means"][lang])}</td><td>{esc(recovery(e["code"], packaged=True))}</td></tr>' for e in g['errors'])
    ipa_line = f'<p>本次出好的包：<code>{esc(os.path.abspath(ipa))}</code>（已在资源管理器里选中）</p>' if ipa else ''  # 非玩家句
    return f'''<!doctype html><html lang="zh-Hans"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>{esc(g["title"][lang])}</title>
<style>:root{{--bg:#fff;--fg:#1d1d1f;--mut:#6e6e73;--card:#f5f5f7;--acc:#0a66d6;--warn:#b25000}}
@media (prefers-color-scheme:dark){{:root{{--bg:#111;--fg:#f2f2f2;--mut:#a1a1a6;--card:#1c1c1e;--acc:#4ea1ff;--warn:#ffb15c}}}}
body{{background:var(--bg);color:var(--fg);font:16px/1.6 system-ui,"Microsoft YaHei",sans-serif;max-width:860px;margin:0 auto;padding:16px}}
section{{background:var(--card);border-radius:12px;padding:12px 18px;margin:14px 0}} h2{{font-size:18px;margin:6px 0}}
.st{{padding:10px 14px;border-radius:10px;background:var(--card);border-left:4px solid var(--acc)}} .note{{color:var(--warn)}}
a{{color:var(--acc)}} code{{word-break:break-all}} table{{border-collapse:collapse;width:100%}} td{{border-top:1px solid var(--mut);padding:6px;vertical-align:top}}</style>
<h1>{esc(g["title"][lang])}</h1>
<p class="st">{esc(head)} 官方下载：<a href="{RELEASE_PAGE}">{RELEASE_PAGE}</a></p>{ipa_line}
{''.join(rows)}
<section><h2>{esc(g["errors_title"][lang])}</h2><table>{errs}</table></section></html>'''  # 非玩家句


def main(a):
    if not a or a[0] not in ('status', 'download', 'reveal', 'guide', 'explain'): print(__doc__, file=sys.stderr); return 2
    if a[0] == 'status': print(json.dumps(status('--online' in a), ensure_ascii=False)); return 0
    if a[0] == 'download': webbrowser.open(RELEASE_PAGE); return 0
    if a[0] == 'reveal' and len(a) == 2: reveal(a[1]); return 0
    if a[0] == 'explain' and len(a) == 2:
        c = explain(a[1]); print(json.dumps({'code': c, 'next': recovery(c, packaged=True)}, ensure_ascii=False)); return 0
    if a[0] == 'guide':
        ipa = a[a.index('--ipa') + 1] if '--ipa' in a else None
        if ipa: reveal(ipa)
        out = os.path.join(tempfile.gettempdir(), 's2a_impactor_guide.html')
        with open(out, 'w', encoding='utf-8') as f: f.write(guide_html(ipa))
        webbrowser.open('file:///' + out.replace('\\', '/')); print(out); return 0
    print(__doc__, file=sys.stderr); return 2


if __name__ == '__main__':
    if hasattr(sys.stdout, 'reconfigure'): sys.stdout.reconfigure(encoding='utf-8')
    sys.exit(main(sys.argv[1:]))
