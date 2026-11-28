import os, zipfile
from PIL import Image
base = r'示例图库\大包'
old = os.path.join(base, 'big1150.zip')
if os.path.exists(old):
    os.remove(old)
big = os.path.join(base, 'bigpage.jpg')
Image.new('RGB', (8000, 10000), (200, 210, 225)).save(big, 'JPEG', quality=92)
print('big jpg', os.path.getsize(big))
data = open(big, 'rb').read()
target = 1150 * 1024 * 1024
out = os.path.join(base, 'big1150.zip')
with zipfile.ZipFile(out, 'w', zipfile.ZIP_STORED, allowZip64=True) as z:
    n = 0
    total = 0
    while total < target:
        z.writestr('big/p%03d.jpg' % n, data)
        total += len(data)
        n += 1
print('entries', n, 'zip', os.path.getsize(out))
