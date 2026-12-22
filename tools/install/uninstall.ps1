#Requires -Version 5.1
<#
.SYNOPSIS
    Per-user, zero-UAC Windows uninstaller for Blood.

.DESCRIPTION
    Removes only files and directories recorded in .blood-install-manifest.json
    (plus stale tombstones and empty owned parent directories) and removes the
    Blood bin entry from HKCU\Environment\Path while preserving REG_EXPAND_SZ
    and broadcasting WM_SETTINGCHANGE("Environment").

    Preserves %LOCALAPPDATA%\blood (caches, toolchain probes, keys) unless
    -PurgeCache is explicitly passed.

.EXAMPLE
    pwsh -File "%LOCALAPPDATA%\Programs\Blood\uninstall.ps1"

.EXAMPLE
    pwsh -File tools/install/uninstall.ps1 -InstallRoot C:\tmp\blood-test -NoPathUpdate
#>
[CmdletBinding()]
param(
    [string]$InstallRoot = "",
    [switch]$NoPathUpdate,
    [switch]$PurgeCache,
    [string]$EnvRegistrySubKey = "Environment"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

# ---------------------------------------------------------------------------
# Pure helpers (safe to unit-test by dot-sourcing tools/install/uninstall.ps1)
# ---------------------------------------------------------------------------

function Normalize-BloodUninstallPathSegment {
    param([string]$Segment)
    if ($null -eq $Segment) { return "" }
    $s = $Segment.Trim()
    if ($s.Length -ge 2 -and $s.StartsWith('"') -and $s.EndsWith('"')) {
        $s = $s.Substring(1, $s.Length - 2).Trim()
    }
    if ($s.Length -eq 0) { return "" }
    $s = $s.Replace('/', '\')
    while ($s.Length -gt 1 -and $s.EndsWith('\')) {
        if ($s.Length -eq 3 -and [char]::IsLetter($s[0]) -and $s[1] -eq ':' -and $s[2] -eq '\') {
            break
        }
        $s = $s.Substring(0, $s.Length - 1)
    }
    return $s
}

function Remove-BloodUserPathEntry {
    <#
    .SYNOPSIS
        Pure user PATH entry removal matching raw or expanded forms case-insensitively
        while preserving every remaining %VAR% entry verbatim.
    #>
    param(
        [AllowEmptyString()]
        [string]$RawPath,
        [Parameter(Mandatory = $true)]
        [string[]]$EntriesToRemove
    )

    $targets = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($e in $EntriesToRemove) {
        if ([string]::IsNullOrWhiteSpace($e)) { continue }
        $nr = Normalize-BloodUninstallPathSegment $e
        if ($nr.Length -gt 0) { [void]$targets.Add($nr) }
        $ne = Normalize-BloodUninstallPathSegment ([System.Environment]::ExpandEnvironmentVariables($nr))
        if ($ne.Length -gt 0) { [void]$targets.Add($ne) }
    }

    $kept = New-Object System.Collections.Generic.List[string]
    $removed = $false

    if (-not [string]::IsNullOrEmpty($RawPath)) {
        foreach ($piece in ($RawPath -split ';')) {
            $trimmed = $piece.Trim()
            if ($trimmed.Length -eq 0) { continue }
            $normRaw = Normalize-BloodUninstallPathSegment $trimmed
            $normExp = Normalize-BloodUninstallPathSegment ([System.Environment]::ExpandEnvironmentVariables($trimmed))
            if ($targets.Contains($normRaw) -or $targets.Contains($normExp)) {
                $removed = $true
                continue
            }
            $kept.Add($trimmed)
        }
    }

    return [pscustomobject]@{
        Changed  = $removed
        NewValue = ($kept -join ';')
    }
}

function Test-BloodPathInsideRoot {
    param(
        [Parameter(Mandatory = $true)][string]$RootFull,
        [Parameter(Mandatory = $true)][string]$RelativePath
    )

    if ([string]::IsNullOrWhiteSpace($RelativePath)) { return $false }
    $rel = $RelativePath.Replace('/', '\')
    if ($rel.StartsWith('\') -or $rel.Contains(':')) { return $false }
    $rootWithSep = $RootFull.TrimEnd('\') + '\'
    $candidate = [System.IO.Path]::GetFullPath((Join-Path $RootFull $rel))
    return $candidate.StartsWith($rootWithSep, [System.StringComparison]::OrdinalIgnoreCase)
}

function ConvertTo-BloodExtendedPath {
    <#
    .SYNOPSIS
        Returns the Win32 extended-length form (\\?\ or \\?\UNC\) of an absolute
        Windows drive or UNC path so .NET Framework / Windows PowerShell 5.1 APIs can
        access paths deeper than MAX_PATH without requiring LongPathsEnabled.
        Leaves extended, device, relative, missing, and non-Windows paths unchanged.
    #>
    param([AllowNull()][AllowEmptyString()][string]$Path)

    if ([string]::IsNullOrEmpty($Path)) { return $Path }
    if ($Path.StartsWith('\\?\')) { return $Path }
    if ($Path.StartsWith('\\.\')) { return $Path }
    if ($Path.StartsWith('\\')) { return '\\?\UNC\' + $Path.Substring(2) }
    if ($Path.Length -ge 3 -and [char]::IsLetter($Path[0]) -and $Path[1] -eq ':' -and $Path[2] -eq '\') {
        return '\\?\' + $Path
    }
    return $Path
}

function Get-BloodNormalizedExtendedPath {
    <#
    .SYNOPSIS
        Normalizes an absolute path to extended-length form and trims trailing
        separators except on a drive root (\\?\X:\), which keeps its rooted
        separator for attribute checks. Pure path normalization; no filesystem access.
    #>
    param([AllowNull()][AllowEmptyString()][string]$Path)

    if ([string]::IsNullOrEmpty($Path)) { return $Path }
    $ext = if ($Path.StartsWith('\\?\') -or $Path.StartsWith('\\.\')) {
        $Path
    } else {
        ConvertTo-BloodExtendedPath -Path ([System.IO.Path]::GetFullPath($Path))
    }
    if ($ext.Length -gt 1 -and $ext.EndsWith('\')) {
        $trimmed = $ext.TrimEnd('\')
        if ($trimmed.Length -eq 6 -and $trimmed.StartsWith('\\?\') -and [char]::IsLetter($trimmed[4]) -and $trimmed[5] -eq ':') {
            return $trimmed + '\'
        }
        return $trimmed
    }
    return $ext
}

function Get-BloodAttributesOrNull {
    <#
    .SYNOPSIS
        Returns GetAttributes for a rooted path, or $null when the path does not exist.
        Re-throws every other filesystem error (for example access denied) unchanged.
    #>
    param([Parameter(Mandatory = $true)][string]$Path)

    try {
        return [System.IO.File]::GetAttributes($Path)
    } catch {
        $ex = $_.Exception
        while ($null -ne $ex) {
            if ($ex -is [System.IO.FileNotFoundException] -or $ex -is [System.IO.DirectoryNotFoundException]) {
                return $null
            }
            $ex = $ex.InnerException
        }
        throw
    }
}

function Get-BloodOwnedPathChain {
    <#
    .SYNOPSIS
        Pure path construction for owned-root cleanup: normalizes Root and Path to
        extended form (keeping drive roots rooted), verifies Path is strictly inside
        Root, and returns rooted ancestors with single-separator child joins.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )

    $rootExt = Get-BloodNormalizedExtendedPath -Path $Root
    $pathExt = Get-BloodNormalizedExtendedPath -Path $Path
    if ([string]::IsNullOrEmpty($rootExt)) {
        throw "Refusing recursive cleanup: invalid owned root '$Root'."
    }
    $rootPrefix = if ($rootExt.EndsWith('\')) { $rootExt } else { $rootExt + '\' }
    if (-not $pathExt.StartsWith($rootPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing recursive cleanup outside owned root '$Root': '$Path'."
    }
    $rel = $pathExt.Substring($rootPrefix.Length)
    if ([string]::IsNullOrEmpty($rel)) {
        throw "Refusing recursive cleanup of the owned root itself: '$Root'."
    }
    $segments = $rel.Split('\')
    $ancestors = New-Object System.Collections.Generic.List[string]
    $ancestors.Add($rootExt)
    $current = $rootExt
    for ($i = 0; $i -lt $segments.Length - 1; $i++) {
        $seg = $segments[$i]
        if ([string]::IsNullOrEmpty($seg) -or $seg -eq '.' -or $seg -eq '..') {
            throw "Refusing recursive cleanup with invalid path component in '$Path'."
        }
        $current = if ($current.EndsWith('\')) { $current + $seg } else { $current + '\' + $seg }
        $ancestors.Add($current)
    }
    return [pscustomobject]@{
        RootPath     = $rootExt
        FullPath     = $pathExt
        RelativePath = $rel
        Ancestors    = @($ancestors)
    }
}

function Assert-BloodOwnedPathChainSafe {
    <#
    .SYNOPSIS
        Validates that Path is strictly inside Root and that Root and every
        intermediate directory before Path is not a reparse point. Uses the
        rooted extended-length chain from Get-BloodOwnedPathChain so drive roots
        and paths beyond MAX_PATH are inspected correctly under PS 5.1.
        Throws (fails closed) before any destructive operation.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )

    $chain = Get-BloodOwnedPathChain -Root $Root -Path $Path
    foreach ($ancestor in $chain.Ancestors) {
        $attrs = Get-BloodAttributesOrNull -Path $ancestor
        if ($null -eq $attrs) { return }
        if (($attrs -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing recursive cleanup through reparse point '$ancestor'."
        }
    }
}

function Assert-BloodSupportedInstallRoot {
    <#
    .SYNOPSIS
        Rejects an existing installation root that is itself a reparse point
        (junction, symlink, mount point) before any install or uninstall mutation.
        A missing root is allowed; reparse points at/below the root are rejected
        separately by Assert-BloodOwnedPathChainSafe before recursive cleanup.
    #>
    param([Parameter(Mandatory = $true)][string]$Root)

    $rootExt = Get-BloodNormalizedExtendedPath -Path $Root
    if ([string]::IsNullOrEmpty($rootExt)) { return }
    $attrs = Get-BloodAttributesOrNull -Path $rootExt
    if ($null -eq $attrs) { return }
    if (($attrs -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Refusing to use installation root '$Root': it is a reparse point (junction or symlink), which is not supported."
    }
}

function Assert-BloodDestinationPathChainSafe {
    <#
    .SYNOPSIS
        Rejects a destination path when Root, any intermediate ancestor, or (with
        -IncludePath) the destination itself is a reparse point. Fails closed before
        install/uninstall mutation. Missing paths are allowed.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path,
        [switch]$IncludePath
    )

    $chain = Get-BloodOwnedPathChain -Root $Root -Path $Path
    $candidates = New-Object System.Collections.Generic.List[string]
    foreach ($ancestor in $chain.Ancestors) { $candidates.Add($ancestor) }
    if ($IncludePath) { $candidates.Add($chain.FullPath) }
    foreach ($candidate in $candidates) {
        $attrs = Get-BloodAttributesOrNull -Path $candidate
        if ($null -eq $attrs) { return }
        if (($attrs -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing to use destination '$Path': '$candidate' is a reparse point (junction or symlink), which is not supported."
        }
    }
}

function Assert-BloodManifestDestinationsSafe {
    <#
    .SYNOPSIS
        Preflights bin, share\blood, manifest-owned destinations and the recorded
        std-store slot before any install or uninstall mutation. Rejects missing-safe
        containment, unsafe manifest entries, and reparse points on destination paths
        or their ancestors.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [AllowNull()]$Manifest
    )

    foreach ($relDir in @("bin", "share", "share\blood")) {
        $fullDir = [System.IO.Path]::GetFullPath((Join-Path $Root $relDir))
        Assert-BloodDestinationPathChainSafe -Root $Root -Path $fullDir -IncludePath
    }
    if ($null -eq $Manifest) { return }
    foreach ($spec in @(
        @{ Prop = "owned_files"; Label = "owned_files" },
        @{ Prop = "owned_dirs"; Label = "owned_dirs" },
        @{ Prop = "owned_tombstones"; Label = "owned_tombstones" }
    )) {
        $prop = $Manifest.PSObject.Properties[$spec.Prop]
        if ($null -eq $prop) { continue }
        foreach ($entry in @($prop.Value)) {
            $relStr = ([string]$entry).Replace('/', '\')
            if ([string]::IsNullOrWhiteSpace($relStr)) {
                throw "Refusing unsafe manifest $($spec.Label) entry: '$entry'"
            }
            if (-not (Test-BloodPathInsideRoot -RootFull $Root -RelativePath $relStr)) {
                throw "Refusing unsafe manifest $($spec.Label) entry: '$entry'"
            }
            $fullPath = [System.IO.Path]::GetFullPath((Join-Path $Root $relStr))
            Assert-BloodDestinationPathChainSafe -Root $Root -Path $fullPath
        }
    }
    $slotProp = $Manifest.PSObject.Properties['std_store_slot']
    if ($null -ne $slotProp -and -not [string]::IsNullOrWhiteSpace([string]$slotProp.Value)) {
        $slotRel = "share\blood\$([string]$slotProp.Value)"
        if (-not (Test-BloodPathInsideRoot -RootFull $Root -RelativePath $slotRel)) {
            throw "Refusing unsafe manifest std_store_slot entry: '$($slotProp.Value)'"
        }
        $slotFull = [System.IO.Path]::GetFullPath((Join-Path $Root $slotRel))
        Assert-BloodDestinationPathChainSafe -Root $Root -Path $slotFull
    }
}

function Remove-BloodPathForce {
    <#
    .SYNOPSIS
        Removes an owned file or directory tree, including paths deeper than MAX_PATH
        under Windows PowerShell 5.1. Refuses (fails closed, no changes) when Path is
        outside Root or when Root or any intermediate ancestor before Path is a reparse
        point. Unlinks junctions/reparse points at or below Path instead of traversing
        them, treats missing paths as a no-op, clears ReadOnly attributes, and lets
        locked-file errors propagate so callers keep their defer/reap semantics.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [AllowNull()][AllowEmptyString()][string]$Path
    )

    if ([string]::IsNullOrWhiteSpace($Path)) { return }
    Assert-BloodOwnedPathChainSafe -Root $Root -Path $Path
    $ext = Get-BloodNormalizedExtendedPath -Path $Path
    if ([System.IO.Directory]::Exists($ext)) {
        $attrs = [System.IO.File]::GetAttributes($ext)
        if (($attrs -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            [System.IO.Directory]::Delete($ext, $false)
            return
        }
        foreach ($child in [System.IO.Directory]::GetFileSystemEntries($ext)) {
            $childExt = if ($child.StartsWith('\\?\')) { $child } else { ConvertTo-BloodExtendedPath -Path $child }
            $childAttrs = [System.IO.File]::GetAttributes($childExt)
            if (($childAttrs -band [System.IO.FileAttributes]::Directory) -ne 0) {
                if (($childAttrs -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                    [System.IO.Directory]::Delete($childExt, $false)
                } else {
                    Remove-BloodPathForce -Root $Root -Path $childExt
                }
            } else {
                if (($childAttrs -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
                    $childAttrs = $childAttrs -band (-bnot [System.IO.FileAttributes]::ReadOnly)
                    [System.IO.File]::SetAttributes($childExt, $childAttrs)
                }
                [System.IO.File]::Delete($childExt)
            }
        }
        if (($attrs -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
            $attrs = $attrs -band (-bnot [System.IO.FileAttributes]::ReadOnly)
            [System.IO.File]::SetAttributes($ext, $attrs)
        }
        [System.IO.Directory]::Delete($ext, $false)
        return
    }
    if ([System.IO.File]::Exists($ext)) {
        $attrs = [System.IO.File]::GetAttributes($ext)
        if (($attrs -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
            $attrs = $attrs -band (-bnot [System.IO.FileAttributes]::ReadOnly)
            [System.IO.File]::SetAttributes($ext, $attrs)
        }
        [System.IO.File]::Delete($ext)
    }
}

function Send-BloodUninstallSettingChange {
    if (-not ("Blood.Win32Native" -as [type])) {
        $sig = @'
using System;
using System.Runtime.InteropServices;

namespace Blood {
    public static class Win32Native {
        public const uint WM_SETTINGCHANGE = 0x001A;
        public const uint SMTO_ABORTIFHUNG = 0x0002;
        public static readonly IntPtr HWND_BROADCAST = new IntPtr(0xFFFF);

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern IntPtr SendMessageTimeoutW(
            IntPtr hWnd,
            uint Msg,
            UIntPtr wParam,
            string lParam,
            uint fuFlags,
            uint uTimeout,
            out UIntPtr lpdwResult
        );
    }
}
'@
        Add-Type -TypeDefinition $sig -Language CSharp | Out-Null
    }
    $result = [UIntPtr]::Zero
    [void][Blood.Win32Native]::SendMessageTimeoutW(
        [Blood.Win32Native]::HWND_BROADCAST,
        [Blood.Win32Native]::WM_SETTINGCHANGE,
        [UIntPtr]::Zero,
        "Environment",
        [Blood.Win32Native]::SMTO_ABORTIFHUNG,
        2000,
        [ref]$result
    )
}

function Test-BloodUninstallOwnedStdStoreDirName {
    param([string]$Name)
    if ([string]::IsNullOrWhiteSpace($Name)) { return $false }
    if ($Name.Equals("std-store", [System.StringComparison]::OrdinalIgnoreCase)) { return $true }
    return ($Name -match '^std-store-[A-Za-z0-9._-]+-[0-9a-fA-F]{12}$')
}

function Test-BloodUninstallOwnedTombstoneItem {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][bool]$IsDirectory,
        [Parameter(Mandatory = $true)][string]$Scope,
        [string[]]$OwnedFiles = @(),
        [string[]]$OwnedDirs = @()
    )

    if ([string]::IsNullOrWhiteSpace($Name)) { return $false }
    if ($Scope -eq "share-blood") {
        if (-not $IsDirectory) { return $false }
        if ($Name -notmatch '^\.(.+)\.old-\d{8}T\d{9}Z(?:-[0-9a-fA-F]{6})?$') { return $false }
        $slotName = $Matches[1]
        if (Test-BloodUninstallOwnedStdStoreDirName -Name $slotName) { return $true }
        $relDir = "share\blood\$slotName"
        foreach ($od in $OwnedDirs) {
            if (([string]$od).Replace('/', '\').Equals($relDir, [System.StringComparison]::OrdinalIgnoreCase)) {
                return $true
            }
        }
        return $false
    }

    if ($IsDirectory) { return $false }
    if ($Name -notmatch '^\.(.+)\.old-\d{8}T\d{9}Z(?:-[0-9a-fA-F]{6})?(\.[^.\\/:*?"<>|]+)?$') { return $false }
    $origName = $Matches[1] + $(if ($Matches.ContainsKey(2) -and $null -ne $Matches[2]) { $Matches[2] } else { "" })
    $relFile = if ($Scope -eq "bin") { "bin\$origName" } else { $origName }
    foreach ($of in $OwnedFiles) {
        if (([string]$of).Replace('/', '\').Equals($relFile, [System.StringComparison]::OrdinalIgnoreCase)) {
            return $true
        }
    }
    return $false
}

function Test-BloodShouldRemoveUserPath {
    param(
        [Parameter(Mandatory = $true)]$Manifest,
        [switch]$NoPathUpdate
    )

    return (-not $NoPathUpdate) -and (($null -eq $Manifest.PSObject.Properties['path_updated']) -or [bool]$Manifest.path_updated)
}

function Remove-BloodDirectoryItem {
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$DirPath
    )

    try {
        Remove-BloodPathForce -Root $Root -Path $DirPath
        return $true
    } catch [System.IO.IOException], [System.UnauthorizedAccessException] {
        return $false
    } catch {
        $inner = if ($null -ne $_.Exception.PSObject.Properties['ErrorRecord'] -and $null -ne $_.Exception.ErrorRecord) {
            $_.Exception.ErrorRecord.Exception
        } else {
            $_.Exception
        }
        if ($inner -is [System.IO.IOException] -or $inner -is [System.UnauthorizedAccessException]) {
            return $false
        }
        throw
    }
}

function Remove-BloodUserPathRegistry {
    param(
        [Parameter(Mandatory = $true)]
        [string[]]$EntriesToRemove,
        [string]$RegistrySubKey = "Environment"
    )

    $subKey = if ([string]::IsNullOrWhiteSpace($RegistrySubKey)) { "Environment" } else { $RegistrySubKey }
    $envKey = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($subKey, $true)
    if ($null -eq $envKey) {
        return [pscustomobject]@{ Changed = $false; NewValue = "" }
    }
    try {
        $rawPath = [string]$envKey.GetValue(
            "Path",
            "",
            [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames
        )
        $res = Remove-BloodUserPathEntry -RawPath $rawPath -EntriesToRemove $EntriesToRemove
        if ($res.Changed) {
            $envKey.SetValue("Path", $res.NewValue, [Microsoft.Win32.RegistryValueKind]::ExpandString)
            if ($subKey.Equals("Environment", [System.StringComparison]::OrdinalIgnoreCase)) {
                Send-BloodUninstallSettingChange
            }
        }
    } finally {
        $envKey.Dispose()
    }

    if ($subKey.Equals("Environment", [System.StringComparison]::OrdinalIgnoreCase)) {
        $procRes = Remove-BloodUserPathEntry -RawPath $env:Path -EntriesToRemove $EntriesToRemove
        if ($procRes.Changed) {
            $env:Path = $procRes.NewValue
        }
    }

    return $res
}

function Remove-BloodDirIfEmpty {
    param([Parameter(Mandatory = $true)][string]$DirPath)
    if (-not (Test-Path -LiteralPath $DirPath)) { return $false }
    $remaining = @(Get-ChildItem -LiteralPath $DirPath -Force -ErrorAction SilentlyContinue)
    if ($remaining.Count -eq 0) {
        try {
            Remove-Item -LiteralPath $DirPath -Force -ErrorAction Stop
            return $true
        } catch {
            # May be current working directory of caller; non-fatal.
            return $false
        }
    }
    return $false
}

function Invoke-BloodUninstall {
    param(
        [string]$InstallRoot = "",
        [switch]$NoPathUpdate,
        [switch]$PurgeCache,
        [string]$EnvRegistrySubKey = "Environment"
    )

    $defaultRoot = if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        Join-Path $env:LOCALAPPDATA "Programs\Blood"
    } else {
        Join-Path ([System.Environment]::GetFolderPath("LocalApplicationData")) "Programs\Blood"
    }

    $resolvedRoot = ""
    if (-not [string]::IsNullOrWhiteSpace($InstallRoot)) {
        $resolvedRoot = [System.IO.Path]::GetFullPath($InstallRoot)
    } elseif ($PSScriptRoot -and (Test-Path -LiteralPath (Join-Path $PSScriptRoot ".blood-install-manifest.json"))) {
        $resolvedRoot = [System.IO.Path]::GetFullPath($PSScriptRoot)
    } elseif ($PSScriptRoot -and (Test-Path -LiteralPath (Join-Path $PSScriptRoot "bin\blood.exe"))) {
        throw "Refusing to uninstall: '$PSScriptRoot' looks like an unpacked portable archive (contains bin\blood.exe without .blood-install-manifest.json). Delete the portable folder manually, or pass -InstallRoot explicitly to target an installed Blood root."
    } else {
        $resolvedRoot = [System.IO.Path]::GetFullPath($defaultRoot)
    }
    Assert-BloodSupportedInstallRoot -Root $resolvedRoot

    $manifestPath = Join-Path $resolvedRoot ".blood-install-manifest.json"
    if (-not (Test-Path -LiteralPath $manifestPath)) {
        throw "Refusing to uninstall: ownership manifest not found at '$manifestPath'."
    }

    $manifest = [System.IO.File]::ReadAllText($manifestPath) | ConvertFrom-Json
    if ($manifest.product -ne "blood") {
        throw "Refusing to uninstall: unexpected manifest product '$($manifest.product)'."
    }

    # Preflight bin, share\blood and every manifest-owned destination ancestor before
    # deleting any owned file, current pointer, directory, or tombstone.
    Assert-BloodManifestDestinationsSafe -Root $resolvedRoot -Manifest $manifest

    $removedFiles = New-Object System.Collections.Generic.List[string]
    $deferredFiles = New-Object System.Collections.Generic.List[string]
    $ts = [DateTime]::UtcNow.ToString("yyyyMMddTHHmmssfffZ")

    # 1. Remove manifest-owned files only (deferring uninstall.ps1 until we know DeferredCount == 0
    #    so a locked uninstall remains cleanly retryable once running processes exit).
    $ownedUninstallRel = $null
    foreach ($relFile in @($manifest.owned_files)) {
        $relStr = ([string]$relFile).Replace('/', '\')
        if (-not (Test-BloodPathInsideRoot -RootFull $resolvedRoot -RelativePath $relStr)) {
            throw "Refusing unsafe manifest owned_files entry: '$relFile'"
        }
        if ($relStr.Equals("uninstall.ps1", [System.StringComparison]::OrdinalIgnoreCase)) {
            $ownedUninstallRel = $relStr
            continue
        }
        $fullPath = [System.IO.Path]::GetFullPath((Join-Path $resolvedRoot $relStr))
        if (-not (Test-Path -LiteralPath $fullPath)) { continue }
        try {
            Remove-Item -LiteralPath $fullPath -Force -ErrorAction Stop
            $removedFiles.Add($relStr)
        } catch {
            # If executable is currently locked/running, leaf-rename to tombstone so bin\ is clear.
            $dir = [System.IO.Path]::GetDirectoryName($fullPath)
            $stem = [System.IO.Path]::GetFileNameWithoutExtension($fullPath)
            $ext = [System.IO.Path]::GetExtension($fullPath)
            $tombstone = Join-Path $dir (".$stem.old-$ts$ext")
            try {
                [System.IO.File]::Move($fullPath, $tombstone)
                $deferredFiles.Add($tombstone)
                Write-Warning "File '$relStr' is in use; renamed to '$tombstone' for post-exit cleanup."
            } catch {
                $deferredFiles.Add($fullPath)
                Write-Warning "Could not remove locked file '$relStr': $_"
            }
        }
    }

    # Ensure share\blood\std-store.current is unlinked for manifests recording std_store_slot
    if ($null -ne $manifest.PSObject.Properties['std_store_slot'] -and -not [string]::IsNullOrWhiteSpace([string]$manifest.std_store_slot)) {
        $currentPtrPath = Join-Path $resolvedRoot "share\blood\std-store.current"
        if (Test-Path -LiteralPath $currentPtrPath) {
            try {
                Remove-Item -LiteralPath $currentPtrPath -Force -ErrorAction Stop
                $removedFiles.Add("share\blood\std-store.current")
            } catch {
                $deferredFiles.Add($currentPtrPath)
                Write-Warning "Could not remove '$currentPtrPath': $_"
            }
        }
    }

    # 2. Remove ONLY manifest-owned directories (never blindly sweeping unrelated share\blood\std-store*
    #    directories absent from the manifest) inside per-item lock-resilient handling so a mapped pack
    #    never aborts HKCU\Environment\Path cleanup.
    $shareBloodDir = Join-Path $resolvedRoot "share\blood"
    $sweptDirs = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $dirsToRemove = New-Object System.Collections.Generic.List[string]
    foreach ($relDir in @($manifest.owned_dirs)) {
        $dirsToRemove.Add(([string]$relDir).Replace('/', '\'))
    }
    if ($null -ne $manifest.PSObject.Properties['std_store_slot'] -and -not [string]::IsNullOrWhiteSpace([string]$manifest.std_store_slot)) {
        $slotRel = "share\blood\$([string]$manifest.std_store_slot)"
        $dirsToRemove.Add($slotRel)
    }
    foreach ($relDir in $dirsToRemove) {
        if ([string]::IsNullOrWhiteSpace($relDir)) { continue }
        if (-not (Test-BloodPathInsideRoot -RootFull $resolvedRoot -RelativePath $relDir)) {
            throw "Refusing unsafe manifest owned_dirs entry: '$relDir'"
        }
        $fullDir = [System.IO.Path]::GetFullPath((Join-Path $resolvedRoot $relDir))
        if (-not $sweptDirs.Add($fullDir)) { continue }
        if (-not (Test-Path -LiteralPath $fullDir)) { continue }
        if (Remove-BloodDirectoryItem -Root $resolvedRoot -DirPath $fullDir) {
            $removedFiles.Add($relDir)
        } else {
            $deferredFiles.Add($fullDir)
            Write-Warning "Directory '$relDir' is locked by a running process (e.g. mapped std-store pack). Close running blood processes and re-run uninstall.ps1 to finish cleanup."
        }
    }

    # 3. Clean up ONLY unlocked installer-owned tombstones (never arbitrary user files/dirs such
    #    as '.notes.old-draft\'); remove uninstall.ps1 and the manifest ONLY when no items were deferred.
    $manifestOwnedFiles = @($manifest.owned_files)
    $manifestOwnedDirs = @($dirsToRemove)
    $manifestOwnedTombstones = if ($null -ne $manifest.PSObject.Properties['owned_tombstones']) {
        @($manifest.owned_tombstones)
    } else {
        @()
    }
    $deferredSet = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($deferredPath in $deferredFiles) {
        [void]$deferredSet.Add((Get-BloodNormalizedExtendedPath -Path $deferredPath))
    }
    foreach ($tRel in $manifestOwnedTombstones) {
        $relStr = ([string]$tRel).Replace('/', '\')
        if ([string]::IsNullOrWhiteSpace($relStr)) { continue }
        if (-not (Test-BloodPathInsideRoot -RootFull $resolvedRoot -RelativePath $relStr)) {
            throw "Refusing unsafe manifest owned_tombstones entry: '$tRel'"
        }
        $tFull = [System.IO.Path]::GetFullPath((Join-Path $resolvedRoot $relStr))
        if (-not (Test-Path -LiteralPath $tFull)) { continue }
        $tKey = Get-BloodNormalizedExtendedPath -Path $tFull
        if ($deferredSet.Contains($tKey)) { continue }
        try {
            Remove-BloodPathForce -Root $resolvedRoot -Path $tFull
        } catch {
            [void]$deferredSet.Add($tKey)
            $deferredFiles.Add($tFull)
            Write-Warning "Could not remove '$tFull': $_"
        }
    }
    foreach ($t in @(
        @{ Dir = (Join-Path $resolvedRoot "bin"); Scope = "bin" },
        @{ Dir = $shareBloodDir; Scope = "share-blood" },
        @{ Dir = $resolvedRoot; Scope = "root" }
    )) {
        if (-not (Test-Path -LiteralPath $t.Dir)) { continue }
        foreach ($item in @(Get-ChildItem -LiteralPath $t.Dir -Filter ".*.old-*" -Force -ErrorAction SilentlyContinue)) {
            if (-not (Test-BloodUninstallOwnedTombstoneItem -Name $item.Name -IsDirectory ([bool]$item.PSIsContainer) -Scope $t.Scope -OwnedFiles $manifestOwnedFiles -OwnedDirs $manifestOwnedDirs)) {
                continue
            }
            $itemKey = Get-BloodNormalizedExtendedPath -Path $item.FullName
            if ($deferredSet.Contains($itemKey)) { continue }
            try {
                Remove-BloodPathForce -Root $resolvedRoot -Path $item.FullName
            } catch {
                [void]$deferredSet.Add($itemKey)
                $deferredFiles.Add($item.FullName)
                Write-Warning "Could not remove '$($item.FullName)': $_"
            }
        }
    }
    if ($deferredFiles.Count -eq 0) {
        if ($null -ne $ownedUninstallRel) {
            $unFull = [System.IO.Path]::GetFullPath((Join-Path $resolvedRoot $ownedUninstallRel))
            if (Test-Path -LiteralPath $unFull) {
                try {
                    Remove-Item -LiteralPath $unFull -Force -ErrorAction Stop
                    $removedFiles.Add($ownedUninstallRel)
                } catch {
                    $deferredFiles.Add($unFull)
                    Write-Warning "Could not remove '$ownedUninstallRel': $_"
                }
            }
        }
        if ($deferredFiles.Count -eq 0 -and (Test-Path -LiteralPath $manifestPath)) {
            Remove-Item -LiteralPath $manifestPath -Force
        }
    }

    # 4. Prune empty owned parent directories (never delete user-added files!)
    [void](Remove-BloodDirIfEmpty (Join-Path $resolvedRoot "bin"))
    [void](Remove-BloodDirIfEmpty $shareBloodDir)
    [void](Remove-BloodDirIfEmpty (Join-Path $resolvedRoot "share"))
    $rootRemoved = Remove-BloodDirIfEmpty $resolvedRoot

    # 5. Remove HKCU\Environment\Path entry (preserving REG_EXPAND_SZ) only when the installer
    #    actually added it (or for legacy manifests without path_updated) and -NoPathUpdate is unset.
    $pathCandidates = New-Object System.Collections.Generic.List[string]
    if ($null -ne $manifest.PSObject.Properties['path_entry'] -and $manifest.path_entry) {
        $pathCandidates.Add([string]$manifest.path_entry)
    }
    $pathCandidates.Add((Join-Path $resolvedRoot "bin"))
    if ($resolvedRoot.Equals([System.IO.Path]::GetFullPath($defaultRoot), [System.StringComparison]::OrdinalIgnoreCase)) {
        $pathCandidates.Add("%LOCALAPPDATA%\Programs\Blood\bin")
    }

    $pathChanged = $false
    if (Test-BloodShouldRemoveUserPath -Manifest $manifest -NoPathUpdate:$NoPathUpdate) {
        $pRes = Remove-BloodUserPathRegistry -EntriesToRemove @($pathCandidates) -RegistrySubKey $EnvRegistrySubKey
        $pathChanged = [bool]$pRes.Changed
        if ($pathChanged) {
            Write-Host "Removed Blood bin entry from user PATH (REG_EXPAND_SZ preserved) and broadcast WM_SETTINGCHANGE."
        }
    } elseif ($NoPathUpdate) {
        Write-Host "Skipped user PATH update (-NoPathUpdate)."
    } else {
        Write-Host "Skipped user PATH removal (manifest records path_updated=false; pre-existing PATH entry preserved)."
    }

    # 6. User cache/data preservation (%LOCALAPPDATA%\blood kept unless -PurgeCache)
    $cacheDir = if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        Join-Path $env:LOCALAPPDATA "blood"
    } else {
        Join-Path ([System.Environment]::GetFolderPath("LocalApplicationData")) "blood"
    }
    $cachePurged = $false
    if ($PurgeCache) {
        if (Test-Path -LiteralPath $cacheDir) {
            Remove-Item -LiteralPath $cacheDir -Recurse -Force
            $cachePurged = $true
            Write-Host "Purged Blood cache/data directory: $cacheDir"
        } else {
            Write-Host "No Blood cache/data directory found at: $cacheDir"
        }
    } else {
        Write-Host "Preserved user caches/keys in '$cacheDir' (pass -PurgeCache to remove)."
    }

    if ($rootRemoved) {
        Write-Host "Blood uninstalled cleanly from: $resolvedRoot"
    } elseif ($deferredFiles.Count -gt 0) {
        Write-Host "Partially uninstalled Blood from: $resolvedRoot ($($deferredFiles.Count) locked item(s) deferred; kept uninstall.ps1 and .blood-install-manifest.json; close running blood processes and re-run uninstall.ps1 to finish cleanup)."
    } else {
        $remainingEntries = @(Get-ChildItem -LiteralPath $resolvedRoot -Force -ErrorAction SilentlyContinue)
        if ($remainingEntries.Count -gt 0) {
            Write-Host "Removed Blood-owned files from: $resolvedRoot (preserved non-owned user files)."
        } else {
            Write-Host "Removed Blood-owned files from: $resolvedRoot (directory could not be removed; it may be in use as a working directory)."
        }
    }

    return [pscustomobject]@{
        InstallRoot   = $resolvedRoot
        RemovedCount  = $removedFiles.Count
        DeferredCount = $deferredFiles.Count
        RootRemoved   = $rootRemoved
        PathChanged   = $pathChanged
        CachePurged   = $cachePurged
    }
}

if ($MyInvocation.InvocationName -ne '.') {
    [void](Invoke-BloodUninstall `
        -InstallRoot $InstallRoot `
        -NoPathUpdate:$NoPathUpdate `
        -PurgeCache:$PurgeCache `
        -EnvRegistrySubKey $EnvRegistrySubKey)
}