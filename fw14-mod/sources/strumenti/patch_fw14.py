# Aggiunge i firmware 14.xx ai programmi d'appoggio del compilatore PortWorld (recibe.elf, discos.elf).
# Valori: ps5-payload-dev/sdk, crt/kernel.c (GPL-3.0-or-later). Uso: patch_fw14.py originale.elf uscita.elf
import sys,struct
FW=(0x14000000,0x14100000,0x14200000,0x14220000,0x14230000,0x14400000,0x14420000)
NEW=(-0x0CE0000,0x28D9EA0,0x0DA4064,0x315B510,0x20A8878)
b=bytearray(open(sys.argv[1],'rb').read())
ph=[list(struct.unpack_from('<IIQQQQQQ',b,64+i*56)) for i in range(struct.unpack_from('<H',b,56)[0])]
T,D=ph[0],ph[1]; assert T[:2]==[1,7] and T[3]==0
base=T[2]; end=T[5]; assert T[5]==T[6]; cave=(end+15)&~15
pat=bytes.fromhex('4181fe000060130f85'); k=b.find(pat,base,base+end); assert k>0 and b.find(pat,k+1,base+end)<0
k-=base; jne=k+7; body=k+13; fail=body+struct.unpack_from('<i',b,base+jne+2)[0]
src=bytes(b[base+body:base+body+0x52])                       # il caso 13.60, da ricopiare con altri numeri
assert src[:3]==bytes.fromhex('488b03') and src[-5]==0xe9
tail=body+len(src)+struct.unpack_from('<i',src,len(src)-4)[0]
c=bytearray(); case=cave+13*len(FW)+5
for f in FW:
    c+=b'\x41\x81\xfe'+struct.pack('<I',f); c+=b'\x0f\x84'+struct.pack('<i',case-(cave+len(c)+6))
c+=b'\xe9'+struct.pack('<i',fail-(cave+len(c)+5)); assert cave+len(c)==case
d=bytearray(src); p=3
for j,v in enumerate(NEW[:4]):
    assert d[p:p+3]==b'\x48\x8d\x88' and d[p+7:p+10]==b'\x48\x8d\x15' and d[p+14:p+17]==b'\x48\x89\x0a'
    struct.pack_into('<i',d,p+3,v)
    struct.pack_into('<i',d,p+10,struct.unpack_from('<i',d,p+10)[0]+body-case); p+=17
assert d[p:p+2]==b'\x48\x05'; struct.pack_into('<i',d,p+2,NEW[4]); p+=6
assert p==len(d)-5; struct.pack_into('<i',d,p+1,tail-(case+len(d))); c+=d
assert cave+len(c)<=D[2]-base and not any(b[base+end:base+cave+len(c)])
b[base+cave:base+cave+len(c)]=c; struct.pack_into('<i',b,base+jne+2,cave-body)
struct.pack_into('<QQ',b,64+32,cave+len(c),cave+len(c))
open(sys.argv[2],'wb').write(b); print('scritto',sys.argv[2],len(b),'aggiunti',len(c),'byte a',hex(cave))