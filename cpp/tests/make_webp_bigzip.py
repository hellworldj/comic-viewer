# 生成 webp 与大压缩包测试素材
import os, zipfile, io
from PIL import Image, ImageDraw

base = r'示例图库'
os.makedirs(os.path.join(base, 'webp'), exist_ok=True)
os.makedirs(os.path.join(base, '大包'), exist_ok=True)

# 1) 彩色 webp：白底，左上红块、右上绿块、下方蓝条，用于验证通道顺序
img = Image.new('RGB', (900, 600), (255, 255, 255))
d = ImageDraw.Draw(img)
d.rectangle([20, 20, 220, 180], fill=(220, 30, 30))      # 红
d.rectangle([680, 20, 880, 180], fill=(30, 160, 40))    # 绿
d.rectangle([20, 460, 880, 560], fill=(30, 60, 200))    # 蓝
d.rectangle([300, 260, 600, 400], fill=(0, 0, 0))
d.text((320, 300), 'WEBP 颜色校验 RED/GREEN/BLUE', fill=(255, 255, 255))
img.save(os.path.join(base, 'webp', 'w1.webp'), 'WEBP', quality=88)

# 2) 第二张 webp（长图比例）
img2 = Image.new('RGB', (800, 2400), (250, 250, 250))
d2 = ImageDraw.Draw(img2)
for i in range(6):
    d2.rectangle([10, i * 400 + 10, 790, i * 400 + 380], outline=(200, 40, 40), width=6)
    d2.text((40, i * 400 + 40), 'WEBP TALL PAGE %d' % (i + 1), fill=(20, 20, 20))
img2.save(os.path.join(base, 'webp', 'w2_long.webp'), 'WEBP', quality=80)

# 3) 一张普通 jpg 用于撑大 zip
pj = os.path.join(base, '大包', 'page.jpg')
Image.new('RGB', (1600, 2200), (210, 220, 235)).save(pj, 'JPEG', quality=70)
print('jpg bytes', os.path.getsize(pj))

# 4) 造 1.15GB 的 zip（STORED 不压缩，条目名 pageNNNN.jpg）
target = 1150 * 1024 * 1024
out = os.path.join(base, '大包', 'big1150.zip')
data = open(pj, 'rb').read()
with zipfile.ZipFile(out, 'w', zipfile.ZIP_STORED, allowZip64=True) as z:
    n = 0
    total = 0
    while total < target:
        z.writestr('pages/p%05d.jpg' % n, data)
        total += len(data)
        n += 1
print('zip entries', n, 'size', os.path.getsize(out))
