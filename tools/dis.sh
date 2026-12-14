#!/bin/sh
# tools/dis.sh <from hex> <to hex>: the game's code between two addresses (build/re/main.dis).
toolchain/python/python.exe - "$1" "$2" <<'P'
import sys,mmap
a,b=int(sys.argv[1],16),int(sys.argv[2],16)
f=open('build/re/main.dis','rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ)
lo,hi=0,len(m)
def at(p):
    while True:
        s=m.rfind(b'\n',0,p)+1; e=m.find(b'\n',p)
        if e<0: return None,len(m)
        try: return int(m[s:e].split(b':')[0],16),s
        except ValueError: p=e+1
while hi-lo>200:
    mid=(lo+hi)//2; v,s=at(mid)
    if v is None or v>=a: hi=mid
    else: lo=mid
p=m.rfind(b'\n',0,max(lo-400,0))+1
while p<len(m):
    e=m.find(b'\n',p); l=m[p:e]; p=e+1
    try: v=int(l.split(b':')[0],16)
    except ValueError: continue
    if v>b: break
    if v>=a: print(l.decode()[:104].replace('<__cxa_pure_virtual+','<').replace('<nnMain+','<'))
P
