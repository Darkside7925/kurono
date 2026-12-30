# 30 test pictures 1280x720 for the emulated camera: colour bars and a moving block
import sys
from PIL import Image, ImageDraw
d = sys.argv[1]
cols = [(235, 235, 235), (235, 235, 16), (16, 235, 235), (16, 235, 16), (235, 16, 235), (235, 16, 16), (16, 16, 235), (16, 16, 16)]
for i in range(30):
    im = Image.new('RGB', (1280, 720))
    g = ImageDraw.Draw(im)
    for k, c in enumerate(cols):
        g.rectangle([k * 160, 0, k * 160 + 159, 719], fill=c)
    g.rectangle([i * 40, 300, i * 40 + 119, 420], fill=(128, 128, 128))
    im.save('%s/%d.jpg' % (d, i), quality=60)
