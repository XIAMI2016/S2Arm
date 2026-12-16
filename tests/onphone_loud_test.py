#!/usr/bin/env python3
"""门禁覆盖：ios/onphone_verdict.m ios/onphone_verdict.h ios/onphone_pack.m pack/onphone/driver.py pack/onphone/shader_build.py ios/onphone_pack_ui.m ios/app.m tools/onphone_pack_state.py tests/onphone_loud_test.py
手机出包「降级要响 + 每段结论行」单测：python3 tests/onphone_loud_test.py（Mac，约 5 秒）
  ① 段 7 走空库（抽取缺口）：driver.shader_build_summary 交回 degrade = runtime_only.txt 里真实原因原文首行；正常出库没有 degrade
  ② 完成页黄条文案（s2a_opp_degrade_note，ios/onphone_verdict.m）：按字符串表 zh-Hans 那条格式出「本次没有预编，首次游玩会卡顿，原因：<原因>」；原因空不出
  ③ 结论行（s2a_opp_verdict，全段共用这一个函数）：正常段列数量；主产物为 0 的段出【黄】具名行（段名 + 为什么是 0）
  ④ 总进度按时间（12-09）：段 7 出库计数器折段内比例（s2a_opp_s7_frac）；预计还要（s2a_opp_eta）有速度按速度、没速度按先验；
     场景回归：前 6 段 120 秒走完、段 7 刚开始（一款大型 3D 游戏 20733 支 × 0.07 秒），总进度应 < 10%（原先按固定权重显示 61%）
  ⑤ 验收测试开关 S2A_ONPHONE_ACTION（12-09）：s2a_opp_test_action 认五个动作、拒绝绝对路径 / .. / 不认得的；出包页按钮、选择器回调与测试开关调同一个具名函数（源码结构核）
  ⑥ 终态文件 pack.state（12-10）：s2a_opp_state_json 出机器可读一行（四种状态、其余拒）；判读 tools/onphone_pack_state.py 只认单号换了的终态
     （上一单留下的 ok 不算本单、running 不算完、坏文件单列）；出包编排的四个结束口（出好 / 失败 / 取消 / 放弃）和起单都落终态（源码结构核）
  ⑦ 关自动锁屏（12-11）：s2a_opp_keep_awake 只看出包状态——在跑 / 正在暂停 1，没活 / 停着 / 出完 / 失败 / 取消 / 上次没跑完 0；
     出包页收起（g_page 不在窗口）照样在跑就不锁屏：onphone_pack_ui.m 的 keep_awake 不看出包页、走 app.m 保持亮屏的第 4 位，不再直接写 idleTimerDisabled（源码结构核）
  ⑧ 段 7 还要多少秒（12-11）：s2a_opp_s7_rem 按当前分步速度外推、后续分步按先验；认不出的分步 / 不知道着色器数返回 −1
期望全部手写，不取自被测实现的输出。"""
import ctypes, json, os, pathlib, subprocess, sys, tempfile, unittest

H = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(H / 'pack/onphone'))
sys.path.insert(0, str(H))
import driver as D  # noqa: E402

GAP = '直连库失败：直连抽取 0 支着色器（认不出着色器容器 0x1f）'


