# Sostituisce file dentro il PKG del compilatore e ricalcola tutte le impronte. Uso: crea_pkg.py originale.pkg posizioni.json passcode.bin formule_pkg.py uscita.pkg [percorso=file ...]
import sys,struct,hashlib,json,zlib,time
B=65536; H=lambda b:hashlib.sha3_256(b).digest()
exec('class MT:'+open(sys.argv[4],encoding='utf8').read().split('class MT:')[1].split('w=m[C+0x1000')[0])
m=bytearray(open(sys.argv[1],'rb').read()); org=bytes(m); N=len(m); tab=json.load(open(sys.argv[2])); K=open(sys.argv[3],'rb').read(); ino=json.load(open(sys.argv[2].replace('posizioni','inode')))
C=struct.unpack_from('<Q',m,0x58)[0]; SB=struct.unpack_from('<Q',m,0x20)[0]; META=0x1d310000
I=lambda o:struct.unpack_from('>I',m,C+o)[0]
L=[struct.unpack_from('>IIIIII',m,C+I(0x18)+i*32) for i in range(I(0x10))]; E={a[0]:(a[4],a[5]) for a in L}
sporchi=set(); starts=sorted(p for p,s in tab.values())
def scrivi(p,b):
    m[p:p+len(b)]=b
    for q in range(p//B,(p+len(b)-1)//B+1): sporchi.add(q*B)
for a in sys.argv[6:]:
    n,f=a.split('=',1); b=open(f,'rb').read()
    if n=='@param':                     # param.json del compilatore: voce 0x2000 del CNT, stessa lunghezza
        o,z=E[0x2000]; assert len(b)==z,(len(b),z); v=''.join(c for c in json.loads(b)['contentVersion'] if c.isdigit()); assert len(v)==8 and org[C+E[0x80][0]+0xc0:][:32]==H(org[C+o:C+o+z])
        scrivi(C+o,b); scrivi(C+E[0x80][0]+0xc0,H(b)); scrivi(0x9c,struct.pack('<I',int(v,16))); assert org[0x20000:0x2000a]==b'01.000.000'; scrivi(0x20000,json.loads(b)['contentVersion'].encode()); print('param.json del compilatore, versione',v); continue
    p,s=tab[n]
    if len(b)!=s: sys.exit(f'{n}: {len(b)} byte, serve la lunghezza originale {s} (la PS5 usa una tabella interna che non viene riscritta)')
    nx=next((x for x in starts if x>p),META); 
    if len(b)>nx-p: sys.exit(f'{n}: {len(b)} byte non entrano ({nx-p})')
    scrivi(p,b+bytes(max(0,s-len(b))))
    if len(b)!=s:
        q=486999040+B+(ino[n]//(B//0xA8))*B+(ino[n]%(B//0xA8))*0xA8; c=[o for o in range(0,0xA8,8) if struct.unpack_from('<Q',m,q+o)[0]==s]; print('  inode',n,'dimensione',s,'->',len(b),'campi',[hex(x) for x in c]); assert c
        for o in c: scrivi(q+o,struct.pack('<Q',len(b)))
    print('sostituito',n,len(b))
reg={}                                  # impronta attualmente registrata nel genitore
lista={x for x in sporchi if B<=x<C}; giri=0
while lista:
    giri+=1; assert giri<2000
    x=min(lista,key=lambda q:(q>=META,q)); lista.discard(x)
    if x==SB: continue
    old=reg.get(x) or H(org[x:x+B]); new=H(m[x:x+B])
    if old==new: continue
    occ=[]; k=m.find(old,META,C)
    while k>=0: occ.append(k); k=m.find(old,k+32,C)
    giuste=[k for k in occ if struct.unpack_from('<I',m,k+32)[0]==x//B-1] or (occ if len(occ)==1 else [])   # dopo l'impronta c'e' il numero del blocco
    assert len(giuste)==1,(hex(x),[hex(k) for k in occ],len(giuste))
    k=giuste[0]; m[k:k+32]=new; g=k//B*B; sporchi.add(g); lista.add(g)
    reg[x]=new
def imp(o,b): m[C+o:C+o+len(b)]=b
o,z=E[0x40a]
for q in {x for x in sporchi if B<=x<C}|{SB}: i=(q-B)//B; m[C+o+i*32:C+o+i*32+32]=H(m[q:q+B])[::-1]
sb=H(m[SB:SB+B])
for x in (0x30,0x70,0xd0): m[x:x+32]=sb
imp(0x440,sb); imp(0x460,H(m[:B])); imp(0x540,H(m[C+o:C+o+z]))
g=E[0x80][0]; oldsb=H(org[SB:SB+B])
for x in range(0,480,32):
    if org[C+g+x:C+g+x+32]==oldsb: imp(g+x,sb)
hd=bytearray(m[C+0x400:C+0x480]); hd[16:24]=struct.pack('>Q',B); imp(g+0x60,H(m[C:C+64]+bytes(hd)))
imp(g+0x20,H(m[C+0x40:C+0x64].ljust(48,b'\0')+struct.pack('>II',I(0x70),I(0x74))+sb+bytes(32)))
for i,a in enumerate(L):
    if a[0]!=1: imp(E[1][0]+i*32,H(m[C+a[4]:C+a[4]+a[5]]))
Q=lambda o:struct.unpack_from('>Q',m,C+o)[0]
imp(0x100,H(m[C+0x2000:C+0x2000+I(0x1c)])); imp(0x120,H(m[C+0x2000:C+0x2000+0x1620])); imp(0x140,H(m[C+E[1][0]:C+sum(E[1])])); imp(0x160,H(m[C+0x2000:C+0x2000+Q(0x28)])); imp(0xfe0,H(m[C:C+0xfe0]))
if m[C:C+0x1000]!=org[C:C+0x1000]: imp(0x1000,wrap(K[3*384:4*384],H(m[C:C+0x1000])))
end=C+0x125e000; cr=end+0x16034; T=[]
for i in range(256):
    c=i
    for _ in range(8): c=(c>>1)^(0x82f63b78 if c&1 else 0)
    T.append(c)
def crc(b):
    c=0xffffffff
    for x in b: c=T[(c^x)&255]^(c>>8)
    return struct.pack('<I',c^0xffffffff)
nb=end//B; loc=m.rfind(b'PK\3\4',end,cr); assert loc>0; un=struct.unpack_from('<I',m,loc+22)[0]; print('tabella crc: byte',un,'blocchi',un/4,'attesi',end/B)
mod=[q for q in range(0,un//4*B,B) if m[q:q+B]!=org[q:q+B]]
assert all(crc(org[q:q+B])==org[cr+q//B*4:cr+q//B*4+4] for q in mod[:6]+mod[-3:])
for q in mod: m[cr+q//B*4:cr+q//B*4+4]=crc(m[q:q+B])
vz=struct.unpack_from('<I',org,loc+14)[0]; nz=zlib.crc32(m[cr:cr+un]); assert vz==zlib.crc32(org[cr:cr+un])
k=m.find(struct.pack('<I',vz),end); cz=0
while k>=0: m[k:k+4]=struct.pack('<I',nz); cz+=1; k=m.find(struct.pack('<I',vz),k+4)
print('blocchi modificati',len(mod),'crc zip aggiornati',cz,'dimensione',len(m)==N)
if sys.argv[5]=='prova': print('SENZA MODIFICHE IDENTICO ALL ORIGINALE:',bytes(m)==org)
else: open(sys.argv[5],'wb').write(m); print('sha256',hashlib.sha256(m).hexdigest())