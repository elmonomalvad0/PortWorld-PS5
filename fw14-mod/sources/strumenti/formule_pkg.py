import sys,mmap,struct,hashlib,zlib
f=open(sys.argv[1],'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); N=len(m); K=open(sys.argv[2],'rb').read()
H=lambda b:hashlib.sha3_256(b).digest(); C=struct.unpack_from('<Q',m,0x58)[0]; I=lambda o:struct.unpack_from('>I',m,C+o)[0]; Q=lambda o:struct.unpack_from('>Q',m,C+o)[0]
n,t=I(0x10),I(0x18); E={}; L=[]
for i in range(n):
    a=struct.unpack_from('>IIIIII',m,C+t+i*32); E[a[0]]=(a[4],a[5]); L.append((a[0],a[4],a[5],a[2]))
def ok(k,v): print('  OK ' if v else '  NO ',k)
# tabella impronte dei blocchi (rovesciate)
o,z=E[0x40a]; T=m[C+o:C+o+z]; nb=z//32; bad=[i for i in range(nb) if H(m[65536+i*65536:131072+i*65536])[::-1]!=T[i*32:i*32+32]]
print('blocchi',nb,'differenze nella tabella',len(bad),bad[:10])
S=struct.unpack_from('<Q',m,0x20)[0]; sb=H(m[S:S+65536]); ok('superblocco in FIH',m[0x30:0x50]==sb==m[0x70:0x90]==m[0xd0:0xf0]); ok('superblocco in CNT 0x440',m[C+0x440:C+0x460]==sb); ok('FIH in CNT 0x460',H(m[:65536])==m[C+0x460:C+0x480])
# 0xb0: impronta annidata
nest=m[0xb0:0xd0]; k=struct.unpack_from('<Q',m,0xa0)[0]; sz=struct.unpack_from('<Q',m,0xa8)[0]; b0=struct.unpack_from('<I',m,0x90)[0]
for nm,x in (('b0*64k',65536+b0*65536),('a0',k),('a0+64k',k+65536)):
    for zz in (sz,(sz+65535)//65536*65536): 
        if H(m[x:x+zz])==nest: print('   0xb0 = sha3 di',nm,hex(x),hex(zz))
# voci
for i,(id,o,z,fl) in enumerate(L):
    if id==1: continue
    st=m[C+E[1][0]+i*32:C+E[1][0]+i*32+32]
    if H(m[C+o:C+o+(z if not fl&0x80000000 else (z+15)&~15)])!=st: ok('voce %x'%id,False)
g=E[0x80][0]; G=lambda x:m[C+g+x:C+g+x+32]
hd=bytearray(m[C+0x400:C+0x480]); hd[16:24]=struct.pack('>Q',65536)
ok('header digest',H(m[C:C+64]+bytes(hd)) in (G(0x60),G(0x80),G(0x20))); 
cd=m[C+0x40:C+0x64].ljust(48,b'\0')+struct.pack('>II',I(0x70),I(0x74)); 
for nm,v in (('con gioco',cd+sb+bytes(32)),('senza gioco',cd+bytes(32))): print('   content digest',nm,[hex(x) for x in range(0,480,32) if H(v)==G(x)])
print('   header digest a',[hex(x) for x in range(0,480,32) if H(m[C:C+64]+bytes(hd))==G(x)])
ok('0x500.. tabella 0x20',H(m[C+E[0x20][0]:C+E[0x20][0]+E[0x20][1]])==m[C+0x520:C+0x540]); ok('0x40a in 0x540',H(T)==m[C+0x540:C+0x560])
b=C+Q(0x20); ok('0x100',H(m[b:b+I(0x1c)])==m[C+0x100:C+0x120])
def reg(nm,o):
    d=m[C+o:C+o+32]; tests={'body':(Q(0x20),Q(0x28)),'digest table':E[1],'metas':E[0x100]}
    for x,(p,z) in tests.items():
        if H(m[C+p:C+p+z])==d: print('   ',nm,'=',x); return
    ids=[L[i] for i in range(n)]
    print('   ',nm,'da trovare; Q20',hex(Q(0x20)),'Q28',hex(Q(0x28)),'I14',hex(I(0x14)))
for o in(0x120,0x140,0x160): reg(hex(o),o)
def body():
    a=C+0x2000
    for z in (I(0x1c),Q(0x28)):
        for p in (Q(0x20),0x2000,t,E[1][0]):
            d=H(m[C+p:C+p+z])
            for o in range(0x100,0x180,32):
                if d==m[C+o:C+o+32]: print('    ',hex(o),'=',hex(p),hex(z))
body()
ok('0xfe0',H(m[C:C+0xfe0])==m[C+0xfe0:C+0x1000])
# campo da 0x180 byte
class MT:
    def __init__(s,seed):
        M=0xffffffff; a=[0x12BD6AA]
        for i in range(1,624): a.append((i+0x6C078965*(a[-1]^(a[-1]>>30)))&M)
        i,j=1,0
        for _ in range(624):
            a[i]=((a[i]^((a[i-1]^(a[i-1]>>30))*0x19660D))+seed[j]+j)&M; i+=1; j+=1
            if i>=624: a[0]=a[623]; i=1
            if j>=len(seed): j=0
        for _ in range(623):
            a[i]=((a[i]^((a[i-1]^(a[i-1]>>30))*0x5D588B65))-i)&M; i+=1
            if i>=624: a[0]=a[623]; i=1
        a[0]=1<<31; s.a=a; s.i=0       # come l'originale: la prima estrazione parte dallo stato non rigenerato
    def n(s):
        a=s.a
        if s.i>=624:
            for k in range(624):
                y=(a[k]&0x80000000)|(a[(k+1)%624]&0x7fffffff); a[k]=a[(k+397)%624]^(y>>1)^(0x9908b0df if y&1 else 0)
            s.i=0
        y=a[s.i]; s.i+=1; y^=y>>11; y^=(y<<7)&0x9d2c5680; y^=(y<<15)&0xefc60000; return (y^(y>>18))&0xffffffff
def wrap(mod,d):
    e=bytearray(384); e[1]=2; pl=384-len(d)-3; sd=hashlib.sha256(hashlib.sha256(mod+d).digest()).digest(); r=MT(struct.unpack('>8I',sd)); c=2
    while c<2+pl:
        for v in hashlib.sha256(struct.pack('>12I',*[r.n() for _ in range(12)])).digest():
            if v: e[c]=v; c+=1
            if c==2+pl: break
    e[3+pl:]=d; return pow(int.from_bytes(e,'big'),65537,int.from_bytes(mod,'big')).to_bytes(384,'big')
w=m[C+0x1000:C+0x1180]; ok('campo firma 0x1000',wrap(K[3*384:4*384],H(m[C:C+0x1000]))==w)
print('variazioni:',[i for i in range(7) if wrap(K[i*384:i*384+384],H(m[C:C+0x1000]))==w])
print('campi non spiegati 0x120,0x140,0x160:',[m[C+o:C+o+8].hex() for o in(0x120,0x140,0x160)])