def lib():
    if not hasattr(lib, 'L'):
        t = tempfile.mkdtemp()
        so = os.path.join(t, 'libv.dylib')
        subprocess.run(['clang', '-dynamiclib', '-O1', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', str(H / 'ios/onphone_verdict.m'),
                        '-framework', 'Foundation', '-o', so], check=True)
        L = ctypes.CDLL(so)
        for f in (L.s2a_opp_verdict, L.s2a_opp_degrade_note):
            f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
            f.restype = ctypes.c_int
        L.s2a_opp_s7_frac.argtypes = [ctypes.c_char_p, ctypes.c_long, ctypes.c_long, ctypes.POINTER(ctypes.c_long)]
        L.s2a_opp_s7_frac.restype = ctypes.c_double
        L.s2a_opp_eta.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_int), ctypes.c_int, ctypes.c_double, ctypes.c_double, ctypes.POINTER(ctypes.c_int)]
        L.s2a_opp_eta.restype = ctypes.c_double
        L.s2a_opp_test_action.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
        L.s2a_opp_test_action.restype = ctypes.c_int
        L.s2a_opp_keep_awake.argtypes = [ctypes.c_int]
        L.s2a_opp_s7_rem.argtypes = [ctypes.c_char_p, ctypes.c_double, ctypes.c_double, ctypes.c_long, ctypes.c_double]
        L.s2a_opp_s7_rem.restype = ctypes.c_double
        L.s2a_opp_total_eta.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_int), ctypes.c_int, ctypes.c_int, ctypes.c_double, ctypes.c_double, ctypes.c_int, ctypes.c_double, ctypes.POINTER(ctypes.c_int)]
        L.s2a_opp_total_eta.restype = ctypes.c_double
        L.s2a_opp_keep_awake.restype = ctypes.c_int
        L.s2a_opp_state_json.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t]
        L.s2a_opp_state_json.restype = ctypes.c_int
        lib.L = L
    return lib.L


def call(f, a, b):
    buf = ctypes.create_string_buffer(2048)
    n = f(a.encode(), b.encode(), buf, len(buf))
    return n, buf.value.decode()


class Summary(unittest.TestCase):
    def mk(self, t, runtime_only, stats=None, nfiles=3):
        w, out = pathlib.Path(t, 'root'), pathlib.Path(t)
        d = w / 'shaders/direct'
        (d / 'b-v1').mkdir(parents=True)
        for i in range(nfiles - (1 if runtime_only else 0)):
            (d / 'b-v1' / f'f{i}').write_text('x')
        if runtime_only:
            (d / 'runtime_only.txt').write_text('本款离线直连库为空（离线 0 支），运行时首遇现编\n' + GAP + '\n第二行细节\n', encoding='utf-8')
        if stats is not None:
            (out / 'shaderbuild').mkdir()
            (out / 'shaderbuild/stats.json').write_text(json.dumps(stats), encoding='utf-8')
        return w, out

    def test_gap_carries_reason(self):
        with tempfile.TemporaryDirectory() as t:
            r = D.shader_build_summary(*self.mk(t, True))
        self.assertEqual(r['degrade'], GAP)
        self.assertEqual(r['verdict'], {'items': [['基础管线进装完后台编清单', 0, 0], ['输出文件', 3]], 'flags': ['没到 dsx'], 'zero_why': GAP})

    def test_normal_no_reason(self):
        with tempfile.TemporaryDirectory() as t:
            r = D.shader_build_summary(*self.mk(t, False, {'base_ok': 7, 'base_n': 9, 'dsx': True, 'why0': ''}, nfiles=5))
        self.assertNotIn('degrade', r)
        self.assertEqual(r['verdict'], {'items': [['基础管线进装完后台编清单', 7, 9], ['输出文件', 5]], 'flags': ['到达 dsx'], 'zero_why': ''})

    def test_cover_only_zero_is_not_yellow(self):
        """单阶段程序的款：配对表全是覆盖对（基础管线不出）、种子表没有对 → 清单 0/0 合法，结论第一项是出库文件、写明原因（宿主不报零产出黄条）"""
        with tempfile.TemporaryDirectory() as t:
            r = D.shader_build_summary(*self.mk(t, False, {'base_ok': 0, 'base_n': 0, 'dsx': True, 'why0': 'x', 'cover': 4685, 'seed': 0}, nfiles=5))
        self.assertEqual(r['verdict'], {'items': [['输出文件', 5], ['基础管线进装完后台编清单', 0, 0]],
                                        'flags': ['到达 dsx', '配对表 4685 行全是单阶段程序的覆盖对、种子表没有对：基础管线不出'], 'zero_why': '出库退 0 但直连库目录里没有文件'})

    def test_zero_without_cover_stays_yellow(self):
        """清单 0 而不是覆盖对造成的（库容器读不出等）：照旧清单在前，宿主报零产出"""
        with tempfile.TemporaryDirectory() as t:
            r = D.shader_build_summary(*self.mk(t, False, {'base_ok': 0, 'base_n': 0, 'dsx': True, 'why0': '库容器里没有', 'cover': 0, 'seed': 0}, nfiles=5))
        self.assertEqual(r['verdict']['items'][0], ['基础管线进装完后台编清单', 0, 0])
        self.assertEqual(r['verdict']['zero_why'], '库容器里没有')


