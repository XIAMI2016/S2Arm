#!/usr/bin/env python3
# 跨平台独占文件锁（#1100 W6，11-04 Windows 出包线）：with xlock.held(<锁文件路径>): …——多进程只让一个进去，进程退出 / 文件关闭即释放。
#   Mac / Linux：fcntl.flock（同原先各工具里的写法）；Windows：msvcrt 锁第 1 字节、拿不到每 0.5 秒重试（msvcrt.LK_LOCK 只重试 10 秒，首次编库就要更久）。
#   dsh_batch.py（编 C# 批量进程）、spvc_inproc.py（编 spirv-cross 库 / 命令行）共用
import contextlib, os, sys, time


# 等锁看得见（12-15 nvn_vppack 一次挂死：单测进程树 CPU 0、无输出 300 秒，被无进展看门狗停掉，栈只看到它在等外部命令；
#   这把锁被别的进程拿着时，等的一方什么都不打，事后查不出卡在锁上还是卡在别处、谁拿着）：
#   拿锁的一方把「进程号 拿到时刻 命令行」写进 <锁文件>.owner；拿不到时先打一行「等锁 … 被谁拿着」到标准错误，拿到后再打一行等了多久。
#   只打这两行、不按时打心跳：等锁本身不该被看门狗当成进展（持锁方真卡死时由它自己那棵树的看门狗判）
def _owner(path):
    try: return open(path + '.owner', encoding='utf-8', errors='replace').read().strip() or '（拿锁的一方没留名）'
    except OSError: return '（拿锁的一方没留名）'


@contextlib.contextmanager
def held(path):
    with open(path, 'a+') as f:
        t0, said = time.time(), False
        if sys.platform == 'win32':
            import msvcrt
            while True:
                try: f.seek(0); msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1); break
                except OSError:
                    if not said: print(f'[xlock] 等锁 {path}：被 {_owner(path)} 拿着', file=sys.stderr, flush=True); said = True
                    time.sleep(0.5)
        else:
            import fcntl
            try: fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                print(f'[xlock] 等锁 {path}：被 {_owner(path)} 拿着', file=sys.stderr, flush=True); said = True
                fcntl.flock(f, fcntl.LOCK_EX)
        if said: print(f'[xlock] 拿到 {path}（等了 {time.time() - t0:.0f} 秒）', file=sys.stderr, flush=True)
        me = f'{os.getpid()} {time.strftime("%m-%d %H:%M:%S")} {" ".join(sys.argv)[:200]}'
        try: open(path + '.owner', 'w', encoding='utf-8').write(me + '\n')
        except OSError: pass
        try: yield
        finally:
            try:
                if open(path + '.owner', encoding='utf-8').read().strip() == me: os.unlink(path + '.owner')
            except OSError: pass
