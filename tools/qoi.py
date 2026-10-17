"""QOI encoder (qoiformat.org): lossless, simple, ~4-5x smaller than raw on the
baked wallpapers. Emuru reads it with ui_image_read (user/ui/image.c)."""
import struct
def encode(px, w, h, channels=4):
    out = bytearray(b"qoif" + struct.pack(">IIBB", w, h, channels, 0))
    index = [(0,0,0,0)] * 64
    prev = (0, 0, 0, 255)
    run = 0
    n = w * h
    mv = memoryview(px)
    for i in range(n):
        o = i * 4
        p = (mv[o], mv[o+1], mv[o+2], mv[o+3])
        if p == prev:
            run += 1
            if run == 62 or i == n - 1:
                out.append(0xc0 | (run - 1)); run = 0
            continue
        if run:
            out.append(0xc0 | (run - 1)); run = 0
        h_ = (p[0]*3 + p[1]*5 + p[2]*7 + p[3]*11) % 64
        if index[h_] == p:
            out.append(h_)
        else:
            index[h_] = p
            if p[3] == prev[3]:
                dr = (p[0]-prev[0]+128) % 256 - 128
                dg = (p[1]-prev[1]+128) % 256 - 128
                db = (p[2]-prev[2]+128) % 256 - 128
                dr_dg = dr - dg; db_dg = db - dg
                if -2 <= dr <= 1 and -2 <= dg <= 1 and -2 <= db <= 1:
                    out.append(0x40 | (dr+2) << 4 | (dg+2) << 2 | (db+2))
                elif -32 <= dg <= 31 and -8 <= dr_dg <= 7 and -8 <= db_dg <= 7:
                    out.append(0x80 | (dg+32)); out.append((dr_dg+8) << 4 | (db_dg+8))
                else:
                    out += bytes((0xfe, p[0], p[1], p[2]))
            else:
                out += bytes((0xff, p[0], p[1], p[2], p[3]))
        prev = p
    out += b"\x00" * 7 + b"\x01"
    return bytes(out)


def encode_bgra(bgra_bytes, w, h):
    """Encodes BGRA8 pixels (Emuru's in-memory order) as an RGBA QOI file."""
    px = bytearray(bgra_bytes)
    px[0::4], px[2::4] = px[2::4], px[0::4]
    return encode(bytes(px), w, h)
