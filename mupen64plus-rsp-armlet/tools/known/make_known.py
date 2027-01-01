#!/usr/bin/env python3
"""Makes src/hle/ucode_known.c from ucode cache files (docs/design.md, "The known microcodes").

make_known.py OUT.c CACHE...   the files are armlet-ucode.cache ones, each written by a run with N64_ARMLET_DET=1 and ARMLET_KNOWN=0.

An entry goes in when a run latched it, no run saw a task that differs, and the runs together checked at least MIN_TASKS tasks. The command kinds are those of all its runs.
"""
import struct
import sys

FORMAT = 9
MIN_TASKS = 1000
LATCHED, DEAD = 1, 2


def layout(size):
    """offsets of the fields used here, in struct ucache_entry (ucache.h): the head's, and the tail's counted from the end"""
    k = size - 8 - 40
    return {"unclean": (45, "<B"), "tier": (k - 25, "<B"), "latch": (k - 24, "<B"), "strikes": (k - 23, "<B"), "near": (k - 22, "<B"), "open": (k - 21, "<B"),
            "matches": (k - 20, "<I"), "mismatches": (k - 16, "<I"), "distinct": (k - 8, "<I"), "kinds": (k, "<Q"), "crc": (k + 40, "<I")}


def main():
    out, files = sys.argv[1], sys.argv[2:]
    seen, size = {}, 0
    for name in files:
        d = open(name, "rb").read()
        magic, bom, fmt, tool, count, size, _ = struct.unpack_from("<8sIIIIII", d)
        assert magic == b"ARMLETUC" and bom == 0x01020304 and fmt == FORMAT, name
        for i in range(count):
            e = bytearray(d[32 + i * size:32 + (i + 1) * size])
            if len(e) == size:
                seen.setdefault(struct.unpack_from("<QQ", e), []).append(e)
    tail = layout(size)
    rows = []
    for key, es in sorted(seen.items()):
        g = lambda e, k: struct.unpack_from(tail[k][1], e, tail[k][0])[0]
        if any(g(e, "latch") == DEAD or g(e, "strikes") or g(e, "mismatches") or g(e, "tier") for e in es):
            print("left out, a task differed: %016x %016x" % key)
            continue
        n = sum(g(e, "matches") for e in es)
        es = [e for e in es if g(e, "matches")]
        lat = [e for e in es if g(e, "latch") == LATCHED]
        if not lat or n < MIN_TASKS:
            print("left out, %u tasks, %u of %u runs latched: %016x %016x" % ((n, len(lat), len(es)) + key))
            continue
        e = bytearray(lat[0])
        kinds = [0] * 5
        for x in es:
            kinds = [a | b for a, b in zip(kinds, struct.unpack_from("<5Q", x, tail["kinds"][0]))]
        struct.pack_into("<5Q", e, tail["kinds"][0], *kinds)
        struct.pack_into("<I", e, tail["matches"][0], n)
        struct.pack_into("<II", e, 16, 0, 0)                # tool, seq
        e[tail["open"][0]] = e[tail["unclean"][0]] = 0
        struct.pack_into("<I", e, tail["crc"][0], 0)
        rows.append((key, n, len(es), bin(sum(k << 64 * i for i, k in enumerate(kinds))).count("1"), e))
    s = open(out, encoding="utf-8").read()
    s = s[:s.index("const unsigned ucode_known_n")]
    s += "const unsigned ucode_known_n = %u;\nconst uint32_t ucode_known[][UCODE_KNOWN_WORDS] = {\n" % len(rows)
    for key, n, runs, k, e in rows:
        w = struct.unpack("<%uI" % (size // 4), e)
        s += "    { /* text %016x, data %016x: %u tasks equal in %u runs, %u command kinds */\n" % (key + (n, runs, k))
        for i in range(0, len(w), 12):
            s += "        " + " ".join("0x%x," % x for x in w[i:i + 12]) + "\n"
        s += "    },\n"
    s += "};\n" if rows else "    { 0 }\n};\n"
    open(out, "w", encoding="utf-8", newline="\n").write(s)
    print(len(rows), "known")


if __name__ == "__main__":
    main()
