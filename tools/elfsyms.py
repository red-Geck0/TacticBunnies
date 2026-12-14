"""Dump the dynamic symbols of an nso2elf ELF: elfsyms.py <elf> [U|D]"""
import struct, sys
d = open(sys.argv[1], 'rb').read()
shoff = struct.unpack_from('<Q', d, 40)[0]; n = struct.unpack_from('<H', d, 60)[0]
sec = [struct.unpack_from('<IIQQQQIIQQ', d, shoff + i * 64) for i in range(n)]
sym = next(s for s in sec if s[1] == 11); st = sec[sym[6]]
for i in range(sym[5] // 24):
    nm, info, oth, shndx, val, size = struct.unpack_from('<IBBHQQ', d, sym[4] + i * 24)
    e = d.index(b'\0', st[4] + nm); name = d[st[4] + nm:e].decode()
    k = 'U' if shndx == 0 else 'D'
    if len(sys.argv) < 3 or sys.argv[2] == k:
        print(k, '%08x' % val, size, 'OBJFUNC'[0:3] if info & 15 == 1 else ('FUNC' if info & 15 == 2 else str(info & 15)), 'WEAK' if info >> 4 == 2 else '', name)
