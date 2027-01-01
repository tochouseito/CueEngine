[CmdletBinding(DefaultParameterSetName='Sign')]
param(
    [string]$BuildDirectory,
    [string]$OutputDirectory,
    [Parameter(Mandatory, ParameterSetName='Sign')][string]$SigningKeyFile,
    [Parameter(Mandatory, ParameterSetName='Prepare')][switch]$PrepareOnly,
    [Parameter(ParameterSetName='Prepare')][ValidateNotNullOrEmpty()][string]$PartsDirectory,
    [Parameter(Mandatory, ParameterSetName='Stage')][ValidateSet('Development', 'Release')][string]$StageOnly,
    [string]$CrtDirectory,
    [switch]$SkipBuild,
    [switch]$SourceOnly,
    [switch]$AllowDirtyLocal,
    [long]$PartSizeBytes = 1073741824,
    [long]$SinglePackageLimitBytes = 2147483647
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Scripts/PackageCommon.ps1')
. (Join-Path $PSScriptRoot 'EnginePackageParts.ps1')
$engineRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$definition = Read-CueVersion (Join-Path $engineRoot 'Engine/Version.json') engine
$version = $definition.version
if ($SourceOnly -and ($StageOnly -or $PartsDirectory)) { throw 'Split SDK builds require Release libraries' }
if ($PartsDirectory -and ($SkipBuild -or $BuildDirectory -or $CrtDirectory)) { throw 'Assembly uses only the staged SDK parts' }
if ($StageOnly -and !$OutputDirectory) { throw 'Staging requires a separate output directory' }
if (-not $BuildDirectory) { $BuildDirectory = Join-Path $engineRoot 'out/build/windows-vs2026-package' }
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $engineRoot "out/packages/Engine/$version" }
$buildRoot = Assert-CuePlainPath $BuildDirectory
$outputRoot = Assert-CuePlainPath $OutputDirectory
if (-not (Test-CuePositiveSize $PartSizeBytes 2147483647) -or
    -not (Test-CuePositiveSize $SinglePackageLimitBytes 2147483647)) { throw 'Invalid package part limits' }
if (!$PrepareOnly -and !$StageOnly -and !(Test-Path -LiteralPath $SigningKeyFile -PathType Leaf)) { throw 'Package signing key is required' }
if (Test-Path -LiteralPath $outputRoot) { throw "Package output already exists: $outputRoot" }

# 公開用は確定した Source から生成する。作業中 Tree はローカル検証に限って明示許可する
$commit = (& git -C $engineRoot rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or $commit -cnotmatch '^[0-9a-f]{40}$') { throw 'A valid source commit is required' }
$dirty = @(& git -C $engineRoot status --porcelain).Count -gt 0
if ($dirty -and -not $AllowDirtyLocal) { throw 'Public packages require a clean checkout; use AllowDirtyLocal only for local validation' }
$buildId = $commit + $(if ($dirty) { '-dirty' } else { '' })

# Build 定義は CMake を正本とし、通常の Debug 開発 Tree と配布用 Tree を混ぜない
if (!$SkipBuild -and !$PartsDirectory)
{
    . (Join-Path $engineRoot 'scripts/vcpkg_environment.ps1')
    $env:VCPKG_ROOT = get_vcpkg_root
    Push-Location -LiteralPath $engineRoot
    try
    {
        & cmake --preset windows-vs2026 -B $buildRoot '-DBUILD_TESTING=OFF' '-DCUE_GAME_PROJECT=' '-DCUE_DISTRIBUTION_BUILD=ON' '-DCUE_RUNTIME_SOURCE_DIR='
        if ($LASTEXITCODE -ne 0) { throw 'Engine package Configure failed' }
        if ($StageOnly -ne 'Release')
        {
            & cmake --build $buildRoot --config Development --target CueEditorHost CuePlayHost CueProjectTool CueAssetCooker --parallel
            if ($LASTEXITCODE -ne 0) { throw 'Engine package Build failed' }
        }
        # Editor の Development 構成とは分離し、製品と同じ Release の実装を一度だけ生成する
        if (!$SourceOnly -and $StageOnly -ne 'Development')
        {
            & cmake --build $buildRoot --config Release --target CueGameLibraries --parallel
            if ($LASTEXITCODE -ne 0) { throw 'Game library build failed' }
        }
    }
    finally { Pop-Location }
}
$cacheFile = Join-Path $buildRoot 'CMakeCache.txt'

