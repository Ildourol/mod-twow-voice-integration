<#
.SYNOPSIS
    Opt-in, hash-verified provisioning helper for local STT/TTS model artifacts.
.DESCRIPTION
    NEVER runs automatically and NEVER downloads unless explicitly invoked with -Download.
    Default mode is DryRun (also when -DryRun is passed explicitly). Reads pinned artifact IDs
    and URLs from assets/manifests/MODEL_PACK_MANIFEST.json, refuses placeholder or mismatched
    SHA-256 values, verifies SHA-256 after download and before moving into place, requires
    -AcceptModelLicenses for any download (gated PocketTTS CC-BY-4.0 weights; no CC-BY-NC-4.0),
    and exits successfully without downloading anything when the effective preset is Cloud.
.EXAMPLE
    .\tools\setup\Get-VoiceModels.ps1 -DryRun
.EXAMPLE
    .\tools\setup\Get-VoiceModels.ps1 -Preset Cloud -DryRun
.EXAMPLE
    # Only after manual invocation and after filling verified SHA-256 values into the manifest:
    .\tools\setup\Get-VoiceModels.ps1 -Preset Hybrid -IncludeTts -Download -AcceptModelLicenses
#>
[CmdletBinding()]
param(
    [string]$WorkspaceRoot = '',
    [string]$ManifestPath = '',
    [ValidateSet('Hybrid', 'Custom', 'Cloud')]
    [string]$Preset = '',
    [ValidateSet('base-q8_0', 'tiny-q8_0', 'small-q8_0')]
    [string]$SttModel = 'base-q8_0',
    [switch]$IncludeTts,
    [switch]$AcceptModelLicenses,
    [switch]$Download,
    [switch]$DryRun,
    [string]$ModelRoot = ''
)

$ErrorActionPreference = 'Stop'

if ([string]::IsNullOrWhiteSpace($WorkspaceRoot)) {
    $scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
    $WorkspaceRoot = Split-Path -Parent (Split-Path -Parent $scriptDir)
}
$WorkspaceRoot = [System.IO.Path]::GetFullPath($WorkspaceRoot)

if ($Download -and $DryRun) {
    Write-Error "-Download and -DryRun are mutually exclusive."
    exit 2
}
# DryRun is the default: network I/O requires the explicit -Download switch.
$isDryRun = -not $Download

if ([string]::IsNullOrWhiteSpace($ManifestPath)) {
    $ManifestPath = Join-Path $WorkspaceRoot 'assets\manifests\MODEL_PACK_MANIFEST.json'
}
if (-not (Test-Path -LiteralPath $ManifestPath)) {
    Write-Error "Model pack manifest not found at '$ManifestPath'."
    exit 2
}
if ([string]::IsNullOrWhiteSpace($ModelRoot)) {
    $ModelRoot = Join-Path $WorkspaceRoot 'assets\models'
}
$ModelRoot = [System.IO.Path]::GetFullPath($ModelRoot)

try {
    $manifest = Get-Content -LiteralPath $ManifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
} catch {
    Write-Error "Cannot parse manifest '$ManifestPath': $($_.Exception.Message)"
    exit 2
}
if (-not $manifest.artifacts -or @($manifest.artifacts).Count -eq 0) {
    Write-Error "Manifest '$ManifestPath' contains no artifacts."
    exit 2
}

function Resolve-EffectivePreset {
    param([string]$Requested)
    $p = $Requested
    if ([string]::IsNullOrWhiteSpace($p) -and -not [string]::IsNullOrWhiteSpace($env:TWOW_VOICE_PRESET)) {
        $p = $env:TWOW_VOICE_PRESET
    }
    if ([string]::IsNullOrWhiteSpace($p)) {
        $cfgPath = Join-Path $WorkspaceRoot 'PROJECT_CONFIG.json'
        if (Test-Path -LiteralPath $cfgPath) {
            try {
                $cfg = Get-Content -LiteralPath $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
                if ($cfg.voicePresets -and -not [string]::IsNullOrWhiteSpace($cfg.voicePresets.default)) {
                    $p = [string]$cfg.voicePresets.default
                }
            } catch { }
        }
    }
    if ([string]::IsNullOrWhiteSpace($p)) { $p = 'hybrid' }
    return $p.ToLowerInvariant()
}

function Test-PresetUsesLocalModels {
    param([string]$EffectivePreset)
    if ($EffectivePreset -eq 'cloud') { return $false }
    $presetFile = Join-Path $WorkspaceRoot ("config\presets\{0}.json" -f $EffectivePreset)
    if (Test-Path -LiteralPath $presetFile) {
        try {
            $pf = Get-Content -LiteralPath $presetFile -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($pf.presetId -and ([string]$pf.presetId).ToLowerInvariant() -eq 'cloud') { return $false }
            $sttProv = if ($pf.stt) { [string]$pf.stt.provider } else { '' }
            $ttsProv = if ($pf.tts) { [string]$pf.tts.provider } else { '' }
            if ($sttProv -and $ttsProv) {
                $localStt = $sttProv.StartsWith('local-')
                $localTts = $ttsProv.StartsWith('local-')
                if (-not $localStt -and -not $localTts) { return $false }
            }
        } catch {
            Write-Error "Cannot parse preset file '$presetFile': $($_.Exception.Message)"
            exit 2
        }
    }
    return $true
}

