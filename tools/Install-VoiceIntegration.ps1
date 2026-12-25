<#
.SYNOPSIS
    Dry-run-default preflight, optional dependency setup, and verification script
    for mod-twow-voice-integration on Windows (PowerShell 5.1+).
.DESCRIPTION
    Default behavior (no mutating switches) is strictly READ-ONLY: it inspects
    module placement, vendored headers, SQL migration presence, libopus availability,
    .conf status, optional worker binaries/models, and prints exact CMake and MariaDB
    commands without compiling, downloading, or touching any database.

    Mutating switches (all explicit opt-in):
      -FetchOpus             Clone pinned xiph/opus commit into deps\opus (only if absent).
      -CopyConf              Copy .conf.dist to <ServerDir>\modules\mod-twow-voice-integration.conf
                             (only if destination does NOT already exist).
      -DownloadModels        Invoke tools\Get-VoiceModels.ps1 into <ServerDir>\voice_models
                             (requires -AcceptModelLicenses and -ServerDir; fails closed otherwise).

    This script NEVER runs CMake builds, NEVER executes SQL, and NEVER overwrites an
    existing mod-twow-voice-integration.conf.
.EXAMPLE
    .\tools\Install-VoiceIntegration.ps1 -CoreRoot .\core -ServerDir .\Server\bin
.EXAMPLE
    .\tools\Install-VoiceIntegration.ps1 -CoreRoot .\core -ServerDir .\Server\bin -FetchOpus -CopyConf
.EXAMPLE
    .\tools\Install-VoiceIntegration.ps1 -ServerDir .\Server\bin -DownloadModels -IncludeTts -AcceptModelLicenses
