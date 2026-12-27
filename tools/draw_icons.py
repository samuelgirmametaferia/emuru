"""Emuru's own line icons, for hosts without the Material Symbols font.

Each is drawn on a 24-unit grid with one stroke weight, at the same
codepoint the font would use, so nothing above the atlas knows the difference.
"""
import math

from PIL import Image, ImageDraw

STROKE = 1.8


class Pen:
    def __init__(self, size):
        self.k = size / 24.0
        self.image = Image.new("L", (size, size), 0)
        self.d = ImageDraw.Draw(self.image)

    def line(self, *pts, w=STROKE, close=False, ink=255):
        pts = [(x * self.k, y * self.k) for x, y in pts]
        if close:
            pts.append(pts[0])
        r = w * self.k / 2
        self.d.line(pts, fill=ink, width=max(1, round(w * self.k)), joint="curve")
        for x, y in pts:
            self.d.ellipse((x - r, y - r, x + r, y + r), fill=ink)

    def poly(self, *pts, ink=255):
        self.d.polygon([(x * self.k, y * self.k) for x, y in pts], fill=ink)

    def box(self, x, y, w, h, r=1.5, fill=False):
        k, s = self.k, STROKE / 2
        if fill:
            self.d.rounded_rectangle((x * k, y * k, (x + w) * k, (y + h) * k), r * k, fill=255)
        else:
            self.d.rounded_rectangle(((x - s) * k, (y - s) * k, (x + w + s) * k, (y + h + s) * k), (r + s) * k,
                                     outline=255, width=round(STROKE * k))

    def ring(self, x, y, r, w=STROKE, ink=255):
        k, R = self.k, r + w / 2
        self.d.ellipse(((x - R) * k, (y - R) * k, (x + R) * k, (y + R) * k), outline=ink, width=round(w * k))

    def dot(self, x, y, r, ink=255):
        k = self.k
        self.d.ellipse(((x - r) * k, (y - r) * k, (x + r) * k, (y + r) * k), fill=ink)

    def arc(self, x, y, r, a0, a1, w=STROKE):
        n = 40
        self.line(*[(x + r * math.cos(math.radians(a0 + (a1 - a0) * i / n)),
                     y + r * math.sin(math.radians(a0 + (a1 - a0) * i / n))) for i in range(n + 1)], w=w)


def folder(p):
    p.line((3, 6), (9, 6), (11, 8.5), (21, 8.5), (21, 19), (3, 19), close=True)


def folder_open(p):
    p.line((3, 18.5), (3, 5.5), (9, 5.5), (11, 8), (19, 8), (19, 10.5))
    p.line((3, 18.5), (6.5, 10.5), (22, 10.5), (19, 18.5), close=True)


def document(p):
    p.line((6, 3), (14, 3), (19, 8), (19, 21), (6, 21), close=True)
    p.line((14, 3), (14, 8), (19, 8))
    p.line((9, 13), (16, 13))
    p.line((9, 17), (16, 17))


def terminal(p):
    p.box(3, 4.5, 18, 15)
    p.line((7, 9), (10, 12), (7, 15))
    p.line((12.5, 15.5), (17, 15.5))


def note(p):
    p.line((3.5, 6), (14, 6))
    p.line((3.5, 10.5), (11, 10.5))
    p.line((3.5, 15), (8, 15))
    p.line((19, 9.5), (21.5, 12), (14, 19.5), (11, 20), (11.5, 17), close=True)


def calculator(p):
    p.box(5, 3, 14, 18)
    p.box(8, 6, 8, 3, 0.3, True)
    for y in (13, 17):
        for x in (8.5, 12, 15.5):
            p.dot(x, y, 1.25)


def cube(p):
    p.line((12, 2.5), (20.5, 7.2), (20.5, 16.8), (12, 21.5), (3.5, 16.8), (3.5, 7.2), close=True)
    p.line((3.5, 7.2), (12, 12), (20.5, 7.2))
    p.line((12, 12), (12, 21.5))


def play_circle(p):
    p.ring(12, 12, 9)
    p.poly((9.8, 7.8), (16.6, 12), (9.8, 16.2))


def movie(p):
    p.box(3.5, 9, 17, 11)
    p.line((3.5, 9), (20, 5), (19.2, 2.8), (3, 6.8), close=True)


def settings(p):
    for i in range(8):
        a = i * math.pi / 4
        p.line((12 + 6 * math.cos(a), 12 + 6 * math.sin(a)), (12 + 8.8 * math.cos(a), 12 + 8.8 * math.sin(a)), w=3.2)
    p.ring(12, 12, 5.8, 2.4)
    p.ring(12, 12, 1.6)


def monitoring(p):
    p.line((3.5, 3.5), (3.5, 20.5), (20.5, 20.5))
    p.line((6.5, 16), (10.5, 10.5), (14, 13.5), (20, 5.5))


def school(p):
    p.line((12, 4), (22, 9), (12, 14), (2, 9), close=True)
    p.line((6, 11.5), (6, 17), (12, 20), (18, 17), (18, 11.5))
    p.line((22, 9), (22, 15))