# 複数一致や空値を診断し、別 Tree の依存物を推測でコピーしない
function Read-CueCache([string]$Name)
{
    $lines = @(Get-Content -LiteralPath $cacheFile | Where-Object { $_ -cmatch ('^' + [regex]::Escape($Name) + ':[^=]+=') })
    if ($lines.Count -ne 1) { throw "Package cache value is missing or ambiguous: $Name" }
    return $lines[0].Split('=', 2)[1]
}
function Assert-CuePackageBuild
{
    if (!(Test-Path -LiteralPath $cacheFile -PathType Leaf)) { throw 'Package CMake cache is missing' }
    if ((Read-CueCache 'CUE_DISTRIBUTION_BUILD') -cne 'ON') { throw 'Package binaries must use CUE_DISTRIBUTION_BUILD=ON' }
    if (Select-String -LiteralPath $cacheFile -Pattern '^CUE_RUNTIME_SOURCE_DIR:[^=]+=.+$' -Quiet)
    {
        throw 'A distribution SDK must use the bundled CueRuntime'
    }
    if ([IO.Path]::GetFullPath((Read-CueCache 'CMAKE_HOME_DIRECTORY')) -ine $engineRoot) { throw 'Build directory belongs to another Engine checkout' }

    # Binary に埋めた識別値を正本にし、別 Commit の既存出力へ新しいラベルを付けない
    $generatedHeader = Join-Path $buildRoot 'Generated/EngineInstallation/EngineVersion.h'
    $builtVersion = @(Select-String -LiteralPath $generatedHeader -Pattern '^#define CUE_ENGINE_VERSION "([^"\r\n]+)"$')
    $builtIdentifier = @(Select-String -LiteralPath $generatedHeader -Pattern '^#define CUE_ENGINE_BUILD_ID "([0-9A-Za-z._+-]+)"$')
    if ($builtVersion.Count -ne 1 -or $builtIdentifier.Count -ne 1 -or
        $builtVersion[0].Matches[0].Groups[1].Value -cne $version -or
        $builtIdentifier[0].Matches[0].Groups[1].Value -cne $buildId)
    {
        throw 'Built binaries do not match the requested version and source identity; rebuild before packaging'
    }
}

