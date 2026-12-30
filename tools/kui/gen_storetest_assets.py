from PIL import Image, ImageDraw, ImageFilter
import io, random
random.seed(5)
# icon 128x128 rgba: purple/pink rounded square, white brush glyph, transparent corners
S=128
ic=Image.new('RGBA',(S,S),(0,0,0,0))
g=Image.new('RGB',(S,S))
px=g.load()
for y in range(S):
    for x in range(S):
        t=(x+y)/(2*S-2)
        px[x,y]=(int(214-120*t),int(60+20*t),int(150+70*t))
m=Image.new('L',(S,S),0); ImageDraw.Draw(m).rounded_rectangle((4,4,S-5,S-5),radius=28,fill=255)
ic.paste(g,(0,0),m)
d=ImageDraw.Draw(ic)
d.ellipse((38,34,92,88),fill=(255,255,255,235))
d.polygon([(70,70),(96,100),(84,106),(62,80)],fill=(255,255,255,235))
d.ellipse((50,46,64,60),fill=(120,40,150,255))
b=io.BytesIO(); ic.save(b,'PNG',optimize=True); png=b.getvalue()
# screenshot 640x400 jpeg
W,H=640,400
sc=Image.new('RGB',(W,H),(30,32,40)); d=ImageDraw.Draw(sc)
for y in range(H):
    d.line((0,y,W,y),fill=(26+y//14,28+y//16,40+y//9))
d.rectangle((0,0,150,H),fill=(36,38,50))
for i in range(9):
    d.rounded_rectangle((14,20+i*38,136,48+i*38),radius=8,fill=(60+i*4,64,86) if i!=2 else (90,110,200))
for k in range(6):
    x=176+(k%3)*148; y=40+(k//3)*170
    d.rounded_rectangle((x,y,x+132,y+150),radius=14,fill=(52,56,74))
    d.ellipse((x+30,y+18,x+102,y+90),fill=[(220,90,120),(90,180,220),(240,190,70),(110,210,140),(180,120,230),(240,140,80)][k])
    d.rectangle((x+14,y+104,x+118,y+112),fill=(210,214,226))
    d.rectangle((x+14,y+122,x+80,y+128),fill=(120,126,146))
sc=sc.filter(ImageFilter.GaussianBlur(0.4))
b=io.BytesIO(); sc.save(b,'JPEG',quality=82,subsampling=2); jpg=b.getvalue()
b=io.BytesIO(); sc.resize((320,200)).save(b,'JPEG',quality=80,progressive=True); jpgp=b.getvalue()
def arr(name,data):
    out="static const unsigned char %s[%d] = {\n"%(name,len(data))
    for i in range(0,len(data),24):
        out+="    "+",".join("0x%02x"%c for c in data[i:i+24])+",\n"
    return out+"};\n"
open('src/apps/kui_storetest_data.h','w').write(
"// kui_storetest_data.h: generated test pictures for kurono.kuitest=store (tools: see p7/store/gen_assets.py)\n#pragma once\n"
+arr('k_png_icon',png)+arr('k_jpg_shot',jpg)+arr('k_jpg_prog',jpgp))
print(len(png),len(jpg),len(jpgp))
