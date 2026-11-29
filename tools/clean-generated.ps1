[CmdletBinding()]
param([switch]$Apply)
$ErrorActionPreference='Stop'
$repoRoot=(Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$outRoot=Join-Path $repoRoot 'out'
$targets=@()
if(Test-Path -LiteralPath $outRoot){
    $retired=@('design-language','focus-outline','interaction-acceptance','tools','varex-docs')
    $targets+=Get-ChildItem -LiteralPath $outRoot -Directory | Where-Object { $_.Name -in $retired -or $_.Name -like 'ui-snapshot-*' }
    $buildRoot=Join-Path $outRoot 'build'
    if(Test-Path -LiteralPath $buildRoot){
        $targets+=Get-ChildItem -LiteralPath $buildRoot -Directory | Where-Object { $_.Name -like 'ui-snapshots-*' }
    }
}
$deviceOutputs=@('varex4343he','xrayworx') | ForEach-Object { Join-Path $repoRoot "devices/$_/out" }
foreach($path in $deviceOutputs){if(Test-Path -LiteralPath $path){$targets+=Get-Item -LiteralPath $path}}
$captures=Join-Path $repoRoot 'design/screenshots'
if(Test-Path -LiteralPath $captures){$targets+=Get-Item -LiteralPath $captures}
foreach($target in $targets){
    $resolved=(Resolve-Path -LiteralPath $target.FullName).Path
    $insideOut=$resolved.StartsWith($outRoot+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase)
    if(-not $insideOut -and $resolved -ne $captures -and $resolved -notin $deviceOutputs){throw "Refusing path outside generated roots: $resolved"}
    if($target.Attributes -band [IO.FileAttributes]::ReparsePoint){throw "Refusing reparse-point target: $resolved"}
    if($Apply){Remove-Item -LiteralPath $resolved -Recurse -Force; Write-Output "Removed: $resolved"}
    else{Write-Output "Would remove: $resolved"}
}
if(-not $Apply){Write-Output 'Preview only. Pass -Apply to remove generated directories; standard build groups and acceptance are preserved.'}
