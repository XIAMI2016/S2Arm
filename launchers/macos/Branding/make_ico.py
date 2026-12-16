# macOS 网格的透明图标 → Windows / Linux 启动器的 S2Arm.ico（16–256 七档，每档 PNG 内嵌，同原 .ico 的档位与格式）
# 用法：python3 make_ico.py AppIcon-macOS-1024.png ../../windows/launcher/App/Assets/S2Arm.ico ../../linux/launcher/App/Assets/S2Arm.ico
#   只用系统自带 sips 缩放
import struct, subprocess, sys, tempfile
from pathlib import Path
src, outs = sys.argv[1], sys.argv[2:]
sizes = (16, 24, 32, 48, 64, 128, 256)
with tempfile.TemporaryDirectory() as t:
    blobs = []
    for n in sizes:
        p = Path(t) / f"{n}.png"
        subprocess.run(["sips", "-z", str(n), str(n), src, "--out", str(p)], check=True, capture_output=True)
        blobs.append(p.read_bytes())
head = struct.pack("<HHH", 0, 1, len(sizes))
off = 6 + 16 * len(sizes)
dirs = b""
for n, b in zip(sizes, blobs):
    dirs += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(b), off)
    off += len(b)
data = head + dirs + b"".join(blobs)
for o in outs:
    Path(o).write_bytes(data)
