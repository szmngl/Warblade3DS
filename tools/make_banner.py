# Rebuilds the Warblade title emblem (logo + eagle) from the layers in your warblade.pac,
# on a transparent background, as the 3DS banner. Usage: python3 make_banner.py warblade.pac outdir
import sys, tarfile, io
import numpy as np
from PIL import Image
pac, out = sys.argv[1], sys.argv[2]
t = tarfile.open(pac); m = {x.name.lower(): x for x in t}
def img(n): return Image.open(io.BytesIO(t.extractfile(m[n]).read())).convert('RGBA')
W, H = 800, 700; OY = 60          # extra room above (the glow reaches y=-45)
rgb = np.zeros((H, W, 3), np.float32)      # what the game would show on black
cover = np.zeros((H, W), np.float32)       # how opaque the solid layers make each pixel

def place(name, cx, cy, size_w, size_h, angle=0.0, tint=(255,255,255), alpha=1.0, additive=False):
    im = img(name).resize((int(size_w), int(size_h)), Image.LANCZOS)
    if angle: im = im.rotate(angle, resample=Image.BICUBIC, expand=True)
    a = np.asarray(im, np.float32) / 255.0
    col = a[..., :3] * np.array(tint, np.float32) / 255.0
    al = a[..., 3] * alpha
    x0 = int(round(cx - im.width / 2)); y0 = int(round(cy - im.height / 2)) + OY
    xs, ys = max(0, -x0), max(0, -y0); xe, ye = min(im.width, W - x0), min(im.height, H - y0)
    sl = (slice(y0 + ys, y0 + ye), slice(x0 + xs, x0 + xe)); c = col[ys:ye, xs:xe]; aa = al[ys:ye, xs:xe, None]
    if additive:
        rgb[sl] = np.minimum(rgb[sl] + c * aa, 1.0)
    else:
        rgb[sl] = rgb[sl] * (1 - aa) + c * aa
        cover[sl] = cover[sl] * (1 - aa[..., 0]) + aa[..., 0]

# On a transparent background: solid parts keep their coverage; glow (added light) becomes
# colour with alpha = its brightness.
def to_rgba(rgb, cover):
    glow_a = rgb.max(axis=2)
    alpha = np.clip(np.maximum(cover, glow_a), 0, 1)
    col = np.where(alpha[..., None] > 0, rgb / np.maximum(alpha[..., None], 1e-6), 0)
    im = Image.fromarray((np.dstack([np.clip(col, 0, 1), alpha]) * 255 + 0.5).astype(np.uint8), 'RGBA')
    bbox = im.getchannel('A').point(lambda v: 255 if v > 24 else 0).getbbox()
    return im.crop(bbox)

def reset():
    rgb[:] = 0
    cover[:] = 0

ax, ay = 400, 350
place('newlogo3.tga', 400, 50 + 55, 693, 110)
place('newlogo3_glow_bigfish.tga', 400, 155, 800, 400, tint=(255,0,0), alpha=0.8, additive=True)
text = to_rgba(rgb, cover)
reset()
place('warblade_logo_bird_flare.tga', ax, ay + 5, 460, 460, tint=(255,0,0), alpha=0.8, additive=True)
for wx, ang in ((18 - 34, 50.0), (-18 + 34, 310.0)):
    place('warblade_logo_sword_glow.tga', ax + wx, ay + 5, 574, 574, ang, tint=(255,64,0), alpha=0.8)
    place('warblade_logo_sword.tga', ax + wx, ay + 5, 460, 460, ang)
place('warblade_logo_bird.tga', ax, ay, 360, 360)
place('warblade_logo_fightershadow.tga', ax + 15, ay - 50 + 15, 168, 168, alpha=0x8c / 255)
place('warblade_logo_fightershadow.tga', ax + 8, ay - 50 + 8, 150, 150, alpha=200 / 255)
place('warblade_logo_fighter.tga', ax, ay - 50, 168, 168)

eagle = to_rgba(rgb, cover)

# The full emblem (as on the title screen), for reference and the icon.
full = Image.new('RGBA', (800, 700), (0, 0, 0, 0))
full.alpha_composite(eagle, ((800 - eagle.width) // 2, 230))
full.alpha_composite(text, ((800 - text.width) // 2, 40))
full = full.crop(full.getbbox()); full.save(out + '/emblem_full.png')
eagle.save(out + '/eagle.png')

# Banner 256x128: the logo nearly full width at the top, the eagle under it. The eagle's heads
# sit just below the letters (EAGLE_DROP: how far below its first, tucked-in position).
TEXT_Y, EAGLE_DROP = -2, 8
ban = Image.new('RGBA', (256, 128), (0, 0, 0, 0))
t = text.copy(); t = t.resize((250, round(text.height * 250 / text.width)), Image.LANCZOS)
top_gap = t.height - 12 + TEXT_Y + EAGLE_DROP
e = eagle.copy(); eh = 128 - top_gap; e = e.resize((round(eagle.width * eh / eagle.height), eh), Image.LANCZOS)
ban.alpha_composite(e, ((256 - e.width) // 2, 128 - e.height))
layer = Image.new('RGBA', (256, 128), (0, 0, 0, 0))
layer.paste(t, ((256 - t.width) // 2, TEXT_Y), t)
ban = Image.alpha_composite(ban, layer)
ban.save(out + '/banner.png')
