#!/usr/bin/env python3
"""Build deterministic Emuru packages and GPT system disks.

The kernel never compiles application or asset bytes into its Rust sources.
This tool turns a declarative manifest into a checked package carried by the
boot medium, and constructs the persistent GPT disk consumed by the NVMe path.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import subprocess
import struct
import uuid
import zlib

import numpy as np

PACKAGE_MAGIC = b"EMUPKG01"
PACKAGE_VERSION = 1
PACKAGE_HEADER_SIZE = 64
ENTRY_HEADER = struct.Struct("<HBBIQIIQ")
ENTRY_DIRECTORY = 1
ENTRY_FILE = 2
ENTRY_EXECUTABLE = 1 << 0
ENTRY_SYSTEM_OWNED = 1 << 1

SECTOR_SIZE = 512
GPT_ENTRY_SIZE = 128
GPT_ENTRY_COUNT = 128
GPT_ENTRY_SECTORS = GPT_ENTRY_SIZE * GPT_ENTRY_COUNT // SECTOR_SIZE
EMURU_TYPE_GUID = uuid.UUID("9b56f8e4-3f4c-4f37-9e82-8db7e390a9d1")
IMAGE_SUFFIXES = {".png", ".jpg", ".jpeg", ".webp"}
VIDEO_SUFFIXES = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v"}


def media_sidecar(source: pathlib.Path) -> tuple[str, bytes] | None:
    suffix = source.suffix.lower()
    if suffix in IMAGE_SUFFIXES:
        result = subprocess.run(
            ["ffmpeg", "-v", "error", "-i", str(source), "-frames:v", "1",
             "-vf", "scale='min(1280,iw)':'min(720,ih)':"
                    "force_original_aspect_ratio=decrease",
             "-f", "image2pipe", "-vcodec", "ppm", "-"],
            check=True, stdout=subprocess.PIPE,
        )
        return ".ppm", result.stdout
    if suffix in VIDEO_SUFFIXES:
        # Keep the automatically generated preview inside the firmware boot
        # package budget. Full-resolution/long-form media belongs on a future
        # separately mounted data volume, not the EFI system package.
        width, height, fps = 320, 180, 10
        result = subprocess.run(
            ["ffmpeg", "-v", "error", "-i", str(source), "-t", "10", "-an",
             "-vf", f"scale={width}:{height}:force_original_aspect_ratio=decrease,"
                    f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2:black",
             "-r", str(fps), "-pix_fmt", "rgb565le", "-f", "rawvideo", "-"],
            check=True, stdout=subprocess.PIPE,
        )
        frame_bytes = width * height * 2
        frames = len(result.stdout) // frame_bytes
        if not frames or len(result.stdout) != frames * frame_bytes:
            raise ValueError(f"ffmpeg produced an invalid raw stream for {source}")
        header = struct.pack(
            "<8sHHHHIIII", b"EMURVID1", width, height, fps, 0,
            frames, frame_bytes, 0, 0,
        )
        return ".emv", header + result.stdout
    return None


def _crc32c_table() -> list[int]:
    table = []
    for value in range(256):
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
        table.append(value)
    return table


CRC32C_TABLE = _crc32c_table()


def _crc32c_bytes(crc: int, data: bytes) -> int:
    for byte in data:
        crc = CRC32C_TABLE[(crc ^ byte) & 0xFF] ^ (crc >> 8)
    return crc


def crc32c(data: bytes) -> int:
    """CRC-32C. Large inputs run as many lanes at once, then are joined: the
    CRC is linear, so advancing a lane past the bytes after it is a table
    lookup per byte of state."""
    lanes = 2048
    length = len(data) // lanes
    crc = 0xFFFFFFFF
    if length >= 64:
        table = np.array(CRC32C_TABLE, dtype=np.uint32)
        rows = np.frombuffer(data, dtype=np.uint8, count=lanes * length).reshape(lanes, length).T
        state = np.zeros(lanes, dtype=np.uint32)
        # basis[k]: the state with bit k set, advanced over one lane of zeros.
        basis = np.left_shift(np.uint32(1), np.arange(32, dtype=np.uint32))
        for row in rows:
            state = table[(state ^ row) & 0xFF] ^ (state >> np.uint32(8))
            basis = table[basis & 0xFF] ^ (basis >> np.uint32(8))
        advance = []
        for byte in range(4):
            column = [0] * 256
            for value in range(256):
                for bit in range(8):
                    if value >> bit & 1:
                        column[value] ^= int(basis[byte * 8 + bit])
            advance.append(column)
        for lane in state.tolist():
            crc = (advance[0][crc & 0xFF] ^ advance[1][crc >> 8 & 0xFF] ^ advance[2][crc >> 16 & 0xFF]
                   ^ advance[3][crc >> 24] ^ lane)
        data = data[lanes * length:]
    return _crc32c_bytes(crc, data) ^ 0xFFFFFFFF


def checked_path(raw: str) -> str:
    path = pathlib.PurePosixPath(raw)
    if not raw.startswith("/") or raw == "/" or ".." in path.parts or "." in path.parts:
        raise ValueError(f"invalid object path: {raw!r}")
    encoded = raw.encode("utf-8")
    if len(encoded) > 1024 or b"\x00" in encoded:
        raise ValueError(f"object path is too long or contains NUL: {raw!r}")
    return raw


def package(manifest_path: pathlib.Path, output: pathlib.Path, root: pathlib.Path) -> None:
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("format") != 1 or not isinstance(manifest.get("entries"), list):
        raise ValueError("manifest format must be 1 and entries must be a list")

    entries = list(manifest["entries"])
    data_dir = getattr(package, "data_dir", None)
    if data_dir is not None and data_dir.exists():
        if not data_dir.is_dir():
            raise ValueError(f"data path is not a directory: {data_dir}")
        for source in sorted(data_dir.rglob("*")):
            if source.is_symlink():
                raise ValueError(f"data directory may not contain symlinks: {source}")
            relative = source.relative_to(data_dir).as_posix()
            if not relative or any(part.startswith(".") for part in pathlib.PurePosixPath(relative).parts):
                continue
            object_path = f"/data/{relative}"
            if source.is_dir():
                entries.append({"type": "directory", "path": object_path, "owner": "user"})
            elif source.is_file():
                entries.append({
                    "type": "file", "path": object_path,
                    "source": source.relative_to(root).as_posix(), "owner": "user"
                })
                if getattr(package, "transcode_media", False):
                    generated = media_sidecar(source)
                    if generated is not None:
                        extension, data = generated
                        entries.append({
                            "type": "file", "path": object_path + extension,
                            "data": data, "owner": "user"
                        })

    seen: set[str] = set()
    encoded_entries: list[bytes] = []
    identity = hashlib.sha256()
    identity.update(json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode())
    for item in entries:
        path = checked_path(item["path"])
        if path in seen:
            raise ValueError(f"duplicate object path: {path}")
        seen.add(path)
        path_bytes = path.encode("utf-8")
        owner_flags = ENTRY_SYSTEM_OWNED if item.get("owner", "system") == "system" else 0
        if item["type"] == "directory":
            kind = ENTRY_DIRECTORY
            data = b""
            mode = 0o755
            flags = owner_flags
        elif item["type"] == "file":
            kind = ENTRY_FILE
            if "data" in item:
                data = item["data"]
            else:
                source = (root / item["source"]).resolve()
                if not source.is_relative_to(root.resolve()):
                    raise ValueError(f"source leaves repository: {source}")
                data = source.read_bytes()
            mode = 0o755 if item.get("executable", False) else 0o644
            flags = owner_flags | (ENTRY_EXECUTABLE if item.get("executable", False) else 0)
        else:
            raise ValueError(f"unsupported entry type for {path}: {item['type']!r}")
        identity.update(path_bytes)
        identity.update(data)
        header = ENTRY_HEADER.pack(
            len(path_bytes), kind, flags, mode, len(data), crc32c(data), 0, 0
        )
        encoded = header + path_bytes + data
        encoded += bytes((-len(encoded)) % 8)
        encoded_entries.append(encoded)

    payload = b"".join(encoded_entries)
    package_id = int.from_bytes(identity.digest()[:8], "little")
    header = bytearray(PACKAGE_HEADER_SIZE)
    struct.pack_into(
        "<8sIIIIQQII",
        header,
        0,
        PACKAGE_MAGIC,
        PACKAGE_VERSION,
        PACKAGE_HEADER_SIZE,
        len(encoded_entries),
        0,
        package_id,
        len(payload),
        crc32c(payload),
        0,
    )
    struct.pack_into("<I", header, 44, crc32c(header))
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(header + payload)
    print(
        f"package {output}: {len(encoded_entries)} objects, "
        f"{len(header) + len(payload)} bytes, id={package_id:016x}"
    )


def guid_bytes(value: uuid.UUID) -> bytes:
    return value.bytes_le


def gpt_header(
    current_lba: int,
    backup_lba: int,
    first_usable: int,
    last_usable: int,
    disk_guid: uuid.UUID,
    entries_lba: int,
    entries_crc: int,
) -> bytes:
    header = bytearray(SECTOR_SIZE)
    struct.pack_into("<8sIIIIQQQQ16sQIII", header, 0,
        b"EFI PART", 0x00010000, 92, 0, 0,
        current_lba, backup_lba, first_usable, last_usable,
        guid_bytes(disk_guid), entries_lba, GPT_ENTRY_COUNT,
        GPT_ENTRY_SIZE, entries_crc)
    struct.pack_into("<I", header, 16, zlib.crc32(header[:92]) & 0xFFFFFFFF)
    return bytes(header)


def disk(output: pathlib.Path, size_mib: int) -> None:
    if size_mib < 64:
        raise ValueError("system disk must be at least 64 MiB")
    size = size_mib * 1024 * 1024
    blocks = size // SECTOR_SIZE
    backup_header_lba = blocks - 1
    backup_entries_lba = backup_header_lba - GPT_ENTRY_SECTORS
    first_usable = 2 + GPT_ENTRY_SECTORS
    last_usable = backup_entries_lba - 1
    partition_first = 2048
    partition_blocks = last_usable + 1 - partition_first
    partition_blocks -= partition_blocks % 8
    partition_last = partition_first + partition_blocks - 1
    if partition_first < first_usable or partition_last > last_usable:
        raise ValueError("disk is too small for aligned Emuru partition")

    disk_guid = uuid.uuid5(uuid.NAMESPACE_URL, f"emuru-system-disk:{size_mib}")
    partition_guid = uuid.uuid5(disk_guid, "objectfs-root")
    entries = bytearray(GPT_ENTRY_SIZE * GPT_ENTRY_COUNT)
    name = "Emuru ObjectFS".encode("utf-16-le")
    entries[0:16] = guid_bytes(EMURU_TYPE_GUID)
    entries[16:32] = guid_bytes(partition_guid)
    struct.pack_into("<QQQ", entries, 32, partition_first, partition_last, 0)
    entries[56:56 + len(name)] = name
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    protective = bytearray(SECTOR_SIZE)
    protective[446 + 4] = 0xEE
    struct.pack_into("<I", protective, 446 + 8, 1)
    struct.pack_into("<I", protective, 446 + 12, min(blocks - 1, 0xFFFFFFFF))
    protective[510:512] = b"\x55\xaa"
    primary = gpt_header(
        1, backup_header_lba, first_usable, last_usable,
        disk_guid, 2, entries_crc
    )
    backup = gpt_header(
        backup_header_lba, 1, first_usable, last_usable,
        disk_guid, backup_entries_lba, entries_crc
    )

    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as image:
        image.truncate(size)
        image.seek(0)
        image.write(protective)
        image.write(primary)
        image.write(entries)
        image.seek(backup_entries_lba * SECTOR_SIZE)
        image.write(entries)
        image.write(backup)
    print(
        f"disk {output}: {size_mib} MiB GPT, ObjectFS LBA "
        f"{partition_first}..{partition_last} ({partition_blocks * SECTOR_SIZE // 1024 // 1024} MiB)"
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest="command", required=True)
    package_parser = commands.add_parser("package")
    package_parser.add_argument("--manifest", type=pathlib.Path, required=True)
    package_parser.add_argument("--output", type=pathlib.Path, required=True)
    package_parser.add_argument("--root", type=pathlib.Path, required=True)
    package_parser.add_argument("--data-dir", type=pathlib.Path)
    package_parser.add_argument("--transcode-media", action="store_true")
    disk_parser = commands.add_parser("disk")
    disk_parser.add_argument("--output", type=pathlib.Path, required=True)
    disk_parser.add_argument("--size-mib", type=int, default=256)
    args = parser.parse_args()
    if args.command == "package":
        package.data_dir = args.data_dir
        package.transcode_media = args.transcode_media
        package(args.manifest, args.output, args.root)
    else:
        disk(args.output, args.size_mib)


if __name__ == "__main__":
    main()
