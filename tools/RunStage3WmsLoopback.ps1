[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$Executable,

    [ValidateRange(1, 1000)]
    [int]$Cycles = 100,

    # 0 skips the large-SysEx check. Otherwise one SysEx of this many bytes is sent as a
    # single message and must arrive byte-exactly (issue #31).
    [ValidateRange(0, 1048576)]
    [int]$LargeSysExBytes = 0
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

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
    throw "Stage 3 integration executable not found: $Executable"
}

$suffix = [guid]::NewGuid().ToString('N').Substring(0, 6).ToUpperInvariant()
$nameA = "TAUREON S3 WMS A $suffix"
$nameB = "TAUREON S3 WMS B $suffix"
$association = $null

# Removal is retried: a transient console failure must not leave the loopback behind.
# Returns $true once the console reports the association removed.
function Remove-Loopback {
    if ($null -eq $script:association) { return $true }
    for ($attempt = 1; $attempt -le 3; ++$attempt) {
        # Out-Host keeps the console text out of this function's return value.
        & $midiConsole loopback remove --association-id $script:association | Out-Host
        if ($LASTEXITCODE -eq 0) {
            $script:association = $null
            return $true
        }
        Write-Host "Removing WMS loopback $script:association failed (attempt $attempt, exit $LASTEXITCODE)."
        Start-Sleep -Milliseconds 500
    }
    return $false
}

& $Executable --assert-absent $nameA $nameB
if ($LASTEXITCODE -eq 77) { exit 77 }
if ($LASTEXITCODE -ne 0) { throw 'Unique Stage 3 loopback names already exist.' }

$testFailure = $null
try {
    $script:association = [guid]::NewGuid().ToString('B')
    $identifier = "taureon-stage3-$([guid]::NewGuid().ToString('N'))"
    & $midiConsole loopback create --name-a $nameA --name-b $nameB `
        --association-id $script:association --unique-identifier $identifier
    if ($LASTEXITCODE -ne 0) { throw 'Failed to create temporary Stage 3 WMS loopback.' }

    $deadline = [DateTime]::UtcNow.AddSeconds(10)
    do {
        & $Executable --lifecycle $nameB $nameA $Cycles
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    if ($LASTEXITCODE -ne 0) { throw 'Stage 3 realtime transport regression failed.' }

    if ($LargeSysExBytes -gt 0) {
        & $Executable --large-sysex $nameB $nameA $LargeSysExBytes
        if ($LASTEXITCODE -ne 0) { throw 'Stage 3 large SysEx transfer failed.' }
    }
}
catch {
    # Kept so that a cleanup problem below cannot replace the test's own failure.
    $testFailure = $_
    Write-Host "Stage 3 WMS test failed: $($_.Exception.Message)"
}

# Cleanup always runs and reports removal and verification separately.
$associationForLog = $script:association
$removed = Remove-Loopback
if (-not $removed) {
    Write-Host "CLEANUP: WMS loopback $associationForLog could not be removed."
}
$absent = $false
$deadline = [DateTime]::UtcNow.AddSeconds(10)
do {
    & $Executable --assert-absent $nameA $nameB
    if ($LASTEXITCODE -eq 0) { $absent = $true; break }
    Start-Sleep -Milliseconds 100
} while ([DateTime]::UtcNow -lt $deadline)
if (-not $absent) {
    Write-Host "CLEANUP: loopback endpoints '$nameA' / '$nameB' (association $associationForLog) are still visible."
}

if ($null -ne $testFailure) { throw $testFailure }
if (-not $removed) { throw "Failed to remove WMS loopback $associationForLog" }
if (-not $absent) { throw 'Temporary Stage 3 loopback remains visible after cleanup.' }
