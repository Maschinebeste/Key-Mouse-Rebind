from PIL import Image, ImageDraw

def make(color, path):
    S = 512
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([16, 16, S - 16, S - 16], radius=110, fill=color)
    # keycap
    d.rounded_rectangle([96, 120, S - 96, S - 120], radius=48, fill=(255, 255, 255, 255))
    c = color
    # two arrows (swap)
    w = 26
    d.line([(150, 210), (350, 210)], fill=c, width=w)
    d.polygon([(330, 170), (380, 210), (330, 250)], fill=c)
    d.line([(162, 302), (362, 302)], fill=c, width=w)
    d.polygon([(182, 262), (132, 302), (182, 342)], fill=c)
    sizes = [(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (256, 256)]
    img.save(path, sizes=sizes)

make((46, 158, 91, 255), "icon_on.ico")
make((120, 128, 138, 255), "icon_off.ico")
