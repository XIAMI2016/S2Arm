"""出包编排作业 export（剃刀 H13）：每一步换成桩子作业，期望值按 batch.py 文件头的规则手写（顺序同一款先 Mac 后 iPhone、一款失败不挡后面、
磁盘满暂停、取消后已出好的保留），不跑被测实现推导。"""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import textwrap
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from jobcase import JobCase   # noqa: E402
import batch   # noqa: E402
from core import atomic, journal, read_events   # noqa: E402
import export_plan   # noqa: E402
import filelock   # noqa: E402
import main   # noqa: E402

JOBS = Path(__file__).resolve().parents[1]
A, B = "0100000000000A00", "0100000000000B00"
# 编排规则（同一款先 Mac 后 iPhone 等）按 Mac 出包机手写：「这台电脑能出的平台」钉成 Mac 那一组（export_plan.SUPPORTED 按 sys.platform 取，
#   非 Mac 上 Mac 版那步直接记「出不了」、不起子作业）；只测「出不了的平台」的那条在用例里另行收窄
MAC_SUPPORTED = ("mac", "iphone", "appletv")

# 桩子作业：按 scenario.json 里给这一款这一平台的结局打事件；把收到的请求存一份（核 followUp / parentPid / location / target）
STUB = textwrap.dedent('''
    import json, os, signal, sys, time
    from pathlib import Path
    here = Path(__file__).parent
    req_path = Path(sys.argv[sys.argv.index("--request") + 1])
    r = json.loads(req_path.read_text())
    (here / "seen").mkdir(exist_ok=True)
    (here / "seen" / (r["taskId"] + ".json")).write_text(json.dumps(dict(r, _switch=os.environ.get("S2A_ANDROID_EXPORT"), _s2a={k: v for k, v in os.environ.items() if k.startswith("S2A_")})))
    platform = {"build": "mac", "ipa": "iphone", "android": "android"}[r["operation"]]
    what = json.loads((here / "scenario.json").read_text()).get(r["gameId"] + "/" + platform, "ok")
    def out(**e):
        print(json.dumps(dict(schema=1, taskId=r["taskId"], operation=r["operation"], gameId=r["gameId"], **e)), flush=True)
    out(type="progress", message="桩：出到一半", done=1, total=2)
    out(type="heartbeat", message="")
    if what == "slow":
        stop = []
        signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
        (here / "slow.pid.tmp").write_text(str(os.getpid())); os.replace(here / "slow.pid.tmp", here / "slow.pid")   # 原子写：读方见到文件就有内容（负载下读到空串）
        for _ in range(600):
            if stop: break
            time.sleep(0.05)
        out(type="result", state="cancelled", message="任务已取消", result={}, diagnostics=[])
        sys.exit(130)
    if what in ("disk_full", "fail"):
        code = "disk_full" if what == "disk_full" else "tool_exit"
        out(type="result", state="failed", message="磁盘空间不足" if what == "disk_full" else "这一步失败", result={},
            diagnostics=[{"severity": "error", "code": code, "summary": "失败"}])
        sys.exit(1)
    out(type="result", state="succeeded", message="操作完成",
        result={"outputPath": "/out/" + r["gameId"] + "-" + platform, "ipa": "/out/" + r["gameId"] + ".ipa" if platform == "iphone" else None}, diagnostics=[])
''')

HARNESS = textwrap.dedent('''
    import sys
    sys.path.insert(0, sys.argv[1])
    import export_plan, main
    export_plan.SUPPORTED = ("mac", "iphone", "appletv")   # 同 MAC_SUPPORTED：子进程里也按 Mac 出包机走
    export_plan.child_command = lambda p: [sys.executable, sys.argv[2], "run", "--request", str(p)]
    sys.exit(main.run_request(sys.argv[3]))
''')


