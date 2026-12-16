"""#774：真实子进程退出后的具体错误、装机分类及玩家恢复码闭包；全为合成输入。"""
import ast
import contextlib
import importlib.util
import io
import subprocess
import json
import re
from pathlib import Path
import plistlib
import shlex
import sys
import os
import unittest
import unittest.mock as um
from unittest.mock import patch
import zipfile

from jobcase import JobCase, JOBS, ROOT, ios_fixture
from core import Context, Failure, Cancelled, atomic
from errors import RECOVERY, WINDOWS_RECOVERY
import errors
import build
import ipa
import install
import layout
import library


def oneclick_stages(source):
    # lap 的真实调用；复用解包路径会重复解包名，末尾无参数 lap 只收计时。
    return tuple(dict.fromkeys(re.findall(r"(?m)^\s*lap\s+([^;\s]+)", source)))


REAL_ONECLICK_STAGES = oneclick_stages((ROOT / "pack/oneclick/oneclick.sh").read_text())


# 导入路径跑完还原（11-16）：本文件有用例在进程内加载 pack/iml_check.py（它把自己所在的 pack/ 插到 sys.path 最前）、经作业层把 tools/ 插进 sys.path；
#   不还原，同一进程里后跑的 test_win_jobs 导入 pack.orch 时 pack 解析成 pack/pack.py（「pack is not a package」），全量 discover 才红
_SYS_PATH = []


def setUpModule():
    _SYS_PATH[:] = sys.path


def tearDownModule():
    sys.path[:] = _SYS_PATH


