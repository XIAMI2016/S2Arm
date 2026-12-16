#!/usr/bin/env python3
# 门禁：android/gate.sh 子项键 linux（android/linux_ctest.sh 之后跑）。真 thread/crash/fault 联合，要 Linux ARM64 内核 + 安卓 C 库头：
#   macOS 上用 NDK 交叉编成 Bionic 静态程序（编译在宿主），进本机 colima 的 aarch64 Linux 虚拟机执行（输出目录须在家目录下，colima 只挂家目录）。
#   11-29 起因：本套不进门禁，diag 模式自 v0.1.0 起红了一整个大版本没人发现（用例断言的是修复前的暂停语义）
"""Real Linux ARM64 thread/crash/fault integration; all mutations use private copies."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import platform
import shlex
import shutil
import pwd
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
FAULT = Path('android/native/runtime/fault')
SOURCES = [FAULT/'tests/thread_test.c', FAULT/'tests/thread_guest.S', FAULT/'tests/guest_stack.S',
           FAULT/'fault.c', FAULT/'trampoline.S', Path('android/native/guest_signal.c'),
           Path('android/native/redzone.S'), Path('runtime/src/crash.c'), Path('runtime/src/xstack.c'),
           FAULT/'elf_host.c', Path('runtime/src/snapsw.c')]   # snapsw.c：thread.c 调即时存档开关 s2a_snap_*（无平台依赖的真实实现，安卓恒关）
# thread-svc 程序（#2817 停世界到期不 die）：同一 thread_test.c 加 -DS2A_THREAD_SVC_MEM，再链真实内存 SVC 源（同 writers-gate/run_android.py 的清单），
#   callback-stuck-release 走真实 svc_mem 0x2D。只编这一个用例，不改上面那套程序的链接面。
SVC_SOURCES = SOURCES + [Path('runtime/src/'+x) for x in ('svc_mem.c','gate.c','layout.c','det.c','os.c')] + [
    Path('graphics/track/track.c'), Path('android/native/runtime/tracking/platform.c'), Path('android/native/runtime/tracking/runtime.c'),
    Path('android/native/runtime/tracking/registry.c'), Path('android/native/plat_android.c'), Path('android/native/memory.c'),
    Path('android/native/runtime/vm/backing.c'), Path('android/native/redlog.c')]
def valid_output(status, text, expected_exit=0, contains=None):
    """Both streams must already be merged; a PASS cannot cancel any FAIL."""
    return (status==expected_exit and (not contains or contains in text)
            and (expected_exit!=0 or not re.search(r"\bFAIL\b",text)))

def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
class ColimaGone(Exception):
    """程序没进虚拟机就失败：回显里没有 S2A_EXIT 标记、且 colima ssh 报虚拟机不在（中途被停）。环境未就绪，不是被测代码的结论。"""
COLIMA_GONE=re.compile(r'colima (is )?not running')
def colima_gone(stdout):
    return not re.search(r'^S2A_EXIT=\d+$',stdout,re.M) and bool(COLIMA_GONE.search(stdout))
# colima ssh 自己报 ssh 以 255 退出（ssh 的传输错误码）且没有 S2A_EXIT 标记：虚拟机里的 sh 没跑完，连接断了，这个变体没有结论。
#   12-14 门禁 runtime-host 先红后绿 3 次都是这样（程序首行已打出、随后 level=fatal msg="exit status 255"）；同版本在一台 Mac 实机上 12 次全过。
SSH_DROPPED=re.compile(r'level=fatal msg="exit status 255"')
def ssh_dropped(stdout):
    return not re.search(r'^S2A_EXIT=\d+$',stdout,re.M) and bool(SSH_DROPPED.search(stdout))
def main():
    ap=argparse.ArgumentParser(description=__doc__);ap.add_argument('--out',type=Path,required=True);ap.add_argument('--cc',default=None);args=ap.parse_args()
    final=args.out.resolve()
    if final==ROOT or ROOT in final.parents:ap.error('output must be outside checkout')
    colima=platform.system()=='Darwin'   # macOS：NDK 交叉编 + colima 虚拟机里执行
    if not colima and (platform.system()!='Linux' or platform.machine() not in ('aarch64','arm64')):ap.error('native Linux ARM64 execution (or macOS + NDK + colima) required')
    target=[];out=final;scratch=None;cenv=None
    if colima:
        # colima 只挂载真实家目录（门禁里 HOME 可能是假家目录、--out 在 TMPDIR）：编译产物与日志放真实家目录下的临时目录，跑完把 results.json 拷回 --out
        real=Path(pwd.getpwuid(os.getuid()).pw_dir).resolve()
        cenv={**os.environ,'HOME':str(real)}   # colima 按 HOME 找实例配置：门禁的假家目录下找不到
        # 按需拉起（同 android/linux_ctest.sh、tests/vulkan/run.sh）：本机巡查闲置 15 分钟会停 colima，这里没起就现起、在跑就刷新闲置标记。
        #   12-10：原先只查 colima status、没起就退 75，巡查一停这步在 Mac 门禁机上整段报环境未就绪
        up=subprocess.run(['bash','-c','source "$1"; s2a_colima_up; rc=$?; [ $rc = 0 ] || echo "$S2A_COLIMA_WHY"; exit $rc','_',str(ROOT/'tools/colima_up.sh')],
                          stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,env=cenv)
        if up.returncode:
            print(f'🟡 线程联合单测：colima 起不来（{up.stdout.strip()[-300:]}；环境未就绪）');sys.exit(75)
        sys.path.insert(0,str(ROOT/'android/core-link'));import link_symbols   # 与同目录 run_xstack_link.py 同一固定 NDK 29.0.14206865
        ndk=link_symbols.find_ndk()
        if args.cc is None:
            if ndk is None:print('🟡 线程联合单测：找不到固定 NDK 29.0.14206865（环境未就绪）');sys.exit(75)
            args.cc=str(ndk/'toolchains/llvm/prebuilt/darwin-x86_64/bin/clang')
        target=['--target=aarch64-linux-android34']   # 同 run_objects.py 的 Bionic API34
        if real not in final.parents:
            (real/'.s2arm/tmp').mkdir(parents=True,exist_ok=True);scratch=Path(tempfile.mkdtemp(prefix='run_thread-',dir=real/'.s2arm/tmp'));out=scratch
    args.cc=args.cc or 'cc'
    out.mkdir(parents=True,exist_ok=True)
    files=set(SOURCES+[Path('runtime/src/thread.c'),Path('platform/plat.h'),Path('graphics/track/s2a_track.h')])
    # 被测源 include 的头 / .inc 按目录整份拷进变异体私有副本（逐个列会漏：redlog.h、crash_android_fatal.inc 就是这样漏的）
    for d in ('runtime/include','runtime/src','android/native'):
        files.update(p.relative_to(ROOT) for p in (ROOT/d).iterdir() if p.is_file() and p.suffix in ('.h','.inc'))
    files.update(p.relative_to(ROOT) for p in (ROOT/FAULT).rglob('*') if p.is_file() and '__pycache__' not in p.parts)
    hashes={str(p):sha(ROOT/p) for p in sorted(files)}
    result={'source_sha256':hashes,'commands':[],'android_executed':False,'managed_callback_executed':False,
            'fixture_boundaries':'module PC range, TSD offset, TLR allocator and tracker callback; actual thread/crash/xstack/fault sources + kernel signals'}
    def run(cmd,name,code=0,contains=None,extra_env=None,guest=False):
        env={'S2A_ANDROID_WAIT_PAUSE':'0',**(extra_env or {})}
        # 程序在虚拟机里跑，环境变量显式带进去；colima ssh 不透传退出码（实测程序 abort 退出 134 时它返回 1），真实退出码由虚拟机里的 sh 回显
        if guest and colima:cmd=['colima','ssh','--','sh','-c',shlex.join(['env',*(f'{k}={v}' for k,v in env.items()),*map(str,cmd)])+'; echo "S2A_EXIT=$?"']
        p=subprocess.run([str(x) for x in cmd],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30,env={**(cenv if guest and colima else os.environ),**env})
        status=p.returncode
        if guest and colima and ssh_dropped(p.stdout):   # 传输断了：这次没有结论，重跑一次；再断就按环境未就绪退 75
            (out/(name+'.ssh-dropped.log')).write_text(p.stdout)
            print(f'🟡 线程联合单测 {name}：colima ssh 连接中途断了（没有 S2A_EXIT 标记），重跑一次',flush=True)
            p=subprocess.run([str(x) for x in cmd],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30,env={**(cenv if guest and colima else os.environ),**env})
            status=p.returncode
            if ssh_dropped(p.stdout):
                (out/(name+'.log')).write_text(p.stdout);raise ColimaGone(f'{name}：连续两次 ssh 连接中途断开')
        if guest and colima:
            if colima_gone(p.stdout):
                (out/(name+'.log')).write_text(p.stdout);raise ColimaGone(f'{name}：'+p.stdout.strip().splitlines()[-1][:200])
            m=re.search(r'^S2A_EXIT=(\d+)$',p.stdout,re.M);status=int(m.group(1)) if m else -1
        (out/(name+'.log')).write_text(p.stdout);ok=valid_output(status,p.stdout,code,contains)
        result['commands'].append({'argv':[str(x) for x in cmd],'exit':status,'expected_exit':code,'pass':ok,'log':name+'.log'})
        (out/'results.json').write_text(json.dumps(result,indent=2)+'\n')
        if not ok:   # 失败原因打到标准输出（门禁摘要只收【红】/ FAIL 行；只抛 RuntimeError 时摘要里只剩一行截断的 ✗，11-29 定因要现场复现）
            fails=[l for l in p.stdout.splitlines() if re.search(r'\bFAIL\b',l)][:3] or p.stdout.splitlines()[-3:]
            print(f'【红】线程联合单测 {name}：退出码 {status}（期望 {code}）；'+' / '.join(l.strip()[:160] for l in fails),flush=True)
            raise RuntimeError(name)
    run([args.cc,'--version'],'compiler')
    def build(root,name,svc=False):
        objects=[]
        for i,p in enumerate(SVC_SOURCES if svc else SOURCES):
            obj=out/f'{name}-{i}.o';objects.append(obj)
            flags=['-D__ANDROID__','-I'+str(root/'runtime/include'),'-std=gnu11','-O2','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-Wno-unused-function','-Wno-unused-variable','-Wno-missing-field-initializers','-Wno-misleading-indentation','-ffunction-sections','-fdata-sections','-pthread']
            if str(p) in ('runtime/src/crash.c','runtime/src/xstack.c'):flags+=['-D_GNU_SOURCE']
            if svc:   # 与 writers-gate/run.py compile_source 同一组差异
                flags+=['-DS2A_UNIT_TEST','-I'+str(root/'android/native'),'-MMD','-MF',str(obj.with_suffix('.d'))]
                if p==SOURCES[0]:flags+=['-DS2A_THREAD_SVC_MEM']
                if str(p) in ('runtime/src/gate.c','runtime/src/svc_mem.c','runtime/src/det.c','runtime/src/os.c','android/native/memory.c'):flags+=['-D_GNU_SOURCE']
                if p.name=='plat_android.c':flags+=['-Dplat_tsd_init=unused_plat_tsd_init','-Dplat_tsd_base=unused_plat_tsd_base','-Dplat_tsd_offset=unused_plat_tsd_offset']
                if str(p)=='graphics/track/track.c':flags.remove('-D__ANDROID__')
            run([args.cc,*target,*flags,'-c',root/p,'-o',obj],f'{name}-compile-{i}')
        exe=out/name;run([args.cc,*target,*(['-static'] if colima else []),'-pthread',*objects,'-Wl,--gc-sections',*(['-ldl'] if colima else []),'-o',exe],name+'-link');return exe
    try:
        exe=build(ROOT,'thread-test')
        for state in ('0','1'):
            for mode in ('','cores','claimed-signal','deadline-scope'):
                run([exe,*([mode] if mode else [])],(mode or 'positive')+'-switch-'+state,
                    contains='PASS ',extra_env={'S2A_ANDROID_WAIT_PAUSE':state},guest=True)
        for mode in ('pause-waits','pause-vm-orders'):
            run([exe,mode],mode+'-positive',contains='PASS ',extra_env={'S2A_ANDROID_WAIT_PAUSE':'1'},guest=True)
        run([exe,'diag'],'diagnostic-on',contains='Android-branch diagnostic checks',extra_env={'S2A_WAIT_DIAG':'1'},guest=True)
        run([exe,'ipc-stuck'],'ipc-stuck-names-call',contains='callback=ipc:?#7(h=0x1234)',guest=True)   # #2817：超时报红点名在途服务调用
        # #2817：宿主回调卡在服务调用里 10 s 再放行 → 真实 0x2D 到期放开全体、不限次重试，放行后完成、不 abort
        svc_exe=build(ROOT,'thread-svc',svc=True)
        for d in out.glob('thread-svc-*.d'):   # 内存 SVC 源及其头进源哈希与负控私有副本
            for dep in d.read_text().replace('\\\n',' ').split()[1:]:
                q=Path(dep).resolve()
                if q.is_relative_to(ROOT) and q.relative_to(ROOT) not in files:files.add(q.relative_to(ROOT));hashes[str(q.relative_to(ROOT))]=sha(q)
        run([svc_exe,'callback-stuck-release'],'callback-stuck-release',contains='PASS callback-stuck-release',guest=True)
        # 负控：私有副本把 svc_mem.c 的到期重试恢复成 4 轮上限（f46f185d7 之前）→ 同一用例 ~8 s 时 die → abort 134，须是协调失败这一条，任意崩溃不算
        private=out/'retry-cap-source';private.mkdir(exist_ok=False)
        for p in files:(private/p).parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(ROOT/p,private/p)
        path=private/'runtime/src/svc_mem.c';text=path.read_text();before='        for (unsigned attempt = 1;; ++attempt) {'
        if text.count(before)!=1:raise RuntimeError('mutation target retry-cap')
        path.write_text(text.replace(before,'        for (unsigned attempt = 1; attempt <= 4; ++attempt) {'))
        run([build(private,'retry-cap',svc=True),'callback-stuck-release'],'retry-cap-dies',134,'宿主writer协调失败 errno=110',guest=True)
        variants=[('pause-context-clobbered',Path('runtime/src/thread.c'),'    if (!already) atomic_store(&t->pause, 1);','    if (!already) { t->pmach = 0; atomic_store(&t->pause, 1); }','FAIL rapid resume/pause keeps async context'),
          ('offguest-false-ack',FAULT/'thread_android.inc','thread->exited || thread->vm_wait_safe','thread->exited || atomic_load(&thread->off_guest) || thread->vm_wait_safe','FAIL off_guest is not quiescence'),
          ('host-safepoint-missing',FAULT/'thread_android.inc','    android_vm_barrier(pthread_getspecific(g_keythr));\n}','    /* deliberately omitted host safepoint park */\n}','FAIL host safepoint quiesces'),
          ('serial-epoch-parks',FAULT/'thread_android.inc','atomic_store(&android_vm_current_serial_only, pin ? 0 : 1);','atomic_store(&android_vm_current_serial_only, 0);','FAIL host loop keeps running in serial-only epoch'),
          ('upgrade-keeps-serial-flag',FAULT/'thread_android.inc','    atomic_store(&android_vm_current_serial_only, 0);\n    android_vm_unpin_locked();\n    int pin_error','    android_vm_unpin_locked();\n    int pin_error','FAIL serial-only epoch upgrades to full quiesce'),
          ('managed-wait-not-safe',FAULT/'thread_android.inc','    if (!nested) thread->vm_wait_safe = 1;\n','','FAIL managed wait quiesces'),
          ('managed-wait-parks-holding-lock',FAULT/'thread_android.inc','    SystemNative_LowLevelMonitor_Release(monitor);\n    if (android_managed_wait_core)','    if (android_managed_wait_core)','FAIL monitor free while managed waiter parked'),
          ('host-wait-not-safe',FAULT/'thread_android.inc','    if (android_host_wait_core) core_release(thread);\n    glock(); thread->vm_wait_safe = 1;','    if (android_host_wait_core) core_release(thread);\n    glock(); /* deliberately not published wait-safe */','FAIL lock waiter in host wait quiesces'),
          ('wake-barrier-missing',FAULT/'thread_android.inc','    android_vm_barrier_poll(thread, condition!=&g_pause_cv && android_wait_pause_on()\n                           ? android_wait_pause_poll : NULL);\n    glock();','    /* deliberately omitted wait-return barrier */\n    glock();','FAIL woken waiter cannot escape'),
          ('entry-barrier-missing',Path('runtime/src/thread.c'),'    android_vm_barrier(t);\n#endif\n    { char nm','    /* deliberately omitted entry barrier */\n#endif\n    { char nm','FAIL new entry stopped'),
          ('vm-pause-poll-missing',FAULT/'thread_android.inc','? android_wait_pause_poll : NULL','? NULL : NULL',
           'FAIL pause-wait VM-boundary pause acknowledged by target','pause-vm-orders'),
          ('vm-pause-notification-missing',Path('runtime/src/thread.c'),'if (atomic_load(&t->vm_ack)) android_futex_wake(&android_vm_epoch);',
           '/* deliberately omitted futex notification */','FAIL pause-wait VM-boundary pause acknowledged by target','pause-vm-orders')]
        for name,path,before,after,message,*modes in variants:
            private=out/(name+'-source');private.mkdir(exist_ok=False)
            for p in files:(private/p).parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(ROOT/p,private/p)
            text=(private/path).read_text()
            if text.count(before)!=1:raise RuntimeError('mutation target '+name)
            (private/path).write_text(text.replace(before,after));binary=build(private,name)
            run([binary,*modes],name,1,message,extra_env={'S2A_ANDROID_WAIT_PAUSE':'1' if modes else '0'},guest=True)
        result['source_unchanged']=hashes=={str(p):sha(ROOT/p) for p in sorted(files)}
        result['pass']=result['source_unchanged'] and all(c['pass'] for c in result['commands'])
        (out/'results.json').write_text(json.dumps(result,indent=2)+'\n')
        if not result['pass']:raise RuntimeError('source changed')
    except ColimaGone as gone:   # 中途 colima 被停：整步按环境未就绪退 75，不记成某个变体退出码不符的红（列车会据此把无关的支判成「弄红的」退回）
        print(f'🟡 线程联合单测：跑到一半 colima 虚拟机不在了（{gone}；环境未就绪）',flush=True);sys.exit(75)
    finally:   # 成败都把日志与 results.json 拷回 --out，再删真实家目录下的临时目录（门禁反复红也不在家目录攒变异体副本）
        if scratch:
            final.mkdir(parents=True,exist_ok=True)
            for f in scratch.iterdir():
                if f.is_file() and f.suffix in ('.log','.json'):shutil.copyfile(f,final/f.name)
            shutil.rmtree(scratch,ignore_errors=True)
    print('PASS real thread-owner integration; '+str(final/'results.json'))
if __name__=='__main__':main()
