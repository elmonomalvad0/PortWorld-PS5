# Verifica indipendente: ogni blocco raggiungibile ha la sua impronta, e i file riletti sono quelli giusti
import sys,struct,hashlib,json
a=open(sys.argv[1],'rb').read(); b=open(sys.argv[2],'rb').read(); t=json.load(open(sys.argv[3])); B=65536; H=lambda x:hashlib.sha3_256(x).digest(); C=struct.unpack_from('<Q',a,0x58)[0]
mod=[q for q in range(0,len(a),B) if a[q:q+B]!=b[q:q+B]]; print('blocchi diversi',len(mod),[hex(x) for x in mod])
mal=0
for q in mod:
    if q and q<C:
        x=a.find(H(a[q:q+B])); y=b.find(H(b[q:q+B])); 
        if x!=y or y<0: mal+=1; print('POSIZIONE DIVERSA',hex(q),hex(x),hex(y))
print('impronte fuori posto',mal)
for n,f in (x.split('=',1) for x in sys.argv[4:]):
    d=open(f,'rb').read(); p=t[n][0]; print(n,'uguale',b[p:p+len(d)]==d)