class Note(unittest.TestCase):
    FMT = next(l.split(' = "', 1)[1][:-2] for l in (H / 'ios/l10n/zh-Hans.lproj/S2ArmHost.strings').read_text(encoding='utf-8').splitlines()
               if l.startswith('"onphonePack.note.noPrecompile"'))

    def test_note_has_reason(self):
        n, s = call(lib().s2a_opp_degrade_note, self.FMT, GAP)
        self.assertEqual(s, '本次没有预编，首次游玩会卡顿，原因：' + GAP)
        self.assertEqual(n, len(s.encode()))

    def test_no_reason_no_note(self):
        self.assertEqual(call(lib().s2a_opp_degrade_note, self.FMT, ''), (0, ''))


class Verdict(unittest.TestCase):
    def test_counts(self):
        j = {'items': [['基础管线进装完后台编清单', 7, 9], ['输出文件', 5]], 'flags': ['到达 dsx'], 'zero_why': ''}
        self.assertEqual(call(lib().s2a_opp_verdict, 'shaderbuild', json.dumps(j))[1], '【结论】段 shaderbuild：基础管线进装完后台编清单 7/9、输出文件 5、到达 dsx')

    def test_zero_named(self):
        j = {'items': [['基础管线进装完后台编清单', 0, 0], ['输出文件', 3]], 'flags': ['没到 dsx'], 'zero_why': GAP}
        self.assertEqual(call(lib().s2a_opp_verdict, 'shaderbuild', json.dumps(j))[1], '【黄】段 shaderbuild 零产出：基础管线进装完后台编清单 0/0——' + GAP)

    def test_zero_without_why_still_named(self):
        j = {'items': [['解出文件', 0]]}
        self.assertEqual(call(lib().s2a_opp_verdict, 'unpack', json.dumps(j))[1], '【黄】段 unpack 零产出：解出文件 0——段没交代为什么是 0')

    def test_bad_json_named(self):
        self.assertEqual(call(lib().s2a_opp_verdict, 'kit', 'not json')[1], '【黄】段 kit 没交结论（结果里没有 verdict）')


def eta(prior, done, cur, frac, el):
    n = len(prior); r = ctypes.c_int(-1)
    v = lib().s2a_opp_eta(n, (ctypes.c_double * n)(*prior), (ctypes.c_int * n)(*done), cur, frac, el, ctypes.byref(r))
    return round(v, 6), r.value