#>
[CmdletBinding()]
param(
    [string]$CoreRoot = '',
    [string]$ServerDir = '',
    [switch]$FetchOpus,
    [switch]$CopyConf,
    [switch]$CheckWorkers,
    [switch]$DownloadModels,
    [switch]$AcceptModelLicenses,
    [switch]$IncludeTts,
    [ValidateSet('base-q8_0', 'tiny-q8_0', 'small-q8_0')]
    [string]$SttModel = 'base-q8_0',
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

# Pinned xiph/opus reference (BSD-3-Clause; license-compatible with GPL-2.0 modules)
$OpusRepoUrl = 'https://github.com/xiph/opus.git'
$OpusPinnedCommit = '02ba31e11009478dfde4a0604f2e56a8cefd7548'
$ServerWorkersReleaseUrl = 'https://github.com/Ildourol/mod-twow-voice-integration/releases/tag/V1.0'
$ClientReleaseUrl = 'https://github.com/Ildourol/mod-twow-proximity-voice/releases/tag/V1.0'

$RequiredTwowHeaders = @(
    'AddonFrameCodec.hpp',
    'LocalIpcProtocol.hpp',
    'ServerAudioBus.hpp',
    'VoiceConfig.hpp',
    'VoiceModePolicy.hpp',
    'VoiceProtocol.hpp'
)

$scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
$ModuleRoot = [System.IO.Path]::GetFullPath((Split-Path -Parent $scriptDir))

if ($DryRun -and ($FetchOpus -or $CopyConf -or $DownloadModels)) {
    Write-Error '-DryRun cannot be combined with -FetchOpus, -CopyConf, or -DownloadModels.'
    exit 2
}

if (-not [string]::IsNullOrWhiteSpace($CoreRoot)) {
    $CoreRoot = [System.IO.Path]::GetFullPath($CoreRoot)
}
if (-not [string]::IsNullOrWhiteSpace($ServerDir)) {
    $ServerDir = [System.IO.Path]::GetFullPath($ServerDir)
}

$mutating = ($FetchOpus -or $CopyConf -or $DownloadModels) -and (-not $DryRun)
$warnings = 0
$failures = 0

function Write-Check {
    param(
        [string]$Status,
        [string]$Label,
        [string]$Detail
    )
    Write-Output ("[{0}] {1}: {2}" -f $Status, $Label, $Detail)
}

Write-Output '================================================================='
Write-Output ' mod-twow-voice-integration Setup & Preflight (Windows)'
Write-Output '================================================================='
Write-Output ("Mode:        {0}" -f $(if ($mutating) { 'APPLY (explicit switches enabled)' } else { 'DRY-RUN / READ-ONLY (no changes made)' }))
Write-Output ("Module root: {0}" -f $ModuleRoot)
Write-Output ("Core root:   {0}" -f $(if ($CoreRoot) { $CoreRoot } else { '(not specified)' }))
Write-Output ("Server dir:  {0}" -f $(if ($ServerDir) { $ServerDir } else { '(not specified)' }))
Write-Output ''

# -----------------------------------------------------------------------------
# 1. Fail-closed validation for explicit mutating switches
# -----------------------------------------------------------------------------
if ($DownloadModels) {
    if (-not $AcceptModelLicenses) {
        Write-Error 'Refusing -DownloadModels without -AcceptModelLicenses. Review PocketTTS CC-BY-4.0, Silero VAD (unverified weight terms), and Whisper weight terms in docs/INSTALL.md or tools/MODEL_PACK_MANIFEST.json.'
        exit 1
    }
    if ([string]::IsNullOrWhiteSpace($ServerDir)) {
        Write-Error 'Refusing -DownloadModels without -ServerDir (models must be written to <ServerDir>\voice_models, never into the git repository).'
        exit 2
    }
}

# -----------------------------------------------------------------------------
# 2. Module placement under <CoreRoot>/modules/mod-twow-voice-integration
# -----------------------------------------------------------------------------
Write-Output '--- 1. Module Layout & Sibling Detection ---'
if ($CoreRoot) {
    $expectedModulePath = [System.IO.Path]::GetFullPath((Join-Path $CoreRoot 'modules\mod-twow-voice-integration'))
    if (Test-Path -LiteralPath $expectedModulePath -PathType Container) {
        if ($expectedModulePath.Equals($ModuleRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
            Write-Check 'OK' 'Module location' $expectedModulePath
        } else {
            Write-Check 'WARN' 'Module location' ("Found at '{0}', but script ran from '{1}'." -f $expectedModulePath, $ModuleRoot)
            $warnings++
        }
    } else {
        Write-Check 'FAIL' 'Module location' ("Not found at expected path '{0}'." -f $expectedModulePath)
        $failures++
    }

    $avCandidates = @('mod-twow-azeroth-voices', 'mod-azeroth-voices')
    $foundAv = @()
    foreach ($av in $avCandidates) {
        $avPath = Join-Path $CoreRoot ("modules\{0}" -f $av)
        if (Test-Path -LiteralPath $avPath -PathType Container) { $foundAv += $av }
    }
    if ($foundAv.Count -gt 0) {
        Write-Check 'OK' 'Azeroth Voices sibling' ("Detected: {0}" -f ($foundAv -join ', '))
        Write-Check 'INFO' 'Shared bus header' 'If building with -DMODULES=dynamic, ensure core\modules\shared\include\TwowVoice\ServerAudioBus.hpp exists so Azeroth Voices enables AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1.'
    } else {
        Write-Check 'INFO' 'Azeroth Voices sibling' 'Not detected under <CoreRoot>\modules\ (standalone mode or different folder name).'
    }

    $proxPath = Join-Path $CoreRoot 'modules\mod-twow-proximity-voice'
    if (Test-Path -LiteralPath $proxPath -PathType Container) {
        Write-Check 'OK' 'Proximity voice sibling' $proxPath
    } else {
        Write-Check 'INFO' 'Proximity voice sibling' 'Not detected (mod-twow-voice-integration can run standalone on UDP 9442 / TCP 9444, or pair with mod-twow-proximity-voice).'
    }
} else {
    Write-Check 'INFO' 'Module location' 'Pass -CoreRoot <path> to verify <CoreRoot>\modules\mod-twow-voice-integration placement and sibling modules.'
}
Write-Output ''

# -----------------------------------------------------------------------------
# 3. Vendored / shared TwowVoice headers + WorkerIpc.hpp
# -----------------------------------------------------------------------------
Write-Output '--- 2. Protocol Headers & Worker IPC ---'
$vendoredTwowDir = Join-Path $ModuleRoot 'deps\include\TwowVoice'
$sharedTwowDir = Join-Path (Split-Path -Parent $ModuleRoot) 'shared\include\TwowVoice'
$twowHeaderDir = $null
if (Test-Path -LiteralPath $vendoredTwowDir -PathType Container) {
    $twowHeaderDir = $vendoredTwowDir
} elseif (Test-Path -LiteralPath $sharedTwowDir -PathType Container) {
    $twowHeaderDir = $sharedTwowDir
}

if ($twowHeaderDir) {
    $missingHeaders = @()
    foreach ($hdr in $RequiredTwowHeaders) {
        if (-not (Test-Path -LiteralPath (Join-Path $twowHeaderDir $hdr) -PathType Leaf)) {
            $missingHeaders += $hdr
        }
    }
    if ($missingHeaders.Count -eq 0) {
        Write-Check 'OK' 'TwowVoice headers' ("All {0} required headers present in '{1}'." -f $RequiredTwowHeaders.Count, $twowHeaderDir)
    } else {
        Write-Check 'FAIL' 'TwowVoice headers' ("Missing in '{0}': {1}" -f $twowHeaderDir, ($missingHeaders -join ', '))
        $failures++
    }
} else {
    Write-Check 'FAIL' 'TwowVoice headers' ("Not found at '{0}' or '{1}'." -f $vendoredTwowDir, $sharedTwowDir)
    $failures++
}

$ipcCandidates = @(
    (Join-Path $ModuleRoot 'deps\include\workers_common\WorkerIpc.hpp'),
    (Join-Path (Split-Path -Parent $ModuleRoot) 'shared\workers_common\WorkerIpc.hpp'),
    (Join-Path $ModuleRoot '..\..\client\twow-voice-client\workers\common\WorkerIpc.hpp'),
    (Join-Path $ModuleRoot '..\..\..\client\twow-voice-client\workers\common\WorkerIpc.hpp')
)
$foundIpc = $null
foreach ($cand in $ipcCandidates) {
    $full = [System.IO.Path]::GetFullPath($cand)
    if (Test-Path -LiteralPath $full -PathType Leaf) {
        $foundIpc = $full
        break
    }
}
if ($foundIpc) {
    Write-Check 'OK' 'WorkerIpc.hpp' $foundIpc
} else {
    Write-Check 'FAIL' 'WorkerIpc.hpp' 'Not found in deps\include\workers_common\ or ..\shared\workers_common\ (pass -DTWOW_VOICE_WORKERS_COMMON_DIR=<path> at CMake configure time if stored elsewhere).'
    $failures++
}
Write-Output ''

# -----------------------------------------------------------------------------
# 4. SQL migration file
# -----------------------------------------------------------------------------
Write-Output '--- 3. SQL Migration ---'
$sqlSibling = Join-Path (Split-Path -Parent $ModuleRoot) 'mod-twow-proximity-voice\data\sql\characters\001_twow_voice_init.sql'
$sqlLocal = Join-Path $ModuleRoot 'data\sql\characters\001_twow_voice_init.sql'
$sqlPathForPrint = $sqlSibling
if (Test-Path -LiteralPath $sqlSibling -PathType Leaf) {
    Write-Check 'OK' 'SQL init file' ("Canonical schema found in sibling mod-twow-proximity-voice: '{0}'." -f $sqlSibling)
} elseif (Test-Path -LiteralPath $sqlLocal -PathType Leaf) {
    $sqlPathForPrint = $sqlLocal
    Write-Check 'OK' 'SQL init file' $sqlLocal
} else {
    Write-Check 'FAIL' 'SQL init file' ("Missing canonical '{0}' (never place sql\manual_rollback\001_twow_voice_rollback.sql.manual in data\sql\)." -f $sqlSibling)
    $failures++
}
Write-Output ''

# -----------------------------------------------------------------------------
# 5. libopus availability (+ optional -FetchOpus)
# -----------------------------------------------------------------------------
Write-Output '--- 4. libopus (BSD-3-Clause static dependency) ---'
$opusDest = Join-Path $ModuleRoot 'deps\opus'
$opusCandidates = @(
    (Join-Path $ModuleRoot 'deps\opus\CMakeLists.txt'),
    (Join-Path $ModuleRoot '..\..\repositories\dependencies\opus\CMakeLists.txt'),
    (Join-Path $ModuleRoot '..\..\..\repositories\dependencies\opus\CMakeLists.txt'),
    (Join-Path (Split-Path -Parent $ModuleRoot) 'shared\deps\opus\CMakeLists.txt')
)
$foundOpus = $null
foreach ($cand in $opusCandidates) {
    $full = [System.IO.Path]::GetFullPath($cand)
    if (Test-Path -LiteralPath $full -PathType Leaf) {
        $foundOpus = Split-Path -Parent $full
        break
    }
}

if ($foundOpus) {
    Write-Check 'OK' 'libopus source' ("Found at '{0}'." -f $foundOpus)
    if ($FetchOpus) {
        Write-Check 'INFO' '-FetchOpus' 'Skipped (libopus is already available).'
    }
} elseif ($FetchOpus) {
    $gitCmd = Get-Command git -ErrorAction SilentlyContinue
    if (-not $gitCmd) {
        Write-Check 'FAIL' '-FetchOpus' 'git was not found on PATH.'
        $failures++
    } elseif ((Test-Path -LiteralPath $opusDest) -and ((Get-ChildItem -LiteralPath $opusDest -Force | Measure-Object).Count -gt 0)) {
        Write-Check 'FAIL' '-FetchOpus' ("Destination '{0}' exists and is not empty; refusing to overwrite." -f $opusDest)
        $failures++
    } else {
        $depsDir = Split-Path -Parent $opusDest
        if (-not (Test-Path -LiteralPath $depsDir)) {
            New-Item -ItemType Directory -Path $depsDir -Force | Out-Null
        }
        Write-Check 'ACTION' '-FetchOpus' ("Cloning {0} into '{1}'..." -f $OpusRepoUrl, $opusDest)
        & git clone $OpusRepoUrl $opusDest
        if ($LASTEXITCODE -ne 0) {
            Write-Error ("git clone failed with exit code {0}." -f $LASTEXITCODE)
            exit $LASTEXITCODE
        }
        Write-Check 'ACTION' '-FetchOpus' ("Checking out pinned commit {0}..." -f $OpusPinnedCommit)
        & git -C $opusDest checkout --detach $OpusPinnedCommit
        if ($LASTEXITCODE -ne 0) {
            Write-Error ("git checkout {0} failed with exit code {1}." -f $OpusPinnedCommit, $LASTEXITCODE)
            exit $LASTEXITCODE
        }
        $foundOpus = $opusDest
        Write-Check 'OK' 'libopus source' ("Fetched pinned commit {0} at '{1}'." -f $OpusPinnedCommit, $opusDest)
    }
} else {
    Write-Check 'WARN' 'libopus source' ("Not found. Re-run with -FetchOpus to clone xiph/opus@{0} into deps\opus, or pass -DTWOW_VOICE_OPUS_DIR=<path> at CMake configure time." -f $OpusPinnedCommit)
    $warnings++
}
Write-Output ''

# -----------------------------------------------------------------------------
# 6. Configuration file (.conf.dist -> <ServerDir>\modules\mod-twow-voice-integration.conf)
# -----------------------------------------------------------------------------
Write-Output '--- 5. Module Configuration ---'
$confDist = Join-Path $ModuleRoot 'conf\mod-twow-voice-integration.conf.dist'
if (Test-Path -LiteralPath $confDist -PathType Leaf) {
    Write-Check 'OK' 'Config template' $confDist
} else {
    Write-Check 'FAIL' 'Config template' ("Missing '{0}'." -f $confDist)
    $failures++
}

if ($ServerDir) {
    $confDest = Join-Path $ServerDir 'modules\mod-twow-voice-integration.conf'
    if (Test-Path -LiteralPath $confDest -PathType Leaf) {
        Write-Check 'OK' 'Active .conf' ("Exists at '{0}' (never overwritten by this script)." -f $confDest)
        if ($CopyConf) {
            Write-Check 'INFO' '-CopyConf' 'Skipped because destination already exists.'
        }
    } elseif ($CopyConf) {
        if (-not (Test-Path -LiteralPath $confDist -PathType Leaf)) {
            Write-Check 'FAIL' '-CopyConf' ("Source template missing: '{0}'." -f $confDist)
            $failures++
        } else {
            $confDir = Split-Path -Parent $confDest
            if (-not (Test-Path -LiteralPath $confDir)) {
                New-Item -ItemType Directory -Path $confDir -Force | Out-Null
            }
            Copy-Item -LiteralPath $confDist -Destination $confDest -Force:$false
            Write-Check 'OK' '-CopyConf' ("Copied template to '{0}'. Review settings before starting mangosd." -f $confDest)
        }
    } else {
        Write-Check 'WARN' 'Active .conf' ("Missing at '{0}'. Re-run with -CopyConf to create it from .conf.dist." -f $confDest)
        $warnings++
    }
} else {
    Write-Check 'INFO' 'Active .conf' 'Pass -ServerDir <path> to inspect <ServerDir>\modules\mod-twow-voice-integration.conf (or copy .conf.dist manually).'
}
Write-Output ''

# -----------------------------------------------------------------------------
# 7. Optional model download (explicit opt-in only)
# -----------------------------------------------------------------------------
if ($DownloadModels) {
    Write-Output '--- 6. Downloading Models (explicit opt-in) ---'
    $downloader = Join-Path $ModuleRoot 'tools\Get-VoiceModels.ps1'
    $manifest = Join-Path $ModuleRoot 'tools\MODEL_PACK_MANIFEST.json'
    $modelRoot = Join-Path $ServerDir 'voice_models'
    if (-not (Test-Path -LiteralPath $downloader -PathType Leaf)) {
        Write-Error ("Downloader not found at '{0}'." -f $downloader)
        exit 2
    }
    if (-not (Test-Path -LiteralPath $manifest -PathType Leaf)) {
        Write-Error ("Manifest not found at '{0}'." -f $manifest)
        exit 2
    }
    $dlArgs = @{
        ManifestPath        = $manifest
        ModelRoot           = $modelRoot
        SttModel            = $SttModel
        Download            = $true
        AcceptModelLicenses = $true
    }
    if ($IncludeTts) { $dlArgs.IncludeTts = $true }
    & $downloader @dlArgs
    if ($LASTEXITCODE -ne 0) {
        Write-Error ("Get-VoiceModels.ps1 failed with exit code {0}." -f $LASTEXITCODE)
        exit $LASTEXITCODE
    }
    Write-Output ''
}

# -----------------------------------------------------------------------------
# 8. Server workers & voice_models check
# -----------------------------------------------------------------------------
if ($CheckWorkers -or $ServerDir) {
    Write-Output '--- Server Workers & Models Check ---'
    if (-not $ServerDir) {
        Write-Check 'WARN' 'Workers check' '-CheckWorkers requires -ServerDir <path> (the directory containing mangosd.exe).'
        $warnings++
    } else {
        $missingWorkersOrVoices = $false

        foreach ($exe in @('twow-voice-tts.exe', 'twow-voice-stt.exe')) {
            $exePath = Join-Path $ServerDir $exe
            if (Test-Path -LiteralPath $exePath -PathType Leaf) {
                $lenMb = [math]::Round(((Get-Item -LiteralPath $exePath).Length / 1MB), 2)
                Write-Check 'OK' $exe ("Present ({0} MB) at '{1}'." -f $lenMb, $exePath)
            } else {
                Write-Check 'WARN' $exe ("Missing at '{0}'." -f $exePath)
                $missingWorkersOrVoices = $true
                $warnings++
            }
        }

        $voicesDir = Join-Path $ServerDir 'voice_models\voices'
        if (Test-Path -LiteralPath $voicesDir -PathType Container) {
            $mp3Count = @(Get-ChildItem -LiteralPath $voicesDir -Filter '*.mp3' -File -ErrorAction SilentlyContinue).Count
            if ($mp3Count -eq 120) {
                Write-Check 'OK' 'Voice clips' ("120 *.mp3 files found in '{0}'." -f $voicesDir)
            } elseif ($mp3Count -gt 0) {
                Write-Check 'WARN' 'Voice clips' ("Found {0} *.mp3 files in '{1}' (expected 120 from TwowVoice-Server-Workers-V1.0.zip)." -f $mp3Count, $voicesDir)
                $warnings++
            } else {
                Write-Check 'WARN' 'Voice clips' ("0 *.mp3 files in '{0}' (expected 120)." -f $voicesDir)
                $missingWorkersOrVoices = $true
                $warnings++
            }
        } else {
            Write-Check 'WARN' 'Voice clips' ("Directory missing: '{0}'." -f $voicesDir)
            $missingWorkersOrVoices = $true
            $warnings++
        }

        $ttsDir = Join-Path $ServerDir 'voice_models\tts'
        $ttsRequiredSpecs = @(
            @{ Label = 'lm_main'; Options = @('lm_main.int8.onnx', 'lm_main.onnx') },
            @{ Label = 'lm_flow'; Options = @('lm_flow.int8.onnx', 'lm_flow.onnx') },
            @{ Label = 'encoder'; Options = @('encoder.onnx') },
            @{ Label = 'vocab'; Options = @('vocab.json') },
            @{ Label = 'token_scores'; Options = @('token_scores.json') },
            @{ Label = 'text_conditioner'; Options = @('text_conditioner.onnx') },
            @{ Label = 'decoder'; Options = @('decoder.int8.onnx', 'decoder.onnx') }
        )
        if (Test-Path -LiteralPath $ttsDir -PathType Container) {
            $missingTts = @()
            foreach ($spec in $ttsRequiredSpecs) {
                $hit = $false
                foreach ($opt in $spec.Options) {
                    if (Test-Path -LiteralPath (Join-Path $ttsDir $opt) -PathType Leaf) { $hit = $true; break }
                }
                if (-not $hit) { $missingTts += ($spec.Options -join '|') }
            }
            if ($missingTts.Count -eq 0) {
                Write-Check 'OK' 'TTS models (7 files)' ("All 7 required PocketTTS files present in '{0}'." -f $ttsDir)
            } else {
                Write-Check 'WARN' 'TTS models (7 files)' ("Missing in '{0}': {1}" -f $ttsDir, ($missingTts -join ', '))
                $warnings++
            }
        } else {
            Write-Check 'WARN' 'TTS models (7 files)' ("Directory missing: '{0}'." -f $ttsDir)
            $warnings++
        }

        $sttDir = Join-Path $ServerDir 'voice_models\stt'
        if (Test-Path -LiteralPath $sttDir -PathType Container) {
            $sileroPath = Join-Path $sttDir 'ggml-silero-v6.2.0.bin'
            if (Test-Path -LiteralPath $sileroPath -PathType Leaf) {
                Write-Check 'OK' 'STT Silero VAD' $sileroPath
            } else {
                Write-Check 'WARN' 'STT Silero VAD' ("Missing '{0}'." -f $sileroPath)
                $warnings++
            }
            $whisperBins = @(Get-ChildItem -LiteralPath $sttDir -Filter 'ggml-*.bin' -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne 'ggml-silero-v6.2.0.bin' })
            if ($whisperBins.Count -gt 0) {
                Write-Check 'OK' 'STT Whisper model' ("Found: {0}" -f (($whisperBins | ForEach-Object { $_.Name }) -join ', '))
            } else {
                Write-Check 'WARN' 'STT Whisper model' ("No ggml-*.bin Whisper model found in '{0}'." -f $sttDir)
                $warnings++
            }
        } else {
            Write-Check 'WARN' 'STT models' ("Directory missing: '{0}'." -f $sttDir)
            $warnings++
        }

        if ($missingWorkersOrVoices) {
            Write-Output ''
            Write-Output '  Download prebuilt Windows x64 workers + 120 GPL-3.0 designed voices:'
            Write-Output ("    TwowVoice-Server-Workers-V1.0.zip -> {0}" -f $ServerWorkersReleaseUrl)
            Write-Output '    Extract directly into your Server\bin\ folder (next to mangosd.exe).'
            Write-Output '    Install Microsoft VC++ 2015-2022 Redistributable (x64) if vcruntime140.dll/msvcp140.dll is missing.'
            Write-Output '  (Players do NOT need the server zip — they only need TwowVoice-Client-V1.0.zip from:'
            Write-Output ("    {0} )" -f $ClientReleaseUrl)
        }
        Write-Output ''
        Write-Check 'INFO' 'Working directory note' 'Default relative paths (TtsVoicesAddonRoot = voice_models, TtsModelDir = voice_models/tts, SttModelDir = voice_models/stt) resolve relative to mangosd''s CWD. Launch mangosd from Server\bin\ or set absolute paths in .conf.'
    }
    Write-Output ''
}

# -----------------------------------------------------------------------------
# 9. Printed next commands (NEVER auto-executed)
# -----------------------------------------------------------------------------
$cmakeSource = if ($CoreRoot) { $CoreRoot } else { '<path-to-core>' }
$cmakeBuild = if ($CoreRoot) { Join-Path (Split-Path -Parent $CoreRoot) 'build-twow-voice' } else { '<out-of-tree-build-dir>' }
$installPrefix = if ($ServerDir) { $ServerDir } else { '<path-to-server-bin>' }

Write-Output '--- Recommended Commands (NOT executed automatically) ---'
Write-Output '1. Configure & build out-of-tree (static modules; requires operator approval):'
Write-Output ("   cmake -S `"{0}`" -B `"{1}`" -A x64 -DMODULES=static -DCMAKE_INSTALL_PREFIX=`"{2}`"" -f $cmakeSource, $cmakeBuild, $installPrefix)
Write-Output ("   cmake --build `"{0}`" --config RelWithDebInfo --target mangosd" -f $cmakeBuild)
Write-Output ''
Write-Output '2. Backup characters DB BEFORE applying SQL (NEVER place rollback SQL in data\sql\):'
Write-Output '   mysqldump -u <user> -p --single-transaction <characters_db> > characters_backup_before_twow_voice.sql'
Write-Output ("   mysql -u <user> -p <characters_db> < `"{0}`"" -f $sqlPathForPrint)
Write-Output ''
Write-Output '3. Model download preview (dry-run) / opt-in download:'
Write-Output ("   .\tools\Get-VoiceModels.ps1 -ManifestPath .\tools\MODEL_PACK_MANIFEST.json -ModelRoot `"{0}\voice_models`" -SttModel {1} -IncludeTts -DryRun" -f $installPrefix, $SttModel)
Write-Output ("   .\tools\Get-VoiceModels.ps1 -ManifestPath .\tools\MODEL_PACK_MANIFEST.json -ModelRoot `"{0}\voice_models`" -SttModel {1} -IncludeTts -Download -AcceptModelLicenses" -f $installPrefix, $SttModel)
Write-Output ''
Write-Output ("Summary: {0} failure(s), {1} warning(s)." -f $failures, $warnings)
if ($failures -gt 0) { exit 1 }
exit 0
