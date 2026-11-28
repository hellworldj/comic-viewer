# -*- coding: utf-8 -*-
from PIL import Image, ImageDraw
import os

base = r"示例图库"

def mk(path):
    d = os.path.dirname(path)
    os.makedirs(d, exist_ok=True)
    return path

# 1) 超长竖图（网漫规格），带分片标记
def longpage(h, idx, path):
    W = 800
    im = Image.new("RGB", (W, h), (250, 250, 248))
    dr = ImageDraw.Draw(im)
    # 每 1200 像素一条色带，标记分片边界
    for y in range(0, h, 1200):
        dr.rectangle([0, y, W, y + 40], fill=(200, 40, 40))
        dr.text((10, y + 10), "band %d  y=%d" % (y // 1200, y), fill=(255, 255, 255))
        dr.line([0, y, W, y], fill=(120, 120, 200), width=3)
    for y in range(0, h, 300):
        dr.line([20, y, W - 20, y], fill=(210, 210, 210), width=1)
    dr.text((20, h - 60), "LONG PAGE %d  %dx%d" % (idx, W, h), fill=(40, 40, 40))
    im.save(mk(path))

longpage(12000, 1, os.path.join(base, "长图", "p1.png"))
longpage(9600, 2, os.path.join(base, "长图", "p2.png"))

# 2) 多帧 GIF
frames = []
for i in range(4):
    im = Image.new("RGB", (480, 320), (30 + i * 40, 60, 160))
    dr = ImageDraw.Draw(im)
    dr.rectangle([20, 20, 460, 300], outline=(255, 255, 255), width=4)
    dr.text((160, 150), "GIF FRAME %d/4" % (i + 1), fill=(255, 255, 255))
    frames.append(im)
frames[0].save(mk(os.path.join(base, "动图", "a.gif")), save_all=True,
               append_images=frames[1:], duration=200, loop=0)

# 3) 多页 TIFF
tf = []
for i in range(3):
    im = Image.new("RGB", (600, 400), (245, 245, 250))
    dr = ImageDraw.Draw(im)
    dr.text((30, 180), "TIFF PAGE %d/3" % (i + 1), fill=(30, 30, 30))
    tf.append(im)
tf[0].save(mk(os.path.join(base, "多页tif", "b.tif")), save_all=True, append_images=tf[1:])

# 4) 最终话排序：目录形式的章节
for name in ["第1话", "第2话", "第13话", "最终话"]:
    im = Image.new("RGB", (600, 900), (255, 255, 255))
    dr = ImageDraw.Draw(im)
    dr.rectangle([10, 10, 590, 890], outline=(200, 30, 30), width=4)
    dr.text((40, 40), name, fill=(30, 30, 30))
    im.save(mk(os.path.join(base, "排话", name, "p1.png")))

print("done")