class ExportPlanTests(JobCase):
    def setUp(self):
        super().setUp()
        self.enterContext(mock.patch.object(export_plan, "SUPPORTED", MAC_SUPPORTED))
        self.stubdir = self.root / "stub"; self.stubdir.mkdir()
        (self.stubdir / "stub.py").write_text(STUB)
        self.scenario({})
        self.n = 0

    def scenario(self, outcomes):
        (self.stubdir / "scenario.json").write_text(json.dumps(outcomes))

    def new_request(self, plan, **extra):
        self.n += 1
        task = f"exp-{self.n}"
        path = self.root / f"{task}.request.json"
        atomic(path, self.request_body(task, plan, **extra))
        os.chmod(path, 0o600)
        return task, path

    def request_body(self, task, plan, **extra):
        body = dict(self.request, taskId=task, operation="export", plan=plan)
        body.update(extra)
        return body

    def run_inline(self, path):
        stub = [sys.executable, str(self.stubdir / "stub.py")]
        with mock.patch.object(export_plan, "child_command", lambda p: stub + ["run", "--request", str(p)]):
            return main.run_request(path)

    def steps(self, task):
        return [(e["step"]["gameId"], e["step"]["platform"]) for e in read_events(self.c.private, task) if e["type"] == "step"]

    def seen(self, child):
        return json.loads((self.stubdir / "seen" / (child + ".json")).read_text())

    def two(self, location=None):
        return [{"gameId": A, "name": "甲", "platforms": ["iphone", "mac"]}, {"gameId": B, "name": "乙", "platforms": ["mac", "iphone"]}]

    # 安卓（开关后）：子作业请求带 installSerial、子进程读得到开关（c.env() 清 S2A_*，编排要原样传；11-18 启动器端到端撞到过）
    def test_android_step_gets_serial_and_switch(self):
        task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["android"]}],
                                       "androidSerial": "10AF4N00TA002NC"}, installSerial="不该漏给别的子作业")
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}):
            self.assertEqual(self.run_inline(path), 0)
        child = self.seen(f"{task}-1")
        self.assertEqual((child["operation"], child["installSerial"], child["_switch"]), ("android", "10AF4N00TA002NC", "1"))

    # 设备号放在 export 请求最外层（应放 plan.androidSerial）：照常出包、不装机，但要记一行黄点名字段和作业号，不能静默（12-09 D2R 验收撞到）
    def test_misplaced_install_serial_warns(self):
        import contextlib, io
        task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["android"]}]},
                                      installSerial="10AF4N00TA002NC")
        err = io.StringIO()
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), contextlib.redirect_stderr(err):
            self.assertEqual(self.run_inline(path), 0)
        self.assertNotIn("installSerial", self.seen(f"{task}-1"))
        self.assertIn(f"【黄】出包请求最外层的 installSerial 不生效（拆子作业时丢弃），要放 plan.androidSerial；作业 {task}", err.getvalue())
        task2, path2 = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["android"]}],
                                         "androidSerial": "10AF4N00TA002NC"})
        err2 = io.StringIO()
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), contextlib.redirect_stderr(err2):
            self.assertEqual(self.run_inline(path2), 0)
        self.assertNotIn("【黄】出包请求最外层", err2.getvalue())   # 放对了不报

    # Linux 离线着色器：s2arm_env.sh 给作业进程设的 Darling / Metal 工具链配置要传到出 iPhone 包的子作业（c.env() 清 S2A_*，
    #   原先子作业一项都拿不到，随包 Darling 判成没装、Linux 出的包不带着色器库）；别的 S2A_* 照旧不传
    def test_iphone_step_gets_darling_env(self):
        task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["iphone"]}]})
        darling = {"S2A_DARLING_INSTALL": "/app/darling", "S2A_DARLING_GUEST": "/opt/s2arm-darling", "S2A_METAL_TOOLCHAIN": "/opt/toolchain"}
        with mock.patch.dict(os.environ, dict(darling, S2A_UNRELATED="x")):
            self.assertEqual(self.run_inline(path), 0)
        seen = self.seen(f"{task}-1")["_s2a"]
        self.assertEqual({k: seen.get(k) for k in darling}, darling)
        # 只传这三项：无关的 S2A_* 不传
        self.assertNotIn("S2A_UNRELATED", seen)

    def test_android_step_unsupported_when_switch_off(self):
        task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["android"]}]})
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "0"}):
            self.run_inline(path)
        ended = [e for e in read_events(self.c.private, task) if e["type"] == "stepEnded"]
        self.assertEqual(ended[0]["outcome"]["message"], export_plan.UNSUPPORTED_MESSAGE)
        self.assertFalse((self.stubdir / "seen" / f"{task}-1.json").exists(), "开关关着不起子作业")

    # ① 单款就地出、全成功
    def test_inline_runs_mac_then_iphone_per_game_and_passes_request_fields(self):
        task, path = self.new_request({"source": "inline", "items": self.two(), "location": str(self.root / "loc"),
                                   "deviceTarget": {"productType": "iPhone18,2"}, "sgrade": False})
        self.assertEqual(self.run_inline(path), 0)
        self.assertEqual(self.steps(task), [(A, "mac"), (A, "iphone"), (B, "mac"), (B, "iphone")])   # 页面上 iPhone 在前也照 Mac 先（batch.PLATFORMS）
        record = journal(self.c.private, task)
        self.assertEqual(record["state"], "completed")
        mac, iphone = self.seen(f"{task}-1"), self.seen(f"{task}-2")
        self.assertEqual((mac["operation"], iphone["operation"]), ("build", "ipa"))
        self.assertEqual((mac["parentPid"], iphone["parentPid"]), (os.getpid(), os.getpid()))   # 本作业没了子作业跟着停
        self.assertEqual((mac["location"], iphone["location"]), (str(self.root / "loc"),) * 2)
        self.assertNotIn("target", mac); self.assertEqual(iphone["target"], {"productType": "iPhone18,2"})
        self.assertNotIn("followUp", iphone)   # iPhone 是这一款最后一个平台
        self.assertNotIn("plan", mac)
        self.assertEqual((mac["sgrade"], iphone["sgrade"]), (False, False))   # 出包页取消 S 级优化：各平台请求都带上（patches.prepare 据此不带社区补丁）
        ended = [e for e in read_events(self.c.private, task) if e["type"] == "stepEnded"]
        self.assertEqual([e["outcome"]["state"] for e in ended], ["completed"] * 4)
        self.assertEqual(ended[1]["outcome"]["ipa"], f"/out/{A}.ipa")
        self.assertFalse((self.c.private / "batch.json").exists())   # 就地出不写批次
        result = [e for e in read_events(self.c.private, task) if e["type"] == "result"][-1]
        self.assertEqual(result["result"]["summary"]["completed"], 2)

    def test_appletv_step_exports_ipa_only_where_tv_install_is_missing(self):
        # Apple TV 一步：请求带 platform = tvos；Windows（装不到电视）再带 tvExport，出好接着导出安装包；Mac 不带（Mac 有「装到 Apple TV」与导出按钮）
        for plat, want in (("win32", True), ("darwin", None)):
            task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["appletv"]}]})
            with mock.patch.object(export_plan.sys, "platform", plat), mock.patch.object(export_plan, "SUPPORTED", ("iphone", "appletv")):
                self.assertEqual(self.run_inline(path), 0)
            req = self.seen(f"{task}-1")
            self.assertEqual((req["operation"], req["platform"], req.get("tvExport")), ("ipa", "tvos", want), plat)

    # ② 按批次出、第 2 步磁盘满 → 暂停，独立终态 paused
    def test_batch_disk_full_pauses_with_terminal_state_paused(self):
        batch.save(self.c.private, batch.create(self.two()))
        self.scenario({f"{A}/iphone": "disk_full"})
        task, path = self.new_request({"source": "batch"})
        self.assertEqual(self.run_inline(path), 0)
        self.assertEqual(self.steps(task), [(A, "mac"), (A, "iphone")])   # B 一步没起
        saved = batch.load(self.c.private)
        self.assertEqual(saved["paused"], "disk_full")
        self.assertEqual(saved["items"][0]["results"]["iphone"], {"state": "failed", "message": "磁盘空间不足", "code": "disk_full"})
        self.assertEqual([saved["items"][1]["results"][p]["state"] for p in ("mac", "iphone")], ["pending", "pending"])
        self.assertEqual(journal(self.c.private, task)["state"], "paused")   # 不是 completed
        result = [e for e in read_events(self.c.private, task) if e["type"] == "result"][-1]
        self.assertEqual((result["state"], result["result"]["pausedReason"], result["result"]["stoppedAt"]), ("paused", "disk_full", 1))

    # 批量出包按款认「出包时打入」（v0.4.0：出包页取消过的款记在条目 sgrade = false）：只有那一款的子作业带 sgrade = false，别的款照旧不带
    def test_batch_passes_per_game_sgrade_off(self):
        items = self.two(); items[1]["sgrade"] = False
        batch.save(self.c.private, batch.create(items))
        task, path = self.new_request({"source": "batch"})
        self.assertEqual(self.run_inline(path), 0)
        seen = [self.seen(f"{task}-{i}") for i in range(1, 5)]
        self.assertEqual([(r["gameId"], r.get("sgrade")) for r in seen], [(A, None), (A, None), (B, False), (B, False)])

    # 一款失败（非磁盘满）不挡后面
    def test_batch_other_failure_does_not_stop_the_rest(self):
        batch.save(self.c.private, batch.create(self.two()))
        self.scenario({f"{A}/mac": "fail"})
        task, path = self.new_request({"source": "batch"})
        self.assertEqual(self.run_inline(path), 0)
        self.assertEqual(len(self.steps(task)), 4)
        self.assertEqual(journal(self.c.private, task)["state"], "completed")
        self.assertEqual(batch.load(self.c.private)["items"][0]["results"]["mac"]["code"], "tool_exit")

    # ③ 出到第 3 步时取消：子作业收到 TERM；已出好的保留，正在出的和没开始的记已取消
    def test_cancel_forwards_to_child_and_keeps_finished(self):
        batch.save(self.c.private, batch.create(self.two()))
        self.scenario({f"{B}/mac": "slow"})
        task, path = self.new_request({"source": "batch"})
        p = subprocess.Popen([sys.executable, "-I", "-B", "-c", HARNESS, str(JOBS), str(self.stubdir / "stub.py"), str(path)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        pid_file = self.stubdir / "slow.pid"
        for _ in range(200):
            if pid_file.exists(): break
            time.sleep(0.05)
        self.assertTrue(pid_file.exists(), p.stderr.read() if p.poll() is not None else "桩没起来")
        child = int(pid_file.read_text())
        p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(timeout=30), 130); p.stderr.close()
        with self.assertRaises(ProcessLookupError):
            os.kill(child, 0)
        saved = batch.load(self.c.private)
        states = [[i["results"][pl]["state"] for pl in ("mac", "iphone")] for i in saved["items"]]
        self.assertEqual(states, [["completed", "completed"], ["cancelled", "cancelled"]])
        self.assertEqual(journal(self.c.private, task)["state"], "cancelled")

    # ⑦ 启动器退出（parentPid 没了）→ 停下记 paused、原因 launcher_exit；出好的保留，正在出的重新排队；「继续剩下的」只出没出的
    def test_launcher_exit_pauses_then_continue_runs_only_the_rest(self):
        batch.save(self.c.private, batch.create(self.two()))
        self.scenario({f"{A}/iphone": "fail", f"{B}/mac": "slow"})   # 前面那款失败过：停在哪款仍按正在出的那款报
        launcher = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"])   # 假启动器
        self.addCleanup(lambda: launcher.poll() is None and launcher.kill())
        task, path = self.new_request({"source": "batch"}, parentPid=launcher.pid)
        p = subprocess.Popen([sys.executable, "-I", "-B", "-c", HARNESS, str(JOBS), str(self.stubdir / "stub.py"), str(path)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        pid_file = self.stubdir / "slow.pid"
        for _ in range(200):
            if pid_file.exists(): break
            time.sleep(0.05)
        self.assertTrue(pid_file.exists())
        launcher.kill(); launcher.wait()   # 玩家退出启动器
        self.assertEqual(p.wait(timeout=30), 0)
        record = journal(self.c.private, task)
        self.assertEqual(record["state"], "paused")
        self.assertIn("第 2 款", record["message"])
        result = [e for e in read_events(self.c.private, task) if e["type"] == "result"][-1]["result"]
        self.assertEqual((result["pausedReason"], result["stoppedAt"]), ("launcher_exit", 2))
        saved = batch.load(self.c.private)
        self.assertEqual([saved["items"][0]["results"][pl]["state"] for pl in ("mac", "iphone")], ["completed", "failed"])
        self.assertEqual(saved["items"][1]["results"]["mac"], {"state": "pending", "interrupted": True})
        self.assertEqual(saved["items"][1]["results"]["iphone"], {"state": "pending"})
        self.assertIsNone(saved["paused"])   # 不是磁盘满：「继续」不用先「重试」
        # 重开启动器点「继续剩下的」：只出 B 的两个平台
        self.scenario({})
        again, path2 = self.new_request({"source": "batch"})
        self.assertEqual(self.run_inline(path2), 0)
        self.assertEqual(self.steps(again), [(B, "mac"), (B, "iphone")])
        self.assertEqual(batch.summary(batch.load(self.c.private))["completed"], 1)   # A 的 iPhone 失败过，「继续」不重出它（走「重试」）

    # 这台电脑出不了的平台：不起子作业、直接记失败，不挡同一款别的平台
    def test_unsupported_platform_marked_failed_without_child(self):
        with mock.patch.object(export_plan, "SUPPORTED", ("iphone",)):
            task, path = self.new_request({"source": "inline", "items": [{"gameId": A, "name": "甲", "platforms": ["mac", "iphone"]}]})
            self.assertEqual(self.run_inline(path), 0)
        ended = [e for e in read_events(self.c.private, task) if e["type"] == "stepEnded"]
        self.assertEqual([(e["step"]["platform"], e["outcome"]["state"]) for e in ended], [("mac", "failed"), ("iphone", "completed")])
        self.assertEqual(ended[0]["outcome"]["message"], "这台电脑出不了这个平台的包")
        self.assertFalse((self.stubdir / "seen" / f"{task}-1.json").exists())   # Mac 那步没起子作业
        self.assertTrue((self.stubdir / "seen" / f"{task}-2.json").exists())

    # ④ 批次记录写不进 → 本作业失败、说清是批次记录，一步都不起
    def test_batch_record_unwritable_fails_loudly(self):
        batch.save(self.c.private, batch.create(self.two()))
        (self.c.private / "batch.json.tmp").mkdir()   # 写临时文件那一下就失败
        task, path = self.new_request({"source": "batch"})
        self.assertEqual(self.run_inline(path), 1)
        record = journal(self.c.private, task)
        self.assertEqual((record["state"], record["diagnostics"][-1]["code"]), ("failed", "batch_record_failed"))
        self.assertIn("batch.json", record["message"])
        self.assertEqual(self.steps(task), [])

    # ⑤ 已有一个编排在跑 → library_busy、点名占着的
    def test_second_export_is_busy_and_names_holder(self):
        holder = {"taskId": "exp-other", "operation": "export", "pid": 1, "startedAt": 1.0}
        with filelock.held(self.c.private / "export.lock", holder=holder):
            task, path = self.new_request({"source": "inline", "items": self.two()})
            self.assertEqual(self.run_inline(path), 1)
        record = journal(self.c.private, task)
        self.assertEqual(record["diagnostics"][-1]["code"], "library_busy")
        self.assertEqual(record["diagnostics"][-1]["holder"]["taskId"], "exp-other")

    # ⑥ 启动器那端读管道断了 → 照跑完，事件全在记录里；子作业的转发事件不进本作业记录（子作业自己有）
    def test_broken_pipe_keeps_running_and_records(self):
        task, path = self.new_request({"source": "inline", "items": self.two()})
        p = subprocess.Popen([sys.executable, "-I", "-B", "-c", HARNESS, str(JOBS), str(self.stubdir / "stub.py"), str(path)],
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        p.stdout.readline(); p.stdout.close()   # 读到第一行就走
        self.assertEqual(p.wait(timeout=60), 0)
        self.assertEqual(journal(self.c.private, task)["state"], "completed")
        events = read_events(self.c.private, task)
        self.assertEqual([e["type"] for e in events].count("stepEnded"), 4)
        self.assertNotIn("child", [e["type"] for e in events])
        self.assertTrue(read_events(self.c.private, f"{task}-1") or (self.stubdir / "seen" / f"{task}-1.json").exists())

    def test_outcome_carries_degrade_notes(self):
        # v0.3.1：子作业结果里的 notes（降级继续的玩家提示）原样进 stepEnded 的 outcome，完成卡读它；没有就不带
        last = dict(type="result", state="succeeded", message="", result=dict(ipa="/out/a.ipa", notes=["提示一", "提示二"]))
        self.assertEqual(export_plan._outcome(self.c, None, last)["notes"], ["提示一", "提示二"])
        last["result"].pop("notes")
        self.assertNotIn("notes", export_plan._outcome(self.c, None, last))

    def test_bad_plan_rejected(self):
        task, path = self.new_request({"source": "nope"})
        self.assertEqual(self.run_inline(path), 1)
        self.assertIn("plan.source", journal(self.c.private, task)["message"])


if __name__ == "__main__":
    unittest.main()
