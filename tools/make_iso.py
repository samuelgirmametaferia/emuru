#!/usr/bin/env python3
"""Writes one bootable image that works both as a disc and as a USB stick.

    tools/make_iso.py --esp FAT_IMAGE --output emuru.iso [--readme FILE]

A UEFI firmware finds the same FAT file system three ways: through the El
Torito catalog when the image is a disc, and through the GPT (or its
protective MBR) when it has been written to a USB stick. Only the standard
library is needed.
"""
import argparse
import binascii
import pathlib
import struct
import time
import uuid

SECTOR = 2048
BLOCK = 512
ESP_SECTOR = 512                 # 1 MiB in, the usual partition alignment
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
VOLUME, BOOT_RECORD, TERMINATOR, PATHS_L, PATHS_M, ROOT, CATALOG, README = range(16, 24)


def both16(n):
    return struct.pack("<H", n) + struct.pack(">H", n)


def both32(n):
    return struct.pack("<I", n) + struct.pack(">I", n)


def record(name, sector, size, when, directory=False):
    stamp = bytes([when.tm_year - 1900, when.tm_mon, when.tm_mday, when.tm_hour, when.tm_min, when.tm_sec, 0])
    body = (b"\0" + both32(sector) + both32(size) + stamp + bytes([2 if directory else 0, 0, 0])
            + both16(1) + bytes([len(name)]) + name)
    if len(body) % 2 == 0:
        body += b"\0"
    return bytes([len(body) + 1]) + body


def volume(sectors, when):
    root = record(b"\0", ROOT, SECTOR, when, True)
    stamp = time.strftime("%Y%m%d%H%M%S00", when).encode() + b"\0"
    out = b"\1CD001\1\0" + b"EMURU".ljust(32) + b"EMURU".ljust(32) + bytes(8) + both32(sectors) + bytes(32)
    out += both16(1) + both16(1) + both16(SECTOR) + both32(10)
    out += struct.pack("<II", PATHS_L, 0) + struct.pack(">II", PATHS_M, 0) + root
    out += b" " * 128 + b"EMURU".ljust(128) + b" " * 128 + b"EMURU MAKE_ISO".ljust(128) + b" " * 111
    out += stamp + stamp + b"0" * 16 + b"\0" + stamp + b"\1\0"
    return out.ljust(SECTOR, b"\0")


def catalog():
    check = bytearray(struct.pack("<BBH24sHBB", 1, 0xEF, 0, b"EMURU", 0, 0x55, 0xAA))
    total = sum(struct.unpack("<16H", check)) & 0xFFFF
    struct.pack_into("<H", check, 28, -total & 0xFFFF)
    # A sector count of zero means "to the end of the disc": the field has 16
    # bits, which is less than the image needs.
    entry = struct.pack("<BBHBBHI", 0x88, 0, 0, 0, 0, 0, ESP_SECTOR)
    return (bytes(check) + entry.ljust(32, b"\0")).ljust(SECTOR, b"\0")


def gpt(blocks, first, last):
    entry = ESP_TYPE.bytes_le + uuid.uuid4().bytes_le + struct.pack("<QQQ", first, last, 0)
    entry += "EMURU".encode("utf-16-le").ljust(72, b"\0")
    entries = entry.ljust(128 * 128, b"\0")
    disk = uuid.uuid4().bytes_le

    def header(own, other, table):
        fields = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, own, other, 34, blocks - 34,
                             disk, table, 128, 128, binascii.crc32(entries))
        return (fields[:16] + struct.pack("<I", binascii.crc32(fields)) + fields[20:]).ljust(BLOCK, b"\0")

    mbr = bytes(446) + struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xEE, b"\xff\xff\xff", 1, min(blocks - 1, 0xFFFFFFFF))
    mbr = mbr.ljust(510, b"\0") + b"\x55\xaa"
    return mbr + header(1, blocks - 1, 2) + entries, entries + header(blocks - 1, 1, blocks - 33)


def build(esp, output, readme):
    esp += bytes(-len(esp) % SECTOR)
    when = time.gmtime()
    sectors = ESP_SECTOR + len(esp) // SECTOR + 9      # room for the second GPT
    blocks = sectors * SECTOR // BLOCK
    first = ESP_SECTOR * SECTOR // BLOCK
    head, tail = gpt(blocks, first, first + len(esp) // BLOCK - 1)

    root = record(b"\0", ROOT, SECTOR, when, True) + record(b"\1", ROOT, SECTOR, when, True)
    root += record(b"BOOT.CAT;1", CATALOG, SECTOR, when) + record(b"README.TXT;1", README, len(readme), when)
    image = bytearray(sectors * SECTOR)

    def put(sector, data):
        image[sector * SECTOR:sector * SECTOR + len(data)] = data

    put(0, head)
    put(VOLUME, volume(sectors, when))
    put(BOOT_RECORD, b"\0CD001\1" + b"EL TORITO SPECIFICATION".ljust(64, b"\0") + struct.pack("<I", CATALOG))
    put(TERMINATOR, b"\xffCD001\1")
    put(PATHS_L, struct.pack("<BBIH", 1, 0, ROOT, 1) + b"\0\0")
    put(PATHS_M, struct.pack(">BBIH", 1, 0, ROOT, 1) + b"\0\0")
    put(ROOT, root)
    put(CATALOG, catalog())
    put(README, readme)
    put(ESP_SECTOR, esp)
    image[-len(tail):] = tail
    output.write_bytes(image)
    return len(image)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--esp", type=pathlib.Path, required=True, help="FAT image holding EFI/BOOT/BOOTX64.EFI")
    parser.add_argument("--output", type=pathlib.Path, required=True)
    parser.add_argument("--readme", type=pathlib.Path, help="text shown to somebody who opens the disc")
    options = parser.parse_args()
    readme = options.readme.read_bytes() if options.readme else b"Emuru: boot this disc on a 64-bit UEFI computer.\r\n"
    if len(readme) > (ESP_SECTOR - README) * SECTOR:
        parser.error("the readme does not fit before the boot partition")
    size = build(options.esp.read_bytes(), options.output, readme)
    print(f"{options.output}: {size / 2**20:.0f} MiB, disc and USB")


if __name__ == "__main__":
    main()
