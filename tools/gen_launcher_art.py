# Original procedural launcher art (no characters, logos or third-party images): deep space,
# nebula, stars, glowing orbit rings around a core, glass shards, sparks, light rails and a
# "PROJECT NEXUS" wordmark. Fixed seed, so the output is reproducible.
# usage: py tools/gen_launcher_art.py <out.jpg> [width height]
import math
import random
import sys
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

out = sys.argv[1]
W, H = (int(sys.argv[2]), int(sys.argv[3])) if len(sys.argv) > 3 else (1342, 2010)
rnd = random.Random(7)
FONT = "C:/Windows/Fonts/seguibl.ttf"


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def screen(base, layer):
    return ImageChops.screen(base, layer)


# 1. vertical gradient
img = Image.new("RGB", (W, H))
d = ImageDraw.Draw(img)
stops = [(0.0, (5, 8, 26)), (0.35, (22, 14, 58)), (0.7, (14, 10, 44)), (1.0, (6, 4, 18))]
for y in range(H):
    t = y / (H - 1)
    for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
        if t0 <= t <= t1:
            d.line([(0, y), (W, y)], fill=lerp(c0, c1, (t - t0) / (t1 - t0)))
            break

# 2. nebula: large soft colour clouds at quarter resolution, blurred and screened on
q = Image.new("RGB", (W // 4, H // 4))
qd = ImageDraw.Draw(q)
palette = [(90, 40, 170), (40, 70, 190), (170, 40, 140), (30, 120, 200), (120, 30, 90)]
for _ in range(38):
    cx, cy = rnd.uniform(-0.1, 1.1) * q.width, rnd.uniform(-0.05, 1.05) * q.height
    rx, ry = rnd.uniform(30, 120), rnd.uniform(20, 90)
    c = rnd.choice(palette)
    k = rnd.uniform(0.25, 0.7)
    qd.ellipse([cx - rx, cy - ry, cx + rx, cy + ry], fill=tuple(int(v * k) for v in c))
q = q.filter(ImageFilter.GaussianBlur(28))
# finer wisps
w = Image.new("RGB", q.size)
wd = ImageDraw.Draw(w)
for _ in range(160):
    cx, cy = rnd.uniform(0, q.width), rnd.uniform(0, q.height)
    r = rnd.uniform(3, 14)
    c = rnd.choice(palette)
    wd.ellipse([cx - r * 2, cy - r, cx + r * 2, cy + r], fill=tuple(int(v * 0.35) for v in c))
w = w.filter(ImageFilter.GaussianBlur(6))
img = screen(img, screen(q, w).resize((W, H), Image.BICUBIC))

# 3. stars
stars = Image.new("RGB", (W, H))
sd = ImageDraw.Draw(stars)
for _ in range(2600):
    x, y = rnd.uniform(0, W), rnd.uniform(0, H)
    b = int(rnd.uniform(60, 200) * (rnd.random() ** 1.5) + 40)
    tint = rnd.choice([(1, 1, 1), (0.8, 0.9, 1), (1, 0.85, 0.95)])
    sd.point((x, y), fill=tuple(int(b * t) for t in tint))
glow = Image.new("RGB", (W, H))
gd = ImageDraw.Draw(glow)
for _ in range(70):
    x, y = rnd.uniform(0, W), rnd.uniform(0, H)
    r = rnd.uniform(1.5, 3.5)
    gd.ellipse([x - r, y - r, x + r, y + r], fill=(230, 235, 255))
img = screen(img, screen(stars, screen(glow, glow.filter(ImageFilter.GaussianBlur(5)))))

# 4. core + orbit rings (centre ~40% down)
cx, cy = W * 0.5, H * 0.40
core = Image.new("RGB", (W, H))
cd = ImageDraw.Draw(core)
for i in range(60, 0, -1):
    r = i * W * 0.0062
    t = i / 60
    cd.ellipse([cx - r, cy - r, cx + r, cy + r], fill=lerp((255, 255, 255), (40, 60, 160), t ** 0.6) if t < 0.95 else (20, 20, 60))
core = core.filter(ImageFilter.GaussianBlur(40))
img = screen(img, core)


def ring(rx, ry, angle, color, width):
    layer = Image.new("RGB", (W * 2, H * 2))
    ld = ImageDraw.Draw(layer)
    ox, oy = W, H
    ld.ellipse([ox - rx, oy - ry, ox + rx, oy + ry], outline=color, width=width)
    layer = layer.rotate(angle, resample=Image.BICUBIC, center=(ox, oy))
    layer = layer.crop((ox - cx, oy - cy, ox - cx + W, oy - cy + H))
    return screen(layer.filter(ImageFilter.GaussianBlur(14)), screen(layer.filter(ImageFilter.GaussianBlur(3)), layer))


for rx, ry, ang, col, wd_ in [(W * 0.46, W * 0.13, -14, (255, 190, 70), 7), (W * 0.40, W * 0.10, 22, (90, 200, 255), 6),
                              (W * 0.52, W * 0.17, 4, (230, 90, 200), 4)]:
    img = screen(img, ring(rx, ry, ang, col, wd_))

# 5. light rails (diagonal glowing platforms, lower half)
rails = Image.new("RGB", (W, H))
rd = ImageDraw.Draw(rails)
for (x0, y0, x1, y1, col, wdt) in [(-80, H * 0.86, W + 80, H * 0.70, (60, 170, 255), 16), (-80, H * 0.93, W * 0.7, H * 0.80, (150, 80, 255), 9),
                                    (W * 0.25, H * 1.02, W + 80, H * 0.83, (255, 110, 170), 6)]:
    rd.line([(x0, y0), (x1, y1)], fill=col, width=wdt)
img = screen(img, screen(rails.filter(ImageFilter.GaussianBlur(22)), screen(rails.filter(ImageFilter.GaussianBlur(4)), rails)))

# 6. glass shards
shards = Image.new("RGBA", (W, H), (0, 0, 0, 0))
shd = ImageDraw.Draw(shards)
for _ in range(46):
    side = rnd.random()
    x = rnd.uniform(0, W * 0.22) if side < 0.5 else rnd.uniform(W * 0.78, W)
    y = rnd.uniform(H * 0.05, H * 0.98)
    s = rnd.uniform(14, 70)
    pts = [(x + math.cos(a) * s * rnd.uniform(0.4, 1.0), y + math.sin(a) * s * rnd.uniform(0.4, 1.0))
           for a in sorted(rnd.uniform(0, 2 * math.pi) for _ in range(rnd.choice([3, 4])))]
    shd.polygon(pts, fill=(170, 210, 255, rnd.randint(25, 70)), outline=(235, 245, 255, 210))
img = Image.alpha_composite(img.convert("RGBA"), shards).convert("RGB")

# 7. sparks (warm, bottom right)
sp = Image.new("RGB", (W, H))
spd = ImageDraw.Draw(sp)
for _ in range(420):
    x = rnd.uniform(W * 0.35, W)
    y = rnd.uniform(H * 0.72, H)
    r = rnd.uniform(0.8, 2.6)
    spd.ellipse([x - r, y - r, x + r, y + r], fill=rnd.choice([(255, 150, 60), (255, 200, 90), (255, 90, 40)]))
fire = Image.new("RGB", (W, H))
fd = ImageDraw.Draw(fire)
fd.ellipse([W * 0.75, H * 0.88, W * 1.25, H * 1.12], fill=(200, 70, 20))
img = screen(img, screen(fire.filter(ImageFilter.GaussianBlur(70)), screen(sp.filter(ImageFilter.GaussianBlur(3)), sp)))

# 8. wordmark: slanted, gradient-filled, with a coloured glow
def wordmark(text, size, y, top, bottom, glowc):
    font = ImageFont.truetype(FONT, size)
    tw, th = font.getbbox(text)[2], font.getbbox(text)[3]
    pad = 60
    mask = Image.new("L", (tw + pad * 2, th + pad * 2))
    ImageDraw.Draw(mask).text((pad, pad), text, font=font, fill=255)
    shear = 0.18
    mask = mask.transform(mask.size, Image.AFFINE, (1, shear, -shear * mask.height * 0.5, 0, 1, 0), resample=Image.BICUBIC)
    grad = Image.new("RGB", mask.size)
    gdd = ImageDraw.Draw(grad)
    for yy in range(mask.height):
        gdd.line([(0, yy), (mask.width, yy)], fill=lerp(top, bottom, min(1, max(0, (yy - pad) / max(1, th)))))
    x = int((W - mask.width) / 2)
    gl = Image.new("RGB", mask.size, glowc)
    global img
    blur = mask.filter(ImageFilter.GaussianBlur(18))
    img.paste(gl, (x, y), blur.point(lambda v: int(v * 0.85)))
    outline = mask.filter(ImageFilter.MaxFilter(9))
    img.paste((10, 10, 30), (x, y), outline)
    img.paste(grad, (x, y), mask)


wordmark("PROJECT", int(W * 0.165), int(H * 0.30), (255, 255, 255), (170, 190, 230), (90, 140, 255))
wordmark("NEXUS", int(W * 0.235), int(H * 0.40), (255, 235, 250), (230, 60, 140), (230, 60, 200))

img = img.filter(ImageFilter.UnsharpMask(radius=1.2, percent=40, threshold=2))
img.save(out, quality=93)
print(out, img.size)