class Progress(unittest.TestCase):
    def test_s7_frac(self):
        f = lambda p, d, t: round(lib().s2a_opp_s7_frac(p.encode(), d, t, None), 6)
        self.assertEqual(f('直连库·翻译与收尾', 10, 20), 0.095)       # 0.01 + 0.17 × 0.5（12-11 按实机冷局实测占比重定）
        self.assertEqual(f('直连库·编批库（MB）', 3614, 3614), 0.93)
        self.assertEqual(f('直连库·拉取库', 4629, 4629), 0.99)
        self.assertEqual(f('直连库·采样模拟变体', 0, 20732), -1)     # 段 7 提速后采样模拟并进 main0，不再单独成段
        self.assertEqual(f('编译着色器库', 3, 5), -1)                 # 步序计数不进段 7 段内比例
        self.assertEqual(f('#dsh_activity', 0, 0), -1)
        k = ctypes.c_long(0)
        lib().s2a_opp_s7_frac('直连库·翻译与收尾'.encode(), 5, 20733, ctypes.byref(k)); self.assertEqual(k.value, 20733)   # 着色器数取翻译计数的总数
        k.value = 0; lib().s2a_opp_s7_frac('直连库·编批库（MB）'.encode(), 5, 3614, ctypes.byref(k)); self.assertEqual(k.value, 0)

    def test_eta_rate_and_prior(self):
        self.assertEqual(eta([10, 100, 5], [1, 0, 0], 1, 0.25, 40), (125.0, 1))   # 40 × 0.75 / 0.25 = 120，加后段 5
        self.assertEqual(eta([10, 100, 5], [1, 0, 0], 1, 0.01, 30), (75.0, 0))    # 没速度：100 − 30 = 70，加 5
        self.assertEqual(eta([10, 100, 5], [1, 0, 0], 1, 0.01, 95), (15.0, 0))    # 先验减已跑不足一成：留 10，加 5

    def test_big3d_stage7_start_not_61(self):
        prior = [1, 5, 30, 50, 3, 20, 20733 * 0.11, 1, 5, 5, 15]   # 段先验同 ios/onphone_pack.m ST，段 7 = 着色器数 × S7_PER_KEY_S（12-11 起 0.11，实机冷局实测）
        rem, rated = eta(prior, [1] * 6 + [0] * 5, 6, 0.0, 0.0)
        self.assertEqual((round(rem, 2), rated), (2306.63, 0))      # 2280.63 + 1 + 5 + 5 + 15
        self.assertLess(120 / (120 + rem), 0.10)                    # 4.9%，不是 61%

    def test_s7_rem_by_phase(self):   # ⑧ 段 7 还要多少秒：按分步速度、后续分步先验（编批库每键 0.085、翻译每键 0.022、拉取库 = 编批库 × 0.07）
        r = lambda p, f, rate, keys, el: round(lib().s2a_opp_s7_rem(p.encode(), f, rate, keys, el), 2)
        self.assertEqual(r('直连库·翻译与收尾', 0.5, 0, 20000, 100), 2039.0)       # 0.5 × 20000 × 0.022 + 1700 × 1.07
        self.assertEqual(r('直连库·翻译与收尾', 0.5, 0.001, 20000, 100), 2319.0)   # 0.5 / 0.001 + 1819
        self.assertEqual(r('直连库·两张表', 0.3, 0.01, 20000, 10), 1819.0)
        self.assertEqual(r('直连库·编批库（MB）', 0.25, 0, 20000, 425), 1394.0)   # 0.75 × 1700 + (425 + 1275) × 0.07
        self.assertEqual(r('直连库·编批库（MB）', 0.5, 0.0005, 20000, 1000), 1140.0)   # 1000 + 2000 × 0.07
        self.assertEqual(r('直连库·拉取库', 0.5, 0, 20000, 30), 59.5)             # 0.5 × 1700 × 0.07
        self.assertEqual(r('直连库·采样模拟变体', 0.5, 0, 20000, 30), -1)        # 认不出：调用方退回整段算法
        self.assertEqual(r('直连库·编批库（MB）', 0.5, 0, 0, 30), -1)            # 还不知道着色器数

    def test_total_eta_resume_not_latched(self):   # ⑨ 预计还要（总进度用）：续跑那一刻不漏当前段、段 7 不按段内比例外推（12-11 真机续跑后总进度锁 98%）
        prior = [1, 5, 30, 50, 3, 20, 20733 * 0.11, 1, 5, 5, 15]; done = [1] * 6 + [0] * 5; n = len(prior)
        def te(stage, running, frac, el, s7_rem):
            r = ctypes.c_int(-1)
            v = lib().s2a_opp_total_eta(n, (ctypes.c_double * n)(*prior), (ctypes.c_int * n)(*done), stage, running, frac, el, 6, s7_rem, ctypes.byref(r))
            return round(v, 2), r.value
        self.assertEqual(te(6, 0, 0.56, 0, -1.0), (2306.63, 0))   # 续跑刚开始、段 7 还没标在跑：从段 7 算起 = 2280.63 + 26，不是只剩后四段的 26
        self.assertLess(1280 / (1280 + te(6, 0, 0.56, 0, -1.0)[0]), 0.40)   # 真机那一刻已用 1280 秒：36%，不是 1280 /（1280 + 26）= 98%
        self.assertEqual(te(6, 1, 0.56, 20, -1.0), (1029.48, 0))  # 段 7 在跑、分步速度没测出：2280.63 × 0.44 + 26，不按 20 秒冲到 56% 外推成十几秒
        self.assertEqual(te(6, 1, 0.56, 20, 900.0), (926.0, 1))   # 测出来了：900 + 26
        self.assertEqual(te(6, 1, 1.5, 20, -1.0), (26.0, 0))      # 比例越界收进 [0, 1]
        self.assertEqual(te(5, 0, 0, 0, -1.0), (2306.63, 0))      # 当前段已做完、没在跑：从下一段算起
        self.assertEqual(te(7, 1, 0.25, 40, -1.0), (145.0, 1))    # 其余段在跑照旧按速度（s2a_opp_eta）：40 × 0.75 / 0.25 = 120，加后三段 25
        src = (H / 'ios/onphone_pack.m').read_text()
        self.assertIn('o->eta_s = s2a_opp_total_eta(S2A_OPP_COUNT, prior, done, G.stage, run,', src)   # 出包页 / 总进度只走它
        self.assertNotIn('s2a_opp_eta(', src)                     # pack.m 不再自己拼规则



