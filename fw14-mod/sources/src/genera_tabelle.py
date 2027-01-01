import re,sys
s=open(sys.argv[1]).read(); T={}
for n,b in re.findall(r"static const uint\w+ (\w+)\[\d+\]\s*=\s*\{(.*?)\};",s,re.S): T[n]=[int(v,0) for v in re.findall(r"0x[0-9A-Fa-f]+|\d+",b)]
o=["// Generato da huffCodes.c di LibAtrac9 (Copyright (c) 2018 Alex Barney, licenza MIT). I codici inesistenti hanno lunghezza 5000.","#include <stdint.h>"]
for n,v in T.items():
    if n.endswith('Bits'): v=[x or 5000 for x in v]
    o.append(f"static const uint16_t {n}[{len(v)}] = {{{','.join(map(str,v))}}};")
def r(k): return k if k in T else '0'
for w in ('Bits','Codes'):
    o.append(f"static const uint16_t *const SP_{w}[2][8][4] = {{"+','.join('{'+','.join('{'+','.join(r(f'Spectrum{c}{p}{k}{w}') for k in range(1,5))+'}' for p in range(8))+'}' for c in 'AB')+"};")
    o.append(f"static const uint16_t *const SF_{w}[2][6] = {{"+','.join('{'+','.join(r(f'ScaleFactors{c}{L}{w}') for L in range(6))+'}' for c in 'AB')+"};")
open(sys.argv[2],'w').write('\n'.join(o)+'\n'); print(len(T),'tabelle')