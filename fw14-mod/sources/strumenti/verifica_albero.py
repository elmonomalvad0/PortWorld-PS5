# Ogni blocco dati deve avere la sua impronta con accanto il suo numero; i blocchi di tabella devono essere registrati da qualche parte.
import sys,struct,hashlib
m=open(sys.argv[1],'rb').read(); B=65536; C=struct.unpack_from('<Q',m,0x58)[0]; META=0x1d310000; SB=struct.unpack_from('<Q',m,0x20)[0]; H=lambda b:hashlib.sha3_256(b).digest(); no=[]; tab=[]
import collections
# indice di tutte le impronte: posizione a passo 4
zona=m[META:C]; num=collections.defaultdict(set)
for off in range(0,len(zona)-36,4): 
    v=struct.unpack_from('<I',zona,off+32)[0]
    if 0<=v<C//B: num[v].add(off)
for x in range(B,C,B):
    d=H(m[x:x+B])
    if not any(zona[o:o+32]==d for o in num[x//B-1]): (no if x<META else tab).append((hex(x),zona.find(d)>=0))
print(sys.argv[1].split('\\')[-1],'blocchi dati senza impronta propria:',len(no),no[:12],'| tabelle senza numero:',tab,'| superblocco',hex(SB))