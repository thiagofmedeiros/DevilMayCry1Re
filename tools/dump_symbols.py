import struct,sys
d=open(sys.argv[1],'rb').read()
shoff=struct.unpack_from('<I',d,0x20)[0]; shnum=struct.unpack_from('<H',d,0x30)[0]
secs=[struct.unpack_from('<10I',d,shoff+40*i) for i in range(shnum)]
sym=next(s for s in secs if s[1]==2); st=secs[sym[6]]
strs=d[st[4]:st[4]+st[5]]
out=[]
for o in range(sym[4],sym[4]+sym[5],16):
    nm,val,sz,info,oth,shn=struct.unpack_from('<IIIBBH',d,o)
    out.append((val,sz,info&15,strs[nm:strs.index(b'\0',nm)].decode('latin1')))
with open(sys.argv[2],'w') as f:
    for v,s,t,n in sorted(out): f.write(f'{v:08x} {s:6d} {t} {n}\n')
