# 安卓自适应图标两层（108dp 画布、各密度 108/162/216/324/432 px）：
#   前景 = AppIcon-1024.png 整张缩到可见区 72dp（画布 2/3）居中，四周透明；背景 = 取源图外圈 16 px 环带的中位色铺满（只在视差位移时露出）
#   效果图：按 108→72 可见区裁圆形 / 圆角方形（vivo 桌面常见 ~22% 圆角）/ 方形三种，各出一张 432 预览拼图
import sys, statistics
from PIL import Image, ImageDraw
src, out = sys.argv[1], sys.argv[2]
im = Image.open(src).convert("RGBA"); W = im.width
px = im.load(); ring = [px[x, y][:3] for y in range(W) for x in range(W) if min(x, y, W - 1 - x, W - 1 - y) < 16]
bg = tuple(int(statistics.median(c[i] for c in ring)) for i in range(3))
print("背景色", "#%02x%02x%02x" % bg)
for name, n in (("mdpi", 108), ("hdpi", 162), ("xhdpi", 216), ("xxhdpi", 324), ("xxxhdpi", 432)):
    vis = round(n * 72 / 108); off = (n - vis) // 2
    fg = Image.new("RGBA", (n, n), (0, 0, 0, 0)); fg.paste(im.resize((vis, vis), Image.LANCZOS), (off, off))
    fg.save(f"{out}/{name}_fg.png", optimize=True)
    Image.new("RGBA", (n, n), bg + (255,)).save(f"{out}/{name}_bg.png", optimize=True)
# 效果图：432 档合成后取中间 288（72dp），三种遮罩
n = 432; vis = 288; off = (n - vis) // 2
comp = Image.alpha_composite(Image.open(f"{out}/xxxhdpi_bg.png"), Image.open(f"{out}/xxxhdpi_fg.png")).crop((off, off, off + vis, off + vis))
def masked(shape):
    m = Image.new("L", (vis, vis), 0); d = ImageDraw.Draw(m)
    if shape == "circle": d.ellipse((0, 0, vis - 1, vis - 1), fill=255)
    elif shape == "squircle": d.rounded_rectangle((0, 0, vis - 1, vis - 1), radius=int(vis * 0.22), fill=255)
    else: d.rectangle((0, 0, vis - 1, vis - 1), fill=255)
    o = Image.new("RGBA", (vis, vis), (0, 0, 0, 0)); o.paste(comp, (0, 0), m); return o
sheet = Image.new("RGBA", (vis * 3 + 80, vis + 40), (235, 235, 240, 255))
for i, s in enumerate(("circle", "squircle", "square")): sheet.alpha_composite(masked(s), (20 + i * (vis + 20), 20))
sheet.save(f"{out}/preview_masks.png")
# 安全圆（66dp）核对：前景不透明像素到中心的最大距离 / 画布，与 33/108 比
a = Image.open(f"{out}/xxxhdpi_fg.png").split()[3].load(); c = n / 2; r = 0
print("前景最远不透明像素半径", "%.1f dp" % (max(((x - c) ** 2 + (y - c) ** 2) ** .5 for y in range(n) for x in range(n) if a[x, y] > 8) * 108 / n), "（整张方图的角，非 S 本体）")
