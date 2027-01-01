# Prova la preparazione dell'aspetto in tutti gli stati "sporchi" immaginabili. Uso: casi.py exe kit mini.nup riferimenti cartella_lavoro
import io
from PIL import Image
import sys,os,shutil,subprocess,time,random,hashlib,struct,concurrent.futures as cf
EXE,KIT,NUP,RIF,LAV=map(os.path.abspath,sys.argv[1:]); S7=['portworld.ini','sce_sys/param.json','sce_sys/icon0.png','sce_sys/pic0.dds','sce_sys/pic1.dds','sce_sys/snd0.at9','assets/intro/presentacion.png']
L=lambda p:open(p,'rb').read(); D='data/PWtitulo2'; N='data/PortWorld/gioco.nup'; H=lambda b:hashlib.sha1(b).hexdigest()
kit={n:L(f'{KIT}/{n}') for n in S7}; kit['sce_sys/pic1.dds']=kit['sce_sys/pic0.dds']
rif={n:(kit[n] if n in S7[:2] else L(f'{RIF}/{n}')) for n in S7}
class T:
    def __init__(s,nome):
        s.d=f'{LAV}/{nome}'; shutil.rmtree(s.d,True); os.makedirs(s.d+'/data/PortWorld'); s.p=lambda x:f'{s.d}/{x}'; s.kit=KIT; s.o=''; s.rc=0; shutil.copyfile(NUP,s.p(N)); s.vecchio(N)
    def vecchio(s,f,sec=9999): t=time.time()-sec; os.utime(s.p(f),(t,t))
    def via(s,tempo=None,**e):
        q=subprocess.Popen([EXE],cwd=s.d,env={**os.environ,'KIT':s.kit,**{k:str(v) for k,v in e.items()}},stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        try: s.o=q.communicate(timeout=tempo)[0].decode('latin1')
        except subprocess.TimeoutExpired: q.kill(); s.o=q.communicate()[0].decode('latin1')
        s.rc=q.returncode; return s
    def scrivi(s,f,b): os.makedirs(os.path.dirname(s.p(f)),exist_ok=True); open(s.p(f),'wb').write(b)
    def stato(s):       # manca | rotta | base | parziale | completa
        if not os.path.isdir(s.p(D)): return 'manca'
        try: x={n:L(s.p(f'{D}/{n}')) for n in S7}
        except OSError: return 'rotta'
        n=sum(len(f) for _,_,f in os.walk(s.p(D)))
        if n!=7: return 'rotta'
        if x==rif: return 'completa'
        if x==kit: return 'base'
        return 'parziale' if all(x[n] in (kit[n],rif[n]) for n in S7) else 'rotta'
    def segno(s):
        try: return L(s.p(D+'.txt')).split()[0].decode()
        except (OSError,IndexError): return '-'
    def avanzi(s): return [x for x in os.listdir(s.p('data')) if x not in ('PortWorld','PWtitulo2','PWtitulo2.txt','PWtitulo2.lock','PWtitulo2.ok','homebrew')]
    def ok(s,stato,segno=None): return s.stato()==stato and (segno is None or s.segno()==segno) and not s.avanzi()
    def intera(s):      # file leggibili per intero, anche se il contenuto viene da un .nup rovinato
        if s.stato()!='rotta': return True
        try:
            x={n:L(s.p(f'{D}/{n}')) for n in S7}
            for n in (S7[2],S7[6]): Image.open(io.BytesIO(x[n])).load()
            return all(x[n]==kit[n] for n in S7[:2]) and all(len(x[n])==8294548 and x[n][:148]==kit[n][:148] for n in S7[3:5]) and struct.unpack('<I',x[S7[5]][4:8])[0]+8==len(x[S7[5]])
        except Exception: return False
    def buona(s): return s.stato() in ('manca','base','parziale','completa')
C={}
def caso(f): C[f.__name__]=f; return f
def pronta(t): t.via(); assert t.ok('completa','7'),(t.stato(),t.o); return t
@caso
def pulita(t): pronta(t); m=os.stat(t.p(D)).st_ctime_ns; t.via(); return t.ok('completa','7') and 'leggo' not in t.o and os.stat(t.p(D)).st_ctime_ns==m
@caso
def avanzi_versione_precedente(t):
    for n in S7: t.scrivi('data/PWtitulo/'+n,kit[n])
    t.scrivi('data/PWtitulo/altro/x','a'.encode()); t.scrivi('data/PWtitulo.txt',b'aspetto-1.1-1 x'); t.scrivi('data/PWtitulo.tmp/a',b''); return pronta(t)
def guasto(n,f):
    def g(t):
        pronta(t); f(t,D+'/'+n); assert t.stato()=='rotta'; t.via(); return t.ok('completa','7')
    g.__name__='guasto_'+n.split('/')[-1]+'_'+f.__name__; C[g.__name__]=g
def vuoto(t,p): open(t.p(p),'wb').close()
def tagliato(t,p): b=L(t.p(p)); open(t.p(p),'wb').write(b[:len(b)*2//3])
def assente(t,p): os.remove(t.p(p))
for n in S7:
    for f in (vuoto,tagliato,assente): guasto(n,f)
@caso
def param_dds_reale(t): pronta(t); b=kit[S7[1]]; t.scrivi(D+'/'+S7[1],b[:-6]+b'DDS |\0'); t.via(); return t.ok('completa','7')
@caso
def file_estraneo_in_old(t): t.scrivi(D+'.old/.DS_Store',b'x'); t.scrivi(D+'.old/a/b/c',b'x'); t.scrivi(D+'.tmp/z/.y',b'x'); return pronta(t)
@caso
def cartella_e_un_file(t): t.scrivi(D,b'x'); return pronta(t)
@caso
def segno_rovinato(t): pronta(t); t.scrivi(D+'.txt',b'\0'*40); t.via(); return t.ok('completa','7')
@caso
def segno_7_cartella_assente(t): t.scrivi(D+'.txt',b'7 1 99\n'); return pronta(t)
@caso
def kit_cambiato(t):
    pronta(t); k=t.p('kit2'); shutil.copytree(KIT,k); b=L(k+'/sce_sys/param.json').replace(b'Mario Kart World',b'Mario Kart Wurld'); open(k+'/sce_sys/param.json','wb').write(b); t.kit=k; t.via(); return L(t.p(D+'/sce_sys/param.json'))==b and t.segno()=='7' and not t.avanzi()
@caso
def kit_illeggibile(t):
    pronta(t); k=t.p('kit3'); os.makedirs(k); open(k+'/portworld.ini','wb').write(kit['portworld.ini']); t.kit=k; t.via(); return t.ok('completa','7')
@caso
def senza_nup_poi_arriva(t): os.rename(t.p(N),t.p('via.nup')); t.via(); a=t.ok('base'); os.rename(t.p('via.nup'),t.p(N)); t.via(); return a and t.ok('completa','7')
@caso
def nup_sparisce_dopo(t): pronta(t); os.remove(t.p(N)); t.via(); return t.ok('completa','7')
@caso
def nup_in_copia(t): t.vecchio(N,3); t.via(); a=t.ok('base','-'); t.vecchio(N); t.via(); return a and t.ok('completa','7')
@caso
def nup_troncato_poi_giusto(t):
    b=L(t.p(N)); t.scrivi(N,b[:len(b)//2]); t.vecchio(N); [t.via() for _ in range(3)]; a=t.buona() and t.stato()!='completa' and t.segno()!='7'; t.via(); a=a and 'leggo' not in t.o
    t.scrivi(N,b); t.vecchio(N); z=L(t.p(D+'.txt')).split(); t.scrivi(D+'.txt',b'%s %s %d\n'%(z[0],z[1],int(z[2])-700)); t.via(); return a and t.ok('completa','7')
@caso
def nup_altro_gioco(t): t.scrivi(N,b'NUP\1'+b'\0'*5000); t.vecchio(N); t.via(); return t.ok('base','-')
@caso
def nup_rovinato(t):
    b=bytearray(L(t.p(N))); random.seed(5)
    for i in range(6):
        c=bytearray(b); [c.__setitem__(random.randrange(4096 if i<3 else len(c)),random.randrange(256)) for _ in range(300)]; t.scrivi(N,bytes(c)); t.vecchio(N); shutil.rmtree(t.p(D),True); t.via()
        if not t.intera() or t.rc not in (0,1): print('   ',i,t.stato(),t.rc); return False
    return True
@caso
def segno_non_scrivibile(t): t.via(SEGNO_PIENO=1); a=t.ok('base') and 'AVVISO' not in t.o; t.via(); return a and t.ok('completa','7')
def pieno(mb):
    def g(t):
        t.via(SPAZIO=int(mb*1e6)); a=t.buona(); s=t.stato(); t.via(); b=t.ok('completa','7')
        if not(a and b): print('   ',mb,s,t.stato(),t.avanzi())
        return a and b
    C[f'disco_pieno_{mb}MB']=g
for m in (0,.001,3,6,14,20,23,24,30,40,42,44,46,50,55,60,64,68): pieno(m)
def pieno_vecchia_rotta(t): pronta(t); t.scrivi(D+'/'+S7[1],b'{rotto'); t.via(SPAZIO=1000); a=t.stato()=='manca'; t.via(); return a and t.ok('completa','7')
caso(pieno_vecchia_rotta)
def corrente(i):
    def g(t):
        random.seed(i); 
        for _ in range(3):
            t.via(tempo=random.uniform(.02,2.5)); 
            if not t.buona(): print('   ',i,'dopo stacco',t.stato()); return False
        t.via(); return t.ok('completa','7')
    C[f'corrente_{i}']=g
for i in range(10): corrente(i)
G='data/PortWorld/PortWorld-PPSA99180.pkg'
@caso
def pkg_vecchio_una_volta(t):
    t.scrivi(G,b'vecchio'); t.via(); a=t.ok('completa','7') and not os.path.exists(t.p(G)) and L(t.p(G+'.old'))==b'vecchio' and 'renamed' in t.o
    t.scrivi(G,b'nuovo'); [t.via() for _ in range(3)]; return a and L(t.p(G))==b'nuovo' and L(t.p(G+'.old'))==b'vecchio' and 'renamed' not in t.o
@caso
def pkg_vecchio_con_altri_old(t):
    t.scrivi(G,b'c'); t.scrivi(G+'.old',b'a'); t.scrivi(G+'.old1',b'b'); t.via(); return [L(t.p(G+x)) for x in ('.old','.old1','.old2')]==[b'a',b'b',b'c'] and not os.path.exists(t.p(G)) and t.ok('completa','7')
@caso
def pkg_segno_impossibile(t):       # disco pieno: niente segno, quindi non si tocca nulla; al giro dopo si fa
    t.scrivi(G,b'x'); t.via(SPAZIO=0); a=L(t.p(G))==b'x' and not os.path.exists(t.p(D+'.ok')); t.via(); return a and L(t.p(G+'.old'))==b'x' and t.ok('completa','7')
@caso
def pkg_senza_vecchio(t): pronta(t); t.scrivi(G,b'nuovo'); t.via(); return L(t.p(G))==b'nuovo' and 'renamed' not in t.o
@caso
def backports_avviso(t): t.scrivi('data/homebrew/backports/PPSA99181/eboot.bin',b'x'); t.via(); a='old patches' in t.o; t.via(); return a and 'old patches' not in t.o and os.path.exists(t.p('data/homebrew/backports/PPSA99181/eboot.bin'))
def uno(n):
    t=T(n)
    try: r=bool(C[n](t))
    except Exception as e: r=False; print('   ',n,type(e).__name__,str(e)[:300])
    if r: shutil.rmtree(t.d,True)
    else: print('  FALLITO',n,t.stato(),t.segno(),t.avanzi(),t.o[-300:])
    return r
if __name__=='__main__':
    t0=time.time()
    with cf.ThreadPoolExecutor(5) as x: r=dict(zip(C,x.map(uno,C)))
    print(f'casi {len(r)}, riusciti {sum(r.values())}, falliti {[k for k,v in r.items() if not v]}, {time.time()-t0:.0f} s'); sys.exit(not all(r.values()))