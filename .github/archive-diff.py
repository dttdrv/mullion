#!/usr/bin/env python3
"""Sets a release archive against main's: fails when a retained file from main is missing, or when a name a Windows library
of main's exports is not exported any more, but for winemetal.dll's, and lists what is new. The exports are the names in a library's PE
export table (an ARM64X library's native one). Prints Markdown.

  archive-diff.py <main's archive> <this archive>
"""
import struct
import sys
import tarfile


def exports(data):
    if data[:2] != b"MZ":
        return None
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    sections, = struct.unpack_from("<H", data, pe + 6)
    optional_size, = struct.unpack_from("<H", data, pe + 20)
    optional = pe + 24
    magic, = struct.unpack_from("<H", data, optional)
    # the data directories follow the optional header's fixed part: 96 bytes in PE32, 112 in PE32+
    rva, = struct.unpack_from("<I", data, optional + (112 if magic == 0x20b else 96))
    table = [struct.unpack_from("<IIII", data, optional + optional_size + i * 40 + 8) for i in range(sections)]

    def at(address):
        for virtual_size, virtual_address, raw_size, raw_offset in table:
            if virtual_address <= address < virtual_address + max(virtual_size, raw_size):
                return address - virtual_address + raw_offset
        raise ValueError(f"RVA {address:#x} is in no section")

    if not rva:
        return set()
    directory = at(rva)
    count, names = struct.unpack_from("<I", data, directory + 24)[0], struct.unpack_from("<I", data, directory + 32)[0]
    found = set()
    for i in range(count):
        start = at(struct.unpack_from("<I", data, at(names) + 4 * i)[0])
        found.add(data[start:data.index(b"\0", start)].decode())
    return found


def contents(path):
    """each file below the archive's top directory, with its exports when it is a Windows library"""
    out = {}
    with tarfile.open(path) as tar:
        for member in tar.getmembers():
            name = member.name.split("/", 1)[1] if "/" in member.name else ""
            if member.isfile() and name:
                out[name] = exports(tar.extractfile(member).read()) if name.endswith(".dll") else None
    return out


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    base, new = contents(sys.argv[1]), contents(sys.argv[2])
    # ARM64X replaced the separate x86_64 libraries only
    removed = base.keys() - new.keys()
    retired = sorted(f for f in removed if f.startswith(("x86_64-windows/", "x86_64-unix/")))
    gone = sorted(removed.difference(retired))
    lost = {f: sorted(base[f] - (new[f] or set())) for f in sorted(base.keys() & new.keys()) if base[f]}
    gained = {f: sorted((new[f] or set()) - (base[f] or set())) for f in sorted(base.keys() & new.keys()) if new[f]}
    lost, gained = {f: n for f, n in lost.items() if n}, {f: n for f, n in gained.items() if n}
    print("### Release archive against main\n")
    print(f"{len(new)} files ({len(base)} on main): {len(gone)} missing, {len(new.keys() - base.keys())} new; "
          f"{sum(map(len, lost.values()))} exports lost, {sum(map(len, gained.values()))} new.\n")
    for title, items in (("Retired", retired), ("Missing", gone), ("New", sorted(new.keys() - base.keys()))):
        if items:
            print(f"{title} files:\n\n```\n" + "\n".join(items) + "\n```\n")
    for title, table in (("Exports lost", lost), ("New exports", gained)):
        if table:
            print(f"{title}:\n\n```\n" + "\n".join(f"{f}: {' '.join(n)}" for f, n in table.items()) + "\n```\n")
    # only the archive's own libraries import winemetal.dll, and they were linked against this one
    if gone or any(not f.endswith("/winemetal.dll") for f in lost):
        sys.exit(1)


if __name__ == "__main__":
    main()