class PackageFailures(JobCase):
    def setUp(self):
        super().setUp()
        self.engine = self.root / "engine"
        script = self.engine / "pack/oneclick/oneclick.sh"
        script.parent.mkdir(parents=True)
        self.script = script
        self.fonts = self.root / "fonts"; self.fonts.mkdir()
        source = self.c.library / "sources/base.nsp"
        source.parent.mkdir(exist_ok=True); source.write_bytes(b"synthetic container")
        pkg = dict(titleId="0100000000000000", baseId="0100000000000000", type="base", version=0,
                   path="sources/base.nsp", sha256="a" * 64, guestIsa="aarch64", size=19)
        atomic(self.c.library / "catalog.json", dict(schema=1, games=[dict(id="0100000000000000", name="Fixture", packages=[pkg])]))
        self.c.keys.parent.mkdir(parents=True, exist_ok=True)
        self.c.keys.write_text("header_key = " + "0" * 64 + "\n")
        self.c.engine = self.engine
        self.c.r.update(gameId="0100000000000000")
        self.extraction = self.root / "shared-extract"; self.extraction.mkdir()   # 共用解包目录（build.ensure_extract）桩成夹具，真解由 Mac 打包单测覆盖
        p = patch.object(ipa, "LINUX", False); p.start(); self.addCleanup(p.stop)   # 本类核 Mac 的 oneclick.sh 那条：跑在 Linux 开发机上也按 Mac 核（Linux 走 oneclick_win.py）

    def script_result(self, phase, message="synthetic reason", ok=False, refresh_lines=None):
        self.assertIn(phase, REAL_ONECLICK_STAGES)
        events = []
        for real in REAL_ONECLICK_STAGES:
            events.append(dict(ev="stage", name=real))
            events.append(dict(ev="stage_end", name=real, ok=False if real == phase else True))
            if real == phase: break
        events.append(dict(ev="result", ok=ok, msg=message))
        self.script.write_text("#!/bin/bash\nwhile [ $# -gt 0 ]; do case \"$1\" in --events) E=$2; shift 2;; --out) O=$2; shift 2;; *) shift;; esac; done\n"
                               + ("mkdir -p \"$O/logs\"\nprintf '%s\\n' " + shlex.quote("\n".join(refresh_lines)) + ' > "$O/logs/refresh.log"\n' if refresh_lines is not None else "")
                               + "printf '%s\\n' " + " ".join(shlex.quote(json.dumps(e, ensure_ascii=False)) for e in events) + ' > "$E"\n'
                               + "echo 'synthetic tool stderr' >&2\nexit 17\n")

    def build(self):
        with patch.object(ipa, "dotnet_sdk", return_value=(self.root, Path(sys.executable))), \
             patch.object(ipa, "resolve_target", return_value={"gpuArch": "applegpu_g18p", "os": 27}), \
             patch.object(ipa, "_iml_device_hint"), patch.object(self.c, "fonts_dir", return_value=self.fonts), \
             patch.object(library, "check_pack_space", return_value=None), \
             patch.object(build, "ensure_extract", return_value=self.extraction), patch.object(build, "seed_from_sibling", return_value=False):
            return ipa.build(self.c)

    def test_oneclick_failures_keep_reason_exit_code_and_one_diagnostic(self):
        # 独立手写预期，不从被测分类表生成；调用真实 c.run / bash / JSONL 读取。
        expected = {"认游戏": "package_failed", "解包": "content_invalid", "播种": "resource_preparation_failed",
                    "刷新各阶段": "package_failed", "出包": "package_failed", "交付": "package_failed",
                    "安卓出包": "package_failed"}
        for phase in REAL_ONECLICK_STAGES:
            code = expected[phase]
            with self.subTest(phase=phase):
                self.c.job["diagnostics"].clear()
                self.script_result(phase)
                with self.assertRaises(Failure) as got:
                    self.build()
                self.assertEqual(got.exception.code, code)
                self.assertIn("synthetic reason", got.exception.internal)
                self.c.report_failure(got.exception)
                ds = self.c.job["diagnostics"]
                self.assertEqual(len(ds), 1)
                self.assertEqual(ds[0]["exitCode"], 17)
                self.assertEqual(ds[0]["code"], code)
                # 阶段名不上屏；原因原文 12-15 起接在话术后面上屏（维护者：失败页要显示真实原因），detail 里照旧有
                if code in errors.VAGUE:   # 只说得出哪一步没成的码才接原因；说得出为什么的（content_invalid 等）话术照旧
                    self.assertTrue(ds[0]["summary"].endswith("原因：synthetic reason"), ds[0]["summary"])
                else:
                    self.assertNotIn("synthetic reason", ds[0]["summary"])
                self.assertNotIn("（" + phase + "）", ds[0]["summary"])
                self.assertIn("synthetic reason", ds[0]["detail"])

    def test_real_packaging_substeps_from_producer_prefixes(self):
        # 这些是 pack/ipa.sh 与它调的收尾 pack/ipa_tail.py（11-04 Windows 出包线从 ipa.sh 搬出）的 fail 前缀，不是新增或虚构的 lap 阶段。
        source = (ROOT / "pack/ipa.sh").read_text() + (ROOT / "pack/ipa_tail.py").read_text()
        for detail, code in (("签名失败（profile missing）", "signing_failed"),
                             ("自签失败（codesign error）", "signing_failed"),
                             ("签名核实失败：权限不符", "signing_failed"),
                             ("出壳失败（编译器报签名失败字段）", "compilation_failed"),
                             ("预编壳组装失败（写外置镜像包失败）", "compilation_failed"),
                             ("组装没产出 fixture.app", "compilation_failed"),
                             ("资源包失败（缺文件）", "resource_preparation_failed"),
                             # #11：PERSONA4 The GOLDEN 的真实失败行（原先落成 package_failed「原因没认出来」）
                             ("直连库不全：有 b-0be3f28548fd/，缺 keys.tsv 或 shader_map.tsv（直连库阶段重出）", "resource_preparation_failed"),
                             ("未知失败（detail内含签名失败）", "package_failed")):
            with self.subTest(detail=detail):
                self.c.job["diagnostics"].clear()
                if code != "package_failed": self.assertIn(detail.split("（")[0].split("：")[0].split(" fixture")[0], source)
                reason = "出包失败：【红】fixture 出包：" + detail
                self.script_result("出包", reason)
                with self.assertRaises(Failure) as got: self.build()
                self.assertEqual(got.exception.code, code)
                self.assertIn(reason, got.exception.internal)
                self.c.report_failure(got.exception)
                self.assertEqual(len(self.c.job["diagnostics"]), 1)
                self.assertEqual(self.c.job["diagnostics"][-1]["exitCode"], 17)

        # iml_check.py 和 verify.py 的真实报错再被 ipa.sh.fail 包一层红标记。
        for detail, literal, producer, expected in (
                ("【红】签名里没有「提高内存上限」权限（synthetic）", "【红】签名里没有「提高内存上限」权限", "pack/iml_check.py", "signing_failed"),
                ("【红】签名含私有 JIT 键 ['synthetic']，出包拒绝", "【红】签名含私有 JIT 键", "pack/iml_check.py", "signing_failed"),
                ("🔴 资源包核对 x：SHA 不一致", "🔴 资源包核对", "pack/verify.py", "resource_preparation_failed")):
            with self.subTest(producer=producer, detail=detail):
                self.assertIn(literal, (ROOT / producer).read_text())
                self.c.job["diagnostics"].clear()
                reason = "出包失败：【红】fixture 出包：" + detail
                self.script_result("出包", reason)
                with self.assertRaises(Failure) as got: self.build()
                self.assertEqual(got.exception.code, expected)
                self.assertIn(reason, got.exception.internal)
                self.c.report_failure(got.exception)
                self.assertEqual(len(self.c.job["diagnostics"]), 1)
                self.assertEqual(self.c.job["diagnostics"][-1]["exitCode"], 17)

    def test_actual_producer_errors_feed_real_job(self):
        # 运行真实 IML 读取及判定；夹具为维护方生成的不含私密信息的 ad hoc 签名。
        spec = importlib.util.spec_from_file_location("job_fixture_iml", ROOT / "pack/iml_check.py")
        iml = importlib.util.module_from_spec(spec); spec.loader.exec_module(iml)
        errors = []
        app = self.root / "Probe.app"; app.mkdir()
        (app / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": "Probe", "CFBundleIdentifier": "org.s2arm.synthetic"}))
        for fixture in ("iml_missing", "iml_banned"):
            (app / "Probe").write_bytes((ROOT / "tests/fixtures/iml_signed" / fixture).read_bytes())
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = iml._check_app(str(app))
            self.assertEqual(code, 1)
            errors.append((output.getvalue().strip(), "signing_failed"))
        # 真实资源核对脚本读取合成的错误版本manifest，自行产生原始红行。
        bad = self.root / "invalid-pack"; bad.mkdir(); (bad / "manifest.json").write_text('{"version": 1}')
        src = self.root / "empty-source"; src.mkdir()
        checked = subprocess.run([sys.executable, str(ROOT / "pack/verify.py"), str(bad), "romfs=" + str(src)], capture_output=True, text=True, timeout=10)
        self.assertEqual(checked.returncode, 1, checked.stderr)
        self.assertTrue(checked.stdout.startswith("🔴 资源包核对"))
        errors.append((checked.stdout.strip(), "resource_preparation_failed"))
        for raw, expected in errors:
            with self.subTest(raw=raw):
                reason = "出包失败：【红】fixture 出包：" + raw
                self.script_result("出包", reason)
                with self.assertRaises(Failure) as got: self.build()
                self.assertEqual(got.exception.code, expected)
                self.assertIn(raw, got.exception.internal)

    def test_real_refresh_log_restores_filtered_stop_reason(self):
        cases = (("【红】fixture 刷新停在直连配置推导（rc=1）：推导内部异常", "configuration_failed"),
                 ("【红】fixture 刷新停在 rewrite 阶段（rc=1），现行 = fixture", "rewrite_failed"),
                 ("【红】fixture 刷新停在抽取阶段（rc=1）：缺少文件", "shader_extract_failed"),
                 ("【红】fixture 刷新停在 sysdata 阶段（rc=1）", "package_failed"))
        for red, code in cases:
            with self.subTest(code=code):
                self.script_result("刷新各阶段", "刷新停在：filtered detail（logs/refresh.log）", refresh_lines=[red, "计时行不是根因"])
                with self.assertRaises(Failure) as got: self.build()
                self.assertEqual(got.exception.code, code)
                self.assertIn("filtered detail", got.exception.internal)
                self.assertIn(red, got.exception.internal)

    def test_refresh_log_cannot_reuse_stale_or_nonterminal_red(self):
        log = layout.ios_work(self.c, "0100000000000000") / "logs/refresh.log"; log.parent.mkdir(parents=True)   # 出包工作目录 build/ios 里上一轮留下的
        log.write_text("【红】fixture 刷新停在直连配置推导（rc=1）：旧错误\n")
        self.script_result("刷新各阶段", "本轮未知错误")
        with self.assertRaises(Failure) as got: self.build()
        self.assertEqual(got.exception.code, "package_failed")
        self.assertNotIn("旧错误", got.exception.internal)
        self.script_result("刷新各阶段", "本轮最终错误", refresh_lines=["【红】fixture 刷新停在直连配置推导（rc=1）：早期行", "【红】fixture 刷新停在 sysdata 阶段（rc=2）"])
        with self.assertRaises(Failure) as got: self.build()
        self.assertEqual(got.exception.code, "package_failed")
        self.assertNotIn("早期行", got.exception.internal)

    def test_nonzero_with_success_result_is_still_failure(self):
        self.script_result("出包", "must not claim successful delivery", ok=True)
        with self.assertRaises(Failure) as got:
            self.build()
        self.assertEqual(got.exception.code, "package_failed")
        self.assertNotIn("must not claim successful delivery", got.exception.internal)

    def test_no_event_preserves_unknown_reason_and_control_failures(self):
        self.script.write_text("#!/bin/bash\necho 'actual compiler failure' >&2\nexit 19\n")
        with self.assertRaises(Failure) as got:
            self.build()
        self.assertEqual(got.exception.code, "package_failed")
        self.assertIn("actual compiler failure", got.exception.internal)
        for code in ("stage_timeout", "tool_missing"):
            with patch.object(self.c, "run", side_effect=Failure("keep me", code=code)):
                with self.assertRaises(Failure) as got:
                    self.build()
                self.assertEqual((got.exception.code, str(got.exception)), (code, "keep me"))
        with patch.object(self.c, "run", side_effect=Cancelled()):
            with self.assertRaises(Cancelled): self.build()

    def test_result_without_stage_and_zero_exit_false_result(self):
        self.script_result("解包", "specific reason without stage")
        script = self.script.read_text()
        # 任务正文的最小夹具：只有 result，没有阶段记录；未知阶段也必须带真实原因。
        lines = [json.dumps(dict(ev="result", ok=False, msg="specific reason without stage"))]
        self.script.write_text("#!/bin/bash\nwhile [ $# -gt 0 ]; do if [ \"$1\" = --events ]; then E=$2; break; fi; shift; done\n"
                               + "printf '%s\\n' " + shlex.quote(lines[0]) + ' > "$E"\nexit 1\n')
        with self.assertRaises(Failure) as got: self.build()
        self.assertEqual(got.exception.code, "package_failed")
        self.assertIn("specific reason without stage", got.exception.internal)
        self.script.write_text(script.replace("exit 17", "exit 0"))
        with self.assertRaises(Failure) as got: self.build()
        self.assertEqual(got.exception.code, "content_invalid")
        self.assertIn("specific reason without stage", got.exception.internal)

    def test_completed_stage_is_not_later_failure_cause(self):
        events = self.root / "events.jsonl"
        for ok, expected in ((True, "package_failed"), (False, "content_invalid")):
            events.write_text("\n".join(json.dumps(e, ensure_ascii=False) for e in [
                dict(ev="stage", name="解包"), dict(ev="stage_end", name="解包", ok=ok),
                dict(ev="result", ok=False, msg="subsequent real reason")]))
            got = ipa.oneclick_failure(events, None, None)
            self.assertEqual(got.code, expected)
            self.assertIn("subsequent real reason", got.internal)

    def test_worker_reports_specific_failed_result(self):
        self.script_result("解包", "bad synthetic container")
        entry = self.root / "worker.py"
        entry.write_text("import sys\nfrom pathlib import Path\nsys.path.insert(0, " + repr(str(JOBS)) + ")\n"
                         "import main, ipa, library\nfrom core import Context\n"
                         "ipa.dotnet_sdk = lambda: (Path(sys.prefix), Path(sys.executable))\n"
                         "ipa.resolve_target = lambda c, required=True: {'gpuArch': 'applegpu_g18p', 'os': 27}\n"
                         "ipa._iml_device_hint = lambda *a: None\n"
                         "ipa.LINUX = False\n"   # 子进程里同样按 Mac 的 oneclick.sh 核（见 setUp）
                         "library.check_pack_space = lambda *a, **kw: None\n"
                         "import build\nbuild.ensure_extract = lambda *a, **k: Path(" + repr(str(self.extraction)) + ")\nbuild.seed_from_sibling = lambda *a: False\n"
                         "Context.fonts_dir = lambda c: Path(" + repr(str(self.fonts)) + ")\n"
                         "raise SystemExit(main.main())\n")
        result, terminal = self.worker("ipa", entrypoint=entry, engineDir=str(self.engine), gameId="0100000000000000")
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic = self.assert_failure(terminal, "content_invalid")
        self.assertIn("bad synthetic container", diagnostic["detail"])
        self.assertEqual(diagnostic["summary"], "文件内容不对：文件结构校验没通过，可能没下完整。")
        self.assertEqual(diagnostic["exitCode"], 17)
        self.assertEqual(len(terminal["diagnostics"]), 1)


class MacFailures(JobCase):
    def test_signing_and_allowed_nonzero_refresh(self):
        self.c.operation = "build"
        signing = self.root / "codesign"
        signing.write_text("#!/bin/sh\n echo 'synthetic signature failure' >&2\nexit 4\n"); signing.chmod(0o755)
        self.c.milestone = "host"
        with self.assertRaises(Failure) as got: self.c.run([str(signing)])
        self.assertEqual(got.exception.code, "signing_failed")
        self.assertIn("synthetic signature failure", got.exception.internal)
        refresh = self.root / "refresh.sh"; refresh.write_text("exit 3\n")
        self.c.job["diagnostics"].clear()
        self.c.run(["bash", refresh], ok_codes=(0, 3))
        self.assertEqual(self.c.last_rc, 3)
        self.assertEqual(self.c.job["diagnostics"], [])

    def test_build_commands_have_specific_codes_other_jobs_unchanged(self):
        self.c.operation = "build"
        refresh = self.root / "pack/refresh.sh"; refresh.parent.mkdir()
        refresh.write_text("echo 'synthetic Metal compiler error' >&2\nexit 17\n")
        import milestones
        milestones.plan(self.c, 0, "build_dual")
        milestones.enter(self.c, "refresh")
        # 刷新没有终止红行（判不出停在哪个子阶段）：不猜，归 package_failed（11-07 起没有通用着色器子阶段可借）
        with self.assertRaises(Failure) as got:
            self.c.run(["bash", refresh])
        self.assertEqual(got.exception.code, "package_failed")
        self.assertIn("synthetic Metal compiler error", got.exception.internal)
        # build.prepare 每次 refresh 前进入 refresh；未知的旧 host 标签也不得误归编译。
        self.c.milestone = "host"
        with self.assertRaises(Failure) as got: self.c.run(["bash", refresh])
        self.assertEqual(got.exception.code, "package_failed")
        # 残留 milestone 不应把任意后续命令误叫成编译失败。
        self.c.milestone = "host"
        with self.assertRaises(Failure) as got: self.c.run([sys.executable, "-c", "raise SystemExit(7)"])
        self.assertEqual(got.exception.code, "package_failed")
        self.c.operation = "import"
        with self.assertRaises(Failure) as got: self.c.run(["bash", refresh])
        self.assertEqual(got.exception.code, "tool_exit")


class InstallFailures(JobCase):
    def test_install_rc_four_causes_and_unknown(self):
        # 装 App 时设备 / devicectl 拒收的原文 → 错误码（install.classify 的 SIGN_ERRORS 表，装机失败按 device_install_failed 兜底）
        cases = (("The maximum number of apps for free development profiles has been reached", "free_app_limit"),   # 装机时设备拒收 = 同时 3 个自签 App
                 ("Developer Mode is disabled on this device", "developer_mode_required"),
                 ("The pairing record is invalid. Please pair the device again", "device_pairing_required"),
                 ("The provisioning profile has expired", "provisioning_expired"),
                 ("synthetic unknown installation error", "device_install_failed"))
        for raw, code in cases:
            with self.subTest(code=code):
                self.assertEqual(install.classify(raw, default="device_install_failed"), code)

    def test_resource_transfer_preserves_control_failures(self):
        pack = self.root / "pack"; pack.mkdir(); (pack / "manifest.json").write_text('{"version": 2, "index_sha256": "x"}')
        for code in ("stage_timeout", "tool_missing"):
            with patch.object(self.c, "run", side_effect=Failure("specific original", code=code)):
                with self.assertRaises(Failure) as got: install.push_pack(self.c, "fixture", "fixture.app", pack)
                self.assertEqual((got.exception.code, str(got.exception)), (code, "specific original"))
        def failed(*args, **kw):
            log = Path(args[1]); log.parent.mkdir(parents=True, exist_ok=True); log.write_text("synthetic cable disconnect\n")
            raise Failure("generic", code="tool_exit")
        with patch.object(self.c, "run", side_effect=failed):
            with self.assertRaises(Failure) as got: install.push_pack(self.c, "fixture", "fixture.app", pack)
        self.assertEqual(got.exception.code, "resource_transfer_failed")
        self.assertIn("synthetic cable disconnect", str(got.exception))

    def test_classification_does_not_guess_from_unrelated_expiry_or_maximum(self):
        for raw, expected in (("Your session has expired", "xcode_account_missing"),
                              ("reached the maximum number of retries", "signing_failed"),
                              ("Developer Mode is enabled; network failed", "signing_failed"),
                              ("certificate has expired", "signing_failed"),
                              ("provisioning profile has a valid expiration date", "signing_failed")):
            with self.subTest(raw=raw): self.assertEqual(install.classify(raw), expected)
        self.assertNotIn("AltStore", RECOVERY["free_app_limit"])


class FreeAccountLimits(unittest.TestCase):
    """免费 Apple ID 两个上限拆成两个码：free_app_limit = 设备上同时 3 个自签 App（删一个就能装）；
    free_appid_limit = Apple 9120，7 天最多注册 10 个包名（删 App 不退额度）。期望手写。"""
    DEVICE = ("This device has reached the maximum number of installed apps using a free developer profile",   # iOS 27 装机原文
              "The maximum number of apps for free development profiles has been reached",                    # 较早 iOS / Xcode 装机原文
              "You have reached the maximum number of apps")
    APPID = ("error: Your maximum App ID limit has been reached. You may create up to 10 App IDs every 7 days.",   # Xcode 原文
             "Developer services error 9120: Your maximum App ID limit has been reached.",
             "You have reached the maximum number of App IDs")

    def test_each_wording_maps_to_its_own_code(self):
        import impactor
        for raw in self.DEVICE:
            with self.subTest(raw=raw):
                self.assertEqual(install.classify(raw), "free_app_limit")
                self.assertEqual(impactor.explain(raw), "free_app_limit")
        for raw in self.APPID:
            with self.subTest(raw=raw):
                self.assertEqual(install.classify(raw), "free_appid_limit")
                self.assertEqual(impactor.explain(raw), "free_appid_limit")
        # 9120 只在带 error / code 前缀时认，日志里别处的数字不算
        self.assertEqual(install.classify("copied 9120 bytes"), "signing_failed")
        self.assertEqual(impactor.explain("copied 9120 bytes"), "device_install_failed")

    def test_patterns_do_not_overlap(self):
        # 两条正则互不相交：任一原文只被一条吃到，不靠排序兜底
        import impactor
        for table in (install.SIGN_ERRORS, impactor.EXPLAIN):
            pats = {c: p for p, c in table if c in ("free_app_limit", "free_appid_limit")}
            for raw in self.DEVICE + self.APPID:
                with self.subTest(raw=raw):
                    hits = [c for c, p in pats.items() if re.search(p, raw if table is install.SIGN_ERRORS else raw.lower(), re.I)]
                    self.assertEqual(len(hits), 1, hits)

    def test_recovery_says_the_right_thing(self):
        dev, appid = RECOVERY["free_app_limit"], RECOVERY["free_appid_limit"]
        self.assertIn("3 个自签 App", dev)
        self.assertIn("删掉", dev)
        for word in ("7 天", "10 个包名", "9120"):
            self.assertNotIn(word, dev)
        for word in ("7 天", "10 个包名", "不会退还", "换一个 Apple ID", "付费 Apple 开发者账号"):
            self.assertIn(word, appid)
        for word in ("删掉", "长按"):   # 删 App 对包名额度无效，不能建议玩家去删
            self.assertNotIn(word, appid)

    def test_registered_everywhere(self):
        loc = {i["source"]: i.get("en") for i in json.loads((ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter/Resources/Localizable.json").read_text())}
        spec = {i["code"]: i for i in json.loads((ROOT / "launchers/shared/experience.v1.json").read_text())["errors"]["items"]}
        guide = {e["code"] for e in json.loads((JOBS / "impactor_guide.json").read_text())["errors"]}
        ctl_spec = importlib.util.spec_from_file_location("s2armctl_fal", ROOT / "launchers/macos/s2armctl.py")
        ctl = importlib.util.module_from_spec(ctl_spec); ctl_spec.loader.exec_module(ctl)
        for code in ("free_app_limit", "free_appid_limit"):
            with self.subTest(code=code):
                self.assertTrue(loc.get(RECOVERY[code]))
                self.assertTrue(spec[code]["title"]["en"] and spec[code]["detail"]["en"])
                self.assertIn(code, guide)
                self.assertEqual(ctl.AI_NEXT[code][0], "human")
        en = loc[RECOVERY["free_appid_limit"]]
        self.assertIn("10 App IDs", en)
        self.assertNotRegex(en, r"(?i)\b(?:delete|remove) (?:a|an|one)\b")
        self.assertNotRegex(loc[RECOVERY["free_app_limit"]], r"10 App IDs|7 days")
        self.assertIn("9120", spec["free_appid_limit"]["detail"]["zh-Hans"])
        # app_id_taken（#408 Apple 9401）：两端分类表都认、各处都登记
        import impactor
        raw = "Developer API error 9401 (HTTP Some(200)): An App ID with Identifier 'io.s2arm.games.abcde12345' is not available."
        self.assertEqual((install.classify(raw), impactor.explain(raw)), ("app_id_taken", "app_id_taken"))
        self.assertTrue(loc.get(RECOVERY["app_id_taken"]) and spec["app_id_taken"]["title"]["en"] and "app_id_taken" in guide)
        self.assertEqual(ctl.AI_NEXT["app_id_taken"][0], "human")
        # apple_session_expired（玩家错误摘要原文，Windows v0.2.7 plumesign 恢复保存的会话时报）：认成登录过期、给 Impactor 重新登录的办法，各处都登记；
        #   旁边的 9401 / 两步验证 / 密码错各自仍归原码，不被这条吞掉
        raw = "Error: Developer API error 1100 (HTTP Some(200)): Your session has expired. Please log in. (listTeams.action)"
        self.assertEqual(impactor.explain(raw), "apple_session_expired")
        self.assertIn("移除账号", RECOVERY["apple_session_expired"]); self.assertIn("添加账号", RECOVERY["apple_session_expired"])
        self.assertTrue(loc.get(RECOVERY["apple_session_expired"]) and spec["apple_session_expired"]["title"]["en"] and "apple_session_expired" in guide)
        self.assertEqual(ctl.AI_NEXT["apple_session_expired"][0], "human")
        # apple_team_not_chosen（D-QH77）：恢复会话之后的 not a terminal 是旧 plumesign 在多个团队时弹选单，不是登录过期；各处都登记，办法里不叫玩家重新登录
        raw = "[2026-12-01T11:11:40Z INFO  plumesign::commands::account] Restoring session for [EMAIL]...\n[x INFO omnisette::remote_anisette_v3] S2A_ANISETTE_IDENTITY\nError: IO error: not a terminal"
        for text in (raw, "Error: S2A_TEAM_NOT_CHOSEN: this Apple ID is in 2 teams and none is chosen: A (AAAAAAAAAA); B (BBBBBBBBBB)"):
            self.assertEqual(impactor.explain(text), "apple_team_not_chosen")
        for table in (RECOVERY, WINDOWS_RECOVERY):
            self.assertIn("重新登录没有用", table["apple_team_not_chosen"]); self.assertTrue(loc.get(table["apple_team_not_chosen"]))
        # 没有团队的账号、plumesign 在别处要终端：各一个码，不落进多团队那句、登录过期、检查连接
        for text, code in (("Restoring session for [EMAIL]...\nError: S2A_NO_TEAM: this Apple ID is in no team", "apple_no_team"),
                           ("Restoring session for [EMAIL]...\nError: S2A_PROMPT_NO_TERMINAL: which device to use (--udid)", "signing_tool_prompted"),
                           ("Error: IO error: not a terminal", "signing_tool_prompted")):
            self.assertEqual(impactor.explain(text), code)
            for table in (RECOVERY, WINDOWS_RECOVERY):
                self.assertTrue(loc.get(table[code]))
            self.assertTrue(spec[code]["title"]["en"] and code in guide); self.assertEqual(ctl.AI_NEXT[code][0], "human")
        self.assertTrue(spec["apple_team_not_chosen"]["title"]["en"] and "apple_team_not_chosen" in guide); self.assertEqual(ctl.AI_NEXT["apple_team_not_chosen"][0], "human")
        # signing_server_unreachable（#3fc02b 玩家原文，Windows 0.3.7）：认成连不上签名服务器、给查网络的办法，各处都登记；
        #   同是 anisette 但不是网络的报错（-80046）仍归原码
        raw = ("Error: Anisette error: Request Error error sending request for url (https://mac-ani.jkcoxson.com/v3/client_info)\n\nCaused by:\n"
               "    2: client error (Connect)\n    3: dns error\n    4: 不知道这样的主机。 (os error 11001)")
        self.assertEqual(impactor.explain(raw), "signing_server_unreachable")
        self.assertIn("mac-ani.jkcoxson.com", RECOVERY["signing_server_unreachable"]); self.assertIn("DNS", RECOVERY["signing_server_unreachable"])
        self.assertTrue(loc.get(RECOVERY["signing_server_unreachable"]) and spec["signing_server_unreachable"]["title"]["en"] and "signing_server_unreachable" in guide)
        self.assertEqual(ctl.AI_NEXT["signing_server_unreachable"][0], "human")
        # 远程 Anisette 异常响应在旧版 plumesign 中会表现为 Rust panic；不能把 RUST_BACKTRACE 提示直接上屏。
        panic = ("thread 'main' panicked at 3rdparty/omnisette/src/remote_anisette_v3.rs:448:54:\n"
                 "called `Option::unwrap()` on a `None` value\n"
                 "note: run with `RUST_BACKTRACE=1` environment variable to display a backtrace")
        self.assertEqual(impactor.explain(panic), "signing_server_unreachable")
        self.assertEqual(impactor.explain("Anisette error: -80046 Apple rejected"), "login_identity_rejected")
        # D-G3PT / #2050 玩家原文（mac 0.6.8）：登录辅助服务器回来的不是 JSON、或回 502——同归连不上签名服务器，不把 serde 原句上屏
        for raw in ("Error: Anisette error: Request Error error decoding response body\n\nCaused by:\n    0: Request Error error decoding response body\n"
                    "    1: error decoding response body\n    2: expected value at line 1 column 1",
                    "Error: Anisette error: Provisioning socket error HTTP error: 502 Bad Gateway\n\nCaused by:\n    1: HTTP error: 502 Bad Gateway"):
            with self.subTest(raw=raw[:60]):
                self.assertEqual(impactor.explain(raw), "signing_server_unreachable")
        self.assertNotEqual(impactor.explain("Error: invalid JSON in config: expected value at line 1 column 1"), "signing_server_unreachable")   # 不是 anisette 的 JSON 错误不归这里
        # #edc5f5 拆三种（期望手写）：没登录 / 没选中 → apple_not_signed_in；连不上 *.apple.com → apple_server_unreachable；1100 仍是过期。
        #   连不上 anisette 服务器（jkcoxson）仍归 signing_server_unreachable，不被新的那条吞掉；各处都登记
        for raw, code in (("Error: No account selected. Please login first using 'plumesign account login'", "apple_not_signed_in"),
                          ("Error: not logged in", "apple_not_signed_in"),
                          ("Error: error sending request for url (https://gsa.apple.com/grandslam/GsService2)\n\nCaused by:\n    dns error", "apple_server_unreachable"),
                          ("Error: Anisette error: Request Error error sending request for url (https://mac-ani.jkcoxson.com/v3/client_info) dns error", "signing_server_unreachable"),
                          ("Error: Developer API error 1100 (HTTP Some(200)): Your session has expired. Please log in.", "apple_session_expired")):
            with self.subTest(raw=raw[:40]):
                self.assertEqual(impactor.explain(raw), code)
        for code in ("apple_not_signed_in", "apple_server_unreachable"):
            with self.subTest(code=code):
                self.assertTrue(loc.get(RECOVERY[code]) and spec[code]["title"]["en"] and spec[code]["detail"]["en"] and code in guide)
                self.assertEqual(ctl.AI_NEXT[code][0], "human")
        self.assertIn("添加账号", WINDOWS_RECOVERY["apple_not_signed_in"]); self.assertNotIn("过期", WINDOWS_RECOVERY["apple_not_signed_in"])
        # Mac 通用壳登录框（apple_login）：Mac 不再叫玩家去开 Impactor（期望手写）
        self.assertNotIn("Impactor", RECOVERY["apple_not_signed_in"]); self.assertIn("S2Arm 不保存", RECOVERY["apple_not_signed_in"])
        self.assertTrue(loc.get(WINDOWS_RECOVERY["apple_not_signed_in"]))
        self.assertIn("DNS", RECOVERY["apple_server_unreachable"]); self.assertIn("不是 Apple ID", RECOVERY["apple_server_unreachable"])
        for other, code in (("Developer API error 9401: An App ID with Identifier 'x' is not available.", "app_id_taken"),
                            ("-21669 verification code", "two_factor_wrong"), ("-20101 entered incorrectly", "apple_id_wrong")):
            self.assertEqual(impactor.explain(other), code)


class LogCauses(JobCase):
    """11-07 现场（联合开发者 Mac 启动器旷野之息）：直连库出库写盘失败只报「刷新停在 direct 阶段（rc=1）」+ package_failed。
    日志夹具按真实产出格式手写：refresh.sh 终止红行、pack/stage_direct.sh 转述 direct_lib.py 的「🔴 出库失败 rc=…（<build.log>）」、.NET 未处理异常。"""
    GID = "01007EF00011E000"
    STOP = "【红】01007EF00011E000 刷新停在 direct 阶段（rc=1），现行 = 01007EF00011E000@ex-b3eed688"

    def mac_refresh(self, refresh_lines, milestone="refresh"):
        import milestones
        self.c.operation = "build"
        refresh = self.root / "pack/refresh.sh"; refresh.parent.mkdir(exist_ok=True)
        refresh.write_text("printf '%s\\n' " + shlex.quote("\n".join(refresh_lines)) + "\nexit 1\n")
        milestones.plan(self.c, 0, "build_dual")
        milestones.enter(self.c, milestone)
        self.c.job["diagnostics"].clear()
        with self.assertRaises(Failure) as got:
            self.c.run(["bash", refresh])
        return got.exception, self.c.job["diagnostics"][-1]

    def direct_build_log(self, body):
        # 玩家机缓存在「Application Support」下，路径带空格（Store.swift privateRoot）
        work = self.root / "Application Support/S2Arm/run/s2arm/cache/direct" / self.GID / "work.stage.4242"
        work.mkdir(parents=True)
        log = work / "build.log"; log.write_text(body)
        return log

    def direct_refresh_lines(self, build_log):
        return ["⏱ 01007EF00011E000 刷新分阶段用时（秒，并行段各记各的墙钟）：direct 812；刷新共 900 秒",
                "【红】01007EF00011E000 直连库出库失败（rc=1，[直连库] 🔴 出库失败 rc=1（%s））" % build_log,
                self.STOP]

    @um.patch("errors._free_bytes", lambda path: 1 << 30)   # 前提：盘真满了（只剩 1 GB）——盘满字样要核实才采信（剃刀 H9）
    def test_direct_stage_dotnet_disk_full_reads_build_log(self):
        log = self.direct_build_log(
            "[直连库] 第 4/5 步 出库：41971 支，8 路并行\n"
            "Unhandled exception. System.IO.IOException: No space left on device : '/w/tmp/dsh_batch/spill.dat'\n"
            "   at Microsoft.Win32.SafeHandles.SafeFileHandle.Init(String path, FileMode mode)\n"
            "   at System.IO.Strategies.OSFileStreamStrategy.Write(ReadOnlySpan`1 buffer)\n"
            "   at S2A.Dsh.Batch.Spill.Flush()\n"
            "Traceback (most recent call last):\n"
            "subprocess.CalledProcessError: Command '['dotnet', 'dsh_batch.dll', 'build']' returned non-zero exit status 134.\n")
        error, d = self.mac_refresh(self.direct_refresh_lines(log))
        self.assertEqual((error.code, d["code"]), ("disk_full", "disk_full"))
        self.assertEqual(d["summary"], "磁盘空间不够：准备这个游戏需要更多空余空间。")
        for internal in ("rc=", "direct", self.GID, "ex-b3eed688", "【红】"):
            self.assertNotIn(internal, d["summary"])
        self.assertEqual(d["suggestion"], RECOVERY["disk_full"])
        # 原文 / 阶段 / rc / 归因依据照旧进 detail（「复制错误摘要」带走）
        for evidence in ("刷新停在 direct 阶段（rc=1）", "No space left on device", "build.log", "归因 disk_full"):
            self.assertIn(evidence, d["detail"])

    def test_unknown_graphics_api_says_not_supported(self):
        # #222 现场（0.1.7，程序号 05F42564C82B0000 同人移植）：配置推导判不出图形接口 → 直连单轨停在配置推导。上屏：这款游戏暂不支持；不是「未归类、请反馈」
        from errors import RECOVERY
        error, d = self.mac_refresh(["【黄】直连缺口：配置推导不支持本款：unsupported graphics API: unknown（没有 NVN / Vulkan / OpenGL 任一接口的证据）",
                                     "【红】05F42564C82B0000 直连单轨停在 直连配置推导：直连缺口：配置推导不支持本款（direct_profile rc=3）"])
        self.assertEqual(error.code, "graphics_api_unsupported")
        self.assertEqual(d["summary"], "这款游戏暂时出不了包：没认出它用的图形接口（NVN / Vulkan / OpenGL）。请把诊断发给我们，我们会核对是不是没认出来。")
        self.assertEqual(d["suggestion"], RECOVERY["graphics_api_unsupported"])

    def test_base_shell_only_says_incomplete_base(self):
        # #2877 现场（Mac 0.7.3）：玩家选的本体 1.28 MB，只剩 main 外壳（main 导入 0 个），原先报「没认出图形接口」，玩家判断不了。
        #   期望手写：归可恢复的 content_invalid；上屏说本体不完整、只有多大、缺主程序；建议重新导出完整本体
        from errors import RECOVERY
        error, d = self.mac_refresh(["【黄】直连缺口：配置推导不支持本款：unsupported graphics API: unknown（没有 NVN / Vulkan / OpenGL 任一接口的证据；"
                                     "依据：main 导入 0 个、按名查找（nn::ro::LookupSymbol）无、映像里 nvnBootstrapLoader 名字串有、带 nvn 的导入 无、ExeFS 模块 main main.npdm、本体解出共 1.21 MB）",
                                     "【红】0100289584648000 直连单轨停在 直连配置推导：直连缺口：配置推导不支持本款（direct_profile rc=3）"])
        self.assertEqual(error.code, "content_invalid")
        self.assertEqual(d["summary"], "所选本体文件不完整（只有 1.21 MB，缺游戏主程序）：出包读不到游戏程序，不是这款不支持。")
        self.assertEqual(d["suggestion"], "从自己的主机重新导出这款的完整本体（通常有几 GB），确认文件大小正常后重新导入再出包。")
        self.assertNotEqual(d["suggestion"], RECOVERY["graphics_api_unsupported"])

    def test_unknown_api_with_imports_unchanged(self):
        # 对照：main 有导入（完整本体）、判不出图形接口 → 照旧 graphics_api_unsupported，不说本体不完整
        from errors import RECOVERY
        error, d = self.mac_refresh(["【黄】直连缺口：配置推导不支持本款：unsupported graphics API: unknown（没有 NVN / Vulkan / OpenGL 任一接口的证据；"
                                     "依据：main 导入 812 个、按名查找（nn::ro::LookupSymbol）有、映像里 nvnBootstrapLoader 名字串有、带 nvn 的导入 无、ExeFS 模块 main main.npdm rtld sdk）",
                                     "【红】0100289584648000 直连单轨停在 直连配置推导：直连缺口：配置推导不支持本款（direct_profile rc=3）"])
        self.assertEqual(error.code, "graphics_api_unsupported")
        self.assertEqual(d["suggestion"], RECOVERY["graphics_api_unsupported"])

    def test_font_copy_denied_says_grant_access(self):
        # 11-09 玩家现场：只见「拷字体失败」、原因被脱敏吃掉。sysdata.sh 红行现带 cp 原文（脱敏只换路径）→ 归到没权限，提示去系统设置授权
        from errors import RECOVERY
        error, d = self.mac_refresh(["【红】拷字体失败：cp: [PRIVATE_PATH]: Operation not permitted / 普通复制：cp: [PRIVATE_PATH]: Operation not permitted",
                                     "【红】01007EF00011E000 刷新停在 sysdata 阶段（rc=1），现行 = 01007EF00011E000@ex-b3eed688"])
        self.assertEqual(error.code, "permission_denied")
        self.assertEqual(d["suggestion"], RECOVERY["permission_denied"])

    def test_exfat_unsupported_ops_says_change_drive(self):
        # 11-10 网友（v0.2.6 Mac）：存放位置设到外接盘写入失败；exFAT 映像复现，解包 seed 克隆退回拷贝后发布用 RENAME_EXCL 回 errno 45。
        #   原先落成笼统的「资源准备失败」；现在说清这块盘格式不支持、换 APFS 盘
        from errors import RECOVERY
        error, d = self.mac_refresh(["克隆失败：main：[Errno 45] Operation not supported: '[PRIVATE_PATH]'",
                                     "【红】克隆 exefs 失败",
                                     "【红】010024B00F9D0000 刷新停在 seed 阶段（rc=1），现行 = 010024B00F9D0000@ex-1234abcd"])
        self.assertEqual(error.code, "volume_ops_unsupported")
        self.assertEqual(d["summary"], "存放位置所在磁盘格式不支持：这块盘不支持出包需要的文件操作（常见于 exFAT / FAT 格式的外接盘）。")
        self.assertEqual(d["suggestion"], RECOVERY["volume_ops_unsupported"])

    def test_memory_error_says_out_of_memory(self):
        # #711（11-11 Windows 16 GB）：抽取进程池按逻辑核数开满，Python 子进程打 MemoryError。原先落成笼统的阶段失败；
        #   现在说「电脑内存不够」、下一步关掉占内存的程序 / 调大页面文件
        from errors import RECOVERY
        error, d = self.mac_refresh(["Traceback (most recent call last):", '  File "nxsh_extract.py", line 88, in <module>', "MemoryError", self.STOP])
        self.assertEqual(error.code, "out_of_memory")
        self.assertEqual(d["summary"], "电脑内存不够：出包时内存用完了。")
        self.assertEqual(d["suggestion"], RECOVERY["out_of_memory"])

    def test_memory_error_mentioned_in_prose_is_not_out_of_memory(self):
        # 反例（同一用例里作业日志会累积，单拆一个）：句中提到 MemoryError 不算，只认独占一行的异常名
        error, _ = self.mac_refresh(["说明：遇到 MemoryError 时请调小并行度", self.STOP])
        self.assertNotEqual(error.code, "out_of_memory")

    def test_windows_precheck_missing_metal_says_metal_unavailable(self):
        # 11-09 Windows 出包机：S2A_METAL_BIN 指到不存在的目录，预检打「环境缺件 metal」、退 75。原先落成笼统的 package_failed（出包未完成）
        error, d = self.mac_refresh(["【红】环境缺件 metal：Metal Developer Tools（D:\\no_such_metal\\bin；S2A_METAL_BIN 可指定，否则查 PATH / 官方安装目录）",
                                     self.STOP])
        self.assertEqual(error.code, "metal_unavailable")

    def test_chain_mismatch_from_newer_xcode_says_update_s2arm(self):
        # 11-07 联合开发者现场（beta.4 + Xcode 27.2，metal 32023.922 比锁 32023.921 新）：当时的 direct_lib.sh 把编译器提示当链号读，
        #   报「链号前后不一（c7a4970bffe5 / note:）」→ 刷新停在 direct 阶段。上屏：这版 S2Arm 不认识你的 Xcode；下一步：更新 S2Arm
        from errors import RECOVERY
        error, d = self.mac_refresh(["[直连库] 🔴 链号前后不一（c7a4970bffe5 / note:）", self.STOP])
        self.assertEqual(error.code, "engine_toolchain_newer")
        self.assertEqual(d["summary"], "这版 S2Arm 不认识你的 Xcode：你的 Xcode 比这版 S2Arm 新。")
        self.assertEqual(d["suggestion"], RECOVERY["engine_toolchain_newer"])
        for internal in ("rc=", "c7a4970bffe5", "note:", "direct"):
            self.assertNotIn(internal, d["summary"])

    def test_direct_stage_without_readable_cause_asks_for_summary(self):
        # 子日志读不到（已清 / 路径截断）：说不清是 direct 的哪一步，不猜——package_failed，下一步请玩家点「故障报修」
        error, d = self.mac_refresh(self.direct_refresh_lines(self.root / "gone/work.stage.1/build.log"))
        self.assertEqual(error.code, "package_failed")
        self.assertIn("「故障报修」", d["suggestion"])

    def test_unclassified_failure_carries_subcommand_text_into_summary(self):
        # #1725 / #1730 / #1744（Mac 0.5.8 玩家）：判不出原因落 package_failed，错误摘要只剩「出包未完成。」。直连库子命令以 1 退出、stderr 带特征串：
        #   direct_lib.py 的 🔴 行带子命令名 / 退出码 / 原文，stage_direct.sh 原样转进刷新红行，后面是刷新终止转述行 → 诊断 detail 有「失败原文：」那一行，
        #   错误摘要（report.build）里看得到特征串。期望值手写
        sig = "Unhandled exception. System.AggregateException: SIG_CS_FAIL_9d2e"
        red = "【红】01007EF00011E000 直连库出库失败（rc=1，[直连库] 🔴 出库失败 rc=1：dsh_batch.py 退出码 1：%s ⏎ at S2A.Dsh.Batch.Build.Run()（/w/build.log））" % sig
        error, d = self.mac_refresh(["[直连库] 第 3/5 步 翻译 + 编库（8 路）", red, self.STOP])
        self.assertEqual(error.code, "package_failed")
        self.assertTrue(str(error).startswith("出包未完成。原因：01007EF00011E000 直连库出库失败"), str(error))   # 12-15 起原因原文接在后面上屏（维护者）
        self.assertIn("失败原文：" + red[:60], d["detail"])
        self.assertIn("SIG_CS_FAIL_9d2e", d["detail"].split("失败原文：", 1)[1].splitlines()[0])
        import report
        private = self.root / "rep"; (private / "jobs").mkdir(parents=True); (private / "keys").mkdir()
        (private / "jobs" / "t.json").write_text(json.dumps({"id": "t", "operation": "build", "state": "failed", "milestone": "refresh", "message": str(error), "diagnostics": [d]}))
        (private / "jobs" / "t.request.json").write_text(json.dumps({"operation": "build"}))
        text = report.build(private, "t")
        summary = text.split("【游戏】")[0].split("【电脑】")[0]   # 摘要上半（出错段），不算日志末尾
        self.assertIn("原文：", summary)
        self.assertIn("SIG_CS_FAIL_9d2e", summary)

    def test_cause_beyond_bounded_tail_is_not_read(self):
        # 子日志只读尾 32000 字节：根因行之后再有 40 KB 输出就读不到，按阶段归（射程有界的反证）
        log = self.direct_build_log("System.IO.IOException: No space left on device\n" + ("x" * 99 + "\n") * 400)
        error, _ = self.mac_refresh(self.direct_refresh_lines(log))
        self.assertEqual(error.code, "package_failed")

    @um.patch("errors._free_bytes", lambda path: 1 << 30)   # 前提：盘真满了（只剩 1 GB）——盘满字样要核实才采信（剃刀 H9）
    def test_python_errno_28_in_fresh_refresh_log(self):
        events = self.root / "events.jsonl"
        events.write_text("\n".join(json.dumps(e, ensure_ascii=False) for e in [
            dict(ev="stage", name="刷新各阶段"), dict(ev="stage_end", name="刷新各阶段", ok=False),
            dict(ev="result", ok=False, msg="刷新停在：【红】fixture sysdata 写不出（logs/refresh.log）")]))
        refresh = self.root / "out/logs/refresh.log"; refresh.parent.mkdir(parents=True)
        before = ipa._log_identity(refresh)
        refresh.write_text("Traceback (most recent call last):\n"
                           "  File \"pack/sysdata.py\", line 88, in write\n"
                           "OSError: [Errno 28] No space left on device: '/w/roots/fixture/sysdata.bin'\n"
                           "【红】fixture 刷新停在 sysdata 阶段（rc=1），现行 = fixture@ex-1\n")
        got = ipa.oneclick_failure(events, None, None, refresh_log=refresh, refresh_before=before)
        self.assertEqual(got.code, "disk_full")
        self.assertEqual(str(got), "磁盘空间不够：准备这个游戏需要更多空余空间。")
        self.assertIn("[Errno 28]", got.internal)
        # 同一份 refresh.log 若不是本轮写的（身份没变），不读、不归因
        got = ipa.oneclick_failure(events, None, None, refresh_log=refresh, refresh_before=ipa._log_identity(refresh))
        self.assertEqual(got.code, "package_failed")

    @um.patch("errors._free_bytes", lambda path: 1 << 30)   # 前提：盘真满了（只剩 1 GB）——盘满字样要核实才采信（剃刀 H9）
    def test_windows_dotnet_not_enough_space(self):
        events = self.root / "events.jsonl"
        events.write_text(json.dumps(dict(ev="result", ok=False, msg="刷新停在：【红】fixture 直连库出库失败（rc=1）")))
        log = self.root / "ipa.log"
        log.write_text("Unhandled exception. System.IO.IOException: There is not enough space on the disk. : 'T:\\work\\tmp\\spill.dat'\n"
                       "   at System.IO.RandomAccess.WriteAtOffset(SafeFileHandle handle, ReadOnlySpan`1 buffer, Int64 fileOffset)\n")
        got = ipa.oneclick_failure(events, None, log)
        self.assertEqual((got.code, str(got)), ("disk_full", "磁盘空间不够：准备这个游戏需要更多空余空间。"))

    def test_metal_missing_beats_direct_stage(self):
        for line in ('xcrun: error: unable to find utility "metal", not a developer tool or in PATH',
                     "error: cannot execute tool 'metal' due to missing Metal Toolchain; use: xcodebuild -downloadComponent MetalToolchain"):
            with self.subTest(line=line):
                error, d = self.mac_refresh([line, "【红】fixture 刷新停在 direct 阶段（rc=1），现行 = fixture@ex-1"], milestone="direct")
                self.assertEqual(error.code, "metal_unavailable")
                self.assertEqual(d["summary"], "缺少 Metal 组件：编着色器要用的 Metal 组件没装上。")

    @um.patch("errors._tool_present", lambda name: False)   # 前提：spirv-cross 真没装（「command not found」要核实才采信，剃刀 H9）
    def test_other_missing_tool(self):
        error, _ = self.mac_refresh(["pack/stage_x.sh: line 9: spirv-cross: command not found", "【红】fixture 刷新停在 caps 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "tool_missing")

    # #1762（Windows 0.6.0，诊断附件原文）：随包 bash 起子进程连续 0xC0000142，玩家关掉「强制 ASLR」后出包恢复
    DOFORK = ("15909633 [main] bash 1387 dofork: child -1 - forked process 45140 died unexpectedly, retry 0, exit code 0xC0000142, errno 11",
              "E:/S2ARM/S2Arm/Engine/graphics/tools/direct/direct_lib.sh: fork: Resource temporarily unavailable",
              "【红】fixture 刷新停在 direct 阶段（rc=254），现行 = fixture@ex-1")

    def test_dofork_with_mandatory_aslr_on_names_it(self):
        # 期望手写：注册表核实强制 ASLR 开着 → windows_mandatory_aslr，上屏句与恢复句都点名「强制 ASLR」与关的位置
        with um.patch("errors._mandatory_aslr_on", return_value="注册表 kernel 开着"):
            error, d = self.mac_refresh(list(self.DOFORK))
        self.assertEqual((error.code, d["code"]), ("windows_mandatory_aslr", "windows_mandatory_aslr"))
        self.assertEqual(d["summary"], "Windows 的强制 ASLR 开着：出包工具起不了子进程。")
        self.assertIn("漏洞利用保护设置", d["suggestion"])

    def test_dofork_without_mandatory_aslr_is_not_believed(self):
        # 剃刀 H9 反例：同样的 0xC0000142，但强制 ASLR 没开（别的原因：桌面堆、注入）→ 不点名 ASLR，字样与未采信理由进 detail
        with um.patch("errors._mandatory_aslr_on", return_value=None):
            error, d = self.mac_refresh(list(self.DOFORK))
        self.assertNotEqual(d["code"], "windows_mandatory_aslr")
        self.assertIn("候选 windows_mandatory_aslr 未采信", d["detail"])

    def test_force_relocate_bits(self):
        # winnt.h：FORCE_RELOCATE_IMAGES 在位 8–9，1 = 总开、2 = 总关、3 = 总开且要求重定位；第 0 字节（DEP 等）不影响
        from errors import _force_relocate_on
        self.assertEqual([_force_relocate_on(bytes([0xFF, b])) for b in (0, 1, 2, 3, 0x11, 0x12)], [False, True, False, True, True, False])
        self.assertFalse(_force_relocate_on(b"\x01"))
        self.assertFalse(_force_relocate_on(None))

    def test_disk_full_words_with_free_space_are_not_believed(self):
        # 剃刀 H9 反例：日志里有 [Errno 28] 字样（例如前面一次已重试成功的写），但点名的盘还剩 40 GB → 不说盘满，按阶段归；字样与未采信理由进 detail
        #   （坑记录 11-09：Windows rc=127 被一律译成盘满，玩家照提示删了 37 GB）
        with um.patch("errors._free_bytes", return_value=40 << 30):
            error, d = self.mac_refresh(["OSError: [Errno 28] No space left on device: '/w/tmp/retry.bin'",
                                         "【红】fixture 刷新停在 sysdata 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(d["code"], "package_failed")
        self.assertIn("候选 disk_full 未采信", d["detail"])
        self.assertIn("40.0 GB", d["detail"])

    def test_measured_disk_full_note_is_believed_despite_free_space(self):
        # #1725（诊断 D-K82N）：DLC 解到工具缓存把系统盘写满；失败后临时文件一删，事后量还剩 36 GB，命中行后面还有「刷新停在」→ 原先不采信、落到「没归类」。
        #   tools/clonedir.py 写满当时量的「【写满】」事实行：照报 disk_full，说明带当时的读数（期望手写）
        with um.patch("errors._free_bytes", return_value=36 << 30):
            error, d = self.mac_refresh(["【写满】/w/tool-cache/run/s2arm/cache/aoc（盘「Macintosh HD」）所在盘剩 0.2 GB，romfs.std 要 6.5 GB",
                                         "克隆失败：romfs.std：[Errno 28] No space left on device",
                                         "【红】fixture 刷新停在 aoc 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "disk_full")
        self.assertIn("失败当时量", d["detail"]); self.assertIn("romfs.std 要 6.5 GB", d["detail"])
        # 玩家看到的两句点名哪块盘、差多少：差额 = 6.5 − 0.2 = 6.3 → 向上取整 7 GB（期望手写）
        self.assertEqual(d["summary"], "「Macintosh HD」空间不够：这一步还要约 6.5 GB，盘上只剩 0.2 GB。")
        self.assertEqual(d["suggestion"], "在「Macintosh HD」上腾出至少 7 GB 后重试；游戏原件、存档和上次成功的运行版本别删。")

    def test_disk_full_without_measured_note_keeps_general_words(self):
        # 没有当场读数（只有系统字样、或写满的是目录读不出大小）：照旧笼统两句，不编数字
        import errors
        with um.patch("errors._free_bytes", return_value=1 << 20):
            error, d = self.mac_refresh(["OSError: [Errno 28] No space left on device: '/w/tmp/a.bin'",
                                         "【写满】/w/x（盘「Macintosh HD」）所在盘剩 0.1 GB",
                                         "【红】fixture 刷新停在 aoc 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "disk_full")
        self.assertEqual(d["summary"], errors.PLAYER_REASON["disk_full"])
        self.assertEqual(d["suggestion"], errors.RECOVERY["disk_full"])
        self.assertEqual(errors.player_words("disk_full", None, ["【写满】/v（盘「Ext」）所在盘剩 2.0 GB，romfs.std 要 2.1 GB"])[1],
                         "在「Ext」上腾出至少 1 GB 后重试；游戏原件、存档和上次成功的运行版本别删。", "差额不足 1 GB 也至少写 1 GB")

    def test_final_disk_full_error_is_believed_despite_free_space(self):
        # 诊断 #9ac7f7：让这一步退出的就是盘满那个异常（回溯末行 WinError 112），失败后临时文件已删、事后量还剩 17 GB → 照报 disk_full，
        #   说明里写「这一步写满了盘」；旧字样后面还有别的输出的（上一条）仍按 H9 核实
        with um.patch("errors._free_bytes", return_value=17 << 30):
            error, d = self.mac_refresh(["Traceback (most recent call last):", '  File "deliver_pack.py", line 26, in clone', "    shutil.copy2(src, dst)",
                                         "OSError: [WinError 112] 磁盘空间不足。"])
        self.assertEqual(d["code"], "disk_full")
        self.assertIn("这一步写满了盘", d["detail"])

    def test_disk_full_measures_the_disk_the_failed_write_names(self):
        # #df9fd6：Windows 交付资源包 shutil.copy2 报 WinError 112，库盘还剩 226.7 GB、写满的是目标盘；winlong 给报错补上源 / 目标之后，
        #   命中行点名两条路径。期望手写：按点名路径里剩得最少的那块盘核（C: 1.0 GB < 5 GB）→ 采信 disk_full，依据点名 C:
        free = lambda p: (1 << 30) if str(p).startswith("C:") else int(226.7 * (1 << 30))
        with um.patch("errors._free_bytes", side_effect=free):
            error, d = self.mac_refresh(["OSError: [WinError 112] 磁盘空间不足。: 'E:\\lib\\games\\t1\\pack\\a.bin' -> 'C:\\out\\t1资源包\\a.bin'",
                                         "【红】fixture 刷新停在 sysdata 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "disk_full")
        self.assertIn("C:", d["detail"]); self.assertIn("1.0 GB", d["detail"])

    def test_command_not_found_for_present_tool_is_not_believed(self):
        # 剃刀 H9 反例：「x: command not found」但 x 现在找得到（可选探测、PATH 一时没带上）→ 不叫玩家去装工具，按阶段归
        with um.patch("errors._tool_present", return_value=True):
            error, d = self.mac_refresh(["pack/stage_x.sh: line 9: spirv-cross: command not found", "【红】fixture 刷新停在 caps 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertNotEqual(error.code, "tool_missing")
        self.assertIn("候选 tool_missing 未采信", d["detail"])

    def test_rewrite_gap_failure_carries_machine_facts(self):
        # 剃刀 G5 / H9：改写失败带机读事实（facts），前端按字段显示、不解析中文。证据里两条统计行取最后一条；GAP 行去掉地址 / 寄存器后按类别计数。
        #   期望手算：最后一条 PFRW mod=main need=120 gaps=3 fatal=0；三条 GAP 归两类——「ldr _, [_, _]」2 次、「svc _」1 次
        error, d = self.mac_refresh(["PFRW mod=rtld need=4 gaps=0 fatal=0",
                                     "PFRW mod=main need=120 gaps=3 fatal=0",
                                     "GAP\t1\t0x7100001000\tldr x1, [x2, #0x10]",
                                     "GAP\t2\t0x7100002000\tldr x3, [x4, #-8]",
                                     "GAP\t3\t0x7100003000\tsvc #0x55",
                                     "【红】fixture 改写 main：这款有程序代码需要的改写空间超过了能放下的上限，出不了包（日志 x）",
                                     "【红】fixture 刷新停在 rewrite 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "rewrite_gap")
        self.assertEqual(d["facts"], {"module": "main", "need": 120, "gaps": 3, "fatal": 0,
                                      "gapKinds": [{"kind": "ldr _, [_, _]", "count": 2}, {"kind": "svc _", "count": 1}]})

    def test_gap_line_from_a_degraded_rewrite_does_not_claim_a_later_failure(self):
        # v0.3.1：改写有缺口照出产物、降级继续，日志里留着 PFRW gaps=3；之后直连阶段失败，不许归成 rewrite_gap（旧规则按 PFRW 认）
        error, d = self.mac_refresh(["PFRW mod=main need=120 gaps=3 fatal=0",
                                     "【黄】fixture 改写降级继续：没改写的缺口 3 处（svc 3）",
                                     "【红】fixture 刷新停在 direct 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertNotEqual(error.code, "rewrite_gap")

    # v0.3.1 拿不准不停 ⑪ / ⑧：物理做不下去照停，但归到说人话的码（原先落成笼统的 package_failed）。每例单独一个方法：任务日志按例累积
    def test_profile_structure_unsupported_speaks_plainly(self):
        error, d = self.mac_refresh(["【黄】直连缺口：配置推导不支持本款：main is not an NSO", "【红】fixture 直连单轨停在 直连配置推导：直连缺口：配置推导不支持本款（direct_profile rc=3）"])
        self.assertEqual(error.code, "game_structure_unsupported", d)

    def test_profile_graphics_api_still_wins(self):
        error, d = self.mac_refresh(["【黄】直连缺口：配置推导不支持本款：unsupported graphics API: unknown（no NVN）", "【红】fixture 直连单轨停在 直连配置推导：直连缺口：配置推导不支持本款（direct_profile rc=3）"])
        self.assertEqual(error.code, "graphics_api_unsupported", d)

    def test_metal_none_built_is_metal_unavailable(self):
        error, d = self.mac_refresh(["[RED] mac Metal 库一份都没出（编不过 12 支、编成 0、复用 0）：编译器在这台机器上用不了，不发布没有着色器库的包", "【红】fixture 刷新停在 direct 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "metal_unavailable", d)

    def test_pack_verify_sha_mismatch_is_package_verify_mismatch(self):
        # 11-13 玩家 Windows 报错原文：ipa 收尾里资源包核对一批 romfs 文件 SHA 与 index 不符，原先落成未归类 package_failed
        error, d = self.mac_refresh(["【红】ipa_tail.log：rc=1；🔴 资源包核对 pkg/pack.files：7 个文件不对：['romfs/Env/a.zs（SHA 与 index 不符）']；已让这 7 个文件下次出包重读重算"])
        self.assertEqual(error.code, "package_verify_mismatch", d)

    def test_native_library_missing_is_tool_missing(self):
        error, d = self.mac_refresh(["[RED] 原生库缺件（出包机环境，不是游戏内容）：DllNotFoundException（abc）", "【红】fixture 刷新停在 direct 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(error.code, "tool_missing", d)

    def test_non_rewrite_failure_has_no_facts(self):
        error, d = self.mac_refresh(["【红】fixture 刷新停在 sysdata 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertNotIn("facts", d)

    def test_unrecognized_cause_asks_for_error_summary(self):
        error, d = self.mac_refresh(["【红】fixture 刷新停在 sysdata 阶段（rc=1），现行 = fixture@ex-1"])
        self.assertEqual(d["code"], "package_failed")
        self.assertEqual(d["summary"], "出包未完成。")
        self.assertIn("「故障报修」", d["suggestion"])
        self.assertIn("刷新停在 sysdata 阶段", d["detail"])


class ToolReason(unittest.TestCase):
    def test_own_cleanup_note_is_not_the_reason(self):
        # #711：写 IMG 的工具崩了只留调用栈，作业层收尾往同一份日志追加「[s2a] 收掉本阶段工具会话里的残留进程…」，原先摘要的原因就成了这一行。
        #   期望：跳过 [s2a] 开头的作业层记录；有红行取最后一条红行，没有就取工具自己的最后一行（异常那行）
        import tempfile
        from errors import tool_reason
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "img.log"
            log.write_text("Traceback (most recent call last):\n  File \"pack/img.py\", line 82, in build\n"
                           "AttributeError: 'os.stat_result' object has no attribute 'st_blocks'\n"
                           "[s2a] 收掉本阶段工具会话里的残留进程 1 个：dotnet.exe\n", encoding="utf-8")
            self.assertEqual(tool_reason(log), "AttributeError: 'os.stat_result' object has no attribute 'st_blocks'")
            log.write_text("【红】写标准 RomFS 段失败：x\nmore\n[s2a] 收掉本阶段工具会话里的残留进程 1 个：dotnet.exe\n", encoding="utf-8")
            self.assertEqual(tool_reason(log), "【红】写标准 RomFS 段失败：x")


class PlayerSummary(unittest.TestCase):
    def test_player_reason_follows_experience_and_has_english(self):
        from errors import PLAYER_REASON
        spec = {i["code"]: i for i in json.loads((ROOT / "launchers/shared/experience.v1.json").read_text())["errors"]["items"]}
        loc = {i["source"]: i.get("en") for i in json.loads((ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter/Resources/Localizable.json").read_text())}
        from errors import STAGE_CODES
        self.assertFalse(set(STAGE_CODES.values()) - PLAYER_REASON.keys())
        for code, text in PLAYER_REASON.items():
            with self.subTest(code=code):
                title, detail = spec[code]["title"]["zh-Hans"], spec[code]["detail"]["zh-Hans"]
                self.assertEqual(text, title + "。" if "具体原因见" in detail else title + "：" + detail)
                self.assertTrue(loc.get(text))


class RecoveryCoverage(unittest.TestCase):
    def test_library_busy_stays_short_and_stuck_lock_has_recovery(self):
        source = RECOVERY["library_busy"]
        self.assertEqual(source, "等正在用游戏库的那个任务结束（或在任务列表里取消它）再重试；什么都没有改动。")
        stuck = RECOVERY["library_lock_stuck"]
        self.assertIn("重新连接或重新挂载", stuck)
        self.assertIn("不要手动删除锁文件", stuck)
        translations = json.loads((ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter/Resources/Localizable.json").read_text())
        self.assertTrue(next(i["en"] for i in translations if i.get("source") == source))
        self.assertTrue(next(i["en"] for i in translations if i.get("source") == stuck))
        spec = json.loads((ROOT / "launchers/shared/experience.v1.json").read_text())
        error = next(i for i in spec["errors"]["items"] if i["code"] == "library_busy")
        self.assertEqual(error["detail"]["zh-Hans"], "等它结束再试，这次什么都没有改动。")
        stuck_error = next(i for i in spec["errors"]["items"] if i["code"] == "library_lock_stuck")
        self.assertEqual(stuck_error["detail"]["zh-Hans"], stuck)
        self.assertIn("remount", stuck_error["detail"]["en"].lower())

    def test_real_lap_names_are_all_mapped_and_unknown_names_fail(self):
        source = (ROOT / "pack/oneclick/oneclick.sh").read_text()
        self.assertEqual(set(oneclick_stages(source)), set(ipa.ONECLICK_PHASES))
        with self.assertRaisesRegex(AssertionError, "未登记新阶段"):
            self.assertEqual(set(oneclick_stages(source + "\nlap 未登记新阶段\n")), set(ipa.ONECLICK_PHASES))

    def test_free_quota_translation_matches_chinese(self):
        loc = json.loads((ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter/Resources/Localizable.json").read_text())
        for code in ("free_app_limit", "free_appid_limit"):
            text = next(i["en"] for i in loc if i["source"] == RECOVERY[code])
            self.assertNotIn("AltStore", text)

    def test_all_literal_player_codes_have_recovery(self):
        found = set()
        for path in JOBS.glob("*.py"):
            tree = ast.parse(path.read_text())
            for node in ast.walk(tree):
                if not isinstance(node, ast.Call): continue
                for kw in node.keywords:
                    if kw.arg == "code" and isinstance(kw.value, ast.Constant) and isinstance(kw.value.value, str):
                        found.add(kw.value.value)
                if path.name == "saves.py" and isinstance(node.func, ast.Name) and node.func.id in ("fail", "report") and len(node.args) >= 3:
                    code = node.args[2]
                    if isinstance(code, ast.Constant) and isinstance(code.value, str): found.add("save_" + code.value)
        # 当前没有需豁免的内部码；控制平面返回给玩家的码也必须能指导恢复。
        self.assertEqual(found - RECOVERY.keys(), set())
        for _, code in install.SIGN_ERRORS: self.assertIn(code, RECOVERY)
        from errors import STAGE_CODES
        self.assertFalse(set(STAGE_CODES.values()) - RECOVERY.keys())
        translations = json.loads((ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter/Resources/Localizable.json").read_text())
        sources = {i["source"] for i in translations if i.get("en")}
        self.assertFalse({k for k, v in RECOVERY.items() if v not in sources})
        spec = json.loads((ROOT / "launchers/shared/experience.v1.json").read_text())
        self.assertEqual({i["code"] for i in spec["errors"]["items"]}, set(RECOVERY) | {"artifact_invalid"})


class FailureSummaryTest(unittest.TestCase):
    """摘要带失败事实：手算期望——红行优先、顺序不变、取满 limit 行；没有日志只有阶段"""
    def test_failure_summary_text(self):
        import tempfile as tf
        import errors
        with tf.NamedTemporaryFile("w", suffix=".log", delete=False, encoding="utf-8") as f:
            f.write("a\nb\n【红】坏了\nc\nd\ne\n")
        self.addCleanup(lambda: os.unlink(f.name))
        lines = errors.last_output_lines(f.name, limit=4)
        self.assertEqual(lines, ["【红】坏了", "c", "d", "e"])
        self.assertEqual(errors.failure_summary("解包", 1, lines),
                         "Failed stage: 解包\nExit code: 1\nLast output:\n  【红】坏了\n  c\n  d\n  e")
        self.assertEqual(errors.failure_summary("", None, []), "Failed stage: unknown")
