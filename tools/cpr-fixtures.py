#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Copies a project file of the reference application into a fixture for our tests, with everything personal and
everything of the vendor's taken out.

The format is described in docs/cpr-format.md. Sanitising has to be length-preserving: an object in such a file is
identified by its byte offset, so any edit that changes a length invalidates every reference behind it. Only the text
of strings is therefore overwritten, never a length field, a size or an offset.

What stays: the four-character chunk names, the section names, the class names of object records, the version block's
version, date, platform, encoding and locale (they say which generation of the format a file is in), and a short list
of field names our reader and importer look for. Everything else that reads as text — track and part names, file
paths, device and plug-in names, the vendor's product name, the machine id — becomes filler of exactly the same
length, and so does a product name inside a class name. So no name, path or product name of anybody else ends up in
the repository.

    tools/cpr-fixtures.py <source> <target>

Run it by hand: it is not part of the build, and its sources are private project files that never enter the repository.
It prints what it kept, so that whoever runs it looks at the result once with fresh eyes.
"""

import os
import subprocess
import sys

# Field names the tests and the importer use. Vocabulary of the format, not anybody's data.
KEPT = {
    b"Volume",
    b"Value",
    b"AnchorValue",
    b"InsertFolder",
    b"Slot",
    b"RuntimeID",
    b"Bypass",
    b"SlotType",
    b"FUID",
    b"AudioSampleRate",
    b"InputGain",
    b"OutputBusValue",
    b"Solo",
    b"Mute",
    b"InputPhase",
    b"Group",
    b"Type",
    b"Flags",
    b"Float",
}


def u32(data, offset):
    return int.from_bytes(data[offset : offset + 4], "big")


def container(data):
    """(width, is64) of the file, from its magic."""
    if data[:4] == b"RIF2":
        return 8, True
    if data[:4] == b"RIFF":
        return 4, False
    raise SystemExit(f"not a project file: magic {data[:4]!r}")


def chunks_of(data):
    width, _ = container(data)
    size = int.from_bytes(data[4 : 4 + width], "big")
    first = 4 + width + 4
    end = first + size if size else len(data)
    chunks, offset = [], first
    while offset < end:
        name = data[offset : offset + 4].decode("latin-1")
        length = int.from_bytes(data[offset + 4 : offset + 4 + width], "big")
        body = offset + 4 + width
        if length == 0:
            length = end - body
        chunks.append((name, body, length))
        offset = body + length
    return width, chunks


def sections_of(data):
    """[(section name, root class, [(class name, body offset, body size)])]."""
    width, chunks = chunks_of(data)
    sections, index = [], 0
    while index + 1 < len(chunks):
        root, arch = chunks[index], chunks[index + 1]
        if root[0] != "ROOT" or arch[0] != "ARCH":
            raise SystemExit(f"chunk {index} is {root[0]}, not a ROOT followed by an ARCH")
        names, at = [], root[1]
        while at < root[1] + root[2]:
            length = u32(data, at)
            names.append(data[at + 4 : at + 4 + length].decode("latin-1"))
            at += 4 + length
        sections.append((names[0], names[1] if len(names) > 1 else "", records_of(data, arch[1], arch[2], width)))
        index += 2
    return sections


def records_of(data, start, size, width):
    """[(class name, body offset, body size, name offset, name size)]."""
    all_ones = (1 << (width * 8)) - 1
    records, offset = [], start
    while offset < start + size:
        tag = int.from_bytes(data[offset : offset + width], "big")
        offset += width
        if tag in (all_ones, all_ones - 1):
            length = u32(data, offset)
            name_offset = offset + 4
            name = data[name_offset : name_offset + length - 1].decode("latin-1")
            offset = name_offset + length + 2
            if tag == all_ones:
                body = int.from_bytes(data[offset : offset + width], "big")
                offset += width
                records.append((name, offset, body, name_offset, length - 1))
                offset += body
            else:
                records.append((name, offset, 0, name_offset, length - 1))
    return records


def strings_in(data, start, end):
    """Every string of a body, as (text offset, text size), found by its length prefix."""
    found, offset = [], start
    while offset + 4 <= end:
        length = u32(data, offset)
        text = offset + 4
        if 1 <= length <= 256 and text + length <= end and data[text + length - 1] == 0:
            body = data[text : text + length - 1]
            if body and all(32 <= byte < 127 for byte in body):
                found.append((text, length - 1))
                offset = text + length
                if data[offset : offset + 3] == b"\xef\xbb\xbf":
                    offset += 3
                continue
        offset += 1
    return found


def protect_records(data, start, end, width, protected):
    """Protects the class name of every record in a body, nested ones included, found by scanning for the two tags."""
    all_ones = (1 << (width * 8)) - 1
    offset = start
    while offset + width <= end:
        tag = int.from_bytes(data[offset : offset + width], "big")
        if tag in (all_ones, all_ones - 1):
            length = u32(data, offset + width)
            name_at = offset + width + 4
            if 2 <= length <= 96 and name_at + length <= end:
                name = data[name_at : name_at + length - 1]
                if data[name_at + length - 1] == 0 and name and all(32 <= byte < 127 for byte in name):
                    protected.append((name_at, name_at + length))
                    after = name_at + length + 2
                    if tag == all_ones and after + width <= end:
                        body_size = int.from_bytes(data[after : after + width], "big")
                        body_at = after + width
                        if body_at + body_size <= end:
                            protect_records(data, body_at, body_at + body_size, width, protected)
                    offset = after
                    continue
        offset += 1


def mask(data, start, end, protected, counter):
    """Overwrites every run of text in [start, end) that is not protected, keeping each run's length."""
    offset = start
    while offset < end:
        if 32 <= data[offset] < 127:
            begin = offset
            while offset < end and 32 <= data[offset] < 127:
                offset += 1
            size = offset - begin
            if size >= 3 and not overlaps(protected, begin, offset) and bytes(data[begin:offset]) not in KEPT:
                counter[0] += 1
                data[begin:offset] = (f"s{counter[0]:02d}" + "_" * size)[:size].encode("ascii")
        else:
            offset += 1


