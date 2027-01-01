# toglie le sezioni di debug da un file oggetto ELF64, rinumerando sezioni e simboli
import sys,struct
b=open(sys.argv[1],'rb').read(); H=bytearray(b[:64]); sh,=struct.unpack_from('<Q',b,40); n,x=struct.unpack_from('<HH',b,60)
L=[list(struct.unpack_from('<IIQQQQIIQQ',b,sh+i*64)) for i in range(n)]; st=L[x][4]; N=[b[st+s[0]:b.find(b'\0',st+s[0])] for s in L]; D=[b'' if s[1] in(0,8) else b[s[4]:s[4]+s[5]] for s in L]
via={i for i in range(n) if N[i].startswith((b'.debug',b'.rela.debug')) or L[i][1]==0x6fff4c03}; assert not any(s[1]==17 for s in L)
ten=[i for i in range(n) if i not in via]; S={o:k for k,o in enumerate(ten)}
t=[i for i in ten if L[i][1]==2][0]; sy=[struct.unpack_from('<IBBHQQ',D[t],k*24) for k in range(len(D[t])//24)]; M={}; Y=[]; loc=0
for k,a in enumerate(sy):
    if a[3] in via: assert a[1]>>4==0; continue
    M[k]=len(Y); Y.append(struct.pack('<IBBHQQ',a[0],a[1],a[2],S[a[3]] if a[3]<0xff00 else a[3],a[4],a[5])); loc+=a[1]>>4==0
D[t]=b''.join(Y); L[t][7]=loc
nomi=b'\0'; pos={}
for i in ten:
    if N[i] not in pos: pos[N[i]]=len(nomi) if N[i] else 0; nomi+=N[i]+b'\0' if N[i] else b''
D[x]=nomi; out=bytearray(64); T=[]
for i in ten:
    s=L[i]; s[0]=pos[N[i]]
    if s[1]==4: D[i]=b''.join(struct.pack('<QQq',o,M[f>>32]<<32|f&0xffffffff,a) for o,f,a in struct.iter_unpack('<QQq',D[i])); s[7]=S[s[7]]
    if s[6]: s[6]=S[s[6]]
    if s[1]!=0:
        al=max(s[8],1); out+=bytes(-len(out)%al); s[4]=len(out); 
        if s[1]!=8: s[5]=len(D[i]); out+=D[i]
    T.append(struct.pack('<IIQQQQIIQQ',*s))
out+=bytes(-len(out)%8); struct.pack_into('<Q',H,40,len(out)); struct.pack_into('<HH',H,60,len(ten),S[x]); out[:64]=H; out+=b''.join(T); open(sys.argv[2],'wb').write(out); print('sezioni',n,'->',len(ten),'simboli',len(sy),'->',len(Y),'byte',len(out))