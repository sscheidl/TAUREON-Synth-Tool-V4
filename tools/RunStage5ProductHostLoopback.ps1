[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$Executable,

    [ValidateRange(1, 100)]
    [int]$Cycles = 20
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
. (Join-Path $PSScriptRoot 'WmsLoopbackConsole.ps1')

# The In-box Preview 10 installer places midi.exe in Tools; RC4 used Tools\Console.
$midiConsole = @(
    'C:\Program Files\Windows MIDI Services\Tools\midi.exe',
    'C:\Program Files\Windows MIDI Services\Tools\Console\midi.exe'
) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $midiConsole) { $midiConsole = 'C:\Program Files\Windows MIDI Services\Tools\midi.exe' }
if (-not (Test-Path -LiteralPath $midiConsole -PathType Leaf)) {
    Write-Host 'SKIP: installed Windows MIDI Services console is unavailable.'
    exit 77
}
if (-not (Test-Path -LiteralPath $Executable -PathType Leaf)) {
    throw "Stage 5 product-host executable not found: $Executable"
}

$suffix = [guid]::NewGuid().ToString('N').Substring(0, 6).ToUpperInvariant()
$nameA = "TAUREON S5 WMS A $suffix"
$nameB = "TAUREON S5 WMS B $suffix"
$association = $null

function Remove-Loopback {
    if ($null -eq $script:association) { return }
    & $midiConsole loopback remove --association-id $script:association
    if ($LASTEXITCODE -ne 0) { throw "Failed to remove WMS loopback $script:association" }
    $script:association = $null
}

& $Executable --assert-absent $nameA $nameB
if ($LASTEXITCODE -eq 77) { exit 77 }
if ($LASTEXITCODE -ne 0) { throw 'Unique Stage 5 loopback names already exist.' }

try {
    $identifier = "taureon-stage5-$([guid]::NewGuid().ToString('N'))"
    $script:association = New-WmsLoopback -Console $midiConsole `
        -NameA $nameA -NameB $nameB -UniqueIdentifier $identifier

    $deadline = [DateTime]::UtcNow.AddSeconds(10)
    do {
        & $Executable --assert-present $nameB $nameA
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    if ($LASTEXITCODE -ne 0) { throw 'Temporary Stage 5 routes did not become visible.' }

    & $Executable --exercise-wms $nameB $nameA $Cycles
    if ($LASTEXITCODE -ne 0) { throw 'Stage 5 WMS product-host regression failed.' }

    & $Executable --exercise-winmm $nameB $nameA $Cycles
    if ($LASTEXITCODE -ne 0) { throw 'Stage 5 WinMM product-host regression failed.' }
}
finally {
    Remove-Loopback
    $deadline = [DateTime]::UtcNow.AddSeconds(10)
    do {
        & $Executable --assert-absent $nameA $nameB
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    if ($LASTEXITCODE -ne 0) { throw 'Temporary Stage 5 loopback remains visible after cleanup.' }
}
