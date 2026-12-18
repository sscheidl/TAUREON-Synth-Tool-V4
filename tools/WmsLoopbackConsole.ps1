# Shared by the RunStage*Loopback.ps1 scripts; dot-source it.

# Creates a temporary WMS loopback pair and returns its association id, which is needed to
# remove it. Nothing is written to the MIDI configuration file.
#
# Older consoles let the caller choose the id with --association-id. Newer ones reject that
# option, assign the id themselves and print it, so the syntax is read from the console's own
# help instead of being guessed from a version number (midi.exe reports 1.0.0.0).
function New-WmsLoopback {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)] [string]$Console,
        [Parameter(Mandatory)] [string]$NameA,
        [Parameter(Mandatory)] [string]$NameB,
        [Parameter(Mandatory)] [string]$UniqueIdentifier
    )

    $arguments = @('loopback', 'create', '--name-a', $NameA, '--name-b', $NameB,
        '--unique-identifier', $UniqueIdentifier)
    $association = $null
    $help = (& $Console loopback create --help | Out-String)
    if ($help -match '--association-id') {
        $association = [guid]::NewGuid().ToString('B')
        $arguments += @('--association-id', $association)
    }

    $output = @(& $Console @arguments)
    $exitCode = $LASTEXITCODE
    # Out-Host keeps the console text out of this function's return value.
    $output | Out-Host
    if ($exitCode -ne 0) { throw "Failed to create temporary WMS loopback '$NameA' (exit $exitCode)." }
    if ($association) { return $association }

    # The endpoint lines also end in a braced GUID, the device interface class. They are device
    # paths, so a line with a backslash is never the association id.
    $guid = '\{[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\}'
    # Every GUID on every candidate line counts: a line with two different GUIDs is as
    # ambiguous as two lines, and taking only the first one could address another pair.
    $candidates = @($output | Where-Object { "$_" -notmatch '\\' } |
        ForEach-Object { [regex]::Matches("$_", $guid) | ForEach-Object { $_.Value } } |
        Select-Object -Unique)
    if ($candidates.Count -ne 1) {
        throw ("The WMS loopback '$NameA' / '$NameB' was created, but its association id could not " +
            "be read from the console output. Find it with 'midi.exe loopback list' and remove it " +
            "with 'midi.exe loopback remove --association-id <id>'.")
    }
    return $candidates[0]
}
