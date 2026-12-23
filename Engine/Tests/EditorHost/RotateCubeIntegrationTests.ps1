param(
    [Parameter(Mandatory)][ValidateSet('Legacy', 'NativeCpp', 'NativeCppTables')][string]$Mode,
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$CMake,
    [Parameter(Mandatory)][string]$Toolchain,
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string]$EngineVersion,
    [Parameter(Mandatory)][string]$EditorTest,
    [Parameter(Mandatory)][string]$ProjectTool,
    [Parameter(Mandatory)][string]$AppTest,
    [string]$FixtureParent
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

# MSBuild が深い Fixture Path で失敗しないよう、短い専用 Root を作る
if (!$FixtureParent) { $FixtureParent = Join-Path $EngineRoot 'out' }
$taskParent = [IO.Directory]::CreateDirectory($FixtureParent).FullName
$taskRoot = Join-Path $taskParent ('r' + [Guid]::NewGuid().ToString('N').Substring(0, 7))
New-Item -ItemType Directory -Path $taskRoot -ErrorAction Stop | Out-Null
$taskProject = Join-Path $taskRoot 'Game'
$taskTestTables = $Mode -eq 'NativeCppTables'

try
{
    if ($Mode -eq 'Legacy')
    {
        # Source と Content だけを複写し、Sample 本体と既存の成果物を変更しない
        $taskSample = Join-Path $EngineRoot 'Samples/RotateCube'
        New-Item -ItemType Directory -Path $taskProject | Out-Null
        foreach ($taskName in 'RotateCube.cueproj', 'Source', 'Content')
        {
            Copy-Item -LiteralPath (Join-Path $taskSample $taskName) -Destination $taskProject -Recurse
        }
        $taskProjectFile = Join-Path $taskProject 'RotateCube.cueproj'
    }
    else
    {
        $taskOutput = & $ProjectTool create --directory $taskProject --name 'Rotate Cube Native' `
            --application-name RotateNative --template RotateCube --engine-version $EngineVersion --script-mode native-cpp
        if ($LASTEXITCODE -ne 0) { throw "ProjectTool create failed: $taskOutput" }
        $taskCreated = $taskOutput | ConvertFrom-Json
        if (!$taskCreated.success) { throw "ProjectTool create failed: $($taskCreated.message)" }
        $taskProjectFile = Join-Path $taskProject 'RotateNative.cueproj'
    }

    if ($taskTestTables)
    {
        $taskLayout = ConvertFrom-StringData ([IO.File]::ReadAllText($taskProjectFile))
        $taskContent = Join-Path $taskProject $taskLayout.contentRoot
        $taskSource = Join-Path $taskProject $taskLayout.sourceRoot

        # 実際の CSV を Editor と製品の両方で使い、Script の型付き参照と日英の保持を検証する
        $taskData = [IO.Directory]::CreateDirectory((Join-Path $taskContent 'Data')).FullName
        [IO.File]::WriteAllText((Join-Path $taskData 'Items.csv'),
            "id,name_key,attack,price`niron_sword,item.iron_sword.name,12,300`n")
        [IO.File]::WriteAllText((Join-Path $taskData 'ItemNames.csv'),
            "key,ja,en`nitem.iron_sword.name,鉄の剣,Iron Sword`nenemy.slime.name,スライム,Slime`n")
        [IO.File]::WriteAllText((Join-Path $taskData 'Enemies.csv'),
            "id,name_key,hp,attack,attack_interval_ms`nslime,enemy.slime.name,32,3,750`n")
        [IO.File]::WriteAllText((Join-Path $taskSource 'RotateCube.cpp'), @'
#include <Script/ModuleEntry.h>

namespace
{
/// @brief Inspector で指定した表を Script から参照するテスト用 Behaviour
class RotateCubeBehaviour final : public cue::Behaviour
{
  public:
    /// @brief Scene が参照する設定項目を登録する
    [[nodiscard]] static cue::ScriptRegistration registration();

    /// @brief 表から取得した攻撃力を、Editor と製品のフレームで観測可能な位置へ反映する
    void start() override
    {
        const auto sword = open_table(m_items).get("iron_sword");
        const auto names = open_table(m_names);
        const auto name = names.get(sword.nameKey);
        const auto enemy = open_table(m_enemies).get("slime");
        const auto enemyName = names.get(enemy.nameKey);
        if (name.ja != "鉄の剣" || name.en != "Iron Sword" || sword.price != 300 ||
            enemy.hp != sword.attack + 20 || enemy.attack != 3 || enemy.attackIntervalMs != 750 ||
            enemyName.ja != "スライム" || enemyName.en != "Slime")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "RotateCube.test_table_values"};
        }
        // 同じ Cook 済みテーブルの言語を変更し、欠損時も表示文字列が得られることを確認する
        cue::GameLocalization labels(names);
        const auto japanese = labels.text(sword.nameKey);
        labels.set_language(cue::GameLanguage::English);
        const auto english = labels.text(sword.nameKey);
        const auto enemyEnglish = labels.text(enemy.nameKey);
        labels.set_language(cue::GameLanguage::Japanese);
        if (japanese != "鉄の剣" || english != "Iron Sword" || enemyEnglish != "Slime" ||
            labels.text(enemy.nameKey) != "スライム" || labels.text("no.translation") != "no.translation" ||
            labels.text("no.translation", "名前未設定") != "名前未設定")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "RotateCube.localization"};
        }
        transform.position.x = static_cast<float>(sword.attack) / 100.0f;
        auto camera = find_by_name("Camera");
        if (!camera.has_value())
        {
            throw *camera.try_error();
        }
        auto selected = camera.try_value()->set_main_camera();
        if (!selected.has_value())
        {
            throw *selected.try_error();
        }
    }

    /// @brief Script が設定した位置を保持しながら Cube を回転させる
    void update() override
    {
        if (m_isRotating)
        {
            transform.rotate.y += m_speedDegrees * delta_time_seconds();
        }
    }

  private:
    cue::TableRef<cue::ItemRow> m_items;
    cue::TableRef<cue::ItemNameRow> m_names;
    cue::TableRef<cue::EnemyRow> m_enemies;
    float m_speedDegrees = 90.0f;
    bool m_isRotating = true;
};