class TestAction(unittest.TestCase):
    NONE, OPEN, PACK, KEYS, RESUME, DISCARD, BAD = 0, 1, 2, 3, 4, 5, -1   # onphone_verdict.h 的 S2A_OPA_*

    def act(self, v, docs='/D', cap=256):
        buf = ctypes.create_string_buffer(cap)
        r = lib().s2a_opp_test_action(None if v is None else v.encode(), docs.encode(), buf, cap)
        return r, buf.value.decode()

    def test_known(self):
        self.assertEqual(self.act(None), (self.NONE, ''))
        self.assertEqual(self.act(''), (self.NONE, ''))
        self.assertEqual(self.act('open'), (self.OPEN, ''))
        self.assertEqual(self.act('resume'), (self.RESUME, ''))
        self.assertEqual(self.act('discard'), (self.DISCARD, ''))
        self.assertEqual(self.act('pack:onphone_test/a.xci'), (self.PACK, '/D/onphone_test/a.xci'))
        self.assertEqual(self.act('keys:prod.keys'), (self.KEYS, '/D/prod.keys'))
        self.assertEqual(self.act('pack:..x/a..b'), (self.PACK, '/D/..x/a..b'))   # 只拒整段是 .. 的

    def test_refused(self):
        for v in ('pack:', 'pack:/etc/x', 'pack:..', 'pack:a/../../x', 'keys:a//../b', 'packs:x', 'pause', 'OPEN', 'open '):
            self.assertEqual(self.act(v), (self.BAD, ''), v)
        self.assertEqual(self.act('pack:abcdef', cap=8), (self.BAD, ''))   # /D/abcdef 放不下 8 字节

    def test_same_handler_as_buttons(self):
        src = (H / 'ios/onphone_pack_ui.m').read_text(encoding='utf-8')
        self.assertIn('if (self.keys) keys_from_url(urls[0]); else pack_from_urls(urls);', src)          # 选择器回调
        self.assertIn('id:@"onphonePack.resume" tap:^{ act_resume(); }', src)                    # 「继续 / 重试」
        self.assertIn('handler:^(UIAlertAction *x) { (void)x; act_discard(self); }', src)       # 「放弃 / 取消」确认
        sw = src[src.index('void s2a_onphone_pack_test_action(void) {'):]
        sw = sw[:sw.index('\n}\n')]
        for call in ('case S2A_OPA_OPEN: s2a_shell_onphone_pack();', 'case S2A_OPA_PACK: {', 'pack_from_urls(in.count ? in : @[u])', 'case S2A_OPA_KEYS: keys_from_url(',
                     'case S2A_OPA_RESUME: act_resume();', 'case S2A_OPA_DISCARD: act_discard('):
            self.assertIn(call, sw)
        app = (H / 'ios/app.m').read_text(encoding='utf-8')
        boot = app[app.index('void s2a_shell_library_appeared(void) {'):]
        self.assertIn('s2a_onphone_pack_test_action();', boot[:boot.index('\n}\n')])



