#!/usr/bin/env python3
# 门禁手动：需要 Vulkan 容器（android/tests/vk/run.sh --land-readback，DQ=1）
"""DQ 录制线程执行 begin / end / reset 的负对照：
分别吞掉录制线程里的 begin、end 或 reset，DQ=1 的 land-readback 必须出现 VVL 报错。
跑完一定还原源码。
用法：python3 android/tests/vk/dq_reset_cmdpool_mutation_test.py
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
INC = ROOT / 'android/native/nvn/nvn_vk_dq.inc'
RUN = ROOT / 'android/tests/vk/run.sh'
BEGIN = '''    case OP_DQ_BEGIN_CMD: { const a_dq_begin *a = (const void *)p; VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi); bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = a->flags;
        VkResult rr = vkBeginCommandBuffer(a->cb, &bi); if (rr != VK_SUCCESS) { dq_note_failure(h->op, rr); dq_cb_kill(a->cb); } else dq_cb_revive(a->cb); break; }'''
END = '''    case OP_DQ_END_CMD: { VkCommandBuffer cb_end; memcpy(&cb_end, p, sizeof cb_end); VkResult rr = vkEndCommandBuffer(cb_end); if (rr != VK_SUCCESS) dq_note_failure(h->op, rr); break; }'''
RESET = '''    case OP_DQ_RESET_POOL: { const a_dq_pool *a = (const void *)p; VkResult rr = vkResetCommandPool(a->dev, a->pool, a->flags); if (rr != VK_SUCCESS) dq_note_failure(h->op, rr); break; }'''
MUTATIONS = [
    ('吞掉 begin', BEGIN, '    case OP_DQ_BEGIN_CMD: { (void)p; break; }   // 变异：不执行 begin'),
    ('吞掉 reset', RESET, '    case OP_DQ_RESET_POOL: { (void)p; break; }   // 变异：不执行 reset'),
    ('吞掉 end', END, '    case OP_DQ_END_CMD: { (void)p; break; }   // 变异：不执行 end'),
]
GREEN = 'LAND_READBACK valid and invalidated paths: failures=0'
VVL_ERROR = re.compile(r'Validation Error|VUID-|SYNC-HAZARD-')


def run():
    return subprocess.run(['bash', str(RUN), '--land-readback'], cwd=ROOT, capture_output=True, text=True,
                          timeout=300, env={**os.environ, 'S2A_TEST_NVK_DQ': '1'})


def main():
    src = INC.read_text(encoding='utf-8')
    for name, old, _ in MUTATIONS:
        if src.count(old) != 1:
            sys.exit(name + '：变异锚点必须恰好出现一次')
    try:
        pos = run()
        out = pos.stdout + pos.stderr
        if pos.returncode != 0 or out.count(GREEN) != 2 or VVL_ERROR.search(out):
            sys.exit('正对照没过\n' + out[-1200:])
        print('正对照：DQ=0/1 皆绿', flush=True)
        print('【负对照开始】', flush=True)
        for name, old, new in MUTATIONS:
            INC.write_text(src.replace(old, new), encoding='utf-8')
            try:
                r = run()
            finally:
                INC.write_text(src, encoding='utf-8')
            out = r.stdout + r.stderr
            if r.returncode == 0:
                sys.exit(name + '：变异体居然通过了')
            # DQ=0 必须先通过，DQ=1 必须在运行时触发校验，构建失败不算拦住。
            _, green, dq_on = out.partition(GREEN)
            error = next((line for line in dq_on.splitlines() if VVL_ERROR.search(line)), None)
            if not green or not error:
                sys.exit(name + '：未在 DQ=1 看到 VVL 报错\n' + out[-1200:])
            print('  %s：已拦住（rc=%d）\n    %s' % (name, r.returncode, error), flush=True)
        print('【负对照结束】', flush=True)
    finally:
        INC.write_text(src, encoding='utf-8')
    print('PASS: DQ begin / end / reset 共 %d 个变异体被单测拦住' % len(MUTATIONS))


main()
