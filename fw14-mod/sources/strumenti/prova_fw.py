# Esegue __kernel_init in emulazione per ogni firmware e confronta gli indirizzi con kernel.c del kit.
import sys,struct,re
from unicorn import *
from unicorn.x86_const import *
src=open(sys.argv[2],encoding='utf8').read(); src=src[src.index('\n__kernel_init('):]
W=['TEXT_BASE','ALLPROC','SECURITY_FLAGS','ROOTVNODE','BUS_DATA_DEVICES','P_ROOT','VM_PMAP']; R={}
for m in re.finditer(r'((?:\s*case 0x[0-9a-fA-F]+:)+)(.*?)break;',src,re.S):
    v={}
    for l in re.findall(r'KERNEL_(?:ADDRESS|OFFSET(?:_VMSPACE)?)_(\w+)\s*=\s*(?:KERNEL_ADDRESS_DATA_BASE\s*([+-])\s*)?(0x[0-9a-fA-F]+)',m[2]): v[l[0].replace('VMSPACE_','')]=int(l[2],16)*(-1 if l[1]=='-' else 1)
    for f in re.findall(r'case (0x[0-9a-fA-F]+)',m[1]): R[int(f,16)]=v
b=open(sys.argv[1],'rb').read(); P=[struct.unpack_from('<IIQQQQQQ',b,64+i*56) for i in range(4)]
sh=struct.unpack_from('<Q',b,40)[0]; S=[struct.unpack_from('<IIQQQQIIQQ',b,sh+i*64) for i in range(struct.unpack_from('<H',b,60)[0])]
s=[x for x in S if x[1]==2][0]; st=S[s[6]]; N={}
for k in range(s[5]//24):
    q=struct.unpack_from('<IBBHQQ',b,s[4]+k*24); z=st[4]+q[0]; N[b[z:b.find(b'\0',z)].decode()]=q[4]
KD=0xffffffff80000000
def run(fw):
    u=Uc(UC_ARCH_X86,UC_MODE_64); u.mem_map(0,0x40000); u.mem_map(0x100000,0x20000)
    for p in P:
        if p[0]==1: u.mem_write(p[3],b[p[2]:p[2]+p[5]])
    A=0x110000; u.mem_write(A,struct.pack('<6Q',0,A+0x100,A+0x108,0x1234,KD,A+0x110)); u.mem_write(A+0x100,struct.pack('<4i',5,6,7,8)); u.mem_write(A+0x200,struct.pack('<QIIII',24,0,0,0,fw|1))
    stop=N['kernel_get_proc']
    def h(u,a,n,_):
        if a==N['__crt_syscall']:
            assert u.reg_read(UC_X86_REG_RDI)==0x289; u.mem_write(u.reg_read(UC_X86_REG_RCX),struct.pack('<Q',A+0x200)); u.reg_write(UC_X86_REG_RAX,0)
            r=u.reg_read(UC_X86_REG_RSP); u.reg_write(UC_X86_REG_RSP,r+8); u.reg_write(UC_X86_REG_RIP,struct.unpack('<Q',u.mem_read(r,8))[0])
        elif a==stop: u.emu_stop()
    u.hook_add(UC_HOOK_CODE,h); u.reg_write(UC_X86_REG_RSP,0x10f000); u.mem_write(0x10f000,struct.pack('<Q',0x3fff0)); u.reg_write(UC_X86_REG_RDI,A)
    u.emu_start(N['__kernel_init'],0x3fff0,count=5000)
    if u.reg_read(UC_X86_REG_RIP)!=stop: return None
    g=lambda n: struct.unpack('<Q',u.mem_read(N[n],8))[0]
    o=[(g('KERNEL_ADDRESS_'+w)-KD+2**63)%2**64-2**63 for w in W[:5]]+[g('KERNEL_OFFSET_VMSPACE_'+w) for w in W[5:]]
    return dict(zip(W,o))
ok=bad=0; no=[]
for f in sorted(R):
    r=run(f)
    if r is None: no.append(f'{f>>16:x}')
    else:
        d=[w for w in W if w in R[f] and r[w]!=R[f][w]]
        if d: bad+=1; print('DIVERSO',f'{f>>16:x}',[(w,hex(r[w]),hex(R[f][w])) for w in d])
        else: ok+=1
print(sys.argv[1].split('\\')[-1],'firmware nel kit',len(R),'uguali',ok,'diversi',bad,'non riconosciuti',no,'| 14.50 e 15.00 rifiutati:',run(0x14500000) is None,run(0x15000000) is None)