function Copy-CueDevelopmentPayload([string]$Payload)
{
    # Source-backed SDK とビルド時の変換器を含める。ゲームや検証結果は同梱しない
    foreach ($name in @('CMakeLists.txt', 'CMakePresets.json', 'LICENSE.txt'))
    {
        [IO.File]::Copy((Join-Path $engineRoot $name), (Join-Path $payload $name), $false)
    }
    foreach ($name in @('Engine/Source', 'Engine/Shader', 'cmake', 'Templates', 'ThirdParty/Fonts', 'ThirdParty/Ports'))
    {
        Copy-CuePackageTree (Join-Path $engineRoot $name) (Join-Path $payload $name)
    }
    # サンプルは利用者が書き込み可能な場所に複製する。中間生成物や個人設定は配布しない
    foreach ($sample in 'RotateCube', 'Navigation', 'GameUI', 'MaterialParameters', 'SpatialAudio', 'TriggerCrossing', 'Locomotion', 'AnimationController', 'NavigationLinks',
        'CameraAim', 'PrefabPool', 'TimelineFlight')
    {
        $sourceRoot = Join-Path $engineRoot "Samples/$sample"
        $destination = Join-Path $payload "Samples/$sample"
        foreach ($folder in 'Content', 'Source')
        {
            $from = Assert-CuePlainPath (Join-Path $sourceRoot $folder)
            $folders = [Collections.Generic.Stack[string]]::new()
            $folders.Push($from)
            while ($folders.Count -gt 0)
            {
                foreach ($item in Get-ChildItem -LiteralPath ($folders.Pop()))
                {
                    if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Unexpected link in $sample" }
                    if ($item.PSIsContainer)
                    {
                        if ($item.Name -notin @('Build','Intermediate','bin','obj')) { $folders.Push($item.FullName) }
                        continue
                    }
                    if ($item.Name -ne 'CMakeLists.txt' -and $item.Extension -notin @(
                        '.md','.cueide','.cs','.cuemodel','.cuemat','.cueanimcontroller','.cuescene','.cueprefab','.cuefx','.cuefxmodule',
                        '.wav','.cuesound','.cueinput','.png','.cuemeta')) { continue }
                    $file = Join-Path $destination ([IO.Path]::GetRelativePath($sourceRoot, $item.FullName))
                    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($file))
                    [IO.File]::Copy($item.FullName, $file, $false)
                }
            }
        }
        foreach ($name in @("$sample.cueproj", 'README.md'))
        {
            $file = Join-Path $sourceRoot $name
            if ([IO.File]::Exists($file)) { [IO.File]::Copy((Assert-CuePlainPath $file), (Join-Path $destination $name)) }
        }
    }
    [IO.File]::Copy((Join-Path $engineRoot 'Samples/README.md'), (Join-Path $payload 'Samples/README.md'))
    # 開発環境の bin / obj や個人設定を SDK に含めず、再ビルドに必要な入力だけを配布する
    $bridge = Join-Path $payload 'Tools/VisualStudioBridge'
    [void][IO.Directory]::CreateDirectory($bridge)
    foreach ($name in @('VisualStudioBridge.csproj', 'App.config', 'Program.cs', 'FolderWorkspace.cs',
        'NativeMethods.cs', 'VisualStudioAutomation.cs'))
    {
        $source = Assert-CuePlainPath (Join-Path $engineRoot "Tools/VisualStudioBridge/$name")
        [IO.File]::Copy($source, (Join-Path $bridge $name), $false)
    }
    [IO.Directory]::CreateDirectory((Join-Path $payload 'Engine')) | Out-Null
    # 移行と復元の入口を配布する。検証用プロジェクト、ネイティブ補助の移植例は含めない
    $migration = Join-Path $payload 'Tools/CueRuntimeMigration'
    [void][IO.Directory]::CreateDirectory($migration)
    foreach ($name in @('Common.ps1', 'Migrate.ps1', 'Restore.ps1', 'README.md'))
    {
        [IO.File]::Copy((Join-Path $engineRoot "Tools/CueRuntimeMigration/$name"), (Join-Path $migration $name), $false)
    }
    # 旧 Native の比較用処理を除き、C# 移行例と共有テンプレートを SDK に収録する
    $dungeon = Join-Path $migration 'Examples/Dungeon'
    $exampleRoot = Join-Path $engineRoot 'Tools/CueRuntimeMigration/Examples/Dungeon'
    [void][IO.Directory]::CreateDirectory($dungeon)
    foreach ($source in Get-ChildItem -LiteralPath $exampleRoot -File) {
        if ($source.Extension -eq '.cs' -or $source.Name -in 'README.md','ImportSave.ps1') {
            [IO.File]::Copy((Assert-CuePlainPath $source.FullName), (Join-Path $dungeon $source.Name), $false)
        }
    }
    Copy-CuePackageTree (Join-Path $exampleRoot 'Shared') (Join-Path $dungeon 'Shared')
    [IO.File]::Copy((Join-Path $engineRoot 'Engine/Version.json'), (Join-Path $payload 'Engine/Version.json'), $false)
    Copy-CuePackageTree (Join-Path $engineRoot 'ThirdParty/Licenses') (Join-Path $payload 'ThirdParty/Licenses')
    Copy-CuePackageTree (Join-Path $engineRoot 'ThirdParty/Licenses') (Join-Path $payload 'Licenses')
    [IO.File]::Copy((Join-Path $engineRoot 'ThirdParty/THIRD_PARTY_NOTICES.md'), (Join-Path $payload 'Licenses/THIRD_PARTY_NOTICES.md'), $false)
    [IO.File]::Copy((Join-Path $engineRoot 'LICENSE.txt'), (Join-Path $payload 'Licenses/CueEngine-MIT.txt'), $false)
    foreach ($name in @('WinPixEventRuntime.cmake', 'DirectXShaderCompiler.cmake', 'vcpkg.json', 'vcpkg-configuration.json'))
    {
        [IO.File]::Copy((Join-Path $engineRoot "ThirdParty/$name"), (Join-Path $payload "ThirdParty/$name"), $false)
    }

    # SDK で再ビルドする Editor と Runtime の依存 File を vcpkg の所有リストから選ぶ
    # Assimp は配布 Editor に静的リンクし、Game SDK に Library や Header を持ち込まない
    # この SDK をリンクしたツリーの依存物と所有リストを組で使う
    $dependencies = Read-CueCache 'VCPKG_INSTALLED_DIR'
    if (![IO.Path]::IsPathFullyQualified($dependencies) -or !(Test-Path -LiteralPath $dependencies -PathType Container)) {
        throw 'Package dependency root is not an installed vcpkg tree'
    }
    $portMetadata = '(copyright|usage|vcpkg_abi_info\.txt|vcpkg\.spdx\.json|vcpkg-spdx-resources\.json)'
    foreach ($portName in @('imgui', 'imguizmo', 'joltphysics', 'libogg', 'libvorbis', 'meshoptimizer',
                            'freetype', 'harfbuzz', 'sqlite3', 'recastnavigation'))
    {
        $fileLists = @(Get-ChildItem -LiteralPath (Join-Path $dependencies 'vcpkg/info') `
            -Filter "${portName}_*_x64-windows.list" -File)
        if ($fileLists.Count -ne 1) { throw "Installed $portName file list is missing or ambiguous" }
        $files = @([IO.File]::ReadAllLines((Assert-CuePlainPath $fileLists[0].FullName)) |
            Where-Object { $_ -and -not $_.EndsWith('/') })
        if ($files.Count -eq 0) { throw "Installed $portName file list is empty" }
        $allowedPath = '^x64-windows/(include|lib|debug/lib|share/' + [regex]::Escape($portName) +
            ')/(?!\.\.?$)[a-zA-Z0-9_.-]+$'
        if ($portName -cin @('freetype','harfbuzz','recastnavigation','sqlite3'))
        {
            # 製品や SDK で使うヘッダーとライブラリだけを対象にする。任意の DLL や補助ツールは収録しない
            $allowedPath = '^x64-windows/(include/((freetype|harfbuzz|recastnavigation)/([a-zA-Z0-9_-]+/)*[a-zA-Z0-9_.-]+\.hh?|(ft2build|sqlite3(ext|-vcpkg-config)?)\.h)|' +
                '(debug/)?(lib/((Recast|Detour(Crowd|TileCache)?|DebugUtils)(-d)?|freetyped?|harfbuzz|sqlite3)\.lib|bin/(freetyped?|harfbuzz|sqlite3)\.dll)|' +
                'share/' + $portName + '/(' + $portMetadata + '|[a-zA-Z0-9_-]+\.cmake)|share/unofficial-sqlite3/unofficial-sqlite3[a-z-]*\.cmake)$'
            $files = @($files | Where-Object { $_ -cnotmatch '\.(pdb|pc)$|/(lib|bin)/harfbuzz-(gpu|raster|subset|vector)\.' })
        }
        if ($portName -ceq 'joltphysics')
        {
            # 階層付き Header と CMake Target、両構成の静的 Library を同じ配置で配布する
            $allowedPath = '^x64-windows/(include/Jolt/([a-zA-Z0-9_-]+/)*[a-zA-Z0-9_.-]+\.(h|inl|cmake|natvis|gliffy)|' +
                '(debug/)?lib/Jolt\.lib|share/Jolt/JoltConfig(-[a-z]+)?\.cmake|' +
                'share/joltphysics/' + $portMetadata + ')$'
        }
        if ($portName -cin @('libogg', 'libvorbis'))
        {
            $audioName = if ($portName -ceq 'libogg') { 'ogg' } else { 'vorbis(file|enc)?' }
            $headerDirectory = if ($portName -ceq 'libogg') { 'ogg' } else { 'vorbis' }
            $config = if ($portName -ceq 'libogg') { 'ogg/Ogg' } else { 'Vorbis/Vorbis' }
            $allowedPath = '^x64-windows/(include/' + $headerDirectory + '/[a-zA-Z0-9_]+\.h|' +
                '(debug/)?(lib/' + $audioName + '\.lib|bin/' + $audioName + '\.dll)|' +
                'share/' + $config + '(Config(Version)?|Targets(-[a-z]+)?)\.cmake|' +
                'share/' + $portName + '/' + $portMetadata + ')$'
            $files = @($files | Where-Object { $_ -cnotmatch '\.(pdb|pc)$' })
        }
        foreach ($name in $files)
        {
            if ($name -cnotmatch $allowedPath)
            {
                throw "Unexpected file in the $portName SDK list: $name"
            }
            $dependencySource = Assert-CuePlainPath (Join-Path $dependencies $name)
            $dependencyTarget = Assert-CuePlainPath (Join-Path $payload "ThirdParty/vcpkg_installed/$name")
            [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dependencyTarget)) | Out-Null
            [IO.File]::Copy($dependencySource, $dependencyTarget, $false)
        }
    }
    $packageDirectory = Join-Path $payload 'ThirdParty/Packages'
    [IO.Directory]::CreateDirectory($packageDirectory) | Out-Null
    $pixArchive = Join-Path $buildRoot 'ThirdParty/WinPixEventRuntime-1.0.240308001.zip'
    $pixOverride = Read-CueCache 'CUE_PIX_ARCHIVE'
    if ($pixOverride) { $pixArchive = $pixOverride }
    $dxcArchive = Read-CueCache 'CUE_DXC_ARCHIVE'
    foreach ($archive in @($pixArchive, $dxcArchive))
    {
        if (-not (Test-Path -LiteralPath $archive -PathType Leaf)) { throw 'Verified dependency archive is missing' }
        [IO.File]::Copy($archive, (Join-Path $packageDirectory ([IO.Path]::GetFileName($archive))), $false)
    }
    # SDK の Source Build では版を固定した Ozz をオフラインで展開する
    $ozzArchive = Read-CueCache 'CUE_OZZ_ARCHIVE'
    if (-not (Test-Path -LiteralPath $ozzArchive -PathType Leaf)) { throw 'Verified ozz-animation archive is missing' }
    [IO.File]::Copy($ozzArchive, (Join-Path $packageDirectory 'OzzAnimation-0.16.0.tar.gz'), $false)

    $editorDirectory = Join-Path $payload 'Bin/Editor'
    $toolDirectory = Join-Path $payload 'Bin/Tools'
    [IO.Directory]::CreateDirectory($editorDirectory) | Out-Null
    [IO.Directory]::CreateDirectory($toolDirectory) | Out-Null
    $binaries = Join-Path $buildRoot 'bin/Development'
    foreach ($name in @('CueEditorHost.exe', 'CuePlayHost.exe', 'VisualStudioBridge.exe', 'VisualStudioBridge.exe.config',
        'dxcompiler.dll', 'dxil.dll', 'WinPixEventRuntime.dll', 'harfbuzz.dll', 'freetype.dll', 'ogg.dll', 'vorbis.dll', 'vorbisfile.dll'))
    {
        [IO.File]::Copy((Join-Path $binaries $name), (Join-Path $editorDirectory $name), $false)
    }
    foreach ($name in @('CueEditorHost.pdb', 'CuePlayHost.pdb', 'VisualStudioBridge.pdb'))
    {
        $file = Join-Path $binaries $name
        if (Test-Path -LiteralPath $file -PathType Leaf) { [IO.File]::Copy($file, (Join-Path $editorDirectory $name), $false) }
    }
    Copy-CuePackageTree (Join-Path $binaries 'EngineResources') (Join-Path $editorDirectory 'EngineResources')
    # 音源検査でも再生と同じ Vorbis Decoder を使う
    foreach ($name in @('ogg.dll', 'vorbis.dll', 'vorbisfile.dll', 'sqlite3.dll'))
    {
        [IO.File]::Copy((Join-Path $binaries $name), (Join-Path $toolDirectory $name), $false)
    }
    foreach ($name in @('CueProjectTool.exe', 'CueProjectTool.pdb', 'CueAssetCooker.exe', 'CueAssetCooker.pdb'))
    {
        $file = Join-Path $binaries $name
        if (Test-Path -LiteralPath $file -PathType Leaf) { [IO.File]::Copy($file, (Join-Path $toolDirectory $name), $false) }
        elseif ($name.EndsWith('.exe')) { throw "Required tool executable is missing: $name" }
    }

    # 再配布一覧に属する Retail CRT のみを app-local に配置する
    if (-not $CrtDirectory)
    {
        $vsRoot = Read-CueCache 'CMAKE_GENERATOR_INSTANCE'
        $redistRoot = Join-Path $vsRoot 'VC/Redist/MSVC'
        $redist = Get-ChildItem -LiteralPath $redistRoot -Directory | Where-Object Name -Match '^[0-9]+\.[0-9]+\.[0-9]+$' |
            Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
        if (-not $redist) { throw 'Retail VC++ redistributable directory is missing' }
        $crt = @(Get-ChildItem -LiteralPath (Join-Path $redist.FullName 'x64') -Directory | Where-Object Name -Match '^Microsoft\.VC[0-9]+\.CRT$')
        if ($crt.Count -ne 1) { throw 'Retail CRT selection is ambiguous' }
        $CrtDirectory = $crt[0].FullName
    }
    $null = Assert-CuePlainPath $CrtDirectory
    foreach ($file in Get-ChildItem -LiteralPath $CrtDirectory -Filter '*.dll' -File)
    {
        foreach ($destination in @($editorDirectory, $toolDirectory))
        {
            [IO.File]::Copy($file.FullName, (Join-Path $destination $file.Name), $false)
        }
    }
}

$stage = New-CuePackageStage $outputRoot
$payload = Join-Path $stage 'payload'
[IO.Directory]::CreateDirectory($payload) | Out-Null
try
{
    $descriptor = @(
        'formatVersion=1', 'product=engine', "version=$version", "buildId=$buildId", 'platform=Windows',
        'architecture=x64', 'configuration=Development', "sdkAbiVersion=$($definition.sdkAbiVersion)",
        'projectFormatMin=1', 'projectFormatMax=2', 'editor=Bin/Editor/CueEditorHost.exe',
        'projectTool=Bin/Tools/CueProjectTool.exe', "useLeaseId=engine-$version-windows-x64"
    ) -join "`n"
    $descriptorFile = Join-Path $payload 'engine.cueengine'
    if ($PartsDirectory)
    {
        # 結合用 Runner では再 Configure せず、Development の配布物だけを引き継ぐ
        Copy-CuePackageTree (Join-Path $PartsDirectory 'Development/payload') $payload
        if ([IO.File]::ReadAllText($descriptorFile) -cne ($descriptor + "`n") -or
            (Test-Path -LiteralPath (Join-Path $payload 'Lib')))
        {
            throw 'Unexpected Development SDK identity or bundled libraries'
        }
        foreach ($binary in 'Editor/CueEditorHost.exe', 'Editor/CuePlayHost.exe', 'Tools/CueProjectTool.exe', 'Tools/CueAssetCooker.exe')
        {
            if (!(Test-Path -LiteralPath (Join-Path $payload "Bin/$binary") -PathType Leaf)) { throw "Missing SDK binary: $binary" }
        }
    }
    else
    {
        Assert-CuePackageBuild
        if ($StageOnly -ne 'Release')
        {
            Copy-CueDevelopmentPayload $payload
            [IO.File]::WriteAllText($descriptorFile, $descriptor + "`n", [Text.UTF8Encoding]::new($false))
        }
    }

    if (!$SourceOnly)
    {
        $plan = Read-CueGameLibraryPlan $buildRoot $PartsDirectory $version $buildId $definition.sdkAbiVersion
        if ($StageOnly -eq 'Development')
        {
            # 比較用の情報は payload の外に置き、最終 SDK には含めない
            Write-CueJson (Join-Path $stage 'GameLibraries.json') ([ordered]@{
                identity = $plan.Identity; targets = @($plan.Sources.Keys)
            })
        }
        else
        {
            Copy-CueGameLibraries $plan $payload
        }
    }
    Assert-CueRedistributablePayload $payload
    if ($StageOnly)
    {
        [IO.Directory]::Move($stage, $outputRoot)
        Write-Host "SDK $StageOnly stage: $outputRoot"
        return
    }
    $packageName = "CueEngine-$version-windows-x64.zip"
    $packageFile = Join-Path $stage $packageName
    $expandedSize = New-CueZip $payload $packageFile
    if (-not (Test-CuePositiveSize $expandedSize)) { throw 'Expanded package exceeds the supported limit' }
    $packageSize = (Get-Item -LiteralPath $packageFile).Length
    $packageHash = (Get-FileHash -LiteralPath $packageFile -Algorithm SHA256).Hash.ToLowerInvariant()
    $parts = @(Split-CuePackage $packageFile $PartSizeBytes $SinglePackageLimitBytes)
    $manifestFile = Join-Path $stage 'engine-release.json'
    $manifest = [ordered]@{
        schemaVersion = $(if ($parts.Count -gt 0) { 2 } else { 1 }); product = 'engine'; version = $version; tag = "engine-v$version";
        platform = 'Windows'; architecture = 'x64'; configuration = 'Development'; buildId = $buildId;
        packageFileName = $packageName; packageSha256 = $packageHash;
        packageSize = $packageSize; expandedSize = $expandedSize
    }
    if ($parts.Count -gt 0)
    {
        $manifest.packageParts = $parts
        $null = Assert-CuePackageParts $manifest $stage
        # この呼出しで生成した ZIP だけを削除する。Stage 外や Link は削除しない
        $ownedStage = Assert-CuePlainPath $stage
        $ownedZip = Assert-CuePlainPath $packageFile
        if ([IO.Path]::GetDirectoryName($ownedZip) -ine $ownedStage -or
            [IO.Path]::GetFileName($ownedZip) -cne $packageName -or
            -not (Test-Path -LiteralPath (Join-Path $ownedStage '.cue-package-owner') -PathType Leaf))
        {
            throw 'Refusing to remove a ZIP outside its owned package stage'
        }
        [IO.File]::Delete($ownedZip)
    }
    Write-CueJson $manifestFile $manifest
    # CI は署名鍵なしで梱包し、全試験が成功した別 Job で同じ Manifest と ZIP を再検証する
    if (!$PrepareOnly)
    {
        Protect-CueManifest $manifestFile $SigningKeyFile
    }
    $null = Assert-CuePlainPath $outputRoot
    if (Test-Path -LiteralPath $outputRoot) { throw 'Another package writer has published this output' }
    [IO.Directory]::Move($stage, $outputRoot)
    Write-Host "Engine package: $outputRoot"
}
catch
{
    # 不明な混入 File を再帰削除せず、失敗した所有 Stage を診断用に残す
    Write-Warning "Package generation failed; staging retained: $stage"
    throw
}
