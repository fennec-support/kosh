# Koshka shell installer.
#
# Copyright 2026 toiletbril
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
#
# 1. Redistributions of source code must retain the above copyright notice,
# this list of conditions and the following disclaimer.
#
# 2. Redistributions in binary form must reproduce the above copyright notice,
# this list of conditions and the following disclaimer in the documentation
# and/or other materials provided with the distribution.
#
# 3. Neither the name of the copyright holder nor the names of its contributors
# may be used to endorse or promote products derived from this software without
# specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
# ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
# LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
# CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
# SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
# INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
# CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
# ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
# POSSIBILITY OF SUCH DAMAGE.

# Run:
#     irm "https://fennec.support/kosh/install" | iex

& {
    [CmdletBinding(PositionalBinding = $false)]
    param(
        [switch]$DryRun,
        [switch]$Force,
        [switch]$Yes,
        [switch]$Uninstall,
        [string]$InstallPath,
        [string[]]$LinkMood,
        [switch]$X,
        [switch]$Help,
        [Parameter(ValueFromRemainingArguments = $true)]$Rest
    )
    $ErrorActionPreference = "Stop"
    $ProgressPreference = "SilentlyContinue"
    [Net.ServicePointManager]::SecurityProtocol =
    [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $RELEASES = "https://github.com/fennec-support/kosh/releases"
    $WORK = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid())
    $HERE = (Get-Location).ProviderPath
    $IS_COLOR = -not $env:NO_COLOR -and -not [Console]::IsOutputRedirected
    $IS_ERROR_COLOR = -not $env:NO_COLOR -and -not [Console]::IsErrorRedirected

    function Paint($Code, $Text, $IsColor = $IS_COLOR) {
        if ($IsColor) { return "$([char]27)[${Code}m$Text$([char]27)[0m" }
        return "$Text"
    }

    function Mark($IsColor = $IS_COLOR) {
        return "$(Paint '1;95' ':3c' -IsColor $IsColor) "
    }

    function Label($Text, $Value) {
        $Tail = if ($Value) { " $Value" } else { "" }
        return "$(Mark)$(Paint 1 $Text)$Tail"
    }

    function Say($Text, $Value) {
        [Console]::Out.WriteLine((Label $Text $Value))
    }

    function Step($Text, $Value) {
        [Console]::Out.Write("$(Label $Text $Value) ")
    }

    function Line($Text) {
        [Console]::Out.WriteLine("$(Mark)$Text")
    }

    function Show-Progress($Percent) {
        if (-not [Console]::IsOutputRedirected) {
            [Console]::Out.Write("{0,3}%`b`b`b`b" -f [Math]::Min(99, $Percent))
        }
    }

    function Get-File($Address, $Path) {
        $Response = [Net.WebRequest]::Create($Address).GetResponse()
        $In = $Response.GetResponseStream()
        $Out = [IO.File]::Create($Path)
        try {
            $Total = $Response.ContentLength
            $Buffer = New-Object byte[] 65536
            $Done = 0
            Show-Progress 0
            while (($Read = $In.Read($Buffer, 0, $Buffer.Length)) -gt 0) {
                $Out.Write($Buffer, 0, $Read)
                $Done += $Read
                if ($Total -gt 0) {
                    Show-Progress ([int][Math]::Floor($Done * 100 / $Total))
                }
            }
        }
        finally {
            $Out.Dispose()
            $In.Dispose()
            $Response.Dispose()
        }
    }

    function Get-InstalledVersion($Path) {
        try {
            $FIRST = & $Path --version 2>$null | Select-Object -First 1
        }
        catch {
            return $null
        }
        if ("$FIRST" -match "^Koshka Shell (\S+)") { return $Matches[1] }
        return $null
    }

    function Test-AtLeast($Have, $Want) {
        $H = $Have -split "[^0-9]+"
        $W = $Want -split "[^0-9]+"
        for ($I = 0; $I -lt 3; $I++) {
            $A = [int]$H[$I]
            $B = [int]$W[$I]
            if ($A -ne $B) { return $A -gt $B }
        }
        if ($Have -match "-" -and $Want -match "-") {
            return [int]$H[3] -ge [int]$W[3]
        }
        return -not ($Have -match "-" -and $Want -notmatch "-")
    }

    function Get-KoshHash($Path) {
        if (Test-Path -LiteralPath $Path) { return (Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash }
        return $null
    }

    function Test-KoshLink($Path, $Hashes) {
        if (-not (Test-Path -LiteralPath $Path)) { return $true }
        $HASH = Get-KoshHash $Path
        return [bool]($HASH -and ($Hashes -contains $HASH))
    }

    # Windows refuses to delete or overwrite a running executable but lets it
    # be renamed, so a file in use moves to a .old name beside it.
    function Move-Aside($Path) {
        if (-not (Test-Path -LiteralPath $Path)) { return }
        try {
            Remove-Item -Force -LiteralPath $Path -ErrorAction Stop
            return
        }
        catch {
        }
        $OLD = "$Path.old"
        if (Test-Path -LiteralPath $OLD) {
            try { Remove-Item -Force -LiteralPath $OLD -ErrorAction Stop }
            catch { $OLD = "$Path.$PID.old" }
        }
        try {
            Move-Item -Force -LiteralPath $Path $OLD -ErrorAction Stop
        }
        catch {
            throw "cannot replace $Path"
        }
    }

    function Test-Writable($Path) {
        $DIR = $Path
        while ($DIR -and -not (Test-Path -LiteralPath $DIR -PathType Container)) {
            $DIR = Split-Path -Parent $DIR
        }
        if (-not $DIR) { throw "cannot write to $Path" }
        $PROBE = Join-Path $DIR ([IO.Path]::GetRandomFileName())
        try {
            [IO.FileStream]::new($PROBE, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write,
                [IO.FileShare]::None, 4096, [IO.FileOptions]::DeleteOnClose).Dispose()
            return $true
        }
        catch {
            return $false
        }
    }

    function Invoke-AsOwner($Dirs, $Block, $Arguments) {
        $LOCKED = @($Dirs | Where-Object { -not (Test-Writable $_) })
        if ($LOCKED.Count -eq 0) {
            & $Block @Arguments
            return
        }
        Line "Writing to $($LOCKED[0]) needs administrator permission, which Windows may ask you for."
        $QUOTE = { "'$([Management.Automation.Language.CodeGeneration]::EscapeSingleQuotedStringContent("$_"))'" }
        $VALUES = foreach ($VALUE in $Arguments) { "@($((@($VALUE) | ForEach-Object $QUOTE) -join ','))" }
        $REPORT = Join-Path ([IO.Path]::GetTempPath()) "kosh-install-$PID.error"
        $SCRIPT = "`$ErrorActionPreference = 'Stop'`nfunction Move-Aside {${function:Move-Aside}}`n" +
            "try { & {$Block} $($VALUES -join ' ') }`n" +
            "catch { Set-Content -LiteralPath $($REPORT | ForEach-Object $QUOTE) `$_.Exception.Message; exit 1 }"
        $ENCODED = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($SCRIPT))
        try {
            $POWERSHELL = Join-Path $PSHOME $(if ($PSVersionTable.PSEdition -eq "Core") { "pwsh.exe" } else { "powershell.exe" })
            $PROCESS = Start-Process $POWERSHELL -Verb RunAs -Wait -PassThru -WindowStyle Hidden `
                -ArgumentList "-NoProfile", "-EncodedCommand", $ENCODED
        }
        catch {
            throw "cannot write to $($LOCKED[0]) without administrator permission"
        }
        if ($PROCESS.ExitCode -ne 0) {
            if (Test-Path -LiteralPath $REPORT) {
                $MESSAGE = Get-Content -Raw -LiteralPath $REPORT
                Remove-Item -Force -LiteralPath $REPORT
                throw $MESSAGE.Trim()
            }
            throw "cannot write to $($LOCKED[0])"
        }
    }

    function Ask($Question) {
        if ($Yes) { return $true }
        if ([Console]::IsInputRedirected) { return $true }
        [Console]::Error.Write("$(Mark -IsColor $IS_ERROR_COLOR)$Question [y/n] ")
        return [Console]::In.ReadLine() -notmatch "^[Nn]"
    }

    # Removal is confirmed only by an explicit yes, and without a console it
    # needs -Yes.
    function Ask-Strict($Question) {
        if ($Yes) { return $true }
        if ([Console]::IsInputRedirected) { return $false }
        [Console]::Error.Write("$(Mark -IsColor $IS_ERROR_COLOR)$Question [y/N] ")
        return [Console]::In.ReadLine() -match "^(?i:y|yes)$"
    }

    try {
        foreach ($ARGUMENT in $Rest) {
            if ($ARGUMENT -in "--help", "-h") { $Help = $true }
            else { throw "unknown option $ARGUMENT" }
        }
        if ($Help) {
            Line "This is the Koshka shell installer. See its source at"
            Line "<github.com/fennec-support/kosh>."
            Line ""
            Line "Usage: install.ps1 [-options]"
            Line ""
            Line "Options:"
            Line "  -DryRun             See what the script does, install nothing."
            Line "  -Force              Reinstall even when kosh is up to date."
            Line "  -Yes                Accept all prompts."
            Line "  -Uninstall          Uninstall the detected version."
            Line "  -InstallPath <DIR>  Change directory for the binary. Install to"
            Line "                      <DIR>, extras to <DIR>\..\share."
            Line "  -LinkMood <MOODS>   Link bash, dash, or sh to kosh in <DIR>."
            Line "                      Commas are accepted, existing files stay."
            Line "  -X                  Trace every installer command."
            Line "  -Help               Print this help."
            Line ""
            Line "Environment:"
            Line "  KOSH_INSTALL_PATH, KOSH_INSTALL_VERSION, KOSH_INSTALL_DRY_RUN,"
            Line "  KOSH_INSTALL_FORCE, NO_COLOR"
            Line ""
            Line "irm | iex passes no flags. To pass the options above, run:"
            Line "  & ([scriptblock]::Create((irm `"https://fennec.support/kosh/install`"))) <options>"
            return
        }
        if ($PSBoundParameters.ContainsKey("InstallPath")) {
            if (-not $InstallPath) { throw "-InstallPath needs a path" }
            if ($InstallPath.StartsWith("-")) { throw "-InstallPath needs a path, not '$InstallPath'" }
        }
        $LINK_MOODS = @()
        foreach ($MOOD in @($LinkMood | ForEach-Object { "$_" -split "," } | Where-Object { $_ })) {
            if ($MOOD -in "bash", "dash", "sh") { $LINK_MOODS += $MOOD }
            elseif ($MOOD -ne "kosh") { throw "-LinkMood needs bash, dash, sh, or kosh, not '$MOOD'" }
        }
        if ($X) { Set-PSDebug -Trace 1 }
        if ($env:KOSH_INSTALL_DRY_RUN) { $DryRun = $true }
        if ($env:KOSH_INSTALL_FORCE) { $Force = $true }

        Say "Hi! This is Koshka Shell installer."
        Say "You can view the repository and this script at <github.com/fennec-support/kosh>"
        Line "Run $(Paint 32 '`& ([scriptblock]::Create((irm "https://fennec.support/kosh/install"))) -Help`') to view help and all of the useful options."
        Line "Flags go after the closing parenthesis of that command, in place of -Help."

        $BIN_DIR = $InstallPath
        if (-not $BIN_DIR) { $BIN_DIR = $env:KOSH_INSTALL_PATH }
        if (-not $BIN_DIR) {
            $EXISTING = Get-Command kosh -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($EXISTING) { $BIN_DIR = Split-Path -Parent $EXISTING.Source }
        }
        if (-not $BIN_DIR) { $BIN_DIR = Join-Path $env:LOCALAPPDATA "kosh\bin" }
        $BIN_DIR = [IO.Path]::GetFullPath([IO.Path]::Combine($HERE, $BIN_DIR)).TrimEnd("\", "/")
        $SHARE_DIR = Join-Path (Split-Path -Parent $BIN_DIR) "share"

        if ($Uninstall) {
            if (-not $DryRun -and -not (Ask-Strict "Do you want to remove Kosh from $BIN_DIR?")) {
                Line "Removal was cancelled. Pass -Yes to remove without a console."
                return
            }
            $INSTALLED = Join-Path $BIN_DIR "kosh.exe"
            if (-not (Test-Path -LiteralPath $INSTALLED)) {
                Line "No Kosh binary was found in $BIN_DIR."
                return
            }
            $HASH = Get-KoshHash $INSTALLED
            $TARGETS = @(@("koshkit", "bash", "dash", "sh") | ForEach-Object { Join-Path $BIN_DIR "$_.exe" } |
                Where-Object { (Test-Path -LiteralPath $_) -and (Test-KoshLink $_ @($HASH)) }) + $INSTALLED
            if ($DryRun) {
                foreach ($TARGET in $TARGETS) { Line "Would remove $TARGET" }
            }
            else {
                Invoke-AsOwner @($BIN_DIR) { param([string[]]$Paths) Remove-Item -Force -LiteralPath $Paths } @(, $TARGETS)
                Line "Removed $INSTALLED"
            }
            Line "Configuration, history, completions, and manuals were kept."
            return
        }

        $ARCH, $ARCH_NAME = switch ([Runtime.InteropServices.RuntimeInformation, mscorlib]::OSArchitecture) {
            "X64" { "amd64", "AMD64" }
            "Arm64" { "aarch64", "ARM64" }
            default { throw "unsupported processor $_" }
        }
        Say "Detecting the system.." "Windows on $ARCH_NAME"

        $VERSION = $env:KOSH_INSTALL_VERSION
        if (-not $VERSION) {
            $VERSION = (Invoke-RestMethod "https://api.github.com/repos/fennec-support/kosh/releases/latest").tag_name
        }
        if ($VERSION -notmatch "^[A-Za-z0-9._-]+$" -or $VERSION -in "latest", "releases") {
            throw "invalid release version '$VERSION'"
        }
        Say "Looking up the latest release.." $VERSION

        $BINARY = "kosh-win32-$ARCH-$VERSION.exe"
        $FILES = @($BINARY, "kosh.bash")

        $INSTALLED = Join-Path $BIN_DIR "kosh.exe"
        if (-not $Force -and (Test-Path -LiteralPath $INSTALLED)) {
            $INSTALLED_VERSION = Get-InstalledVersion $INSTALLED
            $IS_CURRENT = $false
            if ($INSTALLED_VERSION) {
                if ($env:KOSH_INSTALL_VERSION) { $IS_CURRENT = $INSTALLED_VERSION -eq $VERSION }
                else { $IS_CURRENT = Test-AtLeast $INSTALLED_VERSION $VERSION }
            }
            if ($IS_CURRENT) {
                Say "Kosh $INSTALLED_VERSION is already installed:" $INSTALLED
                Line "*pats you gently* You are up to date with $VERSION. Nothing to do."
                Line "Pass -Force to install it again."
                return
            }
        }

        if (-not $DryRun) {
            $QUESTION = "Do you want to install Kosh $VERSION to $BIN_DIR?"
            $EXISTING_EXE = Join-Path $BIN_DIR "kosh.exe"
            if ((Test-Path -LiteralPath $EXISTING_EXE) -and $Force) {
                $QUESTION = "Koshka is detected at '$EXISTING_EXE'. Reinstall it there?"
            }
            elseif (Test-Path -LiteralPath $EXISTING_EXE) {
                $QUESTION = "Koshka is detected at '$EXISTING_EXE'. Replace it with $VERSION?"
            }
            if (-not (Ask $QUESTION)) {
                Say "Okay, nothing was installed. Pass -InstallPath to choose another directory :c"
                return
            }
            if (-not (Ask "Do you want to install completions and manpages to $SHARE_DIR?")) {
                $FILES = @($BINARY)
            }
        }
        $IS_EXTRAS_WANTED = $FILES.Count -gt 1

        New-Item -ItemType Directory $WORK | Out-Null
        Set-Location $WORK
        $URL = "$RELEASES/download/$VERSION"
        try {
            Invoke-WebRequest "$URL/SHA256SUMS" -OutFile SHA256SUMS -UseBasicParsing
            $SUMS = Get-Content SHA256SUMS
        }
        catch {
            throw "release $VERSION has no SHA256SUMS file"
        }
        function Find-Sum($File) {
            return ($SUMS | Where-Object { ($_ -split "\s+\*?", 2)[1] -ceq $File } | Select-Object -First 1) -split "\s+" | Select-Object -First 1
        }
        if (-not (Find-Sum $BINARY)) {
            throw "release $VERSION has no build for win32 on $ARCH"
        }
        if ($IS_EXTRAS_WANTED -and (Get-Command zstd -ErrorAction SilentlyContinue)) {
            $FILES += "kosh.1.zst", "kosh.5.zst"
            if (Find-Sum "kosh-switching.5.zst") { $FILES += "kosh-switching.5.zst" }
        }
        foreach ($FILE in $FILES) {
            if (-not (Find-Sum $FILE)) {
                throw "release $VERSION has no checksum for $FILE"
            }
        }

        $OLD_HASH = Get-KoshHash $INSTALLED
        if ($OLD_HASH) {
            foreach ($MOOD in 'bash', 'dash', 'sh') {
                if ($MOOD -notin $LINK_MOODS -and (Get-KoshHash (Join-Path $BIN_DIR "$MOOD.exe")) -eq $OLD_HASH) {
                    $LINK_MOODS += $MOOD
                }
            }
        }

        if ($DryRun) {
            foreach ($FILE in $FILES) {
                Line "Would download $URL/$FILE and verify it against SHA256SUMS"
            }
            if (@(@($BIN_DIR, $SHARE_DIR) | Where-Object { -not (Test-Writable $_) }).Count -gt 0) {
                Line "Would ask Windows for administrator permission to write the files"
            }
            Line "Would install $(Join-Path $BIN_DIR 'kosh.exe')"
            foreach ($MOOD in $LINK_MOODS) {
                $LINK = Join-Path $BIN_DIR "$MOOD.exe"
                if (Test-KoshLink $LINK @($OLD_HASH)) {
                    Line "Would link $LINK to kosh.exe"
                }
                else {
                    Line "Would keep $LINK, which is not a link to kosh.exe"
                }
            }
            Line "Would install completions and manpages to $SHARE_DIR"
            Line "Dry run: nothing was installed."
            return
        }

        foreach ($FILE in $FILES) {
            Step "Downloading" "$(Paint '1;34' $FILE).."
            try {
                Get-File "$URL/$FILE" (Join-Path $WORK $FILE)
            }
            catch {
                throw "unable to download $FILE"
            }
            [Console]::Out.WriteLine("100%")
        }

        Step "Verifying the binaries.."
        foreach ($FILE in $FILES) {
            if ((Get-FileHash -Algorithm SHA256 $FILE).Hash -ne (Find-Sum $FILE)) {
                [Console]::Out.WriteLine("not ok")
                throw "checksum mismatch"
            }
        }
        [Console]::Out.WriteLine("ok")

        $EXE = $INSTALLED
        $KOSH_HASHES = @($OLD_HASH, (Get-FileHash -Algorithm SHA256 $BINARY).Hash)
        $LINKS = @()
        foreach ($MOOD in $LINK_MOODS) {
            $LINK = Join-Path $BIN_DIR "$MOOD.exe"
            if (Test-KoshLink $LINK $KOSH_HASHES) { $LINKS += $LINK }
            else { Line "Kept $LINK, which is not a link to kosh.exe" }
        }
        $STAGED_SHARE = Join-Path $WORK "share"
        $DIRS = @($BIN_DIR)
        if ($IS_EXTRAS_WANTED) {
            $COMPLETIONS = New-Item -ItemType Directory (Join-Path $STAGED_SHARE "bash-completion\completions")
            Move-Item kosh.bash (Join-Path $COMPLETIONS "kosh")
            if ($FILES -contains "kosh.1.zst") {
                foreach ($PAGE in $FILES -match '^kosh(?:-switching)?\.[15]\.zst$' -replace '\.zst$') {
                    $MAN = New-Item -ItemType Directory -Force (Join-Path $STAGED_SHARE "man\man$($PAGE[-1])")
                    zstd -dqf "$PAGE.zst" -o (Join-Path $MAN $PAGE)
                }
            }
            $DIRS += $SHARE_DIR
        }

        Invoke-AsOwner $DIRS {
            param([string]$BinDir, [string]$Binary, [string[]]$Links, [string]$StagedShare, [string]$ShareDir)
            New-Item -ItemType Directory -Force $BinDir | Out-Null
            $EXE = Join-Path $BinDir "kosh.exe"
            Move-Aside $EXE
            Copy-Item -LiteralPath $Binary $EXE
            foreach ($LINK in $Links) {
                Move-Aside $LINK
                try { New-Item -ItemType HardLink -Path $LINK -Target $EXE | Out-Null }
                catch { Copy-Item -LiteralPath $EXE $LINK }
            }
            if (Test-Path -LiteralPath $StagedShare) {
                New-Item -ItemType Directory -Force $ShareDir | Out-Null
                Copy-Item -Recurse -Force (Join-Path $StagedShare "*") $ShareDir
            }
        } @($BIN_DIR, (Join-Path $WORK $BINARY), $LINKS, $STAGED_SHARE, $SHARE_DIR)

        Say "Success! Meow meow meow. Your binary is here:" $EXE
        $USER_PATH = (Get-Item "HKCU:\Environment").GetValue("Path", "", "DoNotExpandEnvironmentNames")
        $IS_ON_PATH = (($env:Path -split ";") + ($USER_PATH -split ";")) -contains $BIN_DIR
        if (-not $IS_ON_PATH -and (Ask "Do you want to add $BIN_DIR to the user PATH?")) {
            Set-ItemProperty -Path "HKCU:\Environment" -Name Path -Value "$USER_PATH;$BIN_DIR" -Type ExpandString
            [Environment]::SetEnvironmentVariable("KOSH_INSTALL", "1", "User")
            [Environment]::SetEnvironmentVariable("KOSH_INSTALL", $null, "User")
            $env:Path += ";$BIN_DIR"
            $IS_ON_PATH = $true
        }
        if ($IS_ON_PATH) {
            Line "Use $(Paint '1;34' 'kosh') to launch the shell."
        }
        else {
            Line "The install directory is not in the PATH. Use $(Paint '1;34' $EXE) to launch the shell."
        }
    }
    catch {
        [Console]::Error.WriteLine("kosh installer: $(Paint '1;91' 'error:' -IsColor $IS_ERROR_COLOR) $($_.Exception.Message.TrimEnd('.')).")
        if ($PSCommandPath) { exit 1 }
    }
    finally {
        if ($X) { Set-PSDebug -Off }
        Set-Location $HERE
        Remove-Item -Recurse -Force $WORK -ErrorAction SilentlyContinue
    }
} @args
