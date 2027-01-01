# eboot del compilatore 1.1: versione mostrata e cartella /data/PWtitulo2 se esiste (altrimenti quella originale)
import sys,struct
from unicorn import *
from unicorn.x86_const import *
b=bytearray(open(sys.argv[1],'rb').read()); T=0x229d0; RO=(0x441a020,0x43ec000)
for o in (0x149c88,0x14a20a): assert b[o:o+4]==b'1.0\0'; b[o:o+4]=b'1.1\0'
S=0x4a7d9e1; assert b[S:S+24]==b'https://docs.oasis-open.'; b[S:S+16]=b'/data/PWtitulo2\0'; sva=S-RO[0]+RO[1]
ACC=0x43dad60; P=0x4458b; import re
# spazi di riempimento (int3) fra una funzione e l'altra: mai eseguiti. Il controllo e' spezzato in passi uniti da salti.
code=bytes(b[T:T+0x43ea3f0]); buchi=[]
for m in re.finditer(rb'(?<=\xc3)\xcc{14,15}(?=\x55\x48\x89\xe5)',code):
    if (m.end())%16==0: buchi.append((m.start(),m.end()-m.start()))
    if len(buchi)==9: break
print('buchi',[(hex(x),n) for x,n in buchi]); assert len(buchi)==9 and all(code[x-1]==0xc3 for x,n in buchi)
X=[x for x,n in buchi]; R=lambda op,at,dst:op+struct.pack('<i',dst-(at+len(op)+4))
passi=[lambda a:bytes.fromhex('4883ec08be04000000'),            # sub rsp,8 ; mov esi,4
 lambda a:R(b'\x48\x8d\x3d',a,sva),                            # lea rdi,[cartella]
 lambda a:R(b'\xe8',a,ACC)+b'\x85\xc0',                        # access(); test eax,eax
 lambda a:R(b'\x0f\x85',a,X[6]),                               # manca: salta la copia
 lambda a:R(b'\x0f\x10\x05',a,sva),                            # movups xmm0,[cartella]
 lambda a:b'\x0f\x11\x85'+struct.pack('<i',-0x64b0),           # movups [percorso],xmm0
 lambda a:bytes.fromhex('498b8d88370000'),                      # istruzione originale
 lambda a:bytes.fromhex('4883c408c3')]                          # add rsp,8 ; ret
for k,f in enumerate(passi):
    q=f(X[k]); 
    if k<len(passi)-1: q+=R(b'\xe9',X[k]+len(q),X[k+1])
    assert len(q)<=buchi[k][1],(k,len(q)); b[X[k]+T:X[k]+T+len(q)]=q
assert b[P+T:P+T+7]==bytes.fromhex('498b8d88370000'); b[P+T:P+T+7]=R(b'\xe8',P,X[0])+b'\x66\x90'
def prova(esiste):
    u=Uc(UC_ARCH_X86,UC_MODE_64); u.mem_map(0,0x6000000); u.mem_write(0,bytes(b[T:T+0x43ea3f0])); u.mem_write(RO[1],bytes(b[RO[0]:RO[0]+0x1a48b80])); u.mem_map(0x10000000,0x100000)
    bp=0x10080000; sp=bp-0x8000; r13=0x10010000; u.mem_write(bp-0x64b0,b'/app0/kit/titulo\0'); u.mem_write(r13+0x3788,struct.pack('<Q',0x1122334455)); visti=[]
    def h(u,a,n,_):
        if a==ACC:
            rsp=u.reg_read(UC_X86_REG_RSP); visti.append((bytes(u.mem_read(u.reg_read(UC_X86_REG_RDI),16)),u.reg_read(UC_X86_REG_RSI),rsp%16)); u.reg_write(UC_X86_REG_RAX,0 if esiste else 0xffffffff); u.reg_write(UC_X86_REG_RIP,struct.unpack('<Q',u.mem_read(rsp,8))[0]); u.reg_write(UC_X86_REG_RSP,rsp+8)
    u.hook_add(UC_HOOK_CODE,h); u.reg_write(UC_X86_REG_RBP,bp); u.reg_write(UC_X86_REG_RSP,sp); u.reg_write(UC_X86_REG_R13,r13); u.emu_start(P,P+7,count=100)
    print('esiste' if esiste else 'manca ',visti,'->',bytes(u.mem_read(bp-0x64b0,20)).split(b'\0')[0],'pila ok',u.reg_read(UC_X86_REG_RSP)==sp,'rcx ok',u.reg_read(UC_X86_REG_RCX)==0x1122334455,'rip ok',u.reg_read(UC_X86_REG_RIP)==P+7)
prova(True); prova(False)
o=open(sys.argv[1],'rb').read(); print('byte cambiati',sum(x!=y for x,y in zip(o,b)),'lunghezza uguale',len(o)==len(b)); open(sys.argv[2],'wb').write(b)