class TestBgAfterPack(unittest.TestCase):
    """装完后台编不和出包同时跑（12-09 真机冷态局：上一轮对着旧包编了 54 分钟、和出包抢机器，装库换包后余下 1985 对全记缺源码）：
    装库段不再起后台编（那时出包还算在跑）；出包的三个结束口（出好 / 失败 / 取消）在清掉 G.active 之后起，出好的那款排最前；后台编每对之前问 s2a_onphone_pack_active 让路"""
    def test_kick_after_pack_ends(self):
        src = (H / 'ios/onphone_pack.m').read_text(encoding='utf-8')
        inst = src[src.index('static int stage_install('):]
        self.assertNotIn('s2a_pipelines_bg_kick', inst[:inst.index('\n}\n')])
        run = src[src.index('static void *runner(void *a) {'):]
        run = run[:run.index('\n}\n')]
        ends = [i for i in range(len(run)) if run.startswith('bg_after_pack(', i)]
        self.assertEqual(len(ends), 3)
        for i in ends:   # 每处都在本结束口清 G.active 之后、return 之前
            self.assertGreater(i, run.rindex('G.active = 0;', 0, i))
            self.assertLess(run.index('return NULL;', i) - i, 40)
        self.assertIn('bg_after_pack(done_gid);', run)
        self.assertIn('s2a_onphone_pipelines_bg_run(pd.fileSystemRepresentation, seed.fileSystemRepresentation, s2a_onphone_pack_active,', src)


