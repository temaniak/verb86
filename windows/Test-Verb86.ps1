param(
    [string]$Build = "$PSScriptRoot/../build-verb86",
    [Parameter(Mandatory)][string]$Rom,
    [Parameter(Mandatory)][string]$ReferenceAudit,
    [string]$Fixture
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $Build).Path
$report = Get-Content -Raw -LiteralPath $ReferenceAudit | ConvertFrom-Json
if ($report.passed -ne $report.catalog_count -or $report.catalog_count -le 0) { throw "Incomplete AU baseline" }
$hostDir = Join-Path $root 'Lex480Vst3Host_artefacts/Release'
$hostExe = @('Lex480Vst3Host.exe','Lex480 VST3 Test Host.exe') | ForEach-Object { Join-Path $hostDir $_ } |
    Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
$plugin = Join-Path $root 'Lex480Probe_artefacts/Release/VST3/verb86.vst3'
if (!$hostExe -or !(Test-Path -LiteralPath $plugin)) { throw "Missing full VST3 or test host in $root" }

$work = New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid().ToString()))
$oldSelection = $env:LEX480_ROM_SELECTION_FILE
try {
    $env:LEX480_ROM_SELECTION_FILE = Join-Path $work.FullName 'rom-source.txt'
    [IO.File]::WriteAllText($env:LEX480_ROM_SELECTION_FILE, (Resolve-Path -LiteralPath $Rom).Path)
    if (!$Fixture) {
        $Fixture = Join-Path $work.FullName 'test-input.bin'
        & python "$PSScriptRoot/../tools/verb86_fixture.py" $Fixture
        if ($LASTEXITCODE) { throw "Could not generate the reference stimulus" }
    }
    $bytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $Fixture).Path)
    $hash = [Security.Cryptography.SHA256]::Create()
    try { $actual = [BitConverter]::ToString($hash.ComputeHash($bytes, 8, $bytes.Length-8)).Replace('-','') }
    finally { $hash.Dispose() }
    if ($actual -ne $report.stimulus_sha256) { throw "Input differs from the AU reference stimulus" }
    $menu = @(& $hostExe $plugin --menu)
    $positions = if ($null -ne $report.program_positions) { $report.program_positions } else { $report.catalog_count }
    if ($LASTEXITCODE -or $menu[0] -ne "programs`t$positions") { throw "Wrong VST3 program count" }
    if ($null -ne $report.reserved_programs) {
        foreach ($entry in $report.reserved_programs.PSObject.Properties) {
            $index = [int]$entry.Name
            if ($menu[1+$index] -cne "program`t$index`tUnavailable") { throw "Reserved Program $index has a factory name" }
        }
    }
    $pcm = Join-Path $work.FullName 'output.pcm'
    foreach ($p in $report.programs) {
        if ($menu[1+$p.program] -cne "program`t$($p.program)`t$($p.slot) $($p.name)") {
            throw "Factory catalog mismatch at $($p.slot)"
        }
        $action = if ($p.algorithm -eq 11) { 73728 } else { -1 }
        & $hostExe $plugin --render $p.program $Fixture $pcm $report.block $action
        if ($LASTEXITCODE -or (Get-FileHash -Algorithm SHA256 -LiteralPath $pcm).Hash -ne $p.reference_sha256) {
            throw "VST3 PCM mismatch at $($p.slot)"
        }
    }
    & $hostExe $plugin --state
    if ($LASTEXITCODE) { throw "VST3 session recall failed" }
    & $hostExe $plugin --gui
    if ($LASTEXITCODE) { throw "VST3 editor failed" }
    Write-Output "$($report.catalog_count) factory VST3 programs matched the AU baseline"
}
finally {
    $env:LEX480_ROM_SELECTION_FILE = $oldSelection
    Remove-Item -LiteralPath $work.FullName -Recurse -Force
}
