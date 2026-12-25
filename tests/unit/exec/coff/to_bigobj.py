"""Rewrites a COFF object in the /bigobj form: to_bigobj.py <in.obj> <out.obj>"""
import struct
import sys

d = open(sys.argv[1], "rb").read()
machine, nsec, stamp, symptr, nsyms, opt, _ = struct.unpack_from("<HHIIIHH", d)
shift = 56 - 20
sections = bytearray(d[20 : 20 + 40 * nsec])
for i in range(nsec):
    for field in (20, 24):  # raw data and relocations move with the larger header
        at = struct.unpack_from("<I", sections, i * 40 + field)[0]
        if at:
            struct.pack_into("<I", sections, i * 40 + field, at + shift)
symbols, i = b"", 0
while i < nsyms:
    s = d[symptr + 18 * i : symptr + 18 * (i + 1)]
    number = struct.unpack_from("<h", s, 12)[0]
    symbols += s[:12] + struct.pack("<i", number) + s[14:]
    for k in range(s[17]):
        symbols += d[symptr + 18 * (i + 1 + k) : symptr + 18 * (i + 2 + k)] + b"\0\0"
    i += 1 + s[17]
class_id = bytes.fromhex("c7a1bad1eebaa94baf20faf66aa4dcb8")
header = struct.pack("<HHHHI", 0, 0xFFFF, 2, machine, stamp) + class_id + struct.pack("<IIIIIII", 0, 0, 0, 0, nsec, symptr + shift, nsyms)
open(sys.argv[2], "wb").write(header + sections + d[20 + 40 * nsec : symptr] + symbols + d[symptr + 18 * nsyms :])