def private_names():
    """The names that appear nowhere in the repository: the list of its git hooks, which is not part of it."""
    git = subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True, check=True)
    path = os.path.join(git.stdout.decode().strip(), "info", "private-keywords")
    if not os.path.exists(path):
        raise SystemExit("The list of private names is missing: see tools/install-git-hooks.sh")
    with open(path, encoding="utf-8") as handle:
        names = [line.split("\t")[0].strip() for line in handle]
    return [name for name in names if name and not name.startswith("#")]


def mask_private_names(data, names):
    """Overwrites each of them with filler of the same length, in any case and in class names too. Returns how many."""
    masked = 0
    for name in names:
        for encoding in ("latin-1", "utf-16-le"):
            try:
                searched = name.lower().encode(encoding)
            except UnicodeEncodeError:
                continue
            at = bytes(data).lower().find(searched)
            while at >= 0:
                data[at : at + len(searched)] = ("x" * len(name)).encode(encoding)
                masked += 1
                at = bytes(data).lower().find(searched, at + len(searched))
    return masked


def overlaps(protected, begin, end):
    return any(begin < stop and start < end for start, stop in protected)


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    source, target = argv[1], argv[2]
    with open(source, "rb") as handle:
        original = bytearray(handle.read())
    sections = sections_of(original)

    # Byte ranges that carry structure: chunk headers, ROOT payloads and the class name of every record. Masking them
    # would break parsing instead of hiding anybody.
    protected = []
    width, chunks = chunks_of(original)
    for name, body, size in chunks:
        protected.append((body - 4 - width, body))  # the chunk's name and size
        if name == "ROOT":
            protected.append((body, body + size))
    kept = []
    for section_name, root_class, records in sections:
        for class_name, body, body_size, name_offset, name_size in records:
            protected.append((name_offset, name_offset + name_size))
            if body_size:
                # Nested records live inside a body, so their class names are not in the top-level list.
                protect_records(original, body, body + body_size, width, protected)

    # The version block keeps what identifies the generation of the format, not the machine it was written on.
    for section_name, root_class, records in sections:
        if root_class != "PAppVersion":
            continue
        for class_name, body, body_size, name_offset, name_size in records:
            if class_name != "PAppVersion":
                continue
            for index, (text, size) in enumerate(strings_in(original, body, body + body_size)):
                if size and index > 0:  # the first string is the vendor's product name
                    protected.append((text, text + size))
                    kept.append(bytes(original[text : text + size]).decode("latin-1"))

    counter = [0]
    for section_name, root_class, records in sections:
        for class_name, body, body_size, name_offset, name_size in records:
            if body_size:
                mask(original, body, body + body_size, protected, counter)

    # Last, as some class names of the format contain a product name: nothing of ours reads those.
    print(f"private names masked: {mask_private_names(original, private_names())}")
    with open(target, "wb") as handle:
        handle.write(original)

    print(f"{target}: {len(original)} bytes, {len(sections)} sections, {counter[0]} strings replaced")
    print("  kept from the version block: " + ", ".join(kept))
    for section_name, root_class, records in sections:
        for class_name, body, body_size, name_offset, name_size in records:
            for text, size in strings_in(original, body, body + body_size):
                if size >= 3 and bytes(original[text : text + size]) not in KEPT:
                    print(f"  still readable: {bytes(original[text : text + size])!r}")


if __name__ == "__main__":
    main(sys.argv)
