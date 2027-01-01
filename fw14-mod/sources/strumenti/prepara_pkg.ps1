# Costruisce il PKG del compilatore e lo consegna solo se TUTTI i controlli passano. Non tocca la PS5.
$r="D:\Claude\PortWorld-PS5"; $T="$r\strumenti"; $py="$T\venv\Scripts\python.exe"; $u="$r\compilatore-1.0-ufficiale"; $es="$u\estratti"; $w="$r\patch\pkg11-finale"; $a="$r\aspetto"; $t0=Get-Date
New-Item -ItemType Directory -Force $w | Out-Null; $n="$w\PortWorld-1.1-FW14-mod-by-Magixdevil.pkg"; Remove-Item $n,"$w\prova.pkg" -ErrorAction Ignore; $script:no=0
function Esito($che,$ok,$nota=''){ if($ok){ "  OK   $che $nota" } else { "  NO   $che $nota"; $script:no++ } }
Copy-Item "$r\patch\pkg11\riserva.dds","$r\patch\pkg11\param-gioco.json","$r\patch\pkg11\dispatch.o" $w -Force
$V=[IO.File]::ReadAllText("$es\kit\VERSION"); $V2=$V.Replace("describe=portworld-1.0-36-","describe=portworld-1.1-36-"); [IO.File]::WriteAllText("$w\VERSION",$V2)   # entra nell'impronta del lavoro salvato: cambiarla a OGNI versione pubblicata, o si riusa l'eboot vecchio
Esito "VERSION diversa dall'originale, stessa lunghezza" ($V2 -cne $V -and (Get-Item "$w\VERSION").Length -eq (Get-Item "$es\kit\VERSION").Length)
Remove-Item "$a\ps5\avvia.elf","$a\ps5\principale.elf" -ErrorAction Ignore; $b=& "$a\costruisci_ps5.ps1"; Esito 'programmi per PS5' ("$b" -match 'avvia\.elf' -and "$b" -match 'principale\.elf' -and "$b" -notmatch 'error') "$b"
$J=@{}
$J.casi=Start-ThreadJob { & "$using:a\prove\casi\lancia.ps1" }
$J.fw=Start-ThreadJob { & $using:py -I "$using:T\prova_fw.py" "$using:a\ps5\simboli\avvia.elf" "$using:a\terzi\sdk\sdk-master\crt\kernel.c" 2>&1 }
$e=& $py -I "$T\eboot_11.py" "$es\eboot.bin" "$w\eboot.bin" 2>&1; Esito 'eboot: cartella presente e assente' ((@($e) -match "PWtitulo2.*pila ok True rcx ok True rip ok True").Count -eq 2 -and "$e" -match 'lunghezza uguale True') (@($e)[-1])
$q=& $py -I "$T\pezzi_11.py" "$u\PortWorld-Compiler-1.0.pkg" $es $w "$a\ps5" x 2>&1; Esito 'param e discos.elf' ("$q" -match 'ricavata uguale True True')
$c=& $py -I -c @"
import sys,re,json
w,a,e=sys.argv[1:]; R=lambda p:open(p,'rb').read(); q=R(w+'/riserva.dds'); z=R(a+'/principale.elf'); P=0x200000; b=q+bytes(P-len(q))+z; b+=bytes(8294548-len(b)); open(w+'/pic1.dds','wb').write(b)
print('pic1',len(b)==8294548); v=R(a+'/avvia.elf'); d=R(w+'/discos.elf'); print('discos',d==v+bytes(135208-len(v)))
n=set(re.findall(rb'/data/PWtitulo\w*',R(w+'/eboot.bin'))); m={x for x in re.findall(rb'/data/PWtitulo\w+',z)}; print('nome',n=={b'/data/PWtitulo2'} and m=={b'/data/PWtitulo2'},n,m)
o=json.loads(R(e+'/kit/titulo/sce_sys/param.json')); p=json.loads(R(w+'/param-gioco.json')); o['localizedParameters']['en-US']['titleName']='Mario Kart World'; print('param',o==p and R(w+'/param-gioco.json')[-3:]==b'\n}\n')
T=json.load(open(e+'/posizioni.json')); L={'eboot.bin':'eboot.bin','assets/discos.elf':'discos.elf','kit/titulo/sce_sys/pic1.dds':'pic1.dds','kit/titulo/sce_sys/param.json':'param-gioco.json','kit/enlace/runtime/dispatch.o':'dispatch.o'}
print('lunghezze',all(len(R(w+'/'+f))==T[k][1] for k,f in L.items()))
"@ $w "$a\ps5" $es 2>&1; Esito 'pezzi: pic1, discos, nome cartella, param, lunghezze' ((@($c) -match ' True').Count -eq 5) ($(if((@($c) -match ' True').Count -ne 5){"$c"}))
$pz=@("eboot.bin=$w\eboot.bin","assets/discos.elf=$w\discos.elf","assets/recibe.elf=$r\patch\compilatore\recibe.elf","kit/titulo/sce_sys/pic1.dds=$w\pic1.dds","kit/titulo/sce_sys/param.json=$w\param-gioco.json","kit/enlace/runtime/dispatch.o=$w\dispatch.o","kit/VERSION=$w\VERSION")
$k=& $py -I "$T\crea_pkg.py" "$u\PortWorld-Compiler-1.0.pkg" "$es\posizioni.json" "$es\kit\claves\passcode.bin" "$T\formule_pkg.py" "$w\prova.pkg" "@param=$w\param-compilatore.json" @pz 2>&1; Esito 'creazione PKG' ($LASTEXITCODE -eq 0) (@($k)[-1])
if(Test-Path "$w\prova.pkg"){
 $J.albero=Start-ThreadJob { & $using:py -I "$using:T\verifica_albero.py" "$using:w\prova.pkg" 2>&1 }
 $J.formule=Start-ThreadJob { & $using:py -I "$using:T\formule_pkg.py" "$using:w\prova.pkg" "$using:es\kit\claves\passcode.bin" 2>&1 }
 $J.file=Start-ThreadJob { & $using:py -I "$using:T\verifica_pkg2.py" "$using:u\PortWorld-Compiler-1.0.pkg" "$using:w\prova.pkg" "$using:es\posizioni.json" @using:pz 2>&1 }
}
$J.Values | Wait-Job -Timeout 150 | Out-Null; $o=@{}; foreach($x in $J.Keys){ $o[$x]=@(Receive-Job $J[$x] 2>&1 | ForEach-Object { "$_" }) }
Esito 'stati sporchi della console' ("$($o.casi)" -match 'costruito 0' -and "$($o.casi)" -match 'falliti \[\]') ($o.casi[-1])
Esito 'firmware in emulazione' ("$($o.fw)" -match 'diversi 0 non riconosciuti \[\]' -and "$($o.fw)" -match 'rifiutati: True True') ($o.fw[-1])
Esito 'impronte di tutti i blocchi' ("$($o.albero)" -match 'senza impronta propria: 0 ')
Esito 'formule del PKG' ("$($o.formule)" -match 'differenze nella tabella 0 ' -and ($o.formule -match '^\s+OK ').Count -ge 9 -and "$($o.formule)" -notmatch '\bNO\b') "$(($o.formule -match '^\s+OK ').Count) voci OK"
Esito 'sette file riletti dal PKG' (($o.file -match ' uguale True').Count -eq 7 -and ($o.file -match ' uguale False').Count -eq 0)
"controlli falliti: $script:no, $([int]((Get-Date)-$t0).TotalSeconds) s"
if($script:no){ Remove-Item "$w\prova.pkg" -ErrorAction Ignore; 'PKG NON CONSEGNATO'; exit 1 }
Move-Item "$w\prova.pkg" $n; "$((Get-Item $n).Length) $((Get-FileHash $n).Hash.ToLower()) $n"