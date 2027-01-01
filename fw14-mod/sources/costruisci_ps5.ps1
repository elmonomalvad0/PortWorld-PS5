param([string]$Prova='')
$r="D:\Claude\PortWorld-PS5"; $a="$r\aspetto"; $py="$r\strumenti\venv\Scripts\python.exe"; $sdk="$r\rif-payload-sdk\sdk\ps5-payload-sdk"; $crt="$a\terzi\sdk\sdk-master\crt"; $z="$a\terzi\zstd\zstd-1.5.7\lib"; $o="$a\ps5"; if($Prova){ $o="$a\ps5-prova" }; New-Item -ItemType Directory -Force $o | Out-Null; $ex=@(); if($Prova){ $ex=@("-DKIT_PROVA=`"$Prova`"") }; $inc="$r\strumenti\venv\Lib\site-packages\ziglang\lib\include"
$b=@('-target','x86_64-freebsd','-nostdinc','-fPIC','-fno-stack-protector','-fomit-frame-pointer','-fno-plt','-fno-sanitize=all','-mcpu=znver2','-c','-w'); $ps=@('-D__PROSPERO__','-D__ORBIS__',"-I$sdk\target\include","-I$inc"); $err=@()
function Compila($src,$out,$opt){ $m=& $py -I -m ziglang @opt -o "$o\$out.o" $src 2>&1; if($LASTEXITCODE){ $script:err+="--- $out"; $script:err+=$m | Select-Object -First 12 } }
foreach($f in Get-ChildItem $crt -Filter *.c){ Compila $f.FullName "crt_$($f.BaseName)" (@('cc')+$b+@('-O1','-ffreestanding','-fno-builtin','-fms-extensions','-isystem',$inc)) }
Compila "$crt\_start.S" 'crt__start' @('cc','-target','x86_64-freebsd','-c','-masm=intel')
$mem=@('-Dmalloc=pw_malloc','-Dfree=pw_free','-Dcalloc=pw_calloc','-Drealloc=pw_realloc')
foreach($f in (Get-ChildItem "$z\common","$z\decompress" -Filter *.c)){ Compila $f.FullName "z_$($f.BaseName)" (@('cc')+$b+$ps+@('-O2','-DNDEBUG','-DZSTD_DISABLE_ASM=1','-DZSTD_TRACE=0')) }
foreach($n in 'aspetto','at9','tex_astc'){ Compila "$a\src\$n.c" $n (@('cc')+$b+$ps+$mem+@('-O2','-DNDEBUG','-DM_PI=3.14159265358979323846',"-I$z","-I$a\terzi\stb")) }
foreach($n in 'avvia','principale'){ Compila "$a\src\$n.c" $n (@('cc')+$b+$ps+$ex+@('-O2')) }
foreach($n in 'bc7_c','bc7enc'){ Compila "$a\src\$n.cpp" $n (@('c++')+$b+@("-I$a\src\cxx")+$ps+@('-O2','-DNDEBUG','-fno-exceptions','-fno-rtti','-fno-threadsafe-statics')) }
[IO.File]::WriteAllText("$o\discos.S",".section .rodata`n.global discos_elf`n.global discos_elf_len`n.balign 16`ndiscos_elf:`n.incbin `"$(("$r\patch\compilatore\discos.elf").Replace('\','/'))`"`nfine:`n.balign 8`ndiscos_elf_len: .quad fine-discos_elf`n"); Compila "$o\discos.S" 'discos_dati' @('cc','-target','x86_64-freebsd','-c')
# nessuna intestazione di FreeBSD: le strutture della PS5 sono diverse (dirent, stat)
$est=foreach($n in 'avvia','principale','aspetto','at9'){ & $py -I -m ziglang @(@('cc')+$b+$ps+$ex+@("-I$z","-I$a\terzi\stb",'-DM_PI=3.14','-M','-MF','-')) "$a\src\$n.c" 2>$null | Select-String 'libc[\\/]+include' }
if($est){ $err+="intestazioni estranee: $($est.Count) $($est[0])" }
if($err){ $err; exit 1 }
$c=(Get-ChildItem $o -Filter 'crt_*.o').FullName; $lk=@('ld.lld','-m','elf_x86_64','-pie',"-T$sdk\ldscripts\elf_x86_64.x",'--eh-frame-hdr','-z','max-page-size=0x4000','--hash-style=gnu','--gc-sections','-s',"-L$sdk\target\lib"); $lib=@('-lc','-lkernel_web','-lSceLibcInternal','-lSceNet','-lc')
& $py -I -m ziglang @lk -o "$o\avvia.elf" @c "$o\avvia.o" @lib 2>&1 | Select-Object -First 20
$zz=(Get-ChildItem $o -Filter 'z_*.o').FullName; & $py -I -m ziglang @lk -o "$o\principale.elf" @c "$o\principale.o" "$o\aspetto.o" "$o\at9.o" "$o\tex_astc.o" "$o\bc7_c.o" "$o\bc7enc.o" "$o\discos_dati.o" @zz @lib 2>&1 | Select-Object -First 30
New-Item -ItemType Directory -Force "$o\simboli" | Out-Null; & $py -I -m ziglang @($lk | Where-Object { $_ -ne '-s' }) -o "$o\simboli\avvia.elf" @c "$o\avvia.o" @lib
Get-ChildItem $o -Filter *.elf | ForEach-Object { "$($_.Length) $($_.Name)" }