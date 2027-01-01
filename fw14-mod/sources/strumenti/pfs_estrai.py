# Estrae i file dall'immagine PFS interna in chiaro: tabella inode (D32, 0xA8 byte) + cartelle.
import sys,re,struct,mmap,os
f=open(sys.argv[1],'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); out=sys.argv[2]
BLK=0x10000; H=486999040                      # intestazione dell'immagine interna
dirs={}
for x in re.finditer(rb'\x04\x00\x00\x00\x01\x00\x00\x00[\x14-\x20]\x00\x00\x00\.\x00',m[H-0x10000:H+0x300000]):
    p=H-0x10000+x.start()-4; d=[]
    if not H<=p<489800000: continue
    while True:
        i,t,n,z=struct.unpack_from('<IIII',m,p)
        if not z or n>255 or z<n+16 or z>400 or t not in(2,3,4,5): break
        d.append((i,t,m[p+16:p+16+n].decode('latin1'))); p+=z
    dirs[d[0][0]]=d
P={}
def walk(i,pre):
    for j,t,n in dirs.get(i,[]):
        if n in('.','..'): continue
        if t==3: walk(j,pre+n+'/')
        else: P[j]=pre+n
walk(4,''); print('file',len(P))
import json; json.dump({v:k for k,v in P.items()},open(out+'/inode.json','w'),indent=0)
def inode(i):
    p=H+BLK+(i//(BLK//0xA8))*BLK+(i%(BLK//0xA8))*0xA8; r=m[p:p+0xA8]
    k=r.find(b'\x00'*8+b'')            # solo per diagnosi
    return r
def info(i):
    r=inode(i); return struct.unpack_from('<Q',r,8)[0],struct.unpack_from('<Q',r,0x60)[0],struct.unpack_from('<I',r,4)[0]
R={v:k for k,v in P.items()}
S=sorted((info(i)[1],info(i)[0],n) for n,i in R.items())
MAG={'.o':b'\x7fELF','.so':b'\x7fELF','.a':b'!<ar','.png':b'\x89PNG','.dds':b'DDS ','.at9':b'RIFF','.wav':b'RIFF','.elf':b'\x7fELF','.prx':b'\x7fELF'}
up=lambda p:-(-p//65536)*65536
pos=131072; tab={}; bad=0      # i due file di sce_sys occupano un blocco a testa
for o,s,n in S:
    ext=os.path.splitext(n)[1]; e=MAG.get(ext)
    fit=pos%65536+s<=65536; alone=ext in('.o','.so','.elf','.prx') or n=='eboot.bin' or n.endswith('.prx.bin')
    p=pos if fit and not alone else up(pos)
    if e and m[p:p+4]!=e and m[p:p+4]!=b'T\x14\xf5\xee':
        q=up(pos) if p==pos else pos
        if m[q:q+4]==e: p=q
        else:
            bad+=1
            if bad<12: print('FIRMA ERRATA',n,p,s,m[p:p+8])
    tab[n]=(p,s); pos=p+s
    if alone: pos=up(pos)
print('firme errate',bad,'su',len(S)); print('dispatch.o',tab['kit/enlace/runtime/dispatch.o'],'atteso 403636224'); a=tab['kit/titulo/sce_sys/param.json']; [print('   ',n,tab[n]) for o,s,n in S if n.startswith(('kit/titulo','kit/enlace/sdk/libSceV','kit/cc1','kit/enlace.txt'))]; print('param.json',a,'atteso intorno a 466657505')
json.dump(tab,open(out+'/posizioni.json','w'),indent=0)
if not bad:
    for n,(p,s) in tab.items():
        q=os.path.join(out,*n.split('/')); os.makedirs(os.path.dirname(q),exist_ok=True); open(q,'wb').write(m[p:p+s])
    print('estratti',len(tab))