class PackState(unittest.TestCase):
    """⑥ 终态文件：脚本判出完没有只认它；12-10 真机 x8 之鉴——脚本 grep「==== 完成」，日志完成行早改成「🟢 出好了」，出完 25 分钟还在空等"""
    def js(self, rid, st, gid='01007B5017A12000', stage=12):
        buf = ctypes.create_string_buffer(512)
        n = lib().s2a_opp_state_json(rid.encode() if rid is not None else None, st.encode(), gid.encode(), stage, buf, len(buf))
        return n, buf.value.decode()

    def test_json_line(self):
        n, t = self.js('abc123', 'ok')
        self.assertEqual(json.loads(t), {'run_id': 'abc123', 'state': 'ok', 'gid': '01007B5017A12000', 'stage': 12})
        self.assertEqual(n, len(t.encode()))
        self.assertNotIn('\n', t)
        for st in ('running', 'fail', 'cancelled'):
            self.assertEqual(json.loads(self.js('r', st)[1])['state'], st)

    def test_json_rejects(self):
        self.assertEqual(self.js('r', 'done'), (-1, ''))       # 状态不认得
        self.assertEqual(self.js('', 'ok'), (-1, ''))          # 没有单号
        self.assertEqual(json.loads(self.js('r', 'ok', gid='a"b')[1])['gid'], 'a"b')   # 引号转义

    def test_check(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location('ops', H / 'tools/onphone_pack_state.py'); S = importlib.util.module_from_spec(spec); spec.loader.exec_module(S)
        old = '{"gid":"g","run_id":"OLD","stage":12,"state":"ok"}'
        self.assertEqual(S.check(None, '')[0], 2)                                   # 没有文件：还没开始
        self.assertEqual(S.check(old, 'OLD')[0], 2)                                 # 上一单的 ok 不算本单
        self.assertEqual(S.check(old.replace('OLD', 'NEW').replace('"ok"', '"running"'), 'OLD')[0], 2)
        self.assertEqual(S.check(old.replace('OLD', 'NEW'), 'OLD')[0], 0)
        self.assertEqual(S.check(old.replace('OLD', 'NEW').replace('"ok"', '"fail"'), 'OLD')[0], 1)
        self.assertEqual(S.check(old.replace('OLD', 'NEW').replace('"ok"', '"cancelled"'), 'OLD')[0], 1)
        self.assertEqual(S.check(old.replace('OLD', 'NEW'), '')[0], 0)              # 手机上本来没有终态文件
        self.assertEqual(S.check('not json', 'OLD')[0], 3)
        self.assertEqual(S.check('{"run_id":"NEW","state":"done"}', 'OLD')[0], 3)
        n, t = self.js('NEW', 'ok')                                                 # 两边对得上：App 写的行判读认
        self.assertEqual(S.check(t, 'OLD')[0], 0)

    def test_every_end_writes_state(self):
        src = (H / 'ios/onphone_pack.m').read_text(encoding='utf-8')
        run = src[src.index('static void *runner(void *a) {'):]
        run = run[:run.index('\n}\n')]
        for st in ('ok', 'fail', 'cancelled'):
            self.assertEqual(run.count(f'write_state_locked("{st}");'), 1, st)
        launch = src[src.index('static int launch_locked('):]
        launch = launch[:launch.index('\n}\n')]
        self.assertIn('write_state_locked("running");', launch)
        self.assertIn('write_state_locked("fail"); return -1;', launch)
        cancel = src[src.index('void s2a_onphone_pack_cancel(void) {'):]
        self.assertIn('write_state_locked("cancelled");', cancel[:cancel.index('\n}\n')])
        start = src[src.index('int s2a_onphone_pack_start('):]
        self.assertIn('snprintf(G.run_id,', start[:start.index('\n}\n')])       # 新单新号
        self.assertIn('@"run_id": @(G.run_id)', src)                               # 续跑沿用：存进 job.json
        self.assertIn('str_of(d[@"run_id"])', src)


class KeepAwake(unittest.TestCase):
    """⑦ 关自动锁屏只看出包状态，出包页收起照样不锁屏"""
    def states(self):   # 枚举值按 onphone_pack.h 的书写顺序（从 0 起）
        txt = (H / 'ios/onphone_pack.h').read_text(encoding='utf-8')
        body = txt[txt.index('S2A_OPP_IDLE = 0'):]
        body = body[:body.index('}')]
        names = [w.split(',')[0].split('/')[0].split('=')[0].strip() for w in body.split('\n')]
        return {n: i for i, n in enumerate(x for x in names if x.startswith('S2A_OPP_'))}

    def test_by_state(self):
        st = self.states()
        want = {'S2A_OPP_IDLE': 0, 'S2A_OPP_RUNNING': 1, 'S2A_OPP_PAUSING': 1, 'S2A_OPP_PAUSED': 0, 'S2A_OPP_CANCELLING': 0,
                'S2A_OPP_DONE': 0, 'S2A_OPP_FAILED': 0, 'S2A_OPP_CANCELLED': 0, 'S2A_OPP_SAVED': 0}
        self.assertEqual(set(st), set(want), '状态枚举变了：期望表要跟着补')
        for n, w in want.items():
            self.assertEqual(lib().s2a_opp_keep_awake(st[n]), w, n)

    def test_page_closed_still_awake(self):   # 出包页收起（g_page 不在窗口）时：keep_awake 只按状态判、走 app.m 第 4 位
        ui = (H / 'ios/onphone_pack_ui.m').read_text(encoding='utf-8')
        i = ui.index('static void keep_awake(void)'); body = ui[i:ui.index('\n', i)]
        self.assertIn('s2a_ios_pack_awake(s2a_opp_keep_awake(g_last.state))', body)
        self.assertNotIn('g_page', body)
        self.assertNotIn('idleTimerDisabled', ui.replace('// ', ''), '出包界面不再直接写系统开关（会盖掉游戏库解包 / 游戏画面的亮屏）')
        app = (H / 'ios/app.m').read_text(encoding='utf-8')
        self.assertIn('void s2a_ios_pack_awake(int on) { s2a_ios_awake_set(4, on); }', app)


if __name__ == '__main__':
    unittest.main(verbosity=2)
