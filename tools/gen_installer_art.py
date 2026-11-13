"""Installer art from installer/art/logo.jpg: side panel (welcome/finish), small corner image, at several DPIs.
usage: python -I tools/gen_installer_art.py"""
from pathlib import Path
from PIL import Image, ImageFilter, ImageEnhance, ImageDraw

ART = Path(__file__).resolve().parent.parent / "installer" / "art"
BG = (14, 15, 22)  # = WizardBackColor #0e0f16
logo = Image.open(ART / "logo.jpg").convert("RGB")
bb = logo.convert("L").point(lambda v: 255 if v > 24 else 0).getbbox()
logo = logo.crop(bb)


def side(w, h):
    # Backdrop: the logo blown up, blurred and darkened (embers), then the logo itself, then a fade to BG at the bottom.
    back = logo.resize((int(h * logo.width / logo.height), h), Image.LANCZOS)
    back = back.crop(((back.width - w) // 2, 0, (back.width - w) // 2 + w, h)).filter(ImageFilter.GaussianBlur(w / 10))
    back = ImageEnhance.Brightness(back).enhance(0.45)
    lw = int(w * 0.92)
    l = logo.resize((lw, int(lw * logo.height / logo.width)), Image.LANCZOS)
    mask = l.convert("L").point(lambda v: min(255, v * 4))
    back.paste(l, ((w - lw) // 2, int(h * 0.30)), mask)
    fade = Image.new("L", (1, h))
    for y in range(h):
        t = max(0.0, (y / h - 0.62) / 0.38)
        fade.putpixel((0, y), int(255 * t))
    back = Image.composite(Image.new("RGB", (w, h), BG), back, fade.resize((w, h)))
    return back


def small(n):
    sq = max(logo.size)
    canvas = Image.new("RGB", (sq, sq), BG)
    canvas.paste(logo, ((sq - logo.width) // 2, (sq - logo.height) // 2))
    return canvas.resize((n, n), Image.LANCZOS)


for scale, (w, h) in zip((100, 125, 150, 200), ((164, 314), (205, 392), (246, 471), (328, 628))):
    side(w, h).save(ART / f"side_{scale}.png")
for scale, n in zip((100, 125, 150, 200), (55, 69, 83, 110)):
    small(n).save(ART / f"small_{scale}.png")
# (No WizardBackImageFile: with the dark style Inno 6.7 drew it see-through with white specks on inner pages.)
print("ok")