def search(p):
    p.ring(10.5, 10.5, 6)
    p.line((15, 15), (20.5, 20.5), w=2.4)


def wifi(p):
    for r in (4.5, 9, 13.5):
        p.arc(12, 19, r, 225, 315)
    p.dot(12, 19, 1.4)


def volume(p):
    p.poly((3, 9), (7, 9), (12.5, 4), (12.5, 20), (7, 15), (3, 15))
    p.arc(12, 12, 4, -50, 50)
    p.arc(12, 12, 8, -50, 50)


def battery(p):
    p.box(7, 5, 10, 16)
    p.box(10, 2.5, 4, 2, 0.3, True)
    p.box(9, 11, 6, 8, 0.3, True)


def minimize(p):
    p.line((6, 18), (18, 18))


def maximize(p):
    p.box(5.5, 5.5, 13, 13, 0.5)


def close(p):
    p.line((6, 6), (18, 18), w=2)
    p.line((18, 6), (6, 18), w=2)


def restore(p):
    p.box(4, 8, 12, 12, 0.5)
    p.line((8, 8), (8, 4), (20, 4), (20, 16), (16, 16))


def grid(p):
    for x in (4, 14):
        for y in (4, 14):
            p.box(x, y, 6, 6, 1)


def power(p):
    p.arc(12, 13, 8, -55, 235)
    p.line((12, 2.5), (12, 11))


def person(p):
    p.ring(12, 8, 4)
    p.arc(12, 22, 8, 200, 340)


def home(p):
    p.line((3, 11.5), (12, 3.5), (21, 11.5))
    p.line((6, 10), (6, 20.5), (18, 20.5), (18, 10))


def back(p):
    p.line((20, 12), (5, 12))
    p.line((11, 6), (5, 12), (11, 18))


def forward(p):
    p.line((4, 12), (19, 12))
    p.line((13, 6), (19, 12), (13, 18))


def up(p):
    p.line((12, 20), (12, 5))
    p.line((6, 11), (12, 5), (18, 11))


def chevron_right(p):
    p.line((9.5, 6), (15.5, 12), (9.5, 18))


def chevron_up(p):
    p.line((6, 14.5), (12, 8.5), (18, 14.5))


def expand(p):
    p.line((6, 9.5), (12, 15.5), (18, 9.5))


def notifications(p):
    p.arc(12, 10, 6, 180, 360)
    p.line((6, 10), (6, 15), (4, 18), (20, 18), (18, 15), (18, 10))
    p.line((10.5, 21), (13.5, 21))
    p.line((12, 2.5), (12, 4))


def chat(p):
    p.line((3.5, 4), (20.5, 4), (20.5, 16.5), (8, 16.5), (3.5, 21), close=True)


def image(p):
    p.box(3.5, 4.5, 17, 15)
    p.dot(9, 9.5, 1.8)
    p.line((5, 18), (10, 13), (13, 15.5), (16, 11.5), (20, 16.5))


def music(p):
    p.dot(8, 18, 3)
    p.line((10.5, 18), (10.5, 4), (18, 6.5), (18, 9), (10.5, 6.5))


def desktop(p):
    p.box(3, 4, 18, 12.5)
    p.line((12, 17), (12, 20))
    p.line((8, 20.5), (16, 20.5))


def apps(p):
    for x in (5, 12, 19):
        for y in (5, 12, 19):
            p.box(x - 1.8, y - 1.8, 3.6, 3.6, 0.8, True)


def info(p):
    p.ring(12, 12, 9)
    p.line((12, 11), (12, 16.5), w=2.2)
    p.dot(12, 7.5, 1.4)


def memory(p):
    p.box(6.5, 6.5, 11, 11)
    p.box(10, 10, 4, 4, 0.3, True)
    for t in (9, 12, 15):
        p.line((t, 2.5), (t, 5))
        p.line((t, 19), (t, 21.5))
        p.line((2.5, t), (5, t))
        p.line((19, t), (21.5, t))


def speed(p):
    p.arc(12, 15, 9, 180, 360)
    p.line((3, 18.5), (21, 18.5))
    p.line((12, 15), (16.5, 10), w=2.2)
    p.dot(12, 15, 1.8)


def save(p):
    p.line((4, 4), (17, 4), (20, 7), (20, 20), (4, 20), close=True)
    p.box(8, 4, 7, 4, 0.3)
    p.ring(12, 14.5, 2.5)


def add(p):
    p.line((12, 5), (12, 19), w=2)
    p.line((5, 12), (19, 12), w=2)


def refresh(p):
    p.arc(12, 12, 7.5, -20, 290)
    p.poly((14.2, 2), (19.5, 6), (13.6, 8.4))


def delete(p):
    p.line((4, 6.5), (20, 6.5))
    p.line((9, 6.5), (9.5, 3.5), (14.5, 3.5), (15, 6.5))
    p.line((6, 6.5), (7, 20.5), (17, 20.5), (18, 6.5))
    p.line((10, 10.5), (10.3, 16.5))
    p.line((14, 10.5), (13.7, 16.5))


def copy(p):
    p.box(9, 8, 10, 13)
    p.line((5, 16), (5, 3), (15, 3))


