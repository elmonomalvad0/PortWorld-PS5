# PortWorld 1.1 log collector (Windows 10/11). It only READS from the console.
param([string]$Ip='',[int]$Port=3232,[int]$Minutes=60,[int]$FtpPort=0,[switch]$NoFtp)
if(-not $Ip){ $Ip=(Read-Host 'PS5 IP address (Settings > Network), e.g. 192.168.1.50').Trim() }
$dir=Join-Path $PSScriptRoot ('PortWorld-log-'+(Get-Date -Format 'yyyyMMdd-HHmmss')); New-Item -ItemType Directory $dir | Out-Null
$enc=[Text.Encoding]::GetEncoding(28591); $keep='\[(compilador|mkw|aspetto)\]|PPSA9918[01]|PORTWORLD|SIG(SEGV|ILL|BUS|ABRT|SYS|FPE)|CE-\d{6}|coredump|STATE_(COMPLETE|ERROR)|RUN_STATE|applyPatch|FATAL|fault|panic|out of memory'
function Hide-Private([string]$t){ $t=$t -replace '\b(\d{1,3}\.){3}\d{1,3}\b','x.x.x.x'; $t=$t -replace '\b([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b','xx:xx'; $t=$t -replace '(?i)[\w.+-]+@[\w-]+\.[\w.]+','(email)'; $t -replace "(?i)(user(Id)?\W{0,3})(0x)?[0-9a-f]{6,}",'$1(id)' }
$w=New-Object IO.StreamWriter((Join-Path $dir 'console.txt'),$false); $w.AutoFlush=$true; $buf=New-Object byte[] 262144; $end=(Get-Date).AddMinutes($Minutes); $rest=''; $extra=0; $n=0; $ok=$false; $stop=$false
Write-Host "Recording. Now reproduce the problem on the PS5. Press Q here when it has happened."
while(-not $stop -and (Get-Date) -lt $end){
  $k=New-Object Net.Sockets.TcpClient
  try{
    if(-not $k.ConnectAsync($Ip,$Port).Wait(4000)){ throw 'no answer' }
    if(-not $ok){ Write-Host 'Connected to the console log.' }; $ok=$true; $s=$k.GetStream()
    while(-not $stop -and (Get-Date) -lt $end){
      try{ if([Console]::KeyAvailable -and [Console]::ReadKey($true).Key -eq 'Q'){ $stop=$true; break } }catch{}
      if(-not $s.DataAvailable){ if($k.Client.Poll(200000,'SelectRead') -and $k.Client.Available -eq 0){ break }; continue }
      $q=$s.Read($buf,0,$buf.Length); if($q -le 0){ break }
      $p=($rest+$enc.GetString($buf,0,$q)) -split "`r?`n"; $rest=$p[-1]; $h=(Get-Date).ToString('HH:mm:ss')
      for($i=0;$i -lt $p.Count-1;$i++){ if($p[$i] -match 'SIG(SEGV|ILL|BUS|ABRT|SYS|FPE)|FATAL|panic'){ $extra=80 }; if($extra -gt 0 -or $p[$i] -match $keep){ $w.WriteLine($h+' '+(Hide-Private $p[$i])); $n++; if($extra -gt 0){ $extra-- } } }
    }
  }catch{ if(-not $ok){ Write-Host "Port $Port on the PS5 does not answer: start a klog server payload (klogsrv), then wait. Q = stop."; } }
  $k.Close(); $t=0; while(-not $stop -and $t -lt 10){ Start-Sleep -Milliseconds 200; $t++; try{ if([Console]::KeyAvailable -and [Console]::ReadKey($true).Key -eq 'Q'){ $stop=$true } }catch{} }
}
$w.Close(); Write-Host "$n lines saved."
if(-not $NoFtp){
  $a=Read-Host 'CLOSE the game and PortWorld on the PS5 first. Is everything closed and is the FTP server on? (y/n)'
  if($a -match '^[ysYS]'){
    if(-not $FtpPort){ $x=Read-Host 'FTP port [2121]'; if($x -match '^\d+$'){ $FtpPort=[int]$x } else { $FtpPort=2121 } }
    $h="ftp://${Ip}:$FtpPort"; $o=@()
    foreach($d in '/data/PortWorld/','/data/PWtitulo2/','/data/PWtitulo2/sce_sys/','/data/homebrew/backports/'){ $o+="== $d"; $o+=(curl.exe -s --max-time 10 "$h$d" 2>&1 | ForEach-Object { Hide-Private "$_" }) }
    $o+='== PWtitulo2.txt'; $o+=(curl.exe -s --max-time 10 "$h/data/PWtitulo2.txt" 2>&1 | ForEach-Object { "$_" }); $o | Set-Content (Join-Path $dir 'folders.txt')
    foreach($f in 'mkw.log','mkw.1.log','mkw.2.log'){ $g=(curl.exe -s --max-time 15 "$h/data/homebrew/PPSA99180/mkwps5/logs/$f" 2>$null | ForEach-Object { Hide-Private "$_" }); if($g){ $g | Set-Content (Join-Path $dir "game-$f") } }
  }
}
@('PortWorld 1.1 - FW 14 mod by Magixdevil - fill in and send together with a PHOTO of the error on screen','','PS5 model:','System software (firmware):','Jailbreak / kstuff version:','ShadowMountPlus version (if used):','How the PKG was installed:','Game version of the .nup:','Older PortWorld installed before (y/n, which):','Internal or USB/extended storage:','Free space:','What I did, and at what time the error appeared:') | Set-Content (Join-Path $dir 'info.txt')
Compress-Archive -Path (Join-Path $dir '*') -DestinationPath "$dir.zip" -Force
Write-Host "Done: $dir.zip"; Write-Host 'Fill in info.txt in the folder and send it with the zip and a photo of the error. Read the files before posting them in public.'
