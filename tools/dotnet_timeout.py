# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Time limits for `dotnet build`-class commands that do not count waiting for the same-tree C# lock.

Under tools/gate.sh `dotnet` is the tools/dotnet_lock wrapper (S2A_DOTNET_LOCK is set): build / publish / restore / pack /
msbuild / test / clean in one tree run one at a time. A subprocess timeout around such a command also counts the time spent
queueing for that lock, so a parallel step holding the lock long enough makes the command time out although the build itself
is fast. The wrapper understands S2A_DOTNET_TIMEOUT_S and starts that clock only once it holds the lock (exit code 124 on
expiry, like timeout(1)). Outside the wrapper nothing changes: the subprocess timeout applies as before.

    subprocess.run(cmd, ..., **dotnet_timeout.kw(cmd, 90, env))   # instead of timeout=90, env=env
"""
import os

VERBS = ('build', 'publish', 'restore', 'pack', 'msbuild', 'test', 'clean')   # same list as tools/dotnet_lock.c


def kw(command, timeout, env=None):
    """subprocess keyword arguments {'env', 'timeout'} for running `command` with a `timeout`-second limit."""
    argv = [str(a) for a in command]
    locked = len(argv) > 1 and argv[1] in VERBS and os.environ.get('S2A_DOTNET_LOCK') and timeout is not None
    if not locked:
        return {'env': env, 'timeout': timeout}
    env = dict(os.environ if env is None else env)
    env['S2A_DOTNET_TIMEOUT_S'] = str(max(1, int(timeout)))
    return {'env': env, 'timeout': None}