$effectivePreset = Resolve-EffectivePreset -Requested $Preset
if (-not (Test-PresetUsesLocalModels -EffectivePreset $effectivePreset)) {
    Write-Output "Preset '$effectivePreset' uses server-side/cloud audio: local model download skipped."
    Write-Output "No files were downloaded and no network call was made."
    exit 0
}

$sttArtifactId = switch ($SttModel) {
    'base-q8_0' { 'whisper-base-q8_0' }
    'tiny-q8_0' { 'whisper-tiny-q8_0' }
    'small-q8_0' { 'whisper-small-q8_0' }
}
$selectedIds = @($sttArtifactId, 'silero-vad-v6.2.0-ggml')
if ($IncludeTts) {
    $selectedIds += @('pocket-tts-int8-onnx-2026-01-26', 'pocket-tts-full-2026-01-26')
}

$selected = @()
foreach ($id in $selectedIds) {
    $found = @($manifest.artifacts | Where-Object { $_.id -eq $id })
    if ($found.Count -ne 1) {
        Write-Error "Manifest is missing required artifact id '$id'."
        exit 2
    }
    $selected += $found[0]
}

$shaRegex = '^[0-9a-fA-F]{64}$'
$plan = @()
$preflightErrors = @()

foreach ($artifact in $selected) {
    $rel = [string]$artifact.installRelativePath
    if ([string]::IsNullOrWhiteSpace($rel) -or $rel -match '(^[\\/])' -or $rel -match '(^|[\\/])\.\.([\\/]|$)') {
        $preflightErrors += "Artifact '$($artifact.id)' has unsafe installRelativePath '$rel'."
        continue
    }
    $relNorm = $rel -replace '\\', '/'
    if ($relNorm.StartsWith('models/')) { $relNorm = $relNorm.Substring('models/'.Length) }
    $dest = [System.IO.Path]::GetFullPath((Join-Path $ModelRoot ($relNorm -replace '/', '\')))
    $rootWithSep = $ModelRoot.TrimEnd('\', '/') + [System.IO.Path]::DirectorySeparatorChar
    if (-not $dest.StartsWith($rootWithSep, [System.StringComparison]::OrdinalIgnoreCase)) {
        $preflightErrors += "Artifact '$($artifact.id)' destination escapes ModelRoot: '$dest'."
        continue
    }

    $sha = [string]$artifact.sha256
    $shaStatus = 'PENDING_VERIFICATION'
    $shaValid = $false
    if ($sha -match $shaRegex) {
        $shaValid = $true
        $shaStatus = $sha
    } elseif ($artifact.sha256Placeholder -eq $true -or $sha -eq 'PENDING_VERIFICATION') {
        $shaStatus = 'PENDING_VERIFICATION'
    } else {
        $shaStatus = 'INVALID_SHA256_FORMAT'
    }

    $url = ''
    if ($artifact.upstream -and $artifact.upstream.url) { $url = [string]$artifact.upstream.url }
    if ([string]::IsNullOrWhiteSpace($url)) {
        $preflightErrors += "Artifact '$($artifact.id)' has no upstream.url in manifest."
        continue
    }

    $existingStatus = 'ABSENT'
    if (Test-Path -LiteralPath $dest) {
        $existingHash = (Get-FileHash -LiteralPath $dest -Algorithm SHA256).Hash
        if ($shaValid -and $existingHash.Equals($sha, [System.StringComparison]::OrdinalIgnoreCase)) {
            $existingStatus = 'PRESENT_SHA256_OK'
        } else {
            $existingStatus = 'PRESENT_SHA256_UNVERIFIED_OR_MISMATCH'
        }
    }

    $plan += [pscustomobject]@{
        Id = [string]$artifact.id
        Component = [string]$artifact.component
        Destination = $dest
        Url = $url
        Sha256 = $shaStatus
        Sha256Valid = $shaValid
        Existing = $existingStatus
        LicenseCode = if ($artifact.license) { [string]$artifact.license.code } else { '' }
        LicenseWeights = if ($artifact.license) { [string]$artifact.license.weights } else { '' }
    }
}

Write-Output ("Mode: {0}" -f $(if ($isDryRun) { 'DRY-RUN (no network, no file writes)' } else { 'DOWNLOAD (explicit opt-in)' }))
Write-Output ("Workspace: {0}" -f $WorkspaceRoot)
Write-Output ("Preset: {0}" -f $effectivePreset)
Write-Output ("Manifest: {0}" -f $ManifestPath)
Write-Output ("Destination root: {0}" -f $ModelRoot)
Write-Output ("Selected artifacts: {0}" -f (($selected | ForEach-Object { $_.id }) -join ', '))
Write-Output ''

Write-Output 'License notice (separate code vs model weights vs voice clips):'
Write-Output '  - whisper.cpp code: MIT; Whisper GGML weights: OpenAI Whisper (MIT claimed; verify)'
Write-Output '  - Silero VAD: integration MIT; model weights license requires explicit verification'
Write-Output '  - sherpa-onnx: Apache-2.0; ONNX Runtime: MIT; miniaudio: Unlicense/MIT-0'
Write-Output '  - PocketTTS ONNX weights: gated CC-BY-4.0 with use policy (requires acceptance; no real-person cloning)'
Write-Output '  - Voice clips: NOT downloaded here; NO CC-BY-NC-4.0 clips permitted'
Write-Output ''

foreach ($item in $plan) {
    Write-Output ("[{0}] ({1})" -f $item.Id, $item.Component)
    Write-Output ("  URL:         {0}" -f $item.Url)
    Write-Output ("  Destination: {0}" -f $item.Destination)
    Write-Output ("  SHA-256:     {0}" -f $item.Sha256)
    Write-Output ("  Existing:    {0}" -f $item.Existing)
}

if ($preflightErrors.Count -gt 0) {
    Write-Output ''
    foreach ($e in $preflightErrors) { Write-Warning $e }
    exit 2
}

$pending = @($plan | Where-Object { -not $_.Sha256Valid })
$mismatched = @($plan | Where-Object { $_.Existing -eq 'PRESENT_SHA256_UNVERIFIED_OR_MISMATCH' })

if ($isDryRun) {
    Write-Output ''
    if ($pending.Count -gt 0) {
        Write-Output ("DRY-RUN: {0} artifact(s) still have placeholder SHA-256 values; -Download would fail closed until verified hashes are pinned in the manifest." -f $pending.Count)
    }
    if ($mismatched.Count -gt 0) {
        Write-Warning ("DRY-RUN: {0} existing file(s) do not match a verified SHA-256." -f $mismatched.Count)
    }
    if ($IncludeTts) {
        Write-Output 'DRY-RUN: PocketTTS artifacts selected; actual download also requires -AcceptModelLicenses (gated CC-BY-4.0 weights).'
    }
    Write-Output 'DRY-RUN complete: no network call made, no files written.'
    exit 0
}

# Actual download path: explicit opt-in only (default dry-run above).
if (-not $AcceptModelLicenses) {
    Write-Error "Refusing to download without -AcceptModelLicenses. Review the license notice above (PocketTTS weights are gated CC-BY-4.0; no CC-BY-NC-4.0 clips)."
    exit 1
}
if ($mismatched.Count -gt 0) {
    foreach ($m in $mismatched) {
        Write-Warning ("Existing file has unverified/mismatched SHA-256 and will not be overwritten: {0}" -f $m.Destination)
    }
    Write-Error "Refusing download while existing files fail SHA-256 verification."
    exit 1
}
if ($pending.Count -gt 0) {
    foreach ($p in $pending) {
        Write-Warning ("Artifact '{0}' has non-verified SHA-256 ('{1}') in manifest; update it from an offline-verified source before downloading." -f $p.Id, $p.Sha256)
    }
    Write-Error "Refusing to download any artifact while one or more SHA-256 values are placeholders/invalid (fail closed)."
    exit 1
}

# All selected artifacts have verified 64-hex SHA-256 pins before any network call.
$failures = 0
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
} catch { }

foreach ($item in $plan) {
    if ($item.Existing -eq 'PRESENT_SHA256_OK') {
        Write-Output ("[OK] {0}: already present with matching SHA-256; skipping download." -f $item.Id)
        continue
    }
    $parent = Split-Path -Parent $item.Destination
    if (-not (Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }
    $part = $item.Destination + '.part'
    if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part -Force }
    try {
        Write-Output ("[GET] {0} -> {1}" -f $item.Url, $item.Destination)
        Invoke-WebRequest -Uri $item.Url -OutFile $part -UseBasicParsing
        $actual = (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash
        if (-not $actual.Equals($item.Sha256, [System.StringComparison]::OrdinalIgnoreCase)) {
            Write-Warning ("SHA-256 MISMATCH for '{0}': expected {1}, got {2}. Partial file removed." -f $item.Id, $item.Sha256, $actual)
            Remove-Item -LiteralPath $part -Force -ErrorAction SilentlyContinue
            $failures++
            continue
        }
        Move-Item -LiteralPath $part -Destination $item.Destination -Force
        Write-Output ("[OK] {0}: SHA-256 verified ({1})." -f $item.Id, $actual)
    } catch {
        Write-Warning ("Download FAILED for '{0}': {1}" -f $item.Id, $_.Exception.Message)
        if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part -Force -ErrorAction SilentlyContinue }
        $failures++
    }
}

if ($failures -gt 0) {
    Write-Output ("Model acquisition finished with {0} failure(s)." -f $failures)
    exit 1
}
Write-Output 'Model acquisition finished successfully. Archives must be extracted and the split model files assembled into the directory passed to --model / --model-dir.'
exit 0
