# Turns the ORIGINAL PortWorld-Compiler-1.0.pkg by elmonomalvad0 into the 1.1 FW 14 mod. The original file is not changed.
param([string]$Pkg='')
$ErrorActionPreference='Stop'
if(-not $Pkg){ $Pkg=Join-Path $PSScriptRoot 'PortWorld-Compiler-1.0.pkg' }
if(-not (Test-Path -LiteralPath $Pkg)){ Write-Host "Put the original PortWorld-Compiler-1.0.pkg in this folder and run again: $Pkg not found."; exit 1 }
$out=Join-Path $PSScriptRoot 'PortWorld-1.1-FW14-mod-by-Magixdevil.pkg'; $tmp="$out.tmp"
$g=New-Object IO.Compression.GZipStream([IO.File]::OpenRead((Join-Path $PSScriptRoot 'portworld-1.1-fw14.pwp')),[IO.Compression.CompressionMode]::Decompress); $m=New-Object IO.MemoryStream; $g.CopyTo($m); $g.Close(); $m.Position=0; $b=New-Object IO.BinaryReader($m)
$A=[Text.Encoding]::ASCII; if($A.GetString($b.ReadBytes(4)) -ne 'PWP1'){ throw 'damaged patch file' }; $h1=$A.GetString($b.ReadBytes(64)); $h2=$A.GetString($b.ReadBytes(64)); $len=$b.ReadInt64(); $n=$b.ReadInt32()
Write-Host 'Checking the original PKG...'; if((Get-FileHash -LiteralPath $Pkg -Algorithm SHA256).Hash -ne $h1){ Write-Host 'This is not the original PortWorld-Compiler-1.0.pkg, or it is damaged. Download it again.'; exit 1 }
try{
  Copy-Item -LiteralPath $Pkg -Destination $tmp -Force; $f=[IO.File]::Open($tmp,'Open','ReadWrite')
  try{ for($i=0;$i -lt $n;$i++){ $o=$b.ReadInt64(); $l=$b.ReadInt32(); $d=$b.ReadBytes($l); $f.Position=$o; $f.Write($d,0,$l) }; $f.SetLength($len) } finally { $f.Close() }
  if((Get-FileHash -LiteralPath $tmp -Algorithm SHA256).Hash -ne $h2){ throw 'the result is not correct' }
  Move-Item -LiteralPath $tmp -Destination $out -Force; Write-Host "Done and verified: $out"
}catch{ Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue; Write-Host "Failed: $_"; exit 1 }
