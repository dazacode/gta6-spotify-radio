"""Draws docs/images/social.png (1280x640, GitHub's social preview) from the in-game wheel screenshot
(docs/images/ingame-wheel.png) and the offline panel render (docs/images/player.png). Neither is retouched.
Needs Pillow and Windows' Segoe UI: python -I tools/make_social.py"""
import os

from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
IMAGES = os.path.join(ROOT, 'docs', 'images')
FONTS = os.path.join(os.environ.get('WINDIR', 'C:/Windows'), 'Fonts')
W, H = 1280, 640
BG, FG, MUTED, BORDER = (9, 9, 11), (250, 250, 250), (161, 161, 170), (39, 39, 42)


def font(name, size):
    return ImageFont.truetype(os.path.join(FONTS, name), size)


def rounded_mask(size, radius):
    m = Image.new('L', size, 0)
    ImageDraw.Draw(m).rounded_rectangle((0, 0, size[0] - 1, size[1] - 1), radius, fill=255)
    return m


def main():
    img = Image.new('RGB', (W, H), BG)
    d = ImageDraw.Draw(img)

    # Right column: the real wheel (in-game screenshot, cropped, not edited) over the panel (offline render).
    col_x, col_w = 600, 624
    small = font('segoeui.ttf', 16)

    def card(im, top, label):
        x = col_x + (col_w - im.width) // 2
        shadow = Image.new('L', (W, H), 0)
        ImageDraw.Draw(shadow).rounded_rectangle((x, top + 8, x + im.width, top + im.height + 8), 14, fill=150)
        img.paste((0, 0, 0), (0, 0), shadow.filter(ImageFilter.GaussianBlur(14)))
        img.paste(im, (x, top), rounded_mask(im.size, 14))
        d.rounded_rectangle((x, top, x + im.width - 1, top + im.height - 1), 14, outline=BORDER, width=2)
        d.text((x + 2, top + im.height + 8), label, font=small, fill=(113, 113, 122))

    wheel = Image.open(os.path.join(IMAGES, 'ingame-wheel.png')).convert('RGB').crop((40, 20, 1040, 245))
    wheel = wheel.resize((col_w, round(wheel.height * col_w / wheel.width)), Image.LANCZOS)
    panel = Image.open(os.path.join(IMAGES, 'player.png')).convert('RGB').crop((735, 305, 1185, 630))
    ph = 300
    panel = panel.resize((round(panel.width * ph / panel.height), ph), Image.LANCZOS)
    top = (H - (wheel.height + 46 + ph + 26)) // 2
    card(wheel, top, 'In game: the Spotify station on the radio wheel')
    card(panel, top + wheel.height + 46, 'Now Playing panel (offline render of the mod\'s drawing code)')

    # The text.
    left = 72
    tile = Image.open(os.path.join(ROOT, 'assets', 'spotify_tile.png')).convert('RGB').resize((44, 44), Image.LANCZOS)
    img.paste(tile, (left, 150), rounded_mask(tile.size, 10))
    d.text((left + 60, 172), 'GTA VI mod  ·  ScriptHook VI', font=font('seguisb.ttf', 22), fill=MUTED, anchor='lm')
    title = font('segoeuib.ttf', 60)
    d.text((left, 228), 'Spotify Radio', font=title, fill=FG)
    d.text((left, 300), 'for GTA 6', font=title, fill=FG)
    sub = font('segoeui.ttf', 26)
    d.text((left, 400), 'A real Spotify station', font=sub, fill=MUTED)
    d.text((left, 436), 'on the radio wheel', font=sub, fill=MUTED)
    d.text((left, 540), 'github.com/dazacode/gta6-spotify-radio', font=font('segoeui.ttf', 20), fill=(113, 113, 122))

    out = os.path.join(IMAGES, 'social.png')
    img.save(out, optimize=True)
    print(out, img.size)


if __name__ == '__main__':
    main()
