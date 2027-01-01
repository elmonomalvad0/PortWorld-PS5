import sys,json,struct,io
from PIL import Image
import subprocess
pkg,est,w,ps5,disc=sys.argv[1:]
f=open(pkg,'rb'); f.seek(0x1d3f3a60); p=f.read(1049); d=json.loads(p); d['contentVersion']='01.100.000'; L=d['localizedParameters']
for k in ('es-ES','es-419'): L.pop(k)
L['en-US']['titleName']='PortWorld 1.1 - FW 14 mod by Magixdevil'; d['pubtools']['creationDate']='2026-12-31 00:00:00'
q=json.dumps(d,indent=2).encode()+b'\n'; print('param',len(q)); assert len(q)<=1049; q=q[:-1]+b' '*(1049-len(q))+b'\n'; json.loads(q); open(w+'/param-compilatore.json','wb').write(q)
t=json.load(open(est+'/posizioni.json'))
def elf(b): return struct.unpack_from('<Q',b,40)[0]+struct.unpack_from('<H',b,58)[0]*struct.unpack_from('<H',b,60)[0]
a=open(ps5+'/avvia.elf','rb').read(); s=t['assets/discos.elf'][1] if 'assets/discos.elf' in t else None; print([k for k in t if 'discos' in k or 'recibe' in k or 'titulo' in k])
z=open(ps5+'/principale.elf','rb').read(); print('lunghezza ELF ricavata uguale',elf(a)==len(a),elf(z)==len(z)); assert elf(z)==len(z)
open(w+'/discos.elf','wb').write(a.ljust(135208,b'\0'))
# immagine di riserva 1920x1080: dal pic0 originale, stessa intestazione DX10 con dimensioni nuove
b=open(est+'/kit/titulo/sce_sys/pic0.dds','rb').read(); print('intestazione',struct.unpack_from('<7I',b,4),struct.unpack_from('<5I',b,128)); Image.open(io.BytesIO(b)).convert('RGBA').resize((1920,1080),Image.LANCZOS).save(w+'/riserva.png')