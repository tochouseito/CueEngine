#requires -Version 7.4
$ErrorActionPreference = 'Stop'
$compiler = Split-Path $PSScriptRoot -Parent
$contract = Join-Path $compiler 'Contract.cs'
$fixture = Join-Path $PSScriptRoot '../../../../Tests/Script/EngineApiSurface.cs'
$temporary = [IO.Directory]::CreateTempSubdirectory('CueApi-').FullName
$generated = Join-Path $temporary 'EngineApiSurface.cpp'
$invalid = Join-Path $temporary 'InvalidApi.cs'
try {
    & (Join-Path $compiler 'Compile.ps1') -Source $fixture -Output $generated -TypeId test.EngineApiSurface -Registration EngineApiSurface
    $before = [IO.File]::ReadAllText($generated)
    foreach ($fragment in @('try_component<cue::ScriptMeshRenderer>', 'cue::script::found_entity',
        '.loaded_scene(', 'sphere_cast(', 'capsule_cast(', 'open_table(', 'cue::script::request(',
        'set_effect_parameter(', 'cue::script::play_clip(', 'cue::script::set_display(')) {
        if (!$before.Contains($fragment)) { throw "Missing generated API $fragment" }
    }
    $source = [IO.File]::ReadAllText($fixture)
    foreach ($body in @(
        $source.Replace('AddComponent<TransformComponent>', 'AddComponent<int>'),
        $source.Replace('private ObjectRef target;', '[Property("saved","Saved")] private GameObject saved; private ObjectRef target;'),
        $source.Replace('SetPosition(obj, hit.Position)', 'SetPosition(position: hit.Position, target: obj)')
    )) {
        [IO.File]::WriteAllText($invalid, $body)
        try {
            [CueRuntime.Compiler]::Compile($invalid, $generated, 'test.EngineApiSurface', 'EngineApiSurface', $contract)
            throw 'Invalid script API usage was accepted'
        } catch {
            if ($_.Exception.GetBaseException().Message -notmatch 'InvalidApi\.cs\(\d+,\d+\): error CUE281') { throw }
        }
        if ([IO.File]::ReadAllText($generated) -cne $before) { throw 'Failed compilation replaced previous output' }
    }
    Write-Output 'Engine API generation and rejection checks passed'
} finally {
    foreach ($file in @($invalid, $generated)) {
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
    Remove-Item -LiteralPath $temporary
}