CUE_BEGIN_SCRIPT_PROPERTIES(RotateCubeBehaviour, "sample.RotateCube", "Rotate Cube", 1)
    CUE_PROPERTY("speed", m_speedDegrees, 90.0f);
    CUE_PROPERTY("isRotating", m_isRotating, true);
    CUE_PROPERTY("items", m_items, {});
    CUE_PROPERTY("names", m_names, {});
    CUE_PROPERTY("enemies", m_enemies, {});
CUE_END_SCRIPT_PROPERTIES()
} // namespace

CUE_DEFINE_SCRIPT(RotateCubeBehaviour, RotateCubeBehaviour::registration())
'@)
    }

    $taskDescriptor = [IO.File]::ReadAllText($taskProjectFile)
    if (($Mode -eq 'Legacy' -and ($taskDescriptor -cnotmatch '(?m)^formatVersion=1\r?$' -or
                                  $taskDescriptor -cmatch '(?m)^scriptMode=')) -or
        ($Mode -ne 'Legacy' -and $taskDescriptor -cnotmatch '(?m)^scriptMode=native-cpp\r?$'))
    {
        throw "Unexpected script mode in $taskProjectFile"
    }
    $taskHash = (Get-FileHash -LiteralPath $taskProjectFile).Hash

    $taskEditorArguments = @($taskProjectFile, $EngineRoot, $CMake, $Toolchain, $VcpkgRoot)
    if ($taskTestTables) { $taskEditorArguments += '--tables' }
    & $EditorTest @taskEditorArguments
    if ($LASTEXITCODE -ne 0) { throw "Editor integration failed: $LASTEXITCODE" }

    # 成果物を別 CWD から実行し、製品での姿勢と CSV 再取り込み後の攻撃力を確認する
    $taskExpectedX = if ($taskTestTables) { '0.15' } else { '0.25' }
    & $AppTest (Join-Path $taskProject 'Build/Windows/x64/Release/App') --check-cooked $taskExpectedX
    if ($LASTEXITCODE -ne 0) { throw "Release App rotation or Cook validation failed: $LASTEXITCODE" }
    if ((Get-FileHash -LiteralPath $taskProjectFile).Hash -ne $taskHash)
    {
        throw 'The existing project descriptor was rewritten'
    }
    Write-Output "$Mode Release App rendered and rotated the edited Cube"
    if ($taskTestTables) { Write-Output 'Release App tables passed: item attack 15, enemy HP 35, Japanese and English names, language switch and missing-key fallback' }
}
catch
{
    Write-Output "RotateCube fixture retained for diagnosis: $taskRoot"
    throw
}

# この呼び出しで新規作成した Root だけを削除する
$taskResolved = (Resolve-Path -LiteralPath $taskRoot).Path
if ((Split-Path -Parent $taskResolved) -ne $taskParent -or $taskResolved -ne $taskRoot)
{
    throw "Unexpected test cleanup path: $taskResolved"
}
Remove-Item -LiteralPath $taskResolved -Recurse -Force
