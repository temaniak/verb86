param(
    [switch]$Gui, [string]$Build = "$PSScriptRoot/../build-verb86",
    [string]$Fixtures = "$PSScriptRoot/../analysis/local/windows-fixtures"
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $Fixtures).Path
$env:LEX480_WIN_PREPARED = $root
$env:LEX480_WIN_ROM = Join-Path $root '480L-v410.zip'
$env:LEX480_WIN_HALL = Join-Path $root 'prepared/1.1'
$env:LEX480_WIN_DELAY = Join-Path $root 'prepared/6.2'
foreach ($item in @($env:LEX480_WIN_ROM,$env:LEX480_WIN_HALL,$env:LEX480_WIN_DELAY,(Join-Path $root 'experimental-proms.bin'))) {
    if (!(Test-Path -LiteralPath $item)) { throw "Missing local test input: $item" }
}
$out = (Resolve-Path -LiteralPath $Build).Path
$hostExe = Join-Path $out 'Lex480Vst3Host_artefacts/Release/Lex480Vst3Host.exe'
$plugin = Join-Path $out 'Lex480Probe_artefacts/Release/VST3/verb86.vst3'
if (!(Test-Path -LiteralPath $hostExe) -or !(Test-Path -LiteralPath $plugin)) { throw "Missing test host or VST3 under $out" }
if ($Gui) { & $hostExe $plugin --gui } else { & $hostExe $plugin }
exit $LASTEXITCODE
