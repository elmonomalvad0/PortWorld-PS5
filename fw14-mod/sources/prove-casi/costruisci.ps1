$r="D:\Claude\PortWorld-PS5"; $a="$r\aspetto"; $c="$a\prove\casi"; $b="$c\build"; $py="$r\strumenti\venv\Scripts\python.exe"; $z="$a\terzi\zstd\zstd-1.5.7\lib"; New-Item -ItemType Directory -Force $b | Out-Null
Copy-Item "$a\src\*.c","$a\src\*.h","$a\src\*.cpp" $b -Force; Copy-Item "$c\ps5.h" "$b\ps5.h" -Force
foreach($n in 'bc7_c','bc7enc'){ & $py -I -m ziglang c++ -O2 -DNDEBUG -c -o "$b\$n.obj" "$b\$n.cpp" }; & $py -I -m ziglang cc -O2 -c -o "$b\finto.obj" "$c\finto.c"
Remove-Item "$b\prova.exe" -ErrorAction Ignore
& $py -I -m ziglang cc -O2 -Dfwrite=scrivi_finto -w "-I$c\vuoti" -c -o "$b\principale.obj" "$b\principale.c"
$src=@("$b\principale.obj","$b\aspetto.c","$b\at9.c","$b\tex_astc.c")+(Get-ChildItem "$z\common","$z\decompress" -Filter *.c | ForEach-Object FullName)
& $py -I -m ziglang cc -O2 "-Dmalloc=pw_malloc" "-Dfree=pw_free" "-Dcalloc=pw_calloc" "-Drealloc=pw_realloc" -Dfwrite=scrivi_finto -D_USE_MATH_DEFINES -D_CRT_SECURE_NO_WARNINGS '-DZSTD_DISABLE_ASM=1' -DNDEBUG -w "-I$c\vuoti" "-I$z" "-I$a\terzi\stb" -o "$b\prova.exe" @src "$b\bc7_c.obj" "$b\bc7enc.obj" "$b\finto.obj" 2>&1 | Select-Object -First 25
"costruito $(if(Test-Path "$b\prova.exe"){0}else{1})"