def lock(p):
    p.box(5, 10.5, 14, 10.5)
    p.arc(12, 8, 4.2, 180, 360)
    p.line((7.8, 8), (7.8, 10.5))
    p.line((16.2, 8), (16.2, 10.5))
    p.dot(12, 15.7, 1.8)


def language(p):
    p.ring(12, 12, 9)
    p.line((3, 12), (21, 12))
    for s in (-1, 1):
        p.line(*[(12 + s * 4.2 * math.cos(math.radians(a)), 12 + 9 * math.sin(math.radians(a))) for a in range(-90, 91, 10)])


def storage(p):
    for y in (4, 10.2, 16.4):
        p.box(3.5, y, 17, 4, 1)
        p.dot(7, y + 2, 1.1)


def board(p):
    p.box(4, 4, 16, 16)
    p.box(8, 8, 5, 5, 0.3)
    p.line((16, 8), (16, 16), (8, 16))


def games(p):
    p.box(2.5, 7, 19, 11, 5)
    p.line((8, 10), (8, 15), w=1.9)
    p.line((5.5, 12.5), (10.5, 12.5), w=1.9)
    p.dot(15, 14, 1.4)
    p.dot(18, 11, 1.4)


def palette(p):
    p.arc(12, 12, 9, 40, 360)
    p.line((21, 12), (19, 14.5), (14.5, 14), (13, 16.5), (16, 19), (18.9, 17.8))
    for x, y in ((7.5, 12), (9.5, 7.5), (14.5, 7.2), (17.3, 10.5)):
        p.dot(x, y, 1.4)


def brush(p):
    p.line((20.5, 3.5), (11, 13), w=2.4)
    p.poly((9, 12.5), (11.8, 15.2), (9.5, 19.5), (3, 21), (5.5, 17.5), (5.8, 14.5))


def photos(p):
    p.box(7, 3, 14, 14)
    p.line((3, 7), (3, 21), (17, 21))
    p.poly((8.5, 14.5), (12, 10), (14.5, 12.5), (16.5, 10.5), (19.5, 14.5))


def schedule(p):
    p.ring(12, 12, 9)
    p.line((12, 6.5), (12, 12), (16, 14.5))


def calendar(p):
    p.box(4, 5.5, 16, 15)
    p.line((4, 10), (20, 10))
    p.line((8, 2.8), (8, 7))
    p.line((16, 2.8), (16, 7))
    for x in (8, 12, 16):
        p.dot(x, 14, 1.2)
    p.dot(8, 17.5, 1.2)


def videocam(p):
    p.box(3, 7, 12, 10)
    p.line((15, 12), (21, 7.5), (21, 16.5), close=True)


def pause(p):
    p.box(6.5, 5, 3.5, 14, 0.8, True)
    p.box(14, 5, 3.5, 14, 0.8, True)


def play(p):
    p.poly((7.5, 4.5), (19.5, 12), (7.5, 19.5))


def next_(p):
    p.poly((5, 5.5), (15, 12), (5, 18.5))
    p.box(16.5, 5.5, 2.5, 13, 0.5, True)


def previous(p):
    p.poly((19, 5.5), (9, 12), (19, 18.5))
    p.box(5, 5.5, 2.5, 13, 0.5, True)


def check(p):
    p.line((4.5, 12.5), (9.5, 17.5), (19.5, 6.5), w=2.2)


ICONS = {
    0xe2c7: folder, 0xe2c8: folder_open, 0xe873: document, 0xeb8e: terminal, 0xe745: note, 0xea5f: calculator,
    0xf720: cube, 0xe9fe: cube, 0xe038: play_circle, 0xe02c: movie, 0xe8b8: settings, 0xf190: monitoring,
    0xe80c: school, 0xe8b6: search, 0xe63e: wifi, 0xe050: volume, 0xe1a4: battery, 0xe931: minimize,
    0xe3c1: maximize, 0xe14c: close, 0xe3e0: restore, 0xe9b0: grid, 0xe8ac: power, 0xe7fd: person, 0xe88a: home,
    0xe5c4: back, 0xe5c8: forward, 0xe5d8: up, 0xe409: chevron_right, 0xe316: chevron_up, 0xe7f4: notifications,
    0xe0b7: chat, 0xe251: image, 0xe3a1: music, 0xe30c: desktop, 0xe5c3: apps, 0xe88e: info, 0xe322: memory,
    0xe9e4: speed, 0xe161: save, 0xe145: add, 0xe5d5: refresh, 0xe872: delete, 0xe14d: copy, 0xe88d: lock,
    0xe894: language, 0xe1db: storage, 0xe30d: board, 0xea28: games, 0xe3b7: palette, 0xe3ae: brush,
    0xe413: photos, 0xe192: schedule, 0xebcc: calendar, 0xe04b: videocam, 0xe034: pause, 0xe037: play,
    0xe044: next_, 0xe045: previous, 0xe5ca: check, 0xe5cf: expand,
}


def mask(codepoint, size):
    pen = Pen(size)
    ICONS[codepoint](pen)
    return pen.image
