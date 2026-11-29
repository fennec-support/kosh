$ErrorActionPreference = 'Stop'
$Installer = Join-Path $PSScriptRoot '../scripts/install.ps1'
$Root = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid())
$PreviousVersion = $env:KOSH_INSTALL_VERSION
try {
    $Bin = New-Item -ItemType Directory -Path (Join-Path $Root 'bin') -Force
    $Probe = Join-Path $Bin ".kosh.$PID.probe"
    [IO.File]::WriteAllText($Probe, 'keep me')
    $env:KOSH_INSTALL_VERSION = 'test'
    $Pages = @('kosh.1.zst', 'kosh.5.zst')
    function zstd { throw 'Dry run must not decompress files' }
    function Invoke-WebRequest($Uri, $OutFile, [switch]$UseBasicParsing) {
        if ($Uri -notlike '*/test/SHA256SUMS') { throw "Unexpected download: $Uri" }
        $Names = @('kosh-win32-amd64-test.exe', 'kosh-win32-aarch64-test.exe', 'kosh.bash') + $Pages
        $Names | ForEach-Object { ('0' * 64) + '  ' + $_ } | Set-Content -Encoding ascii $OutFile
    }
    foreach ($HasGuide in $false, $true) {
        if ($HasGuide) { $Pages += 'kosh-switching.5.zst' }
        $ConsoleOut = [Console]::Out
        $Output = [IO.StringWriter]::new()
        try {
            [Console]::SetOut($Output)
            & $Installer -Force -DryRun -InstallPath $Bin.FullName
        }
        finally { [Console]::SetOut($ConsoleOut) }
        $Log = $Output.ToString()
        if (-not $Log.Contains('Dry run: nothing was installed.')) { throw "Dry run failed: $Log" }
        if ($Log.Contains('/kosh-switching.5.zst') -ne $HasGuide) { throw "Wrong guide selection: $Log" }
        if ([IO.File]::ReadAllText($Probe) -ne 'keep me') { throw 'Dry run changed an existing file' }
        if (@(Get-ChildItem -Force $Bin).Count -ne 1) { throw 'Dry run left a file in the destination' }
    }
}
finally {
    $env:KOSH_INSTALL_VERSION = $PreviousVersion
    Remove-Item -LiteralPath $Root -Recurse -Force
}
